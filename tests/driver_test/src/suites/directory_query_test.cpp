/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2026 Dokan Project Contributors

  http://dokan-dev.github.io

This program is free software; you can redistribute it and/or modify it under
the terms of the GNU Lesser General Public License as published by the Free
Software Foundation; either version 3 of the License, or (at your option) any
later version.

This program is distributed in the hope that it will be useful, but WITHOUT ANY
WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A
PARTICULAR PURPOSE. See the GNU Lesser General Public License for more details.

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
#include "harness/test_config.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/ntdll.h"
#include "fstest/core/status.h"
#include "sys/public.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dokan_driver_test {
namespace {

using fstest::core::FormatNtStatus;
using fstest::core::FormatWin32Error;
using fstest::core::kShareAll;
using fstest::core::Ntdll;
using fstest::core::UniqueHandle;
namespace nt = fstest::nt;

constexpr UCHAR kIrpMjCreate = 0x00;
constexpr UCHAR kIrpMjClose = 0x02;
constexpr UCHAR kIrpMjDirectoryControl = 0x0C;
constexpr UCHAR kIrpMjCleanup = 0x12;
constexpr UCHAR kIrpMnQueryDirectory = 0x01;

constexpr ULONG kFileOpened = 1;
constexpr ULONG64 kRegularFileContext = 42;
constexpr ULONG64 kCursorDirContext = 1001;
constexpr ULONG kMaxPatternBytes =
    EVENT_CONTEXT_MAX_SIZE - sizeof(EVENT_CONTEXT);
// Windows NtQueryDirectoryFile enforces a 255-WCHAR (510-byte) single-component
// cap on user-mode FileName patterns on Win11+, rejecting >= 256 WCHARs above
// the FSD; keep positive user-mode test patterns <= 255 WCHARs while
// DokanValidateQueryDirectoryPattern enforces kMaxPatternBytes in kernel.
constexpr size_t kMaxUserModePatternChars = 255u;
constexpr int kConcurrentQueryThreads = 8;
constexpr int kConcurrentRaceRounds = 24;
constexpr uint8_t kSentinelByte = 0xA5u;
constexpr ULONG_PTR kIosbInfoSentinel = static_cast<ULONG_PTR>(0xDEADBEEFu);
constexpr size_t kQueryBufBytes = 4096u;
constexpr size_t kCursorBufBytes = 256u;

EVENT_INFORMATION MakeNonBlockingProbe() {
  EVENT_INFORMATION probe{};
  probe.StructSize = sizeof(probe);
  probe.SerialNumber = 0;
  probe.Flags = DOKAN_EVENT_INFO_NONBLOCKING;
  return probe;
}

FsctlOutcome ArmRawSession(HANDLE disk, DWORD timeout_ms) {
  const EVENT_INFORMATION probe = MakeNonBlockingProbe();
  return SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, &probe,
                          sizeof(probe), nullptr, 0, timeout_ms);
}

std::vector<uint8_t> BuildDirReply(ULONG serial, NTSTATUS status,
                                   ULONG64 context, ULONG dir_index,
                                   const uint8_t *payload, ULONG payload_len,
                                   ULONG reported_buffer_len) {
  const size_t total =
      (std::max)(sizeof(EVENT_INFORMATION),
                 offsetof(EVENT_INFORMATION, Buffer) + payload_len);
  std::vector<uint8_t> buf(total, 0u);
  auto *reply = reinterpret_cast<PEVENT_INFORMATION>(buf.data());
  reply->StructSize = static_cast<ULONG>(total);
  reply->SerialNumber = serial;
  reply->Status = status;
  reply->Context = context;
  reply->BufferLength = reported_buffer_len;
  reply->Operation.Directory.Index = dir_index;
  if (payload != nullptr && payload_len > 0) {
    std::memcpy(buf.data() + offsetof(EVENT_INFORMATION, Buffer), payload,
                payload_len);
  }
  return buf;
}

std::vector<uint8_t> BuildSingleBothDirEntry(std::wstring_view name,
                                             ULONG file_index) {
  constexpr size_t kHeaderBytes = offsetof(nt::FileBothDirInfo, file_name);
  const size_t name_bytes = name.size() * sizeof(wchar_t);
  std::vector<uint8_t> buf(kHeaderBytes + name_bytes, 0u);
  auto *entry = reinterpret_cast<nt::FileBothDirInfo *>(buf.data());
  entry->next_entry_offset = 0;
  entry->file_index = file_index;
  entry->file_attributes = FILE_ATTRIBUTE_NORMAL;
  entry->file_name_length = static_cast<ULONG>(name_bytes);
  if (name_bytes > 0) {
    std::memcpy(buf.data() + kHeaderBytes, name.data(), name_bytes);
  }
  return buf;
}

bool ParseBothDirNames(const uint8_t *raw, size_t valid_bytes,
                       std::vector<std::wstring> *names_out,
                       std::string *error_out) {
  constexpr size_t kHeaderBytes = offsetof(nt::FileBothDirInfo, file_name);
  size_t offset = 0;
  while (offset < valid_bytes) {
    if (valid_bytes - offset < kHeaderBytes) {
      *error_out = "Truncated FileBothDirInfo header";
      return false;
    }
    nt::FileBothDirInfo entry{};
    std::memcpy(&entry, raw + offset, kHeaderBytes);
    const size_t remaining = valid_bytes - (offset + kHeaderBytes);
    if (entry.file_name_length > remaining ||
        (entry.file_name_length % sizeof(wchar_t)) != 0) {
      *error_out = "Malformed FileNameLength in FileBothDirInfo";
      return false;
    }
    std::wstring name(entry.file_name_length / sizeof(wchar_t), L'\0');
    if (!name.empty()) {
      std::memcpy(name.data(), raw + offset + kHeaderBytes,
                  entry.file_name_length);
    }
    names_out->push_back(std::move(name));
    if (entry.next_entry_offset == 0) {
      break;
    }
    if (entry.next_entry_offset > valid_bytes - offset) {
      *error_out = "NextEntryOffset extends past buffer";
      return false;
    }
    offset += entry.next_entry_offset;
  }
  return true;
}

bool AllBytesEqual(const uint8_t *buf, size_t len, uint8_t expected) noexcept {
  for (size_t i = 0; i < len; ++i) {
    if (buf[i] != expected) {
      return false;
    }
  }
  return true;
}

struct AsyncDirQueryState {
  UniqueHandle event;
  nt::IoStatusBlock iosb{};
  std::vector<uint64_t> out_words;
  std::wstring pattern_storage;
  nt::UnicodeString pattern_us{};
};

void RecordAbandonedDirQuery() noexcept {
  MarkHarnessLeaked();
  RecordFatalTeardownFailure();
  std::fprintf(stderr,
               "[directory_query_test] NtQueryDirectoryFile did not drain "
               "within %lu ms after CancelIoEx; abandoning async state to "
               "avoid late-completion UAF.\n",
               kCancelDrainTimeoutMs);
  if (IsRunningGtestCase()) {
    try {
      ADD_FAILURE() << "[directory_query_test] NtQueryDirectoryFile did not "
                       "drain within "
                    << kCancelDrainTimeoutMs
                    << " ms after CancelIoEx; abandoning async state.";
    } catch (...) {
    }
  }
}

struct OverlappedDirQueryOptions {
  const std::wstring *pattern = nullptr;
  BOOLEAN return_single_entry = FALSE;
  BOOLEAN restart_scan = FALSE;
  uint8_t buffer_fill = 0u;
  ULONG_PTR initial_iosb_info = 0u;
  DWORD timeout_ms = 0;
};

struct OverlappedDirQueryResult {
  NTSTATUS status = STATUS_UNSUCCESSFUL;
  ULONG_PTR information = 0;
  bool pended = false;
};

// Issues one overlapped NtQueryDirectoryFile using heap-owned state (matching
// raw_ioctl.cpp's cancel-and-drain/abandon discipline). On timeout, cancels
// only this request via its IOSB address, waits kCancelDrainTimeoutMs, and
// abandons the heap allocation if undrained before returning STATUS_IO_TIMEOUT.
OverlappedDirQueryResult RunOverlappedQueryDirectory(
    HANDLE dir_handle, void *out_buf, ULONG out_buf_len,
    const OverlappedDirQueryOptions &opts) {
  OverlappedDirQueryResult result;
  result.information = opts.initial_iosb_info;
  auto state = std::make_unique<AsyncDirQueryState>();
  state->event.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                    /*bInitialState=*/FALSE, nullptr));
  if (!state->event.valid()) {
    result.status = STATUS_INSUFFICIENT_RESOURCES;
    return result;
  }
  state->iosb.status = STATUS_PENDING;
  state->iosb.information = opts.initial_iosb_info;
  const size_t word_count =
      (static_cast<size_t>(out_buf_len) + sizeof(uint64_t) - 1u) /
      sizeof(uint64_t);
  state->out_words.assign((std::max)(word_count, size_t{1}), 0u);
  if (opts.buffer_fill != 0u && out_buf_len > 0) {
    std::memset(state->out_words.data(), opts.buffer_fill, out_buf_len);
  }

  nt::UnicodeString *pat_ptr = nullptr;
  if (opts.pattern != nullptr) {
    state->pattern_storage = *opts.pattern;
    state->pattern_us = nt::MakeUnicodeString(state->pattern_storage.data(),
                                              state->pattern_storage.size());
    pat_ptr = &state->pattern_us;
  }

  NTSTATUS st = Ntdll().NtQueryDirectoryFile(
      dir_handle, state->event.get(), nullptr, &state->iosb, &state->iosb,
      state->out_words.data(), out_buf_len,
      nt::FileInfoClass::FileBothDirectoryInformation, opts.return_single_entry,
      pat_ptr, opts.restart_scan);
  if (st == STATUS_PENDING) {
    result.pended = true;
    const DWORD wait =
        ::WaitForSingleObject(state->event.get(), opts.timeout_ms);
    if (wait != WAIT_OBJECT_0) {
      ::CancelIoEx(dir_handle, reinterpret_cast<LPOVERLAPPED>(&state->iosb));
      if (::WaitForSingleObject(state->event.get(), kCancelDrainTimeoutMs) !=
          WAIT_OBJECT_0) {
        RecordAbandonedDirQuery();
        static_cast<void>(state.release());
      }
      result.status = STATUS_IO_TIMEOUT;
      return result;
    }
    st = state->iosb.status;
  }

  result.status = st;
  result.information = state->iosb.information;
  if (out_buf != nullptr && out_buf_len > 0) {
    std::memcpy(out_buf, state->out_words.data(), out_buf_len);
  }
  return result;
}

bool EnumerateAllOverlapped(HANDLE dir_handle, DWORD timeout_ms,
                            std::set<std::wstring> *names_out,
                            std::string *error_out) {
  names_out->clear();
  std::vector<uint64_t> words(kQueryBufBytes / sizeof(uint64_t), 0u);
  const auto *raw = reinterpret_cast<const uint8_t *>(words.data());
  BOOLEAN restart = TRUE;
  for (int iter = 0; iter < 32; ++iter) {
    OverlappedDirQueryOptions opts;
    opts.restart_scan = restart;
    opts.timeout_ms = timeout_ms;
    const OverlappedDirQueryResult res = RunOverlappedQueryDirectory(
        dir_handle, words.data(), static_cast<ULONG>(kQueryBufBytes), opts);
    restart = FALSE;
    if (res.status == STATUS_NO_MORE_FILES ||
        res.status == STATUS_NO_SUCH_FILE) {
      return true;
    }
    if (res.status != STATUS_SUCCESS) {
      *error_out =
          "EnumerateAllOverlapped failed: " + FormatNtStatus(res.status);
      return false;
    }
    std::vector<std::wstring> batch;
    if (!ParseBothDirNames(
            raw,
            (std::min)(static_cast<size_t>(res.information), kQueryBufBytes),
            &batch, error_out)) {
      return false;
    }
    for (auto &n : batch) {
      names_out->insert(std::move(n));
    }
  }
  *error_out = "EnumerateAllOverlapped exceeded iteration bound";
  return false;
}

bool CreateEventMatchesSuffix(const EVENT_CONTEXT *ev, ULONG ev_len,
                              std::wstring_view suffix) {
  if (ev->MajorFunction != kIrpMjCreate) {
    return false;
  }
  const ULONG name_len = ev->Operation.Create.FileNameLength;
  const ULONG rel_offset = ev->Operation.Create.FileNameOffset;
  const size_t create_offset = offsetof(EVENT_CONTEXT, Operation.Create);
  if ((name_len % sizeof(WCHAR)) != 0 || ev_len < create_offset ||
      rel_offset > ev_len - create_offset ||
      name_len > ev_len - create_offset - rel_offset) {
    return false;
  }
  std::wstring name(name_len / sizeof(WCHAR), L'\0');
  const auto *src =
      reinterpret_cast<const uint8_t *>(&ev->Operation.Create) + rel_offset;
  std::memcpy(name.data(), src, name_len);
  return fstest::core::EndsWithIgnoreCase(name, suffix);
}

void ForEachPulledEvent(
    const std::vector<uint8_t> &buf, ULONG_PTR bytes,
    const std::function<void(const EVENT_CONTEXT *, ULONG)> &fn) {
  size_t off = 0;
  std::vector<uint8_t> aligned;
  while (off < bytes && bytes - off >= sizeof(EVENT_CONTEXT)) {
    ULONG ev_len = 0;
    std::memcpy(&ev_len, buf.data() + off + offsetof(EVENT_CONTEXT, Length),
                sizeof(ev_len));
    if (ev_len < sizeof(EVENT_CONTEXT) || ev_len > bytes - off) {
      break;
    }
    aligned.resize(ev_len);
    std::memcpy(aligned.data(), buf.data() + off, ev_len);
    fn(reinterpret_cast<const EVENT_CONTEXT *>(aligned.data()), ev_len);
    off += ev_len;
  }
}

void SendRawReply(HANDLE disk, const void *reply, ULONG reply_size,
                  DWORD timeout_ms) {
  static_cast<void>(SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, reply,
                                     reply_size, nullptr, 0, timeout_ms));
}

void ReplySimpleCreate(HANDLE disk, ULONG serial, ULONG64 context,
                       ULONG create_flags, DWORD timeout_ms) {
  EVENT_INFORMATION reply{};
  reply.StructSize = sizeof(reply);
  reply.SerialNumber = serial;
  reply.Status = STATUS_SUCCESS;
  reply.Context = context;
  reply.Operation.Create.Flags = create_flags;
  reply.Operation.Create.Information = kFileOpened;
  SendRawReply(disk, &reply, sizeof(reply), timeout_ms);
}

void ReplyIncidental(HANDLE disk, const EVENT_CONTEXT *ev, DWORD timeout_ms) {
  if (ev->MajorFunction == kIrpMjClose) {
    return;
  }
  EVENT_INFORMATION reply{};
  reply.StructSize = sizeof(reply);
  reply.SerialNumber = ev->SerialNumber;
  reply.Context = ev->Context;
  if (ev->MajorFunction == kIrpMjCreate) {
    reply.Status = STATUS_SUCCESS;
    reply.Operation.Create.Information = kFileOpened;
  } else if (ev->MajorFunction == kIrpMjCleanup) {
    reply.Status = STATUS_SUCCESS;
  } else {
    reply.Status = STATUS_NOT_IMPLEMENTED;
  }
  SendRawReply(disk, &reply, sizeof(reply), timeout_ms);
}

struct ConcurrentQueryRoundState {
  explicit ConcurrentQueryRoundState(int threads)
      : barrier(std::make_shared<SyncBarrier>(threads)) {}

  std::shared_ptr<SyncBarrier> barrier;
  UniqueHandle dir_handle;
  DWORD timeout_ms = 15000;
  std::array<std::wstring, kConcurrentQueryThreads> patterns;
  std::array<bool, kConcurrentQueryThreads> pass_null_pattern{};
  std::array<std::set<std::wstring>, kConcurrentQueryThreads> worker_names;
  std::mutex err_mu;
  std::vector<std::string> errors;
};

void RunConcurrentQueryWorker(
    const std::shared_ptr<ConcurrentQueryRoundState> &st, int tid) {
  const size_t idx = static_cast<size_t>(tid);
  const std::wstring *pat_ptr =
      st->pass_null_pattern[idx] ? nullptr : &st->patterns[idx];
  std::vector<uint64_t> buf(kQueryBufBytes / sizeof(uint64_t), 0u);

  if (!st->barrier->ArriveAndWait()) {
    return;
  }

  OverlappedDirQueryOptions opts;
  opts.pattern = pat_ptr;
  opts.restart_scan = TRUE;
  opts.timeout_ms = st->timeout_ms;
  const OverlappedDirQueryResult res =
      RunOverlappedQueryDirectory(st->dir_handle.get(), buf.data(),
                                  static_cast<ULONG>(kQueryBufBytes), opts);
  const NTSTATUS status = res.status;
  const ULONG_PTR info = res.information;
  if (status == STATUS_NO_SUCH_FILE || status == STATUS_NO_MORE_FILES) {
    if (info != 0) {
      std::lock_guard<std::mutex> lock(st->err_mu);
      st->errors.push_back(
          "tid=" + std::to_string(tid) +
          " non-zero info on empty status: " + std::to_string(info));
    }
    return;
  }
  if (status != STATUS_SUCCESS) {
    std::lock_guard<std::mutex> lock(st->err_mu);
    st->errors.push_back("tid=" + std::to_string(tid) +
                         " unexpected status: " + FormatNtStatus(status));
    return;
  }

  std::vector<std::wstring> batch;
  std::string parse_err;
  const auto *raw = reinterpret_cast<const uint8_t *>(buf.data());
  if (!ParseBothDirNames(raw,
                         (std::min)(static_cast<size_t>(info), kQueryBufBytes),
                         &batch, &parse_err)) {
    std::lock_guard<std::mutex> lock(st->err_mu);
    st->errors.push_back("tid=" + std::to_string(tid) + " " + parse_err);
    return;
  }
  for (auto &n : batch) {
    st->worker_names[idx].insert(std::move(n));
  }
}

// Exercises 8 concurrent threads issuing initial NtQueryDirectoryFile calls
// with varying short, long, empty, and NULL FileName patterns on a single
// asynchronous (unserialized) directory handle across multiple rounds. Verifies
// zero heap corruption, UAF, or double-free under Driver Verifier Special Pool
// and proves every concurrent query and post-race scan observe the single
// winning latched pattern.
TEST(DirectoryQuerySuite, ConcurrentInitialQueriesLatchConsistentPattern) {
  const auto &ntdll = Ntdll();
  ASSERT_NE(ntdll.NtQueryDirectoryFile, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  auto fs = ControllableFs::Create(L"DirRaceVol");
  fs->SeedDirectory(L"\\race_dir");
  fs->SeedFile(L"\\race_dir\\alpha_01.txt", {'a'});
  fs->SeedFile(L"\\race_dir\\beta_01.log", {'b'});
  fs->SeedFile(L"\\race_dir\\gamma_01.dat", {'g'});

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring dir_path = mount.Path(L"race_dir");
  const std::set<std::set<std::wstring>> valid_latched_sets = {
      {},
      {L"alpha_01.txt"},
      {L"beta_01.log"},
      {L"gamma_01.dat"},
      {L".", L"..", L"alpha_01.txt", L"beta_01.log", L"gamma_01.dat"},
  };

  for (int round = 0; round < kConcurrentRaceRounds; ++round) {
    SCOPED_TRACE("round=" + std::to_string(round));
    auto st =
        std::make_shared<ConcurrentQueryRoundState>(kConcurrentQueryThreads);
    // Open asynchronously (FILE_FLAG_OVERLAPPED) so the I/O Manager does not
    // serialize concurrent NtQueryDirectoryFile calls behind FileObject->Lock.
    st->dir_handle.reset(::CreateFileW(
        dir_path.c_str(), FILE_LIST_DIRECTORY | SYNCHRONIZE, kShareAll, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
        nullptr));
    ASSERT_TRUE(st->dir_handle.valid()) << FormatWin32Error(::GetLastError());

    st->timeout_ms = timeout_ms;
    st->patterns[0] = L"alpha_*";
    st->patterns[1] = std::wstring(120, L'a') + L"*";
    st->patterns[2] = L"beta_*";
    st->patterns[3] = std::wstring(kMaxUserModePatternChars - 1u, L'b') + L"*";
    st->patterns[4] = L"gamma_*";
    st->patterns[5] = std::wstring(64, L'c') + L"*";
    st->pass_null_pattern[6] = true;
    st->patterns[7] = L"";

    std::vector<ScopedWorker> workers;
    workers.reserve(kConcurrentQueryThreads);
    for (int t = 0; t < kConcurrentQueryThreads; ++t) {
      workers.emplace_back(timeout_ms);
    }
    BarrierAbortGuard abort_guard(st->barrier);

    for (int t = 0; t < kConcurrentQueryThreads; ++t) {
      ASSERT_TRUE(workers[static_cast<size_t>(t)].Start(
          [st, t] { RunConcurrentQueryWorker(st, t); }));
    }
    for (int t = 0; t < kConcurrentQueryThreads; ++t) {
      ASSERT_TRUE(workers[static_cast<size_t>(t)].Join(timeout_ms))
          << "Worker " << t << " timed out";
    }
    ASSERT_TRUE(st->errors.empty()) << st->errors.front();

    // Verify the single winning pattern remains latched consistently across
    // repeated restarts AND matches every racing worker's returned entries.
    std::set<std::wstring> scan1;
    std::set<std::wstring> scan2;
    ASSERT_TRUE(EnumerateAllOverlapped(st->dir_handle.get(), timeout_ms, &scan1,
                                       &error))
        << error;
    ASSERT_TRUE(EnumerateAllOverlapped(st->dir_handle.get(), timeout_ms, &scan2,
                                       &error))
        << error;
    EXPECT_EQ(scan1, scan2);
    EXPECT_NE(valid_latched_sets.find(scan1), valid_latched_sets.end());
    for (int t = 0; t < kConcurrentQueryThreads; ++t) {
      EXPECT_EQ(st->worker_names[static_cast<size_t>(t)], scan1)
          << "Worker " << t << " observed a different pattern result";
    }
    st->dir_handle.reset();
  }

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies that an oversized initial search pattern (> EVENT_CONTEXT_MAX_SIZE
// - sizeof(EVENT_CONTEXT)) is rejected without mutating CCB state or invoking
// user mode, leaving the handle usable for a subsequent valid query, and that
// a max-length user-mode pattern (255 WCHARs) dispatches cleanly to user mode.
TEST(DirectoryQuerySuite, OversizedPatternRejectedWithoutPoisoningHandle) {
  const auto &ntdll = Ntdll();
  ASSERT_NE(ntdll.NtQueryDirectoryFile, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  auto fs = ControllableFs::Create(L"DirPatVol");
  fs->SeedDirectory(L"\\pat_dir");
  fs->SeedFile(L"\\pat_dir\\kept.txt", {'k'});

  const std::wstring target_key = ControllableFs::NormalizeKey(L"\\pat_dir");
  auto find_files_calls = std::make_shared<std::atomic<int>>(0);
  fs->SetHook(
      FsOp::kFindFiles,
      [find_files_calls, target_key](const OpContext &ctx, NTSTATUS *) -> bool {
        if (ctx.normalized_path == target_key) {
          find_files_calls->fetch_add(1, std::memory_order_relaxed);
        }
        return false;
      });
  ScopedClearHooks clear_hooks(fs);

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring dir_path = mount.Path(L"pat_dir");
  UniqueHandle dir(::CreateFileW(
      dir_path.c_str(), FILE_LIST_DIRECTORY | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  ASSERT_TRUE(dir.valid()) << FormatWin32Error(::GetLastError());

  std::vector<uint64_t> out_words(kQueryBufBytes / sizeof(uint64_t), 0u);
  const auto *out_raw = reinterpret_cast<const uint8_t *>(out_words.data());

  // 1. Oversized pattern (2 bytes over max) rejected immediately in kernel.
  static_assert((kMaxPatternBytes % sizeof(wchar_t)) == 0);
  static_assert(kMaxPatternBytes + sizeof(wchar_t) <= UINT16_MAX);
  std::wstring oversized_pat((kMaxPatternBytes / sizeof(wchar_t)) + 1u, L'x');
  nt::UnicodeString oversized_us =
      nt::MakeUnicodeString(oversized_pat.data(), oversized_pat.size());
  nt::IoStatusBlock iosb{};
  const NTSTATUS oversized_st = ntdll.NtQueryDirectoryFile(
      dir.get(), nullptr, nullptr, nullptr, &iosb, out_words.data(),
      static_cast<ULONG>(kQueryBufBytes),
      nt::FileInfoClass::FileBothDirectoryInformation,
      /*return_single_entry=*/FALSE, &oversized_us, /*restart_scan=*/TRUE);
  EXPECT_EQ(oversized_st, STATUS_INVALID_PARAMETER)
      << FormatNtStatus(oversized_st);
  EXPECT_EQ(find_files_calls->load(std::memory_order_acquire), 0);

  // 2. Subsequent valid query on the SAME handle latches "kept.txt" cleanly.
  std::wstring valid_pat = L"kept.txt";
  nt::UnicodeString valid_us =
      nt::MakeUnicodeString(valid_pat.data(), valid_pat.size());
  iosb = {};
  const NTSTATUS valid_st = ntdll.NtQueryDirectoryFile(
      dir.get(), nullptr, nullptr, nullptr, &iosb, out_words.data(),
      static_cast<ULONG>(kQueryBufBytes),
      nt::FileInfoClass::FileBothDirectoryInformation,
      /*return_single_entry=*/FALSE, &valid_us, /*restart_scan=*/TRUE);
  ASSERT_EQ(valid_st, STATUS_SUCCESS) << FormatNtStatus(valid_st);
  EXPECT_GT(find_files_calls->load(std::memory_order_acquire), 0);

  std::vector<std::wstring> names;
  ASSERT_TRUE(ParseBothDirNames(
      out_raw,
      (std::min)(static_cast<size_t>(iosb.information), kQueryBufBytes), &names,
      &error))
      << error;
  ASSERT_EQ(names.size(), 1u);
  EXPECT_EQ(names[0], L"kept.txt");

  // 3. Max OS-deliverable user-mode pattern (255 WCHARs = 510 bytes) on a fresh
  // handle dispatches cleanly to user mode and completes with
  // STATUS_NO_SUCH_FILE (not STATUS_INVALID_PARAMETER).
  UniqueHandle boundary_dir(::CreateFileW(
      dir_path.c_str(), FILE_LIST_DIRECTORY | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  ASSERT_TRUE(boundary_dir.valid()) << FormatWin32Error(::GetLastError());

  const int calls_before_boundary =
      find_files_calls->load(std::memory_order_acquire);
  std::wstring long_pat(kMaxUserModePatternChars, L'z');
  nt::UnicodeString long_us =
      nt::MakeUnicodeString(long_pat.data(), long_pat.size());
  iosb = {};
  const NTSTATUS long_st = ntdll.NtQueryDirectoryFile(
      boundary_dir.get(), nullptr, nullptr, nullptr, &iosb, out_words.data(),
      static_cast<ULONG>(kQueryBufBytes),
      nt::FileInfoClass::FileBothDirectoryInformation,
      /*return_single_entry=*/FALSE, &long_us, /*restart_scan=*/TRUE);
  EXPECT_EQ(long_st, STATUS_NO_SUCH_FILE) << FormatNtStatus(long_st);
  EXPECT_GT(find_files_calls->load(std::memory_order_acquire),
            calls_before_boundary);

  boundary_dir.reset();
  dir.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

struct RawDirPumpState {
  UniqueHandle disk;
  DWORD timeout_ms = 15000;
  std::atomic<bool> stop{false};
  std::atomic<int> dir_control_events_seen{0};
  std::atomic<bool> pump_error{false};
  std::mutex mu;
  std::vector<ULONG> observed_file_indices;
};

void PumpRawRegularFileEvents(const std::shared_ptr<RawDirPumpState> &st) {
  const EVENT_INFORMATION probe = MakeNonBlockingProbe();
  std::vector<uint8_t> out_buf(EVENT_CONTEXT_MAX_SIZE * 2, 0u);
  while (!st->stop.load(std::memory_order_acquire)) {
    const FsctlOutcome res = SendFsctlBounded(
        st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, &probe, sizeof(probe),
        out_buf.data(), static_cast<ULONG>(out_buf.size()), st->timeout_ms);
    if (!res.ok()) {
      if (!st->stop.load(std::memory_order_acquire)) {
        st->pump_error.store(true, std::memory_order_release);
      }
      return;
    }
    if (res.information == 0) {
      WaitBoundedMs(5);
      continue;
    }
    ForEachPulledEvent(
        out_buf, res.information, [&](const EVENT_CONTEXT *ev, ULONG ev_len) {
          if (CreateEventMatchesSuffix(ev, ev_len, L"\\regular_probe.bin")) {
            ReplySimpleCreate(st->disk.get(), ev->SerialNumber,
                              kRegularFileContext, /*create_flags=*/0,
                              st->timeout_ms);
          } else if (ev->MajorFunction == kIrpMjDirectoryControl &&
                     ev->Context == kRegularFileContext) {
            st->dir_control_events_seen.fetch_add(1, std::memory_order_relaxed);
            const auto reply =
                BuildDirReply(ev->SerialNumber, STATUS_INVALID_PARAMETER,
                              ev->Context, 0, nullptr, 0, 0);
            SendRawReply(st->disk.get(), reply.data(),
                         static_cast<ULONG>(reply.size()), st->timeout_ms);
          } else {
            ReplyIncidental(st->disk.get(), ev, st->timeout_ms);
          }
        });
  }
}

// Verifies that NtQueryDirectoryFile on a regular-file handle is rejected
// directly in dokan3.sys with STATUS_INVALID_PARAMETER before MDL allocation
// and without dispatching any IRP_MJ_DIRECTORY_CONTROL event to user mode.
TEST(DirectoryQuerySuite, RegularFileHandleRejectedBeforeUserMode) {
  const auto &ntdll = Ntdll();
  ASSERT_NE(ntdll.NtQueryDirectoryFile, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  // 1. End-to-end ControllableFs check (dokan3.dll also rejects non-directory
  // opens before FindFiles; part 2 below isolates the dokan3.sys rejection).
  {
    auto fs = ControllableFs::Create(L"DirRegVol");
    fs->SeedFile(L"\\regular.txt", {'r', 'e', 'g'});
    const std::wstring target_key =
        ControllableFs::NormalizeKey(L"\\regular.txt");
    auto find_files_calls = std::make_shared<std::atomic<int>>(0);
    fs->SetHook(FsOp::kFindFiles,
                [find_files_calls, target_key](const OpContext &ctx,
                                               NTSTATUS *) -> bool {
                  if (ctx.normalized_path == target_key) {
                    find_files_calls->fetch_add(1, std::memory_order_relaxed);
                  }
                  return false;
                });
    ScopedClearHooks clear_hooks(fs);

    ScopedMount mount;
    std::string error;
    ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
    ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

    const std::wstring file_path = mount.Path(L"regular.txt");
    UniqueHandle file(::CreateFileW(
        file_path.c_str(), FILE_READ_DATA | SYNCHRONIZE, kShareAll, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(file.valid()) << FormatWin32Error(::GetLastError());

    std::vector<uint64_t> buf(512 / sizeof(uint64_t), 0u);
    nt::IoStatusBlock iosb{};
    const NTSTATUS st = ntdll.NtQueryDirectoryFile(
        file.get(), nullptr, nullptr, nullptr, &iosb, buf.data(), 512u,
        nt::FileInfoClass::FileBothDirectoryInformation,
        /*return_single_entry=*/FALSE, nullptr, /*restart_scan=*/TRUE);
    EXPECT_EQ(st, STATUS_INVALID_PARAMETER) << FormatNtStatus(st);
    EXPECT_EQ(find_files_calls->load(std::memory_order_acquire), 0);

    file.reset();
    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  }

  // 2. Raw-IOCTL check (no dokan3.dll): confirms the kernel itself rejects the
  // IRP without ever enqueueing an IRP_MJ_DIRECTORY_CONTROL event.
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/0, timeout_ms, &error))
      << error;
  auto opened_disk =
      OpenNtObject(KernelDeviceToNtPath(session.info().device_name),
                   FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   FILE_SHARE_READ | FILE_SHARE_WRITE, /*create_options=*/0);
  ASSERT_TRUE(opened_disk.ok()) << FormatNtStatus(opened_disk.status);
  const FsctlOutcome arm = ArmRawSession(opened_disk.value->get(), timeout_ms);
  ASSERT_TRUE(arm.ok()) << FormatNtStatus(arm.status);

  auto st = std::make_shared<RawDirPumpState>();
  st->disk = std::move(*opened_disk.value);
  st->timeout_ms = timeout_ms;

  ScopedWorker pump(timeout_ms);
  RawSessionStopGuard stop_guard(
      &session, std::shared_ptr<std::atomic<bool>>(st, &st->stop), timeout_ms);
  ASSERT_TRUE(pump.Start([st] { PumpRawRegularFileEvents(st); }));

  const std::wstring target = L"\\??\\" + std::wstring(1, slot.drive_letter()) +
                              L":\\regular_probe.bin";
  auto h = OpenNtObject(target, FILE_READ_DATA | SYNCHRONIZE, kShareAll,
                        FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE);
  ASSERT_TRUE(h.ok()) << FormatNtStatus(h.status);

  std::vector<uint64_t> buf(512 / sizeof(uint64_t), 0u);
  nt::IoStatusBlock iosb{};
  const NTSTATUS qst = ntdll.NtQueryDirectoryFile(
      h.value->get(), nullptr, nullptr, nullptr, &iosb, buf.data(), 512u,
      nt::FileInfoClass::FileBothDirectoryInformation,
      /*return_single_entry=*/FALSE, nullptr, /*restart_scan=*/TRUE);
  EXPECT_EQ(qst, STATUS_INVALID_PARAMETER) << FormatNtStatus(qst);
  h.value->reset();

  stop_guard.ReleaseNow();
  ASSERT_TRUE(pump.Join(timeout_ms));
  EXPECT_FALSE(st->pump_error.load(std::memory_order_acquire));
  EXPECT_EQ(st->dir_control_events_seen.load(std::memory_order_acquire), 0);
  if (stop_guard.released) {
    slot_guard.Disarm();
  }
  EXPECT_FALSE(slot_guard.is_armed());
}

std::vector<uint8_t> BuildCursorStepReply(int step, const EVENT_CONTEXT *ev) {
  static constexpr std::array<uint8_t, 16> kBogusPayload = {
      0x5Au, 0x5Au, 0x5Au, 0x5Au, 0x5Au, 0x5Au, 0x5Au, 0x5Au,
      0x5Au, 0x5Au, 0x5Au, 0x5Au, 0x5Au, 0x5Au, 0x5Au, 0x5Au,
  };
  switch (step) {
    case 0:
    case 6: {
      // Step 0 advances cursor to 7; step 6 observes the rewind from step 5 and
      // advances cursor to 19 before the oversized restart reply in step 7.
      const auto entry = BuildSingleBothDirEntry(L"one.txt", 1);
      const ULONG next_index = (step == 0) ? 7u : 19u;
      return BuildDirReply(ev->SerialNumber, STATUS_SUCCESS, ev->Context,
                           next_index, entry.data(),
                           static_cast<ULONG>(entry.size()),
                           static_cast<ULONG>(entry.size()));
    }
    case 1:
    case 5:
      // Step 1 (non-restart) must keep cursor 7; step 5 (SL_RESTART_SCAN) must
      // rewind cursor 11 -> 0. Both must ignore bogus Index=999, leave the
      // caller output buffer untouched, and report Information == 0.
      return BuildDirReply(ev->SerialNumber, STATUS_ACCESS_DENIED, ev->Context,
                           /*dir_index=*/999, kBogusPayload.data(),
                           static_cast<ULONG>(kBogusPayload.size()),
                           static_cast<ULONG>(kBogusPayload.size()));
    case 2: {
      // Step 2: STATUS_BUFFER_OVERFLOW returns partial entry and updates cursor
      // to 11.
      const auto entry = BuildSingleBothDirEntry(L"two.txt", 2);
      return BuildDirReply(ev->SerialNumber, STATUS_BUFFER_OVERFLOW,
                           ev->Context, /*dir_index=*/11, entry.data(),
                           static_cast<ULONG>(entry.size()),
                           static_cast<ULONG>(entry.size()));
    }
    case 3:
    case 7: {
      // BufferLength exceeding caller's QueryDirectory.Length fails closed with
      // STATUS_INSUFFICIENT_RESOURCES, Information == 0, and untouched caller
      // buffer. Step 3 (non-restart) keeps cursor 11; step 7 (SL_RESTART_SCAN)
      // rewinds cursor 19 -> 0 (ignoring bogus Index=777).
      const ULONG oversized = ev->Operation.Directory.BufferLength + 16;
      std::vector<uint8_t> payload(oversized, 0x3Cu);
      return BuildDirReply(ev->SerialNumber, STATUS_SUCCESS, ev->Context,
                           /*dir_index=*/777, payload.data(), oversized,
                           oversized);
    }
    case 4:
      // Step 4: non-restart query verifies step 3 preserved cursor 11, then
      // returns STATUS_NO_MORE_FILES with bogus Index=888 (preserving 11).
      return BuildDirReply(ev->SerialNumber, STATUS_NO_MORE_FILES, ev->Context,
                           /*dir_index=*/888, nullptr, 0, 0);
    default:
      // Step 8: observe cursor rewound to 0 by step 7 and finish cleanly.
      return BuildDirReply(ev->SerialNumber, STATUS_NO_MORE_FILES, ev->Context,
                           /*dir_index=*/0, nullptr, 0, 0);
  }
}

void PumpRawCursorReplies(const std::shared_ptr<RawDirPumpState> &st) {
  const EVENT_INFORMATION probe = MakeNonBlockingProbe();
  std::vector<uint8_t> out_buf(EVENT_CONTEXT_MAX_SIZE * 2, 0u);
  int step = 0;

  while (!st->stop.load(std::memory_order_acquire)) {
    const FsctlOutcome res = SendFsctlBounded(
        st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, &probe, sizeof(probe),
        out_buf.data(), static_cast<ULONG>(out_buf.size()), st->timeout_ms);
    if (!res.ok()) {
      if (!st->stop.load(std::memory_order_acquire)) {
        st->pump_error.store(true, std::memory_order_release);
      }
      return;
    }
    if (res.information == 0) {
      WaitBoundedMs(5);
      continue;
    }
    ForEachPulledEvent(
        out_buf, res.information, [&](const EVENT_CONTEXT *ev, ULONG ev_len) {
          if (CreateEventMatchesSuffix(ev, ev_len, L"\\cursor_dir")) {
            ReplySimpleCreate(st->disk.get(), ev->SerialNumber,
                              kCursorDirContext, DOKAN_FILE_DIRECTORY,
                              st->timeout_ms);
            return;
          }
          if (ev->MajorFunction == kIrpMjDirectoryControl &&
              ev->MinorFunction == kIrpMnQueryDirectory &&
              ev->Context == kCursorDirContext) {
            {
              std::lock_guard<std::mutex> lock(st->mu);
              st->observed_file_indices.push_back(
                  ev->Operation.Directory.FileIndex);
            }
            const auto reply = BuildCursorStepReply(step++, ev);
            SendRawReply(st->disk.get(), reply.data(),
                         static_cast<ULONG>(reply.size()), st->timeout_ms);
            return;
          }
          ReplyIncidental(st->disk.get(), ev, st->timeout_ms);
        });
  }
}

// Verifies DokanCompleteDirectoryControl copies exact payloads and updates
// ccb->Context on NT_SUCCESS / STATUS_BUFFER_OVERFLOW, preserves ccb->Context
// and leaves the caller buffer untouched on non-restart errors or oversized
// replies, and rewinds ccb->Context to 0 (ignoring untrusted Index) on failed
// SL_RESTART_SCAN queries (including oversized-reply buffer failures). Uses an
// asynchronous handle with a non-zero IOSB Information sentinel so pended
// NT_ERROR completions actually copy Irp->IoStatus back to UserIosb.
TEST(DirectoryQuerySuite,
     CompletionCursorUpdatedOnlyOnSuccessOrOverflowAndRejectsOversizedReply) {
  const auto &ntdll = Ntdll();
  ASSERT_NE(ntdll.NtQueryDirectoryFile, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/0, timeout_ms, &error))
      << error;
  auto opened_disk =
      OpenNtObject(KernelDeviceToNtPath(session.info().device_name),
                   FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   FILE_SHARE_READ | FILE_SHARE_WRITE, /*create_options=*/0);
  ASSERT_TRUE(opened_disk.ok()) << FormatNtStatus(opened_disk.status);
  const FsctlOutcome arm = ArmRawSession(opened_disk.value->get(), timeout_ms);
  ASSERT_TRUE(arm.ok()) << FormatNtStatus(arm.status);

  auto st = std::make_shared<RawDirPumpState>();
  st->disk = std::move(*opened_disk.value);
  st->timeout_ms = timeout_ms;

  ScopedWorker pump(timeout_ms);
  RawSessionStopGuard stop_guard(
      &session, std::shared_ptr<std::atomic<bool>>(st, &st->stop), timeout_ms);
  ASSERT_TRUE(pump.Start([st] { PumpRawCursorReplies(st); }));

  const std::wstring target =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":\\cursor_dir";
  // Omit FILE_SYNCHRONOUS_IO_NONALERT so the I/O Manager writes UserIosb on
  // pended NT_ERROR completions (synchronous file objects skip UserIosb there).
  auto h = OpenNtObject(target, FILE_LIST_DIRECTORY | SYNCHRONIZE, kShareAll,
                        FILE_DIRECTORY_FILE);
  ASSERT_TRUE(h.ok()) << FormatNtStatus(h.status);

  const auto expected_one = BuildSingleBothDirEntry(L"one.txt", 1);
  const auto expected_two = BuildSingleBothDirEntry(L"two.txt", 2);
  std::vector<uint64_t> buf(kCursorBufBytes / sizeof(uint64_t), 0u);
  auto *buf_bytes = reinterpret_cast<uint8_t *>(buf.data());

  const auto run_step = [&](BOOLEAN restart_scan) {
    std::memset(buf_bytes, kSentinelByte, kCursorBufBytes);
    OverlappedDirQueryOptions opts;
    opts.return_single_entry = TRUE;
    opts.restart_scan = restart_scan;
    opts.buffer_fill = kSentinelByte;
    opts.initial_iosb_info = kIosbInfoSentinel;
    opts.timeout_ms = timeout_ms;
    return RunOverlappedQueryDirectory(
        h.value->get(), buf.data(), static_cast<ULONG>(kCursorBufBytes), opts);
  };

  // Step 0: STATUS_SUCCESS -> exact entry copied, trailing zeroed, cursor = 7.
  OverlappedDirQueryResult res = run_step(/*restart_scan=*/TRUE);
  ASSERT_EQ(res.status, STATUS_SUCCESS) << FormatNtStatus(res.status);
  ASSERT_EQ(res.information, expected_one.size());
  EXPECT_EQ(std::memcmp(buf_bytes, expected_one.data(), expected_one.size()),
            0);
  EXPECT_TRUE(AllBytesEqual(buf_bytes + expected_one.size(),
                            kCursorBufBytes - expected_one.size(), 0u));

  // Step 1: non-restart STATUS_ACCESS_DENIED -> cursor stays 7, info == 0,
  // entire caller buffer untouched.
  res = run_step(/*restart_scan=*/FALSE);
  EXPECT_TRUE(res.pended);
  EXPECT_EQ(res.status, STATUS_ACCESS_DENIED) << FormatNtStatus(res.status);
  EXPECT_EQ(res.information, 0u);
  EXPECT_TRUE(AllBytesEqual(buf_bytes, kCursorBufBytes, kSentinelByte));

  // Step 2: STATUS_BUFFER_OVERFLOW -> exact partial entry copied, trailing
  // zeroed, cursor advances to 11.
  res = run_step(/*restart_scan=*/FALSE);
  ASSERT_EQ(res.status, STATUS_BUFFER_OVERFLOW) << FormatNtStatus(res.status);
  ASSERT_EQ(res.information, expected_two.size());
  EXPECT_EQ(std::memcmp(buf_bytes, expected_two.data(), expected_two.size()),
            0);
  EXPECT_TRUE(AllBytesEqual(buf_bytes + expected_two.size(),
                            kCursorBufBytes - expected_two.size(), 0u));

  // Step 3: oversized reply BufferLength -> STATUS_INSUFFICIENT_RESOURCES,
  // info == 0, entire caller buffer untouched, cursor stays 11.
  res = run_step(/*restart_scan=*/FALSE);
  EXPECT_TRUE(res.pended);
  EXPECT_EQ(res.status, STATUS_INSUFFICIENT_RESOURCES)
      << FormatNtStatus(res.status);
  EXPECT_EQ(res.information, 0u);
  EXPECT_TRUE(AllBytesEqual(buf_bytes, kCursorBufBytes, kSentinelByte));

  // Step 4: non-restart query verifies cursor is still 11 after step 3.
  res = run_step(/*restart_scan=*/FALSE);
  EXPECT_EQ(res.status, STATUS_NO_MORE_FILES) << FormatNtStatus(res.status);
  EXPECT_EQ(res.information, 0u);
  EXPECT_TRUE(AllBytesEqual(buf_bytes, kCursorBufBytes, kSentinelByte));

  // Step 5: failed SL_RESTART_SCAN -> STATUS_ACCESS_DENIED, info == 0, entire
  // buffer untouched, cursor rewinds from 11 to 0 (ignoring untrusted 999).
  res = run_step(/*restart_scan=*/TRUE);
  EXPECT_TRUE(res.pended);
  EXPECT_EQ(res.status, STATUS_ACCESS_DENIED) << FormatNtStatus(res.status);
  EXPECT_EQ(res.information, 0u);
  EXPECT_TRUE(AllBytesEqual(buf_bytes, kCursorBufBytes, kSentinelByte));

  // Step 6: non-restart continuation observes cursor == 0 (rewound by step 5)
  // and advances cursor to 19.
  res = run_step(/*restart_scan=*/FALSE);
  ASSERT_EQ(res.status, STATUS_SUCCESS) << FormatNtStatus(res.status);
  ASSERT_EQ(res.information, expected_one.size());
  EXPECT_EQ(std::memcmp(buf_bytes, expected_one.data(), expected_one.size()),
            0);
  EXPECT_TRUE(AllBytesEqual(buf_bytes + expected_one.size(),
                            kCursorBufBytes - expected_one.size(), 0u));

  // Step 7: oversized reply on SL_RESTART_SCAN -> STATUS_INSUFFICIENT_RESOURCES
  // (early-return path), info == 0, buffer untouched, cursor rewinds 19 -> 0.
  res = run_step(/*restart_scan=*/TRUE);
  EXPECT_TRUE(res.pended);
  EXPECT_EQ(res.status, STATUS_INSUFFICIENT_RESOURCES)
      << FormatNtStatus(res.status);
  EXPECT_EQ(res.information, 0u);
  EXPECT_TRUE(AllBytesEqual(buf_bytes, kCursorBufBytes, kSentinelByte));

  // Step 8: non-restart continuation observes cursor == 0 (rewound by step 7).
  res = run_step(/*restart_scan=*/FALSE);
  EXPECT_EQ(res.status, STATUS_NO_MORE_FILES) << FormatNtStatus(res.status);
  EXPECT_EQ(res.information, 0u);
  EXPECT_TRUE(AllBytesEqual(buf_bytes, kCursorBufBytes, kSentinelByte));

  h.value->reset();

  stop_guard.ReleaseNow();
  ASSERT_TRUE(pump.Join(timeout_ms));
  EXPECT_FALSE(st->pump_error.load(std::memory_order_acquire));

  std::vector<ULONG> observed;
  {
    std::lock_guard<std::mutex> lock(st->mu);
    observed = st->observed_file_indices;
  }
  const std::vector<ULONG> expected = {0u, 7u, 7u, 11u, 11u, 0u, 0u, 0u, 0u};
  EXPECT_EQ(observed, expected);

  if (stop_guard.released) {
    slot_guard.Disarm();
  }
  EXPECT_FALSE(slot_guard.is_armed());
}

}  // namespace
}  // namespace dokan_driver_test
