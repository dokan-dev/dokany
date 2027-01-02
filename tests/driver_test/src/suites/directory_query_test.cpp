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
#include "fstest/core/os_info.h"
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
constexpr ULONG64 kChainDirContext = 1002;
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
constexpr size_t kChainBufBytes = 512u;

EVENT_INFORMATION MakeNonBlockingProbe() {
  EVENT_INFORMATION probe{};
  probe.Length = sizeof(probe);
  probe.SerialNumber = 0;
  probe.Flags = DOKAN_EVENT_INFO_NONBLOCKING;
  return probe;
}

FsctlOutcome ArmRawSession(HANDLE disk, DWORD timeout_ms) {
  const EVENT_INFORMATION probe = MakeNonBlockingProbe();
  return SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, &probe,
                          sizeof(probe), nullptr, 0, timeout_ms);
}

std::vector<uint8_t> BuildDirReply(ULONG64 serial, NTSTATUS status,
                                   ULONG64 context, ULONG dir_index,
                                   const uint8_t *payload, ULONG payload_len,
                                   ULONG reported_buffer_len) {
  const size_t total = (std::max)(sizeof(EVENT_INFORMATION),
                                  offsetof(EVENT_INFORMATION, Buffer) +
                                      static_cast<size_t>(payload_len));
  std::vector<uint8_t> buf(total, 0u);
  auto *reply = reinterpret_cast<PEVENT_INFORMATION>(buf.data());
  reply->Length = static_cast<ULONG>(total);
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

void RecordAbandonedDirQuery(DWORD drain_ms = kCancelDrainTimeoutMs) noexcept {
  MarkHarnessLeaked();
  RecordFatalTeardownFailure();
  std::fprintf(stderr,
               "[directory_query_test] NtQueryDirectoryFile did not drain "
               "within %lu ms after CancelIoEx; abandoning async state to "
               "avoid late-completion UAF.\n",
               drain_ms);
  if (IsRunningGtestCase()) {
    try {
      ADD_FAILURE() << "[directory_query_test] NtQueryDirectoryFile did not "
                       "drain within "
                    << drain_ms
                    << " ms after CancelIoEx; abandoning async state.";
    } catch (...) {
    }
  }
}

struct OverlappedDirQueryOptions {
  nt::FileInfoClass info_class =
      nt::FileInfoClass::FileBothDirectoryInformation;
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
      state->out_words.data(), out_buf_len, opts.info_class,
      opts.return_single_entry, pat_ptr, opts.restart_scan);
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
  const ULONG hdr_size = ev->HeaderSize;
  const ULONG name_len = ev->Operation.Create.FileNameLength;
  const ULONG name_off = ev->Operation.Create.FileNameOffset;
  if (hdr_size < DOKAN_EVENT_CONTEXT_V3_0_SIZE || hdr_size > ev_len ||
      (name_len % sizeof(WCHAR)) != 0) {
    return false;
  }
  if (name_len == 0) {
    return name_off == 0 && suffix.empty();
  }
  if (name_off < hdr_size || name_off > ev_len ||
      name_len > ev_len - name_off) {
    return false;
  }
  std::wstring name(name_len / sizeof(WCHAR), L'\0');
  const auto *src = reinterpret_cast<const uint8_t *>(ev) + name_off;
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

void SendRawCreateReply(HANDLE disk, EVENT_INFORMATION *reply,
                        DWORD timeout_ms) {
  reply->Flags |= DOKAN_EVENT_INFO_CREATE_REPLY | DOKAN_EVENT_INFO_NO_PULL;
  EVENT_CONTEXT orphan_out{};
  void *out_ptr = (reply->Status >= 0) ? &orphan_out : nullptr;
  const ULONG out_len =
      (reply->Status >= 0) ? DOKAN_EVENT_CONTEXT_V3_0_SIZE : 0u;
  static_cast<void>(SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, reply,
                                     sizeof(*reply), out_ptr, out_len,
                                     timeout_ms));
}

void ReplySimpleCreate(HANDLE disk, ULONG64 serial, ULONG64 context,
                       ULONG create_flags, DWORD timeout_ms) {
  EVENT_INFORMATION reply{};
  reply.Length = sizeof(reply);
  reply.SerialNumber = serial;
  reply.Status = STATUS_SUCCESS;
  reply.Context = context;
  reply.Operation.Create.Flags = create_flags;
  reply.Operation.Create.Information = kFileOpened;
  SendRawCreateReply(disk, &reply, timeout_ms);
}

void ReplyIncidental(HANDLE disk, const EVENT_CONTEXT *ev, DWORD timeout_ms) {
  if (ev->SerialNumber == 0u || ev->MajorFunction == kIrpMjClose ||
      ev->MajorFunction == DOKAN_IRP_ORPHAN_CREATE) {
    return;
  }
  EVENT_INFORMATION reply{};
  reply.Length = sizeof(reply);
  reply.SerialNumber = ev->SerialNumber;
  if (ev->MajorFunction == kIrpMjCreate) {
    reply.Status = STATUS_SUCCESS;
    reply.Operation.Create.Information = kFileOpened;
    SendRawCreateReply(disk, &reply, timeout_ms);
    return;
  }
  if (ev->MajorFunction == kIrpMjCleanup) {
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
                              /*context=*/0u, 0, nullptr, 0, 0);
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
      return BuildDirReply(ev->SerialNumber, STATUS_SUCCESS, /*context=*/0u,
                           next_index, entry.data(),
                           static_cast<ULONG>(entry.size()),
                           static_cast<ULONG>(entry.size()));
    }
    case 1:
    case 5:
      // Step 1 (non-restart) must keep cursor 7; step 5 (SL_RESTART_SCAN) must
      // rewind cursor 11 -> 0. Both must ignore bogus Index=999, leave the
      // caller output buffer untouched, and report Information == 0.
      return BuildDirReply(ev->SerialNumber, STATUS_ACCESS_DENIED,
                           /*context=*/0u, /*dir_index=*/999,
                           kBogusPayload.data(),
                           static_cast<ULONG>(kBogusPayload.size()),
                           static_cast<ULONG>(kBogusPayload.size()));
    case 2: {
      // Step 2: STATUS_BUFFER_OVERFLOW returns partial entry and updates cursor
      // to 11.
      const auto entry = BuildSingleBothDirEntry(L"two.txt", 2);
      return BuildDirReply(ev->SerialNumber, STATUS_BUFFER_OVERFLOW,
                           /*context=*/0u, /*dir_index=*/11, entry.data(),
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
      return BuildDirReply(ev->SerialNumber, STATUS_SUCCESS, /*context=*/0u,
                           /*dir_index=*/777, payload.data(), oversized,
                           oversized);
    }
    case 4:
      // Step 4: non-restart query verifies step 3 preserved cursor 11, then
      // returns STATUS_NO_MORE_FILES with bogus Index=888 (preserving 11).
      return BuildDirReply(ev->SerialNumber, STATUS_NO_MORE_FILES,
                           /*context=*/0u, /*dir_index=*/888, nullptr, 0, 0);
    default:
      // Step 8: observe cursor rewound to 0 by step 7 and finish cleanly.
      return BuildDirReply(ev->SerialNumber, STATUS_NO_MORE_FILES,
                           /*context=*/0u, /*dir_index=*/0, nullptr, 0, 0);
  }
}

using RawDirStepReplyFn =
    std::function<std::vector<uint8_t>(int, const EVENT_CONTEXT *)>;

void PumpRawDirReplies(const std::shared_ptr<RawDirPumpState> &st,
                       std::wstring_view dir_suffix, ULONG64 dir_context,
                       const RawDirStepReplyFn &build_reply) {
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
          if (CreateEventMatchesSuffix(ev, ev_len, dir_suffix)) {
            ReplySimpleCreate(st->disk.get(), ev->SerialNumber, dir_context,
                              DOKAN_CREATE_REPLY_DIRECTORY, st->timeout_ms);
            return;
          }
          if (ev->MajorFunction == kIrpMjDirectoryControl &&
              ev->MinorFunction == kIrpMnQueryDirectory &&
              ev->Context == dir_context) {
            {
              std::lock_guard<std::mutex> lock(st->mu);
              st->observed_file_indices.push_back(
                  ev->Operation.Directory.FileIndex);
            }
            const auto reply = build_reply(step++, ev);
            if (!reply.empty()) {
              SendRawReply(st->disk.get(), reply.data(),
                           static_cast<ULONG>(reply.size()), st->timeout_ms);
            }
            return;
          }
          ReplyIncidental(st->disk.get(), ev, st->timeout_ms);
        });
  }
}

// Verifies DokanCompleteDirectoryControl copies exact payloads and updates
// ccb->Context on STATUS_SUCCESS / STATUS_BUFFER_OVERFLOW, preserves
// ccb->Context and leaves the caller buffer untouched on non-restart errors or
// oversized replies, and rewinds ccb->Context to 0 (ignoring untrusted Index)
// on failed SL_RESTART_SCAN queries (including oversized-reply buffer
// failures). Uses an asynchronous handle with a non-zero IOSB Information
// sentinel so pended NT_ERROR completions actually copy Irp->IoStatus back to
// UserIosb.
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
  ASSERT_TRUE(pump.Start([st] {
    PumpRawDirReplies(st, L"\\cursor_dir", kCursorDirContext,
                      BuildCursorStepReply);
  }));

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

void WriteU32At(std::vector<uint8_t> *buf, size_t offset, ULONG value) {
  std::memcpy(buf->data() + offset, &value, sizeof(value));
}

std::vector<uint8_t> BuildTwoBothDirEntries(std::wstring_view first_name,
                                            std::wstring_view second_name,
                                            ULONG stride) {
  const auto first = BuildSingleBothDirEntry(first_name, 1);
  const auto second = BuildSingleBothDirEntry(second_name, 2);
  std::vector<uint8_t> buf(static_cast<size_t>(stride) + second.size(), 0u);
  std::memcpy(buf.data(), first.data(), first.size());
  WriteU32At(&buf, offsetof(nt::FileBothDirInfo, next_entry_offset), stride);
  std::memcpy(buf.data() + stride, second.data(), second.size());
  return buf;
}

std::vector<uint8_t> BuildTruncatedBothDirEntry(std::wstring_view full_name,
                                                size_t copied_name_bytes) {
  constexpr size_t kHeaderBytes = offsetof(nt::FileBothDirInfo, file_name);
  const ULONG full_name_bytes =
      static_cast<ULONG>(full_name.size() * sizeof(wchar_t));
  std::vector<uint8_t> buf(kHeaderBytes + copied_name_bytes, 0u);
  WriteU32At(&buf, offsetof(nt::FileBothDirInfo, file_index), 1u);
  WriteU32At(&buf, offsetof(nt::FileBothDirInfo, file_attributes),
             FILE_ATTRIBUTE_NORMAL);
  WriteU32At(&buf, offsetof(nt::FileBothDirInfo, file_name_length),
             full_name_bytes);
  if (copied_name_bytes > 0) {
    std::memcpy(buf.data() + kHeaderBytes, full_name.data(), copied_name_bytes);
  }
  return buf;
}

std::vector<uint8_t> BuildTwoNamesDirEntries(ULONG stride) {
  constexpr size_t kHeaderBytes = offsetof(nt::FileNamesInfo, file_name);
  constexpr wchar_t kFirst[] = L"abc";
  constexpr wchar_t kSecond[] = L"de";
  constexpr size_t kFirstBytes = 3u * sizeof(wchar_t);
  constexpr size_t kSecondBytes = 2u * sizeof(wchar_t);
  std::vector<uint8_t> buf(
      static_cast<size_t>(stride) + kHeaderBytes + kSecondBytes, 0u);
  WriteU32At(&buf, offsetof(nt::FileNamesInfo, next_entry_offset), stride);
  WriteU32At(&buf, offsetof(nt::FileNamesInfo, file_index), 1u);
  WriteU32At(&buf, offsetof(nt::FileNamesInfo, file_name_length),
             static_cast<ULONG>(kFirstBytes));
  std::memcpy(buf.data() + kHeaderBytes, kFirst, kFirstBytes);

  WriteU32At(&buf, stride + offsetof(nt::FileNamesInfo, file_index), 2u);
  WriteU32At(&buf, stride + offsetof(nt::FileNamesInfo, file_name_length),
             static_cast<ULONG>(kSecondBytes));
  std::memcpy(buf.data() + stride + kHeaderBytes, kSecond, kSecondBytes);
  return buf;
}

template <typename EntryStruct>
std::vector<uint8_t> BuildSingleBothLikeEntry(std::wstring_view name,
                                              uint8_t short_name_len) {
  constexpr size_t kHeaderBytes = offsetof(EntryStruct, file_name);
  constexpr wchar_t kShortSample[] = L"A1234567.TXT";
  constexpr size_t kShortSampleBytes = 12u * sizeof(wchar_t);
  const size_t name_bytes = name.size() * sizeof(wchar_t);
  std::vector<uint8_t> buf(kHeaderBytes + name_bytes, 0u);
  WriteU32At(&buf, offsetof(EntryStruct, file_index), 1u);
  WriteU32At(&buf, offsetof(EntryStruct, file_attributes),
             FILE_ATTRIBUTE_NORMAL);
  WriteU32At(&buf, offsetof(EntryStruct, file_name_length),
             static_cast<ULONG>(name_bytes));
  buf[offsetof(EntryStruct, short_name_length)] = short_name_len;
  const size_t copy_short =
      (std::min)(static_cast<size_t>(short_name_len), kShortSampleBytes);
  if (copy_short > 0) {
    std::memcpy(buf.data() + offsetof(EntryStruct, short_name), kShortSample,
                copy_short);
  }
  if (name_bytes > 0) {
    std::memcpy(buf.data() + kHeaderBytes, name.data(), name_bytes);
  }
  return buf;
}

template <typename EntryStruct>
std::vector<uint8_t> BuildSingleBothLikeEntryWithShortName(
    std::wstring_view name, std::wstring_view short_name) {
  constexpr size_t kMaxShortBytes = 12u * sizeof(wchar_t);
  const size_t short_bytes =
      (std::min)(short_name.size() * sizeof(wchar_t), kMaxShortBytes);
  auto buf = BuildSingleBothLikeEntry<EntryStruct>(
      name, static_cast<uint8_t>(short_bytes));
  if (short_bytes > 0) {
    std::memcpy(buf.data() + offsetof(EntryStruct, short_name),
                short_name.data(), short_bytes);
  }
  return buf;
}

std::vector<uint8_t> BuildSingleNamesDirEntry(std::wstring_view name) {
  constexpr size_t kHeaderBytes = offsetof(nt::FileNamesInfo, file_name);
  const size_t name_bytes = name.size() * sizeof(wchar_t);
  std::vector<uint8_t> buf(kHeaderBytes + name_bytes, 0u);
  WriteU32At(&buf, offsetof(nt::FileNamesInfo, file_index), 1u);
  WriteU32At(&buf, offsetof(nt::FileNamesInfo, file_name_length),
             static_cast<ULONG>(name_bytes));
  if (name_bytes > 0) {
    std::memcpy(buf.data() + kHeaderBytes, name.data(), name_bytes);
  }
  return buf;
}

struct DirChainStep {
  const char *name;
  nt::FileInfoClass info_class;
  BOOLEAN restart_scan;
  NTSTATUS reply_status;
  ULONG64 reply_context;
  ULONG reply_index;
  std::vector<uint8_t> payload;
  NTSTATUS expected_status;
  bool expect_copied;
  ULONG expected_observed_index;
  size_t out_buf_len = kChainBufBytes;
  BOOLEAN return_single_entry = FALSE;
  bool allow_oversized_payload = false;
};

std::vector<DirChainStep> BuildDirChainSteps(bool include_extd_both) {
  constexpr size_t kBothNextOff =
      offsetof(nt::FileBothDirInfo, next_entry_offset);
  constexpr size_t kBothNameLenOff =
      offsetof(nt::FileBothDirInfo, file_name_length);
  constexpr size_t kBothShortLenOff =
      offsetof(nt::FileBothDirInfo, short_name_length);
  constexpr size_t kBothHeader = offsetof(nt::FileBothDirInfo, file_name);
  static_assert(kBothHeader + 8u >= sizeof(nt::FileBothDirInfo));
  constexpr auto kBoth = nt::FileInfoClass::FileBothDirectoryInformation;
  constexpr auto kIdBoth = nt::FileInfoClass::FileIdBothDirectoryInformation;
  constexpr auto kIdExtdBoth =
      nt::FileInfoClass::FileIdExtdBothDirectoryInformation;
  constexpr auto kNames = nt::FileInfoClass::FileNamesInformation;
  // Non-create replies must carry Context == 0; ccb->UserContext remains pinned
  // to kChainDirContext from the create reply (non-zero non-create Context
  // rejection is covered by IoctlSecurityAndBoundsSuite).
  constexpr ULONG64 kCtx = 0u;
  const std::vector<uint8_t> empty;

  // "a.txt" is 10 bytes: header 94 + 10 = 104 (8-byte aligned).
  const auto valid_two = BuildTwoBothDirEntries(L"a.txt", L"b.txt", 104u);

  auto next_max = BuildSingleBothDirEntry(L"a.txt", 1);
  WriteU32At(&next_max, kBothNextOff, 0xFFFFFFFFu);

  // 108 is 4-byte aligned, not 8-byte aligned, with room for a second entry.
  const auto next_unaligned = BuildTwoBothDirEntries(L"a.txt", L"b.txt", 108u);

  auto next_past_end = BuildSingleBothDirEntry(L"a.txt", 1);
  next_past_end.resize(160u, 0u);
  WriteU32At(&next_past_end, kBothNextOff, 112u);  // 48 < kBothHeader (94).

  auto next_beyond_buf = BuildSingleBothDirEntry(L"a.txt", 1);
  WriteU32At(&next_beyond_buf, kBothNextOff, 200u);  // 200 > 104, 8-aligned.

  auto next_below_header = valid_two;
  WriteU32At(&next_below_header, kBothNextOff, 88u);

  auto name_oversized = BuildSingleBothDirEntry(L"a.txt", 1);
  WriteU32At(&name_oversized, kBothNameLenOff, 12u);  // 10 bytes available.

  auto name_overlaps_next = valid_two;
  WriteU32At(&name_overlaps_next, kBothNameLenOff, 12u);  // 94 + 12 > 104.

  auto name_odd = BuildSingleBothDirEntry(L"a.txt", 1);
  WriteU32At(&name_odd, kBothNameLenOff, 9u);

  auto name_empty = BuildSingleBothDirEntry(L"a.txt", 1);
  WriteU32At(&name_empty, kBothNameLenOff, 0u);

  auto short_too_long = BuildSingleBothDirEntry(L"a.txt", 1);
  short_too_long[kBothShortLenOff] = 26u;

  auto short_negative = BuildSingleBothDirEntry(L"a.txt", 1);
  short_negative[kBothShortLenOff] = 0xFEu;  // -2 as signed CCHAR.

  auto short_odd = BuildSingleBothDirEntry(L"a.txt", 1);
  short_odd[kBothShortLenOff] = 3u;

  auto short_bad_second = valid_two;
  short_bad_second[104u + kBothShortLenOff] = 26u;

  const auto short_valid_max =
      BuildSingleBothLikeEntry<nt::FileBothDirInfo>(L"a.txt", 24u);
  const auto id_both_short_too_long =
      BuildSingleBothLikeEntry<nt::FileIdBothDirInfo>(L"a.txt", 26u);
  // FileIdExtdBothDirInfo places ShortNameLength at offset 88 (vs 68 on
  // FileBothDirInfo / FileIdBothDirInfo), pinning the per-class layout row.
  const auto extd_both_short_too_long =
      BuildSingleBothLikeEntry<nt::FileIdExtdBothDirInfo>(L"a.txt", 26u);
  const auto extd_both_short_valid_max =
      BuildSingleBothLikeEntry<nt::FileIdExtdBothDirInfo>(L"a.txt", 24u);

  auto short_header = BuildSingleBothDirEntry(L"a.txt", 1);
  short_header.resize(kBothHeader - 2u);

  auto overflow_huge_name =
      BuildTruncatedBothDirEntry(L"overflow_long_name.txt", 8u);
  WriteU32At(&overflow_huge_name, kBothNameLenOff, 0xFFFFFFFEu);

  const auto overflow_even =
      BuildTruncatedBothDirEntry(L"overflow_long_name.txt", 8u);
  const auto overflow_odd =
      BuildTruncatedBothDirEntry(L"overflow_long_name.txt", 9u);

  // FileNamesInformation header 12 + "abc" (6) = 18 -> 20 is 4-byte aligned
  // (not 8-byte aligned); 18 is only 2-byte aligned.
  const auto names_align4 = BuildTwoNamesDirEntries(20u);
  const auto names_align2 = BuildTwoNamesDirEntries(18u);

  std::vector<DirChainStep> steps = {
      {"valid_two_both", kBoth, TRUE, STATUS_SUCCESS, kCtx, 5u, valid_two,
       STATUS_SUCCESS, true, 0u},
      {"next_u32_max", kBoth, FALSE, STATUS_SUCCESS, kCtx, 101u, next_max,
       STATUS_INVALID_PARAMETER, false, 5u},
      {"next_unaligned_both", kBoth, FALSE, STATUS_SUCCESS, kCtx, 102u,
       next_unaligned, STATUS_INVALID_PARAMETER, false, 5u},
      {"next_past_end_short_tail", kBoth, FALSE, STATUS_SUCCESS, kCtx, 103u,
       next_past_end, STATUS_INVALID_PARAMETER, false, 5u},
      {"next_beyond_buf", kBoth, FALSE, STATUS_SUCCESS, kCtx, 103u,
       next_beyond_buf, STATUS_INVALID_PARAMETER, false, 5u},
      {"next_below_header", kBoth, FALSE, STATUS_SUCCESS, kCtx, 104u,
       next_below_header, STATUS_INVALID_PARAMETER, false, 5u},
      {"name_oversized", kBoth, FALSE, STATUS_SUCCESS, kCtx, 105u,
       name_oversized, STATUS_INVALID_PARAMETER, false, 5u},
      {"name_overlaps_next", kBoth, FALSE, STATUS_SUCCESS, kCtx, 106u,
       name_overlaps_next, STATUS_INVALID_PARAMETER, false, 5u},
      {"name_odd", kBoth, FALSE, STATUS_SUCCESS, kCtx, 107u, name_odd,
       STATUS_INVALID_PARAMETER, false, 5u},
      {"name_empty", kBoth, FALSE, STATUS_SUCCESS, kCtx, 107u, name_empty,
       STATUS_INVALID_PARAMETER, false, 5u},
      {"overflow_name_empty", kBoth, FALSE, STATUS_BUFFER_OVERFLOW, kCtx, 107u,
       name_empty, STATUS_INVALID_PARAMETER, false, 5u},
      {"short_name_too_long", kBoth, FALSE, STATUS_SUCCESS, kCtx, 108u,
       short_too_long, STATUS_INVALID_PARAMETER, false, 5u},
      {"short_name_negative", kBoth, FALSE, STATUS_SUCCESS, kCtx, 109u,
       short_negative, STATUS_INVALID_PARAMETER, false, 5u},
      {"short_name_odd", kBoth, FALSE, STATUS_SUCCESS, kCtx, 110u, short_odd,
       STATUS_INVALID_PARAMETER, false, 5u},
      {"short_name_bad_second_entry", kBoth, FALSE, STATUS_SUCCESS, kCtx, 110u,
       short_bad_second, STATUS_INVALID_PARAMETER, false, 5u},
      {"id_both_short_name_too_long", kIdBoth, FALSE, STATUS_SUCCESS, kCtx,
       110u, id_both_short_too_long, STATUS_INVALID_PARAMETER, false, 5u},
      {"short_header", kBoth, FALSE, STATUS_SUCCESS, kCtx, 111u, short_header,
       STATUS_INVALID_PARAMETER, false, 5u},
      {"success_zero_length", kBoth, FALSE, STATUS_SUCCESS, kCtx, 112u, empty,
       STATUS_INVALID_PARAMETER, false, 5u},
      {"overflow_zero_length", kBoth, FALSE, STATUS_BUFFER_OVERFLOW, kCtx, 112u,
       empty, STATUS_INVALID_PARAMETER, false, 5u},
      {"overflow_multi_entry", kBoth, FALSE, STATUS_BUFFER_OVERFLOW, kCtx, 113u,
       valid_two, STATUS_INVALID_PARAMETER, false, 5u},
      {"overflow_huge_name", kBoth, FALSE, STATUS_BUFFER_OVERFLOW, kCtx, 114u,
       overflow_huge_name, STATUS_INVALID_PARAMETER, false, 5u},
      // Exact-fit caller buffers (102 and 103 bytes) also exercise the
      // EventInfo->BufferLength == bufferLen path (no trailing RtlZeroMemory).
      {"overflow_single_even_tail", kBoth, FALSE, STATUS_BUFFER_OVERFLOW, kCtx,
       9u, overflow_even, STATUS_BUFFER_OVERFLOW, true, 5u,
       overflow_even.size()},
      {"overflow_single_odd_tail", kBoth, FALSE, STATUS_BUFFER_OVERFLOW, kCtx,
       12u, overflow_odd, STATUS_BUFFER_OVERFLOW, true, 9u,
       overflow_odd.size()},
      {"short_name_valid_max_24", kBoth, FALSE, STATUS_SUCCESS, kCtx, 13u,
       short_valid_max, STATUS_SUCCESS, true, 12u},
  };
  ULONG cursor = 13u;
  if (include_extd_both) {
    steps.push_back({"id_extd_both_short_name_too_long", kIdExtdBoth, FALSE,
                     STATUS_SUCCESS, kCtx, 118u, extd_both_short_too_long,
                     STATUS_INVALID_PARAMETER, false, cursor});
    steps.push_back({"id_extd_both_short_name_valid_24", kIdExtdBoth, FALSE,
                     STATUS_SUCCESS, kCtx, 14u, extd_both_short_valid_max,
                     STATUS_SUCCESS, true, cursor});
    cursor = 14u;
  }
  steps.push_back({"names_valid_4byte_align", kNames, FALSE, STATUS_SUCCESS,
                   kCtx, 15u, names_align4, STATUS_SUCCESS, true, cursor});
  steps.push_back({"names_invalid_2byte_align", kNames, FALSE, STATUS_SUCCESS,
                   kCtx, 115u, names_align2, STATUS_INVALID_PARAMETER, false,
                   15u});
  // Unsupported classes (e.g., FileReparsePointInformation) are rejected at
  // dispatch before crossing IPC; see
  // DispatchRejectsUnsupportedClassAndShortBufferBeforeIpc.
  steps.push_back({"malformed_on_restart_rewinds", kBoth, TRUE, STATUS_SUCCESS,
                   kCtx, 117u, next_max, STATUS_INVALID_PARAMETER, false, 0u});
  steps.push_back({"observe_rewound_cursor", kBoth, FALSE, STATUS_NO_MORE_FILES,
                   kCtx, 0u, empty, STATUS_NO_MORE_FILES, false, 0u});
  return steps;
}

void AppendStatusAndSingleEntrySteps(std::vector<DirChainStep> *steps,
                                     ULONG cursor) {
  constexpr auto kBoth = nt::FileInfoClass::FileBothDirectoryInformation;
  constexpr ULONG64 kCtx = 0u;
  constexpr size_t kSmallOutLen = 256u;
  const auto valid_one = BuildSingleBothDirEntry(L"ok.txt", 1u);
  const auto valid_two = BuildTwoBothDirEntries(L"a.txt", L"b.txt", 104u);
  const std::vector<uint8_t> oversized(kSmallOutLen + 64u, 0x3Cu);
  const std::vector<uint8_t> empty;

  // Non-zero NT_SUCCESS (including informational 0x40000000 and
  // STATUS_MORE_ENTRIES 0x00000105 with an oversized payload) is rewritten to
  // STATUS_INVALID_PARAMETER before buffer-length checks or MDL mapping.
  steps->push_back({"nonzero_success_1", kBoth, FALSE,
                    static_cast<NTSTATUS>(0x00000001L), kCtx, 201u, valid_one,
                    STATUS_INVALID_PARAMETER, false, cursor});
  steps->push_back({"nonzero_success_info", kBoth, FALSE,
                    static_cast<NTSTATUS>(0x40000000L), kCtx, 202u, valid_one,
                    STATUS_INVALID_PARAMETER, false, cursor});
  steps->push_back({"nonzero_success_more_entries_oversized", kBoth, FALSE,
                    static_cast<NTSTATUS>(0x00000105L), kCtx, 203u, oversized,
                    STATUS_INVALID_PARAMETER, false, cursor, kSmallOutLen,
                    FALSE, /*allow_oversized_payload=*/true});
  steps->push_back({"nonzero_success_restart_rewinds", kBoth, TRUE,
                    static_cast<NTSTATUS>(0x00000001L), kCtx, 204u, valid_one,
                    STATUS_INVALID_PARAMETER, false, 0u});
  steps->push_back({"after_nonzero_success_rewind", kBoth, FALSE,
                    STATUS_SUCCESS, kCtx, 7u, valid_one, STATUS_SUCCESS, true,
                    0u});

  // SL_RETURN_SINGLE_ENTRY accepts a single-entry STATUS_SUCCESS reply and
  // rejects multi-entry STATUS_SUCCESS replies (rewinding on SL_RESTART_SCAN).
  steps->push_back({"single_entry_flag_one_ok", kBoth, FALSE, STATUS_SUCCESS,
                    kCtx, 8u, valid_one, STATUS_SUCCESS, true, 7u,
                    kChainBufBytes, /*return_single_entry=*/TRUE});
  steps->push_back({"single_entry_flag_two_rejected", kBoth, FALSE,
                    STATUS_SUCCESS, kCtx, 205u, valid_two,
                    STATUS_INVALID_PARAMETER, false, 8u, kChainBufBytes,
                    /*return_single_entry=*/TRUE});
  steps->push_back({"single_entry_flag_two_restart_rewinds", kBoth, TRUE,
                    STATUS_SUCCESS, kCtx, 206u, valid_two,
                    STATUS_INVALID_PARAMETER, false, 0u, kChainBufBytes,
                    /*return_single_entry=*/TRUE});
  steps->push_back({"after_single_entry_rewind", kBoth, FALSE, STATUS_SUCCESS,
                    kCtx, 9u, valid_one, STATUS_SUCCESS, true, 0u});

  // Forbidden FileName on SL_RESTART_SCAN also rewinds the cursor to 0.
  steps->push_back({"bad_name_restart_rewinds", kBoth, TRUE, STATUS_SUCCESS,
                    kCtx, 207u, BuildSingleBothDirEntry(L"a\\b", 1u),
                    STATUS_INVALID_PARAMETER, false, 0u});
  steps->push_back({"after_bad_name_rewind", kBoth, FALSE, STATUS_SUCCESS, kCtx,
                    10u, valid_one, STATUS_SUCCESS, true, 0u});

  // Non-output statuses with stale BufferLength > caller Length skip MDL
  // mapping, preserve the status, report Information == 0, ignore bogus Index,
  // and rewind only on SL_RESTART_SCAN.
  steps->push_back({"no_more_files_stale_oversized", kBoth, FALSE,
                    STATUS_NO_MORE_FILES, kCtx, 999u, oversized,
                    STATUS_NO_MORE_FILES, false, 10u, kSmallOutLen, FALSE,
                    /*allow_oversized_payload=*/true});
  steps->push_back({"no_such_file_stale_oversized", kBoth, FALSE,
                    STATUS_NO_SUCH_FILE, kCtx, 998u, oversized,
                    STATUS_NO_SUCH_FILE, false, 10u, kSmallOutLen, FALSE,
                    /*allow_oversized_payload=*/true});
  steps->push_back({"no_more_files_stale_oversized_restart", kBoth, TRUE,
                    STATUS_NO_MORE_FILES, kCtx, 997u, oversized,
                    STATUS_NO_MORE_FILES, false, 0u, kSmallOutLen, FALSE,
                    /*allow_oversized_payload=*/true});
  steps->push_back({"observe_final_rewound_cursor", kBoth, FALSE,
                    STATUS_NO_MORE_FILES, kCtx, 0u, empty, STATUS_NO_MORE_FILES,
                    false, 0u});
}

std::vector<DirChainStep> BuildNameAndStatusSteps(bool include_extd_both) {
  constexpr auto kBoth = nt::FileInfoClass::FileBothDirectoryInformation;
  constexpr auto kIdBoth = nt::FileInfoClass::FileIdBothDirectoryInformation;
  constexpr auto kIdExtdBoth =
      nt::FileInfoClass::FileIdExtdBothDirectoryInformation;
  constexpr auto kNames = nt::FileInfoClass::FileNamesInformation;
  constexpr ULONG64 kCtx = 0u;

  // "." is 2 bytes: header 94 + 2 = 96 (8-byte aligned).
  const auto dots = BuildTwoBothDirEntries(L".", L"..", 96u);
  constexpr wchar_t kUnicodeChars[] = {L'\x0100', L'\x4E5C', L'\x012F',
                                       L'\x013A', L'\xD83D', L'\xDE00'};
  const auto unicode_ok =
      BuildSingleBothLikeEntryWithShortName<nt::FileBothDirInfo>(
          std::wstring_view(kUnicodeChars, 6u), L"SHORT~1.TXT");

  constexpr wchar_t kNulStart[] = {L'\0', L'a', L'b'};
  constexpr wchar_t kNulMid[] = {L'a', L'\0', L'b'};
  constexpr wchar_t kNulEnd[] = {L'a', L'b', L'\0'};
  constexpr wchar_t kShortNul[] = {L'A', L'\0', L'B'};

  // Truncated single-entry STATUS_BUFFER_OVERFLOW: 7-byte prefix contains
  // complete '\' (rejected); 5-byte prefix ends in the lone low byte 0x5C of
  // U+4E5C (accepted because only complete UTF-16LE code units are checked).
  constexpr wchar_t kTruncBad[] = {L'a', L'b', L'\\', L'c', L'd', L'e', L'f'};
  constexpr wchar_t kTruncOddOk[] = {L'a', L'b', L'\x4E5C', L'd', L'e', L'f'};
  const auto trunc_bad =
      BuildTruncatedBothDirEntry(std::wstring_view(kTruncBad, 7u), 7u);
  const auto trunc_odd_ok =
      BuildTruncatedBothDirEntry(std::wstring_view(kTruncOddOk, 6u), 5u);
  const auto trunc_even_ok =
      BuildTruncatedBothDirEntry(std::wstring_view(kTruncOddOk, 6u), 4u);
  auto trunc_bad_short =
      BuildTruncatedBothDirEntry(L"overflow_long_name.txt", 8u);
  constexpr wchar_t kBadShortSlash[] = L"A/B";
  trunc_bad_short[offsetof(nt::FileBothDirInfo, short_name_length)] = 6u;
  std::memcpy(
      trunc_bad_short.data() + offsetof(nt::FileBothDirInfo, short_name),
      kBadShortSlash, 6u);

  auto second_bad_short = BuildTwoBothDirEntries(L"a.txt", L"b.txt", 104u);
  constexpr wchar_t kBadShortColon[] = L"A:B";
  second_bad_short[104u + offsetof(nt::FileBothDirInfo, short_name_length)] =
      6u;
  std::memcpy(second_bad_short.data() + 104u +
                  offsetof(nt::FileBothDirInfo, short_name),
              kBadShortColon, 6u);

  // Unused ShortName bytes past ShortNameLength are not part of the counted
  // name and must not cause rejection.
  auto short_zero_with_unused = BuildSingleBothDirEntry(L"a.txt", 1u);
  constexpr wchar_t kUnusedSep[] = L"\\/:X";
  std::memcpy(
      short_zero_with_unused.data() + offsetof(nt::FileBothDirInfo, short_name),
      kUnusedSep, 8u);
  auto short_partial_with_unused =
      BuildSingleBothLikeEntryWithShortName<nt::FileBothDirInfo>(L"a.txt",
                                                                 L"AB");
  const wchar_t kBackslash = L'\\';
  std::memcpy(short_partial_with_unused.data() +
                  offsetof(nt::FileBothDirInfo, short_name) + 4u,
              &kBackslash, sizeof(kBackslash));

  std::vector<DirChainStep> steps = {
      {"dot_and_dotdot_valid", kBoth, TRUE, STATUS_SUCCESS, kCtx, 2u, dots,
       STATUS_SUCCESS, true, 0u},
      {"unicode_bmp_and_surrogate_valid", kBoth, FALSE, STATUS_SUCCESS, kCtx,
       3u, unicode_ok, STATUS_SUCCESS, true, 2u},
      {"name_nul_start", kBoth, FALSE, STATUS_SUCCESS, kCtx, 101u,
       BuildSingleBothDirEntry(std::wstring_view(kNulStart, 3u), 1u),
       STATUS_INVALID_PARAMETER, false, 3u},
      {"name_nul_mid", kBoth, FALSE, STATUS_SUCCESS, kCtx, 102u,
       BuildSingleBothDirEntry(std::wstring_view(kNulMid, 3u), 1u),
       STATUS_INVALID_PARAMETER, false, 3u},
      {"name_nul_end", kBoth, FALSE, STATUS_SUCCESS, kCtx, 103u,
       BuildSingleBothDirEntry(std::wstring_view(kNulEnd, 3u), 1u),
       STATUS_INVALID_PARAMETER, false, 3u},
      {"name_backslash", kBoth, FALSE, STATUS_SUCCESS, kCtx, 104u,
       BuildSingleBothDirEntry(L"a\\b", 1u), STATUS_INVALID_PARAMETER, false,
       3u},
      {"name_slash", kBoth, FALSE, STATUS_SUCCESS, kCtx, 105u,
       BuildSingleBothDirEntry(L"a/b", 1u), STATUS_INVALID_PARAMETER, false,
       3u},
      {"name_colon", kBoth, FALSE, STATUS_SUCCESS, kCtx, 106u,
       BuildSingleBothDirEntry(L"a:b", 1u), STATUS_INVALID_PARAMETER, false,
       3u},
      {"name_backslash_second_entry", kBoth, FALSE, STATUS_SUCCESS, kCtx, 107u,
       BuildTwoBothDirEntries(L"a.txt", L"b\\c", 104u),
       STATUS_INVALID_PARAMETER, false, 3u},
      {"names_class_colon", kNames, FALSE, STATUS_SUCCESS, kCtx, 108u,
       BuildSingleNamesDirEntry(L"a:b"), STATUS_INVALID_PARAMETER, false, 3u},
      {"overflow_prefix_backslash", kBoth, FALSE, STATUS_BUFFER_OVERFLOW, kCtx,
       109u, trunc_bad, STATUS_INVALID_PARAMETER, false, 3u, trunc_bad.size()},
      {"overflow_odd_low_byte_5c_ok", kBoth, FALSE, STATUS_BUFFER_OVERFLOW,
       kCtx, 4u, trunc_odd_ok, STATUS_BUFFER_OVERFLOW, true, 3u,
       trunc_odd_ok.size()},
      {"overflow_odd_low_byte_5c_short_of_caller_buf", kBoth, FALSE,
       STATUS_BUFFER_OVERFLOW, kCtx, 119u, trunc_odd_ok,
       STATUS_INVALID_PARAMETER, false, 4u, trunc_odd_ok.size() + 1u},
      {"overflow_short_name_slash", kBoth, FALSE, STATUS_BUFFER_OVERFLOW, kCtx,
       110u, trunc_bad_short, STATUS_INVALID_PARAMETER, false, 4u,
       trunc_bad_short.size()},
      {"short_name_nul", kBoth, FALSE, STATUS_SUCCESS, kCtx, 111u,
       BuildSingleBothLikeEntryWithShortName<nt::FileBothDirInfo>(
           L"a.txt", std::wstring_view(kShortNul, 3u)),
       STATUS_INVALID_PARAMETER, false, 4u},
      {"short_name_backslash", kBoth, FALSE, STATUS_SUCCESS, kCtx, 112u,
       BuildSingleBothLikeEntryWithShortName<nt::FileBothDirInfo>(L"a.txt",
                                                                  L"A\\B"),
       STATUS_INVALID_PARAMETER, false, 4u},
      {"short_name_slash", kBoth, FALSE, STATUS_SUCCESS, kCtx, 113u,
       BuildSingleBothLikeEntryWithShortName<nt::FileBothDirInfo>(L"a.txt",
                                                                  L"A/B"),
       STATUS_INVALID_PARAMETER, false, 4u},
      {"short_name_colon", kBoth, FALSE, STATUS_SUCCESS, kCtx, 114u,
       BuildSingleBothLikeEntryWithShortName<nt::FileBothDirInfo>(L"a.txt",
                                                                  L"A:B"),
       STATUS_INVALID_PARAMETER, false, 4u},
      {"short_name_colon_second_entry", kBoth, FALSE, STATUS_SUCCESS, kCtx,
       115u, second_bad_short, STATUS_INVALID_PARAMETER, false, 4u},
      {"id_both_short_name_backslash", kIdBoth, FALSE, STATUS_SUCCESS, kCtx,
       116u,
       BuildSingleBothLikeEntryWithShortName<nt::FileIdBothDirInfo>(L"a.txt",
                                                                    L"A\\B"),
       STATUS_INVALID_PARAMETER, false, 4u},
  };
  if (include_extd_both) {
    // FileIdExtdBothDirInfo places ShortName at offset 90 (vs 70 on
    // FileBothDirInfo / FileIdBothDirInfo).
    steps.push_back(
        {"id_extd_both_short_name_backslash", kIdExtdBoth, FALSE,
         STATUS_SUCCESS, kCtx, 117u,
         BuildSingleBothLikeEntryWithShortName<nt::FileIdExtdBothDirInfo>(
             L"a.txt", L"A\\B"),
         STATUS_INVALID_PARAMETER, false, 4u});
    steps.push_back(
        {"id_extd_both_short_name_colon", kIdExtdBoth, FALSE, STATUS_SUCCESS,
         kCtx, 118u,
         BuildSingleBothLikeEntryWithShortName<nt::FileIdExtdBothDirInfo>(
             L"a.txt", L"A:B"),
         STATUS_INVALID_PARAMETER, false, 4u});
  }
  steps.push_back({"short_name_zero_ignores_unused_bytes", kBoth, FALSE,
                   STATUS_SUCCESS, kCtx, 5u, short_zero_with_unused,
                   STATUS_SUCCESS, true, 4u});
  steps.push_back({"short_name_partial_ignores_tail", kBoth, FALSE,
                   STATUS_SUCCESS, kCtx, 6u, short_partial_with_unused,
                   STATUS_SUCCESS, true, 5u});
  steps.push_back({"id_both_short_name_valid", kIdBoth, FALSE, STATUS_SUCCESS,
                   kCtx, 7u,
                   BuildSingleBothLikeEntryWithShortName<nt::FileIdBothDirInfo>(
                       L"a.txt", L"SHORT~1.TXT"),
                   STATUS_SUCCESS, true, 6u});
  steps.push_back({"overflow_even_short_of_caller_buf_ok", kBoth, FALSE,
                   STATUS_BUFFER_OVERFLOW, kCtx, 8u, trunc_even_ok,
                   STATUS_BUFFER_OVERFLOW, true, 7u,
                   trunc_even_ok.size() + 1u});
  AppendStatusAndSingleEntrySteps(&steps, /*cursor=*/8u);
  return steps;
}

void RunDirChainSteps(std::wstring_view dir_suffix, ULONG64 dir_context,
                      std::vector<DirChainStep> step_list) {
  const auto &ntdll = Ntdll();
  ASSERT_NE(ntdll.NtQueryDirectoryFile, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const auto steps =
      std::make_shared<std::vector<DirChainStep>>(std::move(step_list));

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
  const std::wstring suffix_copy(dir_suffix);

  ScopedWorker pump(timeout_ms);
  RawSessionStopGuard stop_guard(
      &session, std::shared_ptr<std::atomic<bool>>(st, &st->stop), timeout_ms);
  ASSERT_TRUE(pump.Start([st, steps, suffix_copy, dir_context] {
    PumpRawDirReplies(
        st, suffix_copy, dir_context,
        [steps](int step, const EVENT_CONTEXT *ev) {
          const size_t idx = static_cast<size_t>(step);
          if (idx >= steps->size()) {
            return BuildDirReply(ev->SerialNumber, STATUS_NO_MORE_FILES,
                                 /*context=*/0u, 0u, nullptr, 0u, 0u);
          }
          const DirChainStep &tc = (*steps)[idx];
          const ULONG len = static_cast<ULONG>(tc.payload.size());
          return BuildDirReply(ev->SerialNumber, tc.reply_status,
                               tc.reply_context, tc.reply_index,
                               len > 0 ? tc.payload.data() : nullptr, len, len);
        });
  }));

  const std::wstring target =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":" + suffix_copy;
  // Omit FILE_SYNCHRONOUS_IO_NONALERT so pended NT_ERROR completions copy
  // Irp->IoStatus back to UserIosb (verified against kIosbInfoSentinel).
  auto h = OpenNtObject(target, FILE_LIST_DIRECTORY | SYNCHRONIZE, kShareAll,
                        FILE_DIRECTORY_FILE);
  ASSERT_TRUE(h.ok()) << FormatNtStatus(h.status);

  std::vector<uint64_t> buf(kChainBufBytes / sizeof(uint64_t), 0u);
  auto *buf_bytes = reinterpret_cast<uint8_t *>(buf.data());
  std::vector<ULONG> expected_indices;
  expected_indices.reserve(steps->size());

  for (const DirChainStep &tc : *steps) {
    SCOPED_TRACE(tc.name);
    expected_indices.push_back(tc.expected_observed_index);
    ASSERT_LE(tc.out_buf_len, kChainBufBytes);
    if (tc.allow_oversized_payload) {
      ASSERT_GT(tc.payload.size(), tc.out_buf_len);
      ASSERT_FALSE(tc.expect_copied);
    } else {
      ASSERT_LE(tc.payload.size(), tc.out_buf_len);
    }
    std::memset(buf_bytes, kSentinelByte, kChainBufBytes);

    OverlappedDirQueryOptions opts;
    opts.info_class = tc.info_class;
    opts.return_single_entry = tc.return_single_entry;
    opts.restart_scan = tc.restart_scan;
    opts.buffer_fill = kSentinelByte;
    opts.initial_iosb_info = kIosbInfoSentinel;
    opts.timeout_ms = timeout_ms;
    const OverlappedDirQueryResult res = RunOverlappedQueryDirectory(
        h.value->get(), buf.data(), static_cast<ULONG>(tc.out_buf_len), opts);

    EXPECT_TRUE(res.pended);
    EXPECT_EQ(res.status, tc.expected_status) << FormatNtStatus(res.status);
    if (!res.pended) {
      // Avoid shifting the pump's step index for subsequent cases if a request
      // was rejected synchronously above dokan3.sys.
      break;
    }
    if (tc.expect_copied) {
      ASSERT_EQ(res.information, tc.payload.size());
      EXPECT_EQ(std::memcmp(buf_bytes, tc.payload.data(), tc.payload.size()),
                0);
      EXPECT_TRUE(AllBytesEqual(buf_bytes + tc.payload.size(),
                                tc.out_buf_len - tc.payload.size(), 0u));
    } else {
      EXPECT_EQ(res.information, 0u);
      EXPECT_TRUE(AllBytesEqual(buf_bytes, tc.out_buf_len, kSentinelByte));
    }
  }

  h.value->reset();
  stop_guard.ReleaseNow();
  ASSERT_TRUE(pump.Join(timeout_ms));
  EXPECT_FALSE(st->pump_error.load(std::memory_order_acquire));

  std::vector<ULONG> observed;
  {
    std::lock_guard<std::mutex> lock(st->mu);
    observed = st->observed_file_indices;
  }
  EXPECT_EQ(observed, expected_indices);

  if (stop_guard.released) {
    slot_guard.Disarm();
  }
  EXPECT_FALSE(slot_guard.is_armed());
}

// Sends raw FSCTL_EVENT_PROCESS_N_PULL directory replies to verify
// DokanCompleteDirectoryControl rejects malformed entry chains, invalid
// ShortNameLength values, and zero-length success replies with
// STATUS_INVALID_PARAMETER, IoStatus.Information == 0, untouched caller
// buffers, and preserved ccb->Context / ccb->UserContext (rewinding cursor to 0
// on failed SL_RESTART_SCAN), while preserving valid multi-entry and truncated
// single-entry STATUS_BUFFER_OVERFLOW replies. Unsupported classes are rejected
// at dispatch and covered by
// DispatchRejectsUnsupportedClassAndShortBufferBeforeIpc.
TEST(DirectoryQuerySuite,
     CompletionRejectsMalformedEntryChainsAndPreservesOverflow) {
  const bool include_extd_both =
      fstest::core::GetOsInfo().build >= fstest::core::kBuildWin10_1607;
  ASSERT_NO_FATAL_FAILURE(RunDirChainSteps(
      L"\\chain_dir", kChainDirContext, BuildDirChainSteps(include_extd_both)));
}

// Verifies DokanCompleteDirectoryControl rejects U+0000, '\', '/', and ':' in
// FileName and ShortName (across *Both* layouts and truncated overflow
// prefixes while keeping '.' and '..' and valid BMP/surrogate code units),
// normalizes non-zero NT_SUCCESS replies to STATUS_INVALID_PARAMETER, rejects
// multi-entry STATUS_SUCCESS replies under SL_RETURN_SINGLE_ENTRY, and skips
// MDL mapping/length rejection on non-output statuses with stale BufferLength.
TEST(DirectoryQuerySuite, CompletionValidatesEntryNamesStatusAndSingleEntry) {
  constexpr ULONG64 kNameDirContext = 1006u;
  const bool include_extd_both =
      fstest::core::GetOsInfo().build >= fstest::core::kBuildWin10_1607;
  ASSERT_NO_FATAL_FAILURE(
      RunDirChainSteps(L"\\name_status_dir", kNameDirContext,
                       BuildNameAndStatusSteps(include_extd_both)));
}

constexpr ULONG64 kCancelDirContext = 1003;
constexpr ULONG64 kTimeoutKeepDirContext = 1004;
constexpr ULONG64 kTimeoutRestartDirContext = 1005;
// Exceeds DOKAN_IRP_PENDING_TIMEOUT (15 s) + DOKAN_CHECK_INTERVAL (5 s) with
// slack so the driver's timeout sweep fires before the test cancels.
constexpr DWORD kMinTimeoutWaitMs = 35000u;

void ActivateRawKeepalive(const RawDriverSession &session, DWORD timeout_ms,
                          UniqueHandle *keepalive_out) {
  auto opened =
      OpenNtObject(KernelDeviceToNtPath(session.info().device_name),
                   FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   FILE_SHARE_READ | FILE_SHARE_WRITE, /*create_options=*/0);
  ASSERT_TRUE(opened.ok()) << FormatNtStatus(opened.status);
  const FsctlOutcome act =
      SendFsctlBounded(opened.value->get(), FSCTL_ACTIVATE_KEEPALIVE, nullptr,
                       0, nullptr, 0, timeout_ms);
  ASSERT_TRUE(act.ok()) << FormatNtStatus(act.status);
  *keepalive_out = std::move(*opened.value);
}

OverlappedDirQueryResult RunCanceledQueryDirectory(
    HANDLE dir_handle, BOOLEAN restart_scan, HANDLE parked_event,
    DWORD park_timeout_ms, DWORD drain_timeout_ms, uint8_t *out_buf) {
  OverlappedDirQueryResult result;
  result.information = kIosbInfoSentinel;
  auto state = std::make_unique<AsyncDirQueryState>();
  state->event.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                    /*bInitialState=*/FALSE, nullptr));
  if (!state->event.valid()) {
    result.status = STATUS_INSUFFICIENT_RESOURCES;
    return result;
  }
  state->iosb.status = STATUS_PENDING;
  state->iosb.information = kIosbInfoSentinel;
  state->out_words.assign(kCursorBufBytes / sizeof(uint64_t), 0u);
  std::memset(state->out_words.data(), kSentinelByte, kCursorBufBytes);
  ::ResetEvent(parked_event);

  NTSTATUS st = Ntdll().NtQueryDirectoryFile(
      dir_handle, state->event.get(), nullptr, &state->iosb, &state->iosb,
      state->out_words.data(), static_cast<ULONG>(kCursorBufBytes),
      nt::FileInfoClass::FileBothDirectoryInformation,
      /*return_single_entry=*/TRUE, nullptr, restart_scan);
  if (st != STATUS_PENDING) {
    result.status = st;
    result.information = state->iosb.information;
    std::memcpy(out_buf, state->out_words.data(), kCursorBufBytes);
    return result;
  }

  result.pended = true;
  const HANDLE waits[2] = {parked_event, state->event.get()};
  const DWORD wait =
      ::WaitForMultipleObjects(2, waits, /*bWaitAll=*/FALSE, park_timeout_ms);
  if (wait != WAIT_OBJECT_0 + 1) {
    const BOOL canceled =
        ::CancelIoEx(dir_handle, reinterpret_cast<LPOVERLAPPED>(&state->iosb));
    const DWORD cancel_err = (canceled == FALSE) ? ::GetLastError() : 0u;
    if (canceled == FALSE && cancel_err != ERROR_NOT_FOUND) {
      ADD_FAILURE() << "CancelIoEx failed: " << FormatWin32Error(cancel_err);
    }
    const DWORD drain_ms =
        (wait == WAIT_OBJECT_0) ? drain_timeout_ms : kCancelDrainTimeoutMs;
    if (::WaitForSingleObject(state->event.get(), drain_ms) != WAIT_OBJECT_0) {
      RecordAbandonedDirQuery(drain_ms);
      static_cast<void>(state.release());
      result.status = STATUS_IO_TIMEOUT;
      return result;
    }
    if (wait != WAIT_OBJECT_0) {
      result.status = STATUS_IO_TIMEOUT;
      return result;
    }
  }

  result.status = state->iosb.status;
  result.information = state->iosb.information;
  std::memcpy(out_buf, state->out_words.data(), kCursorBufBytes);
  return result;
}

// Verifies DokanIrpCancelRoutine rewinds ccb->Context to 0 when a pended
// SL_RESTART_SCAN IRP_MN_QUERY_DIRECTORY is canceled, while canceling a
// non-restart query preserves the existing cursor (7). Kept separate from the
// timeout test and bounded with an active keepalive handle so the 15 s driver
// IRP timeout still unblocks without unmounting if a filter synchronizes the
// request.
TEST(DirectoryQuerySuite, RestartScanCancelRewindsCursor) {
  ASSERT_NE(Ntdll().NtQueryDirectoryFile, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD drain_ms = (std::max)(timeout_ms, kMinTimeoutWaitMs);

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
  auto parked = std::make_shared<UniqueHandle>(::CreateEventW(
      nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(parked->valid());

  // Declare keepalive_disk before pump and stop_guard so teardown releases the
  // session before closing the keepalive handle.
  UniqueHandle keepalive_disk;
  ScopedWorker pump(timeout_ms);
  RawSessionStopGuard stop_guard(
      &session, std::shared_ptr<std::atomic<bool>>(st, &st->stop), timeout_ms);
  ASSERT_TRUE(pump.Start([st, parked] {
    PumpRawDirReplies(
        st, L"\\cancel_dir", kCancelDirContext,
        [parked](int step, const EVENT_CONTEXT *ev) -> std::vector<uint8_t> {
          if (step == 0) {
            const auto entry = BuildSingleBothDirEntry(L"one.txt", 1);
            return BuildDirReply(ev->SerialNumber, STATUS_SUCCESS,
                                 /*context=*/0u, /*dir_index=*/7u, entry.data(),
                                 static_cast<ULONG>(entry.size()),
                                 static_cast<ULONG>(entry.size()));
          }
          if (step == 1 || step == 3) {
            ::SetEvent(parked->get());
            return {};
          }
          return BuildDirReply(ev->SerialNumber, STATUS_NO_MORE_FILES,
                               /*context=*/0u, /*dir_index=*/0u, nullptr, 0u,
                               0u);
        });
  }));

  const std::wstring target =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":\\cancel_dir";
  auto h = OpenNtObject(target, FILE_LIST_DIRECTORY | SYNCHRONIZE, kShareAll,
                        FILE_DIRECTORY_FILE);
  ASSERT_TRUE(h.ok()) << FormatNtStatus(h.status);
  ASSERT_NO_FATAL_FAILURE(
      ActivateRawKeepalive(session, timeout_ms, &keepalive_disk));

  std::vector<uint64_t> buf(kCursorBufBytes / sizeof(uint64_t), 0u);
  auto *buf_bytes = reinterpret_cast<uint8_t *>(buf.data());
  const auto run_normal = [&](BOOLEAN restart_scan) {
    OverlappedDirQueryOptions opts;
    opts.return_single_entry = TRUE;
    opts.restart_scan = restart_scan;
    opts.buffer_fill = kSentinelByte;
    opts.initial_iosb_info = kIosbInfoSentinel;
    opts.timeout_ms = timeout_ms;
    return RunOverlappedQueryDirectory(
        h.value->get(), buf.data(), static_cast<ULONG>(kCursorBufBytes), opts);
  };

  // Advance cursor to 7.
  OverlappedDirQueryResult res = run_normal(/*restart_scan=*/TRUE);
  ASSERT_EQ(res.status, STATUS_SUCCESS) << FormatNtStatus(res.status);

  // Non-restart cancel control: cursor must stay 7.
  res =
      RunCanceledQueryDirectory(h.value->get(), /*restart_scan=*/FALSE,
                                parked->get(), timeout_ms, drain_ms, buf_bytes);
  ASSERT_TRUE(res.pended);
  ASSERT_EQ(res.status, STATUS_CANCELLED) << FormatNtStatus(res.status);
  EXPECT_EQ(res.information, 0u);
  EXPECT_TRUE(AllBytesEqual(buf_bytes, kCursorBufBytes, kSentinelByte));

  res = run_normal(/*restart_scan=*/FALSE);
  ASSERT_EQ(res.status, STATUS_NO_MORE_FILES) << FormatNtStatus(res.status);

  // Restart cancel: cursor must rewind from 7 to 0.
  res =
      RunCanceledQueryDirectory(h.value->get(), /*restart_scan=*/TRUE,
                                parked->get(), timeout_ms, drain_ms, buf_bytes);
  ASSERT_TRUE(res.pended);
  ASSERT_EQ(res.status, STATUS_CANCELLED) << FormatNtStatus(res.status);
  EXPECT_EQ(res.information, 0u);
  EXPECT_TRUE(AllBytesEqual(buf_bytes, kCursorBufBytes, kSentinelByte));

  res = run_normal(/*restart_scan=*/FALSE);
  ASSERT_EQ(res.status, STATUS_NO_MORE_FILES) << FormatNtStatus(res.status);

  h.value->reset();
  stop_guard.ReleaseNow();
  ASSERT_TRUE(pump.Join(timeout_ms));
  keepalive_disk.reset();
  EXPECT_FALSE(st->pump_error.load(std::memory_order_acquire));

  std::vector<ULONG> observed;
  {
    std::lock_guard<std::mutex> lock(st->mu);
    observed = st->observed_file_indices;
  }
  const std::vector<ULONG> expected = {0u, 7u, 7u, 0u, 0u};
  EXPECT_EQ(observed, expected);

  if (stop_guard.released) {
    slot_guard.Disarm();
  }
  EXPECT_FALSE(slot_guard.is_armed());
}

struct RawTimeoutDirState {
  UniqueHandle disk;
  DWORD timeout_ms = 15000;
  std::atomic<bool> stop{false};
  std::atomic<bool> pump_error{false};
  std::mutex mu;
  std::array<std::vector<ULONG>, 2> observed;
};

void DispatchTimeoutDirEvent(RawTimeoutDirState *st, std::array<int, 2> *steps,
                             const EVENT_CONTEXT *ev, ULONG ev_len) {
  static constexpr std::array<std::wstring_view, 2> kSuffixes = {
      L"\\timeout_keep", L"\\timeout_restart"};
  static constexpr std::array<ULONG64, 2> kContexts = {
      kTimeoutKeepDirContext, kTimeoutRestartDirContext};

  for (size_t i = 0; i < 2u; ++i) {
    if (CreateEventMatchesSuffix(ev, ev_len, kSuffixes[i])) {
      ReplySimpleCreate(st->disk.get(), ev->SerialNumber, kContexts[i],
                        DOKAN_CREATE_REPLY_DIRECTORY, st->timeout_ms);
      return;
    }
    if (ev->MajorFunction != kIrpMjDirectoryControl ||
        ev->MinorFunction != kIrpMnQueryDirectory ||
        ev->Context != kContexts[i]) {
      continue;
    }
    {
      std::lock_guard<std::mutex> lock(st->mu);
      st->observed[i].push_back(ev->Operation.Directory.FileIndex);
    }
    const int step = (*steps)[i]++;
    if (step == 0) {
      const auto entry = BuildSingleBothDirEntry(L"one.txt", 1);
      const auto reply = BuildDirReply(
          ev->SerialNumber, STATUS_SUCCESS, /*context=*/0u, /*dir_index=*/7u,
          entry.data(), static_cast<ULONG>(entry.size()),
          static_cast<ULONG>(entry.size()));
      SendRawReply(st->disk.get(), reply.data(),
                   static_cast<ULONG>(reply.size()), st->timeout_ms);
    } else if (step >= 2) {
      const auto reply =
          BuildDirReply(ev->SerialNumber, STATUS_NO_MORE_FILES,
                        /*context=*/0u, /*dir_index=*/0u, nullptr, 0u, 0u);
      SendRawReply(st->disk.get(), reply.data(),
                   static_cast<ULONG>(reply.size()), st->timeout_ms);
    }
    // Step 1 intentionally withholds the reply so DokanTimeoutThread expires
    // it.
    return;
  }
  ReplyIncidental(st->disk.get(), ev, st->timeout_ms);
}

void PumpRawTimeoutDirReplies(const std::shared_ptr<RawTimeoutDirState> &st) {
  const EVENT_INFORMATION probe = MakeNonBlockingProbe();
  std::vector<uint8_t> out_buf(EVENT_CONTEXT_MAX_SIZE * 2, 0u);
  std::array<int, 2> steps = {0, 0};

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
    ForEachPulledEvent(out_buf, res.information,
                       [&](const EVENT_CONTEXT *ev, ULONG ev_len) {
                         DispatchTimeoutDirEvent(st.get(), &steps, ev, ev_len);
                       });
  }
}

// Verifies DokanCancelPendingIrp rewinds ccb->Context to 0 when a pended
// SL_RESTART_SCAN IRP_MN_QUERY_DIRECTORY expires in DokanTimeoutThread with an
// active keepalive handle, while a concurrent non-restart timeout preserves
// cursor 7. Both handles expire in one 15 s pending-IRP timeout window.
TEST(DirectoryQuerySuite, RestartScanTimeoutRewindsCursorWithKeepalive) {
  ASSERT_NE(Ntdll().NtQueryDirectoryFile, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD wait_ms = (std::max)(timeout_ms, kMinTimeoutWaitMs);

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

  auto st = std::make_shared<RawTimeoutDirState>();
  st->disk = std::move(*opened_disk.value);
  st->timeout_ms = timeout_ms;

  struct TimeoutQueryOutcome {
    OverlappedDirQueryResult res;
    std::vector<uint8_t> buf = std::vector<uint8_t>(kCursorBufBytes, 0u);
  };
  auto keep_h = std::make_shared<UniqueHandle>();
  auto restart_h = std::make_shared<UniqueHandle>();
  auto keep_out = std::make_shared<TimeoutQueryOutcome>();
  auto restart_out = std::make_shared<TimeoutQueryOutcome>();

  // Declare stop_guard after the workers and keepalive_disk so early-exit
  // unwind releases the session (canceling parked IRPs) before joining workers
  // or closing the keepalive handle.
  UniqueHandle keepalive_disk;
  ScopedWorker pump(timeout_ms);
  ScopedWorker keep_worker(wait_ms);
  ScopedWorker restart_worker(wait_ms);
  RawSessionStopGuard stop_guard(
      &session, std::shared_ptr<std::atomic<bool>>(st, &st->stop), timeout_ms);
  ASSERT_TRUE(pump.Start([st] { PumpRawTimeoutDirReplies(st); }));

  const std::wstring prefix =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":";
  auto opened_keep = OpenNtObject(prefix + L"\\timeout_keep",
                                  FILE_LIST_DIRECTORY | SYNCHRONIZE, kShareAll,
                                  FILE_DIRECTORY_FILE);
  ASSERT_TRUE(opened_keep.ok()) << FormatNtStatus(opened_keep.status);
  *keep_h = std::move(*opened_keep.value);

  auto opened_restart = OpenNtObject(prefix + L"\\timeout_restart",
                                     FILE_LIST_DIRECTORY | SYNCHRONIZE,
                                     kShareAll, FILE_DIRECTORY_FILE);
  ASSERT_TRUE(opened_restart.ok()) << FormatNtStatus(opened_restart.status);
  *restart_h = std::move(*opened_restart.value);

  ASSERT_NO_FATAL_FAILURE(
      ActivateRawKeepalive(session, timeout_ms, &keepalive_disk));

  const auto run_query = [](HANDLE h, BOOLEAN restart_scan, DWORD q_timeout_ms,
                            uint8_t *buf) {
    OverlappedDirQueryOptions opts;
    opts.return_single_entry = TRUE;
    opts.restart_scan = restart_scan;
    opts.buffer_fill = kSentinelByte;
    opts.initial_iosb_info = kIosbInfoSentinel;
    opts.timeout_ms = q_timeout_ms;
    return RunOverlappedQueryDirectory(
        h, buf, static_cast<ULONG>(kCursorBufBytes), opts);
  };

  std::vector<uint8_t> scratch(kCursorBufBytes, 0u);
  ASSERT_EQ(run_query(keep_h->get(), /*restart_scan=*/TRUE, timeout_ms,
                      scratch.data())
                .status,
            STATUS_SUCCESS);
  ASSERT_EQ(run_query(restart_h->get(), /*restart_scan=*/TRUE, timeout_ms,
                      scratch.data())
                .status,
            STATUS_SUCCESS);

  ASSERT_TRUE(keep_worker.Start([keep_h, keep_out, wait_ms, run_query] {
    keep_out->res = run_query(keep_h->get(), /*restart_scan=*/FALSE, wait_ms,
                              keep_out->buf.data());
  }));
  ASSERT_TRUE(
      restart_worker.Start([restart_h, restart_out, wait_ms, run_query] {
        restart_out->res = run_query(restart_h->get(), /*restart_scan=*/TRUE,
                                     wait_ms, restart_out->buf.data());
      }));

  const DWORD join_ms = wait_ms + kCancelDrainTimeoutMs + 1000u;
  ASSERT_TRUE(keep_worker.Join(join_ms));
  ASSERT_TRUE(restart_worker.Join(join_ms));

  EXPECT_TRUE(keep_out->res.pended);
  EXPECT_EQ(keep_out->res.status, STATUS_INSUFFICIENT_RESOURCES)
      << FormatNtStatus(keep_out->res.status);
  EXPECT_EQ(keep_out->res.information, 0u);
  EXPECT_TRUE(
      AllBytesEqual(keep_out->buf.data(), kCursorBufBytes, kSentinelByte));

  EXPECT_TRUE(restart_out->res.pended);
  EXPECT_EQ(restart_out->res.status, STATUS_INSUFFICIENT_RESOURCES)
      << FormatNtStatus(restart_out->res.status);
  EXPECT_EQ(restart_out->res.information, 0u);
  EXPECT_TRUE(
      AllBytesEqual(restart_out->buf.data(), kCursorBufBytes, kSentinelByte));

  // Volume stays mounted under keepalive; follow-up non-restart queries observe
  // cursor 7 on the control handle and cursor 0 on the restarted handle.
  EXPECT_EQ(run_query(keep_h->get(), /*restart_scan=*/FALSE, timeout_ms,
                      scratch.data())
                .status,
            STATUS_NO_MORE_FILES);
  EXPECT_EQ(run_query(restart_h->get(), /*restart_scan=*/FALSE, timeout_ms,
                      scratch.data())
                .status,
            STATUS_NO_MORE_FILES);

  keep_h->reset();
  restart_h->reset();
  stop_guard.ReleaseNow();
  ASSERT_TRUE(pump.Join(timeout_ms));
  keepalive_disk.reset();
  EXPECT_FALSE(st->pump_error.load(std::memory_order_acquire));

  std::array<std::vector<ULONG>, 2> observed;
  {
    std::lock_guard<std::mutex> lock(st->mu);
    observed = st->observed;
  }
  EXPECT_EQ(observed[0], (std::vector<ULONG>{0u, 7u, 7u}));
  EXPECT_EQ(observed[1], (std::vector<ULONG>{0u, 0u, 0u}));

  if (stop_guard.released) {
    slot_guard.Disarm();
  }
  EXPECT_FALSE(slot_guard.is_armed());
}

struct CapturedDirPattern {
  ULONG frame_len = 0;
  USHORT header_size = 0;
  ULONG file_flags = 0;
  ULONG pat_off = 0;
  ULONG pat_len = 0;
  ULONG dir_flags = 0;
  bool slice_in_bounds = false;
  std::wstring pattern;
};

CapturedDirPattern CaptureDirPatternFromEvent(const EVENT_CONTEXT *ev) {
  CapturedDirPattern cap;
  cap.frame_len = ev->Length;
  cap.header_size = ev->HeaderSize;
  cap.file_flags = ev->FileFlags;
  cap.pat_off = ev->Operation.Directory.SearchPatternOffset;
  cap.pat_len = ev->Operation.Directory.SearchPatternLength;
  cap.dir_flags = ev->Operation.Directory.Flags;
  if (cap.pat_len == 0u) {
    cap.slice_in_bounds = (cap.pat_off == 0u);
    return cap;
  }
  if ((cap.pat_len % sizeof(WCHAR)) == 0u && cap.pat_off >= cap.header_size &&
      cap.pat_off <= cap.frame_len &&
      cap.pat_len <= cap.frame_len - cap.pat_off) {
    cap.slice_in_bounds = true;
    cap.pattern.assign(cap.pat_len / sizeof(WCHAR), L'\0');
    std::memcpy(cap.pattern.data(),
                reinterpret_cast<const uint8_t *>(ev) + cap.pat_off,
                cap.pat_len);
  }
  return cap;
}

void VerifyRawSearchPatternWireOffsets(DWORD timeout_ms) {
  struct SharedCaptures {
    std::mutex mu;
    std::vector<CapturedDirPattern> items;
  };
  const DWORD self_pid = ::GetCurrentProcessId();
  auto captures = std::make_shared<SharedCaptures>();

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
  ASSERT_TRUE(ArmRawSession(opened_disk.value->get(), timeout_ms).ok());

  auto st = std::make_shared<RawDirPumpState>();
  st->disk = std::move(*opened_disk.value);
  st->timeout_ms = timeout_ms;
  constexpr ULONG64 kPatWireDirContext = 1003u;

  ScopedWorker pump(timeout_ms);
  RawSessionStopGuard stop_guard(
      &session, std::shared_ptr<std::atomic<bool>>(st, &st->stop), timeout_ms);
  ASSERT_TRUE(pump.Start([st, captures, self_pid] {
    PumpRawDirReplies(st, L"\\pat_wire_dir", kPatWireDirContext,
                      [captures, self_pid](int, const EVENT_CONTEXT *ev) {
                        if (ev->ProcessId == self_pid) {
                          CapturedDirPattern cap =
                              CaptureDirPatternFromEvent(ev);
                          std::lock_guard<std::mutex> lock(captures->mu);
                          captures->items.push_back(std::move(cap));
                        }
                        return BuildDirReply(
                            ev->SerialNumber, STATUS_NO_SUCH_FILE,
                            /*context=*/0u, /*dir_index=*/0u, nullptr, 0u, 0u);
                      });
  }));

  const std::wstring target =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":\\pat_wire_dir";
  std::vector<uint64_t> buf(kCursorBufBytes / sizeof(uint64_t), 0u);
  auto issue_query = [&](HANDLE h, const std::wstring *pat) {
    OverlappedDirQueryOptions opts;
    opts.pattern = pat;
    opts.restart_scan = TRUE;
    opts.timeout_ms = timeout_ms;
    return RunOverlappedQueryDirectory(
        h, buf.data(), static_cast<ULONG>(kCursorBufBytes), opts);
  };

  // NULL pattern (initial + second query on same handle to confirm latched
  // DOKAN_DIR_MATCH_ALL never leaks via SetCommonEventContext).
  {
    auto h = OpenNtObject(target, FILE_LIST_DIRECTORY | SYNCHRONIZE, kShareAll,
                          FILE_DIRECTORY_FILE);
    ASSERT_TRUE(h.ok()) << FormatNtStatus(h.status);
    EXPECT_EQ(issue_query(h.value->get(), nullptr).status, STATUS_NO_SUCH_FILE);
    EXPECT_EQ(issue_query(h.value->get(), nullptr).status, STATUS_NO_SUCH_FILE);
  }
  const std::wstring kPatterns[] = {L"", L"abcd", L"kept.txt"};
  for (const std::wstring &pat : kPatterns) {
    auto h = OpenNtObject(target, FILE_LIST_DIRECTORY | SYNCHRONIZE, kShareAll,
                          FILE_DIRECTORY_FILE);
    ASSERT_TRUE(h.ok()) << FormatNtStatus(h.status);
    EXPECT_EQ(issue_query(h.value->get(), &pat).status, STATUS_NO_SUCH_FILE);
  }

  stop_guard.ReleaseNow();
  ASSERT_TRUE(pump.Join(timeout_ms));
  EXPECT_FALSE(st->pump_error.load(std::memory_order_acquire));

  std::vector<CapturedDirPattern> items;
  {
    std::lock_guard<std::mutex> lock(captures->mu);
    items = captures->items;
  }
  const std::wstring kExpected[] = {L"", L"", L"", L"abcd", L"kept.txt"};
  ASSERT_EQ(items.size(), 5u);
  for (size_t i = 0; i < items.size(); ++i) {
    SCOPED_TRACE(i);
    const CapturedDirPattern &cap = items[i];
    const ULONG exp_len =
        static_cast<ULONG>(kExpected[i].size() * sizeof(WCHAR));
    EXPECT_EQ(cap.header_size, DOKAN_EVENT_CONTEXT_V3_0_SIZE);
    EXPECT_EQ(cap.file_flags & ~DOKAN_EVENT_FILE_FLAGS_MASK, 0u);
    EXPECT_EQ(cap.dir_flags, 0u);
    EXPECT_TRUE(cap.slice_in_bounds);
    EXPECT_EQ(cap.pat_len, exp_len);
    EXPECT_EQ(cap.pat_off,
              exp_len > 0u ? static_cast<ULONG>(sizeof(EVENT_CONTEXT)) : 0u);
    EXPECT_EQ(cap.frame_len,
              static_cast<ULONG>(sizeof(EVENT_CONTEXT)) + exp_len);
    EXPECT_EQ(cap.pattern, kExpected[i]);
  }
  if (stop_guard.released) {
    slot_guard.Disarm();
  }
  EXPECT_FALSE(slot_guard.is_armed());
}

struct BatchedPatternRoundState {
  explicit BatchedPatternRoundState(int threads)
      : barrier(std::make_shared<SyncBarrier>(threads)) {}
  std::shared_ptr<SyncBarrier> barrier;
  std::array<UniqueHandle, kConcurrentQueryThreads> handles;
  DWORD timeout_ms = 0;
  std::mutex err_mu;
  std::vector<std::string> errors;
};

void RunBatchedPatternWorker(
    const std::shared_ptr<BatchedPatternRoundState> &rs, int tid) {
  const std::wstring expected = (tid % 2 == 0) ? L"abcd" : L"kept.txt";
  std::vector<uint64_t> buf(kQueryBufBytes / sizeof(uint64_t), 0u);
  auto record_err = [&](std::string msg) {
    std::lock_guard<std::mutex> lock(rs->err_mu);
    rs->errors.push_back(std::move(msg));
  };
  if (!rs->barrier->ArriveAndWait()) {
    record_err("barrier wait failed");
    return;
  }
  OverlappedDirQueryOptions opts;
  opts.pattern = &expected;
  opts.restart_scan = TRUE;
  opts.timeout_ms = rs->timeout_ms;
  const OverlappedDirQueryResult res = RunOverlappedQueryDirectory(
      rs->handles[static_cast<size_t>(tid)].get(), buf.data(),
      static_cast<ULONG>(kQueryBufBytes), opts);
  if (res.status != STATUS_SUCCESS) {
    record_err("tid=" + std::to_string(tid) +
               " status=" + FormatNtStatus(res.status));
    return;
  }
  std::vector<std::wstring> names;
  std::string parse_err;
  if (!ParseBothDirNames(
          reinterpret_cast<const uint8_t *>(buf.data()),
          (std::min)(static_cast<size_t>(res.information), kQueryBufBytes),
          &names, &parse_err)) {
    record_err(std::move(parse_err));
    return;
  }
  if (names.size() != 1u || names[0] != expected) {
    record_err("tid=" + std::to_string(tid) +
               " unexpected match count=" + std::to_string(names.size()));
  }
}

void VerifyConcurrentBatchedEightBytePatterns(DWORD timeout_ms) {
  auto fs = ControllableFs::Create(L"DirBatchPatVol");
  fs->SeedDirectory(L"\\batch_dir");
  fs->SeedFile(L"\\batch_dir\\abcd", {'1'});
  fs->SeedFile(L"\\batch_dir\\abcd_extra", {'2'});
  fs->SeedFile(L"\\batch_dir\\kept.txt", {'3'});
  fs->SeedFile(L"\\batch_dir\\kept.txt.bak", {'4'});
  fs->SeedFile(L"\\batch_dir\\other.bin", {'5'});

  ScopedMount mount;
  MountConfig cfg;
  cfg.extra_options = DOKAN_OPTION_ALLOW_IPC_BATCHING;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  std::wstring nt_dir = L"\\??\\" + mount.mount_point();
  while (!nt_dir.empty() && nt_dir.back() == L'\\') {
    nt_dir.pop_back();
  }
  nt_dir += L"\\batch_dir";

  constexpr int kRounds = 8;
  for (int round = 0; round < kRounds; ++round) {
    auto rs =
        std::make_shared<BatchedPatternRoundState>(kConcurrentQueryThreads);
    rs->timeout_ms = timeout_ms;
    std::vector<ScopedWorker> workers;
    workers.reserve(kConcurrentQueryThreads);
    for (int t = 0; t < kConcurrentQueryThreads; ++t) {
      auto h = OpenNtObject(nt_dir, FILE_LIST_DIRECTORY | SYNCHRONIZE,
                            kShareAll, FILE_DIRECTORY_FILE);
      ASSERT_TRUE(h.ok()) << FormatNtStatus(h.status);
      rs->handles[static_cast<size_t>(t)] = std::move(*h.value);
      workers.emplace_back(timeout_ms);
    }
    for (int t = 0; t < kConcurrentQueryThreads; ++t) {
      ASSERT_TRUE(workers[static_cast<size_t>(t)].Start(
          [rs, t] { RunBatchedPatternWorker(rs, t); }));
    }
    for (int t = 0; t < kConcurrentQueryThreads; ++t) {
      ASSERT_TRUE(workers[static_cast<size_t>(t)].Join(timeout_ms));
    }
    ASSERT_TRUE(rs->errors.empty()) << rs->errors.front();
  }

  auto h_all = OpenNtObject(nt_dir, FILE_LIST_DIRECTORY | SYNCHRONIZE,
                            kShareAll, FILE_DIRECTORY_FILE);
  ASSERT_TRUE(h_all.ok()) << FormatNtStatus(h_all.status);
  std::set<std::wstring> all_names;
  ASSERT_TRUE(EnumerateAllOverlapped(h_all.value->get(), timeout_ms, &all_names,
                                     &error))
      << error;
  const std::set<std::wstring> kExpectedAll = {
      L".",        L"..",           L"abcd",     L"abcd_extra",
      L"kept.txt", L"kept.txt.bak", L"other.bin"};
  EXPECT_EQ(all_names, kExpectedAll);
  h_all.value->reset();

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies EVENT_CONTEXT-relative counted DIRECTORY_CONTEXT search patterns on
// the raw wire (0 iff absent, sizeof(EVENT_CONTEXT) with no trailing NUL
// headroom for exact 8-byte-multiple 4- and 8-WCHAR patterns, and no leaked
// internal DOKAN_DIR_MATCH_ALL bit in FileFlags) and verifies concurrent
// batched 4- and 8-WCHAR queries through dokan3.dll return exact matches.
TEST(DirectoryQuerySuite, SearchPatternOffsetsAndEightByteMultiplePatterns) {
  ASSERT_NE(Ntdll().NtQueryDirectoryFile, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  ASSERT_NO_FATAL_FAILURE(VerifyRawSearchPatternWireOffsets(timeout_ms));
  ASSERT_NO_FATAL_FAILURE(VerifyConcurrentBatchedEightBytePatterns(timeout_ms));
}

struct SharedDirCaptures {
  std::mutex mu;
  std::vector<CapturedDirPattern> patterns;
  std::vector<ULONG> file_indices;

  size_t Count() {
    std::lock_guard<std::mutex> lock(mu);
    return patterns.size();
  }

  CapturedDirPattern At(size_t idx) {
    std::lock_guard<std::mutex> lock(mu);
    return patterns[idx];
  }
};

// Verifies DokanQueryDirectory rejects unsupported directory information
// classes (FileReparsePointInformation -> STATUS_INVALID_PARAMETER) and
// zero/sub-header output lengths (STATUS_INFO_LENGTH_MISMATCH; also enforced by
// the I/O Manager for user-mode callers, while DokanQueryDirectory guards
// direct kernel/filter IRPs) without crossing IPC, latching Ccb->SearchPattern,
// or rewinding an existing cursor on SL_RESTART_SCAN. Does not assert !pended
// because Driver Verifier Force Pending I/O (0x200) can pend synchronous
// completions without enqueueing a Dokan event.
TEST(DirectoryQuerySuite,
     DispatchRejectsUnsupportedClassAndShortBufferBeforeIpc) {
  ASSERT_NE(Ntdll().NtQueryDirectoryFile, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD self_pid = ::GetCurrentProcessId();
  constexpr ULONG64 kDispatchDirContext = 1007u;
  auto captures = std::make_shared<SharedDirCaptures>();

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
  ASSERT_TRUE(ArmRawSession(opened_disk.value->get(), timeout_ms).ok());

  auto st = std::make_shared<RawDirPumpState>();
  st->disk = std::move(*opened_disk.value);
  st->timeout_ms = timeout_ms;

  ScopedWorker pump(timeout_ms);
  RawSessionStopGuard stop_guard(
      &session, std::shared_ptr<std::atomic<bool>>(st, &st->stop), timeout_ms);
  ASSERT_TRUE(pump.Start([st, captures, self_pid] {
    PumpRawDirReplies(
        st, L"\\dispatch_guard_dir", kDispatchDirContext,
        [captures, self_pid](int, const EVENT_CONTEXT *ev) {
          if (ev->ProcessId != self_pid) {
            return BuildDirReply(ev->SerialNumber, STATUS_NO_MORE_FILES, 0u, 0u,
                                 nullptr, 0u, 0u);
          }
          size_t seq = 0u;
          {
            std::lock_guard<std::mutex> lock(captures->mu);
            seq = captures->patterns.size();
            captures->patterns.push_back(CaptureDirPatternFromEvent(ev));
            captures->file_indices.push_back(ev->Operation.Directory.FileIndex);
          }
          if (seq == 0u) {
            const auto entry = BuildSingleBothDirEntry(L"kept.txt", 1u);
            return BuildDirReply(ev->SerialNumber, STATUS_SUCCESS, 0u, 15u,
                                 entry.data(), static_cast<ULONG>(entry.size()),
                                 static_cast<ULONG>(entry.size()));
          }
          return BuildDirReply(ev->SerialNumber, STATUS_NO_MORE_FILES, 0u, 0u,
                               nullptr, 0u, 0u);
        });
  }));

  const std::wstring target = L"\\??\\" + std::wstring(1, slot.drive_letter()) +
                              L":\\dispatch_guard_dir";
  auto h = OpenNtObject(target, FILE_LIST_DIRECTORY | SYNCHRONIZE, kShareAll,
                        FILE_DIRECTORY_FILE);
  ASSERT_TRUE(h.ok()) << FormatNtStatus(h.status);

  std::vector<uint64_t> buf(kChainBufBytes / sizeof(uint64_t), 0u);
  auto *buf_bytes = reinterpret_cast<uint8_t *>(buf.data());
  auto query = [&](nt::FileInfoClass cls, ULONG len, const std::wstring *pat,
                   BOOLEAN restart) {
    std::memset(buf_bytes, kSentinelByte, kChainBufBytes);
    OverlappedDirQueryOptions opts;
    opts.info_class = cls;
    opts.pattern = pat;
    opts.restart_scan = restart;
    opts.buffer_fill = kSentinelByte;
    opts.initial_iosb_info = kIosbInfoSentinel;
    opts.timeout_ms = timeout_ms;
    return RunOverlappedQueryDirectory(h.value->get(), buf.data(), len, opts);
  };

  constexpr auto kBoth = nt::FileInfoClass::FileBothDirectoryInformation;
  constexpr auto kReparse = nt::FileInfoClass::FileReparsePointInformation;
  constexpr ULONG kSubHeaderLen =
      static_cast<ULONG>(offsetof(nt::FileBothDirInfo, file_name) - 1u);

  const std::wstring bad_reparse = L"unlatched_reparse_*";
  OverlappedDirQueryResult res =
      query(kReparse, static_cast<ULONG>(kChainBufBytes), &bad_reparse, TRUE);
  EXPECT_EQ(res.status, STATUS_INVALID_PARAMETER) << FormatNtStatus(res.status);
  if (res.pended) {
    EXPECT_EQ(res.information, 0u);
  }
  EXPECT_TRUE(AllBytesEqual(buf_bytes, kChainBufBytes, kSentinelByte));
  EXPECT_EQ(captures->Count(), 0u);

  const std::wstring bad_zero = L"unlatched_zero_*";
  res = query(kBoth, 0u, &bad_zero, TRUE);
  EXPECT_EQ(res.status, STATUS_INFO_LENGTH_MISMATCH)
      << FormatNtStatus(res.status);
  EXPECT_EQ(captures->Count(), 0u);

  const std::wstring bad_short = L"unlatched_short_*";
  res = query(kBoth, kSubHeaderLen, &bad_short, TRUE);
  EXPECT_EQ(res.status, STATUS_INFO_LENGTH_MISMATCH)
      << FormatNtStatus(res.status);
  EXPECT_TRUE(AllBytesEqual(buf_bytes, kSubHeaderLen, kSentinelByte));
  EXPECT_EQ(captures->Count(), 0u);

  // First valid query latches "kept.txt" (not any rejected pattern) and
  // advances the cursor to 15.
  const std::wstring kept = L"kept.txt";
  res = query(kBoth, static_cast<ULONG>(kChainBufBytes), &kept, TRUE);
  ASSERT_EQ(res.status, STATUS_SUCCESS) << FormatNtStatus(res.status);
  ASSERT_EQ(captures->Count(), 1u);
  EXPECT_EQ(captures->At(0u).pattern, kept);

  // Mid-scan unsupported class with SL_RESTART_SCAN is rejected before IPC and
  // leaves cursor 15 intact.
  res = query(kReparse, static_cast<ULONG>(kChainBufBytes), nullptr, TRUE);
  EXPECT_EQ(res.status, STATUS_INVALID_PARAMETER) << FormatNtStatus(res.status);
  if (res.pended) {
    EXPECT_EQ(res.information, 0u);
  }
  EXPECT_EQ(captures->Count(), 1u);

  res = query(kBoth, static_cast<ULONG>(kChainBufBytes), nullptr, FALSE);
  EXPECT_EQ(res.status, STATUS_NO_MORE_FILES) << FormatNtStatus(res.status);
  ASSERT_EQ(captures->Count(), 2u);
  EXPECT_EQ(captures->At(1u).pattern, kept);
  {
    std::lock_guard<std::mutex> lock(captures->mu);
    const std::vector<ULONG> expected_idx = {0u, 15u};
    EXPECT_EQ(captures->file_indices, expected_idx);
  }

  h.value->reset();
  stop_guard.ReleaseNow();
  ASSERT_TRUE(pump.Join(timeout_ms));
  EXPECT_FALSE(st->pump_error.load(std::memory_order_acquire));
  if (stop_guard.released) {
    slot_guard.Disarm();
  }
  EXPECT_FALSE(slot_guard.is_armed());
}

NTSTATUS ProbeHostDirPatternStatus(const std::wstring &pattern) {
  wchar_t win_dir[MAX_PATH] = {};
  const UINT len = ::GetWindowsDirectoryW(win_dir, MAX_PATH);
  if (len == 0u || len >= MAX_PATH) {
    return STATUS_UNSUCCESSFUL;
  }
  UniqueHandle dir(::CreateFileW(win_dir, FILE_LIST_DIRECTORY | SYNCHRONIZE,
                                 kShareAll, nullptr, OPEN_EXISTING,
                                 FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  if (!dir.valid()) {
    return STATUS_UNSUCCESSFUL;
  }
  std::wstring copy = pattern;
  nt::UnicodeString us = nt::MakeUnicodeString(copy.data(), copy.size());
  std::vector<uint64_t> buf(kCursorBufBytes / sizeof(uint64_t), 0u);
  nt::IoStatusBlock iosb{};
  return Ntdll().NtQueryDirectoryFile(
      dir.get(), nullptr, nullptr, nullptr, &iosb, buf.data(),
      static_cast<ULONG>(kCursorBufBytes),
      nt::FileInfoClass::FileBothDirectoryInformation, FALSE, &us, TRUE);
}

void VerifyLongSearchPatternCase(const std::wstring &target, size_t chars,
                                 SharedDirCaptures *captures,
                                 DWORD timeout_ms) {
  SCOPED_TRACE(chars);
  auto h = OpenNtObject(target, FILE_LIST_DIRECTORY | SYNCHRONIZE, kShareAll,
                        FILE_DIRECTORY_FILE);
  ASSERT_TRUE(h.ok()) << FormatNtStatus(h.status);

  std::vector<uint64_t> buf(kCursorBufBytes / sizeof(uint64_t), 0u);
  auto issue = [&](const std::wstring *pat) {
    OverlappedDirQueryOptions opts;
    opts.pattern = pat;
    opts.restart_scan = TRUE;
    opts.timeout_ms = timeout_ms;
    return RunOverlappedQueryDirectory(
        h.value->get(), buf.data(), static_cast<ULONG>(kCursorBufBytes), opts);
  };

  const std::wstring pat(chars, L'p');
  const size_t before = captures->Count();
  const OverlappedDirQueryResult res = issue(&pat);
  const uint32_t build = fstest::core::GetOsInfo().build;

  if (res.status == STATUS_NO_SUCH_FILE) {
    std::printf("[  INFO    ] SearchPattern len=%zu build=%u delivered=yes\n",
                chars, build);
    ASSERT_EQ(captures->Count(), before + 1u);
    const CapturedDirPattern first = captures->At(before);
    EXPECT_TRUE(first.slice_in_bounds);
    EXPECT_EQ(first.pat_off, static_cast<ULONG>(sizeof(EVENT_CONTEXT)));
    EXPECT_EQ(first.pattern, pat);

    const OverlappedDirQueryResult replay = issue(nullptr);
    ASSERT_EQ(replay.status, STATUS_NO_SUCH_FILE)
        << FormatNtStatus(replay.status);
    ASSERT_EQ(captures->Count(), before + 2u);
    EXPECT_EQ(captures->At(before + 1u).pattern, pat);
    return;
  }

  // Some Windows builds (such as Win11+) reject >= 256-WCHAR user-mode
  // FileName patterns in NtQueryDirectoryFile above the FSD. Confirm the host
  // OS directory returns the same STATUS_INVALID_PARAMETER and that the handle
  // remains unlatched.
  const NTSTATUS host_st = ProbeHostDirPatternStatus(pat);
  std::printf(
      "[  INFO    ] SearchPattern len=%zu build=%u delivered=no status=%s "
      "host=%s\n",
      chars, build, FormatNtStatus(res.status).c_str(),
      FormatNtStatus(host_st).c_str());
  EXPECT_EQ(res.status, STATUS_INVALID_PARAMETER) << FormatNtStatus(res.status);
  EXPECT_EQ(host_st, STATUS_INVALID_PARAMETER) << FormatNtStatus(host_st);
  EXPECT_EQ(captures->Count(), before);

  const std::wstring kept = L"kept.txt";
  EXPECT_EQ(issue(&kept).status, STATUS_NO_SUCH_FILE);
  ASSERT_EQ(captures->Count(), before + 1u);
  EXPECT_EQ(captures->At(before).pattern, kept);
}

// Exercises PagedPool allocation, explicit PsChargePoolQuota /
// PsReturnPoolQuota accounting, shared-lock replay, and DokanFreeCCB release
// for Ccb->SearchPattern across small, 255-WCHAR, concurrently held, and
// > 255-WCHAR patterns (including exact PAGE_SIZE, > PAGE_SIZE, and exact
// kMaxPatternBytes on OS builds that forward them past NtQueryDirectoryFile).
TEST(DirectoryQuerySuite, SearchPatternPagedPoolAllocReplayAndFree) {
  ASSERT_NE(Ntdll().NtQueryDirectoryFile, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD self_pid = ::GetCurrentProcessId();
  constexpr ULONG64 kPoolDirContext = 1008u;
  auto captures = std::make_shared<SharedDirCaptures>();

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
  ASSERT_TRUE(ArmRawSession(opened_disk.value->get(), timeout_ms).ok());

  auto st = std::make_shared<RawDirPumpState>();
  st->disk = std::move(*opened_disk.value);
  st->timeout_ms = timeout_ms;

  ScopedWorker pump(timeout_ms);
  RawSessionStopGuard stop_guard(
      &session, std::shared_ptr<std::atomic<bool>>(st, &st->stop), timeout_ms);
  ASSERT_TRUE(pump.Start([st, captures, self_pid] {
    PumpRawDirReplies(
        st, L"\\pat_pool_dir", kPoolDirContext,
        [captures, self_pid](int, const EVENT_CONTEXT *ev) {
          if (ev->ProcessId == self_pid) {
            std::lock_guard<std::mutex> lock(captures->mu);
            captures->patterns.push_back(CaptureDirPatternFromEvent(ev));
          }
          return BuildDirReply(ev->SerialNumber, STATUS_NO_SUCH_FILE, 0u, 0u,
                               nullptr, 0u, 0u);
        });
  }));

  const std::wstring target =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":\\pat_pool_dir";
  std::vector<uint64_t> buf(kCursorBufBytes / sizeof(uint64_t), 0u);
  auto issue = [&](HANDLE h, const std::wstring *pat) {
    OverlappedDirQueryOptions opts;
    opts.pattern = pat;
    opts.restart_scan = TRUE;
    opts.timeout_ms = timeout_ms;
    return RunOverlappedQueryDirectory(
        h, buf.data(), static_cast<ULONG>(kCursorBufBytes), opts);
  };

  for (size_t chars : {size_t{1u}, size_t{4u}, kMaxUserModePatternChars}) {
    SCOPED_TRACE(chars);
    auto h = OpenNtObject(target, FILE_LIST_DIRECTORY | SYNCHRONIZE, kShareAll,
                          FILE_DIRECTORY_FILE);
    ASSERT_TRUE(h.ok()) << FormatNtStatus(h.status);
    const std::wstring pat(chars, L'm');
    const size_t before = captures->Count();
    ASSERT_EQ(issue(h.value->get(), &pat).status, STATUS_NO_SUCH_FILE);
    ASSERT_EQ(issue(h.value->get(), nullptr).status, STATUS_NO_SUCH_FILE);
    ASSERT_EQ(captures->Count(), before + 2u);
    EXPECT_EQ(captures->At(before).pattern, pat);
    EXPECT_EQ(captures->At(before + 1u).pattern, pat);
  }

  // Hold 16 distinct 255-WCHAR latched patterns open simultaneously, replay
  // each via a NULL pattern, then release all handles together.
  constexpr size_t kHandleCount = 16u;
  std::vector<UniqueHandle> handles;
  handles.reserve(kHandleCount);
  for (size_t i = 0u; i < kHandleCount; ++i) {
    auto h = OpenNtObject(target, FILE_LIST_DIRECTORY | SYNCHRONIZE, kShareAll,
                          FILE_DIRECTORY_FILE);
    ASSERT_TRUE(h.ok()) << FormatNtStatus(h.status);
    const std::wstring pat(kMaxUserModePatternChars,
                           static_cast<wchar_t>(L'a' + i));
    ASSERT_EQ(issue(h.value->get(), &pat).status, STATUS_NO_SUCH_FILE);
    handles.push_back(std::move(*h.value));
  }
  for (size_t i = 0u; i < kHandleCount; ++i) {
    const size_t before = captures->Count();
    ASSERT_EQ(issue(handles[i].get(), nullptr).status, STATUS_NO_SUCH_FILE);
    ASSERT_EQ(captures->Count(), before + 1u);
    EXPECT_EQ(
        captures->At(before).pattern,
        std::wstring(kMaxUserModePatternChars, static_cast<wchar_t>(L'a' + i)));
  }
  handles.clear();

  // > 255-WCHAR patterns: sub-page (300), exact PAGE_SIZE (2047 -> 4096 B),
  // multi-page (2500 -> 5002 B > 4 KiB), and exact EVENT_CONTEXT_MAX_SIZE
  // ceiling (kMaxPatternBytes / 2).
  constexpr size_t kMaxPatternChars = kMaxPatternBytes / sizeof(wchar_t);
  for (size_t chars :
       {size_t{300u}, size_t{2047u}, size_t{2500u}, kMaxPatternChars}) {
    ASSERT_NO_FATAL_FAILURE(
        VerifyLongSearchPatternCase(target, chars, captures.get(), timeout_ms));
  }

  stop_guard.ReleaseNow();
  ASSERT_TRUE(pump.Join(timeout_ms));
  EXPECT_FALSE(st->pump_error.load(std::memory_order_acquire));
  if (stop_guard.released) {
    slot_guard.Disarm();
  }
  EXPECT_FALSE(slot_guard.is_armed());
}

struct VirtualBufferGuard {
  void *ptr = nullptr;
  std::atomic<bool> abandoned{false};

  ~VirtualBufferGuard() {
    if (ptr != nullptr && !abandoned.load(std::memory_order_acquire)) {
      ::VirtualFree(ptr, 0, MEM_RELEASE);
    }
  }
};

struct DirectAsyncDirQuery {
  UniqueHandle event;
  nt::IoStatusBlock iosb{};
  std::wstring pattern;
  nt::UnicodeString pattern_us{};
};

NTSTATUS RunDirectOverlappedQueryDirectory(HANDLE dir_handle, void *user_buf,
                                           ULONG user_buf_len,
                                           std::wstring_view pattern,
                                           DWORD timeout_ms,
                                           bool *abandoned_out) {
  auto state = std::make_unique<DirectAsyncDirQuery>();
  state->event.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  if (!state->event.valid()) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  state->iosb.status = STATUS_PENDING;
  state->pattern.assign(pattern);
  state->pattern_us =
      nt::MakeUnicodeString(state->pattern.data(), state->pattern.size());

  NTSTATUS st = Ntdll().NtQueryDirectoryFile(
      dir_handle, state->event.get(), nullptr, &state->iosb, &state->iosb,
      user_buf, user_buf_len, nt::FileInfoClass::FileBothDirectoryInformation,
      /*return_single_entry=*/FALSE, &state->pattern_us, /*restart_scan=*/TRUE);
  if (st != STATUS_PENDING) {
    return st;
  }
  if (::WaitForSingleObject(state->event.get(), timeout_ms) == WAIT_OBJECT_0) {
    return state->iosb.status;
  }
  ::CancelIoEx(dir_handle, reinterpret_cast<LPOVERLAPPED>(&state->iosb));
  if (::WaitForSingleObject(state->event.get(), kCancelDrainTimeoutMs) !=
      WAIT_OBJECT_0) {
    *abandoned_out = true;
    RecordAbandonedDirQuery();
    static_cast<void>(state.release());
  }
  return STATUS_IO_TIMEOUT;
}

struct SecurityRaceResult {
  std::atomic<bool> open_ok{false};
  std::atomic<DWORD> open_err{ERROR_SUCCESS};
  std::atomic<bool> protect_ok{true};
  std::atomic<NTSTATUS> static_status{STATUS_UNSUCCESSFUL};
  std::atomic<NTSTATUS> baseline_status{STATUS_UNSUCCESSFUL};
  std::atomic<int> baseline_calls_delta{0};
  std::atomic<int> iterations{0};
  std::atomic<int> av_count{0};
  std::atomic<int> baseline_count{0};
  std::atomic<int> unexpected_iter{-1};
  std::atomic<NTSTATUS> unexpected_status{STATUS_SUCCESS};
};

bool RunWithProtectionFlipper(const std::shared_ptr<VirtualBufferGuard> &region,
                              size_t page_size, DWORD timeout_ms,
                              const std::function<void()> &body) {
  auto stop_flip = std::make_shared<std::atomic<bool>>(false);
  ScopedWorker flipper(timeout_ms);
  StopFlagGuard stop_guard(stop_flip);
  if (!flipper.Start([region, stop_flip, page_size] {
        bool make_ro = true;
        while (!stop_flip->load(std::memory_order_acquire)) {
          DWORD prev = 0;
          static_cast<void>(::VirtualProtect(
              region->ptr, page_size, make_ro ? PAGE_READONLY : PAGE_READWRITE,
              &prev));
          make_ro = !make_ro;
        }
      })) {
    ADD_FAILURE() << "Failed to start VirtualProtect flipper worker";
    return false;
  }
  body();
  stop_flip->store(true, std::memory_order_release);
  if (!flipper.Join(timeout_ms)) {
    region->abandoned.store(true, std::memory_order_release);
    ADD_FAILURE() << "VirtualProtect flipper worker did not join in time";
    return false;
  }
  return true;
}

void RunQuerySecurityProbe(const std::wstring &file_path,
                           const std::atomic<int> &sec_calls, void *buf,
                           ULONG buf_bytes, SecurityRaceResult *res) {
  UniqueHandle file(::CreateFileW(file_path.c_str(), READ_CONTROL | SYNCHRONIZE,
                                  kShareAll, nullptr, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL, nullptr));
  if (!file.valid()) {
    res->open_err.store(::GetLastError(), std::memory_order_release);
    return;
  }
  res->open_ok.store(true, std::memory_order_release);

  DWORD old_prot = 0;
  if (!::VirtualProtect(buf, buf_bytes, PAGE_READONLY, &old_prot)) {
    res->protect_ok.store(false, std::memory_order_release);
    return;
  }
  ULONG needed = 0;
  res->static_status.store(
      Ntdll().NtQuerySecurityObject(file.get(), OWNER_SECURITY_INFORMATION, buf,
                                    buf_bytes, &needed),
      std::memory_order_release);

  if (!::VirtualProtect(buf, buf_bytes, PAGE_READWRITE, &old_prot)) {
    res->protect_ok.store(false, std::memory_order_release);
    return;
  }
  const int before = sec_calls.load(std::memory_order_acquire);
  needed = 0;
  res->baseline_status.store(
      Ntdll().NtQuerySecurityObject(file.get(), OWNER_SECURITY_INFORMATION, buf,
                                    buf_bytes, &needed),
      std::memory_order_release);
  res->baseline_calls_delta.store(
      sec_calls.load(std::memory_order_acquire) - before,
      std::memory_order_release);
}

void RunQuerySecurityRaceLoop(const std::wstring &file_path, void *buf,
                              ULONG buf_bytes, NTSTATUS baseline_st,
                              ULONGLONG budget_ms,
                              const std::atomic<bool> &stop,
                              SecurityRaceResult *res) {
  UniqueHandle file(::CreateFileW(file_path.c_str(), READ_CONTROL | SYNCHRONIZE,
                                  kShareAll, nullptr, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL, nullptr));
  if (!file.valid()) {
    res->open_err.store(::GetLastError(), std::memory_order_release);
    return;
  }
  res->open_ok.store(true, std::memory_order_release);

  constexpr int kSecIterations = 256;
  const ULONGLONG deadline = ::GetTickCount64() + budget_ms;
  int av = 0;
  int base = 0;
  int i = 0;
  for (; i < kSecIterations && !stop.load(std::memory_order_acquire); ++i) {
    if (i > 0 && ::GetTickCount64() >= deadline) {
      break;
    }
    ULONG needed = 0;
    const NTSTATUS st = Ntdll().NtQuerySecurityObject(
        file.get(), OWNER_SECURITY_INFORMATION, buf, buf_bytes, &needed);
    if (st == STATUS_ACCESS_VIOLATION) {
      ++av;
    } else if (st == baseline_st) {
      ++base;
    } else {
      res->unexpected_iter.store(i, std::memory_order_release);
      res->unexpected_status.store(st, std::memory_order_release);
      ++i;
      break;
    }
  }
  res->iterations.store(i, std::memory_order_release);
  res->av_count.store(av, std::memory_order_release);
  res->baseline_count.store(base, std::memory_order_release);
}

// Exercises DokanAllocateMdl's MmProbeAndLockPages exception path via
// NtQuerySecurityObject, which arrives with Irp->MdlAddress == NULL and calls
// DokanPrepareQuerySecurityMdl -> DokanAllocateMdl (sys/security.c).
// NtQuerySecurityObject is synchronous and not canceled by CancelSynchronousIo,
// so run it on a ScopedWorker holding region via std::shared_ptr.
void VerifyQuerySecurityReadOnlyProtection(
    const std::wstring &file_path,
    const std::shared_ptr<std::atomic<int>> &sec_calls,
    const std::shared_ptr<VirtualBufferGuard> &region, ULONG buf_bytes,
    size_t page_size, DWORD timeout_ms) {
  const DWORD join_ms = std::max<DWORD>(timeout_ms, 15000u);
  auto res = std::make_shared<SecurityRaceResult>();

  // Phase 1: static PAGE_READONLY probe and writable baseline (confirming the
  // request reaches user-mode GetFileSecurity through DokanAllocateMdl).
  {
    ScopedWorker probe_worker(join_ms);
    ASSERT_TRUE(
        probe_worker.Start([file_path, sec_calls, region, buf_bytes, res] {
          RunQuerySecurityProbe(file_path, *sec_calls, region->ptr, buf_bytes,
                                res.get());
        }));
    if (!probe_worker.Join(join_ms)) {
      region->abandoned.store(true, std::memory_order_release);
      FAIL() << "NtQuerySecurityObject probe worker did not join in time";
    }
  }

  ASSERT_TRUE(res->open_ok.load(std::memory_order_acquire))
      << FormatWin32Error(res->open_err.load(std::memory_order_acquire));
  ASSERT_TRUE(res->protect_ok.load(std::memory_order_acquire));
  const NTSTATUS static_st = res->static_status.load(std::memory_order_acquire);
  EXPECT_EQ(static_st, STATUS_ACCESS_VIOLATION) << FormatNtStatus(static_st);
  const NTSTATUS baseline_st =
      res->baseline_status.load(std::memory_order_acquire);
  ASSERT_NE(baseline_st, STATUS_ACCESS_VIOLATION);
  ASSERT_NE(baseline_st, STATUS_INSUFFICIENT_RESOURCES);
  EXPECT_EQ(baseline_st, STATUS_NOT_SUPPORTED) << FormatNtStatus(baseline_st);
  EXPECT_GE(res->baseline_calls_delta.load(std::memory_order_acquire), 1);

  // Phase 2: toggle page 0 of the 64 KiB buffer concurrently with
  // NtQuerySecurityObject to exercise the ProbeForWrite-to-MmProbeAndLockPages
  // window inside DokanAllocateMdl on a best-effort basis.
  const ULONGLONG budget_ms =
      std::min<ULONGLONG>(std::max<DWORD>(timeout_ms / 2u, 1000u), 5000u);
  const int calls_before_race = sec_calls->load(std::memory_order_acquire);
  bool race_joined = false;
  const bool flipper_ok =
      RunWithProtectionFlipper(
          region, page_size, join_ms, [&] {
            auto stop_race = std::make_shared<std::atomic<bool>>(false);
            ScopedWorker race_worker(join_ms);
            StopFlagGuard stop_guard(stop_race);
            res->open_ok.store(false, std::memory_order_release);
            if (!race_worker.Start([file_path, region, buf_bytes, baseline_st,
                                    budget_ms, stop_race, res] {
                  RunQuerySecurityRaceLoop(file_path, region->ptr, buf_bytes,
                                           baseline_st, budget_ms, *stop_race,
                                           res.get());
                })) {
              ADD_FAILURE()
                  << "Failed to start NtQuerySecurityObject race worker";
              return;
            }
            race_joined = race_worker.Join(join_ms);
            if (!race_joined) {
              stop_race->store(true, std::memory_order_release);
              region->abandoned.store(true, std::memory_order_release);
              ADD_FAILURE()
                  << "NtQuerySecurityObject race worker did not join in time";
            }
          });

  ASSERT_TRUE(flipper_ok);
  ASSERT_TRUE(race_joined);
  ASSERT_TRUE(res->open_ok.load(std::memory_order_acquire))
      << FormatWin32Error(res->open_err.load(std::memory_order_acquire));
  const int bad_iter = res->unexpected_iter.load(std::memory_order_acquire);
  if (bad_iter >= 0) {
    ADD_FAILURE() << "NtQuerySecurityObject iter=" << bad_iter
                  << " unexpected status="
                  << FormatNtStatus(res->unexpected_status.load(
                         std::memory_order_acquire));
  }
  std::printf(
      "[  INFO    ] VirtualProtect NtQuerySecurityObject race: iters=%d "
      "access_violation=%d baseline=%d (%s) sec_calls=%d\n",
      res->iterations.load(std::memory_order_acquire),
      res->av_count.load(std::memory_order_acquire),
      res->baseline_count.load(std::memory_order_acquire),
      FormatNtStatus(baseline_st).c_str(),
      sec_calls->load(std::memory_order_acquire) - calls_before_race);
}

// Verifies read-only output buffers return STATUS_ACCESS_VIOLATION rather than
// being masked as STATUS_INSUFFICIENT_RESOURCES. Because Dokan volume devices
// set DO_DIRECT_IO (sys/fscontrol.c), user-mode NtQueryDirectoryFile arrives
// with an I/O-Manager-owned MDL (DokanQueryDirectory's DokanAllocateMdl branch
// is reached only for MDL-less kernel/filter IRPs). This test checks
// NtQueryDirectoryFile and also drives NtQuerySecurityObject, which arrives
// with Irp->MdlAddress == NULL and calls DokanAllocateMdl (sys/security.c),
// toggling page 0 of a 64 KiB buffer concurrently with VirtualProtect to
// exercise the ProbeForWrite-to-MmProbeAndLockPages window on a best-effort
// basis without requiring a guaranteed race hit.
TEST(DirectoryQuerySuite, ConcurrentReadOnlyProtectionNeverMaskedAsOom) {
  ASSERT_NE(Ntdll().NtQueryDirectoryFile, nullptr);
  ASSERT_NE(Ntdll().NtQuerySecurityObject, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD self_pid = ::GetCurrentProcessId();

  auto fs = ControllableFs::Create(L"DirMdlProtVol");
  fs->SeedDirectory(L"\\mdl_dir");
  fs->SeedFile(L"\\mdl_file.bin", {'s'});
  const std::wstring file_key = ControllableFs::NormalizeKey(L"\\mdl_file.bin");
  auto sec_calls = std::make_shared<std::atomic<int>>(0);
  // Return STATUS_NOT_SUPPORTED (not STATUS_NOT_IMPLEMENTED) so
  // dokan/security.c skips DefaultGetFileSecurity token/SDDL synthesis and
  // returns quickly with BufferLength == 0.
  fs->SetHook(FsOp::kGetFileSecurity,
              [sec_calls, file_key, self_pid](const OpContext &ctx,
                                              NTSTATUS *status_out) -> bool {
                if (ctx.file_info != nullptr &&
                    ctx.file_info->ProcessId == self_pid &&
                    ctx.normalized_path == file_key) {
                  sec_calls->fetch_add(1, std::memory_order_release);
                  *status_out = STATUS_NOT_SUPPORTED;
                  return true;
                }
                return false;
              });
  ScopedClearHooks clear_hooks(fs);

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  std::wstring nt_dir = L"\\??\\" + mount.mount_point();
  while (!nt_dir.empty() && nt_dir.back() == L'\\') {
    nt_dir.pop_back();
  }
  nt_dir += L"\\mdl_dir";
  auto h = OpenNtObject(nt_dir, FILE_LIST_DIRECTORY | SYNCHRONIZE, kShareAll,
                        FILE_DIRECTORY_FILE);
  ASSERT_TRUE(h.ok()) << FormatNtStatus(h.status);

  SYSTEM_INFO sys_info{};
  ::GetSystemInfo(&sys_info);
  const size_t page_size = sys_info.dwPageSize > 0u
                               ? static_cast<size_t>(sys_info.dwPageSize)
                               : 4096u;
  constexpr ULONG kBufBytes = 64u * 1024u;
  auto region = std::make_shared<VirtualBufferGuard>();
  region->ptr = ::VirtualAlloc(nullptr, kBufBytes, MEM_COMMIT | MEM_RESERVE,
                               PAGE_READONLY);
  ASSERT_NE(region->ptr, nullptr) << FormatWin32Error(::GetLastError());

  bool abandoned = false;
  const NTSTATUS static_st =
      RunDirectOverlappedQueryDirectory(h.value->get(), region->ptr, kBufBytes,
                                        L"missing_*", timeout_ms, &abandoned);
  if (abandoned) {
    region->abandoned.store(true, std::memory_order_release);
  }
  ASSERT_FALSE(abandoned);
  EXPECT_EQ(static_st, STATUS_ACCESS_VIOLATION) << FormatNtStatus(static_st);

  DWORD old_prot = 0;
  ASSERT_TRUE(
      ::VirtualProtect(region->ptr, kBufBytes, PAGE_READWRITE, &old_prot))
      << FormatWin32Error(::GetLastError());

  constexpr int kIterations = 128;
  int av_count = 0;
  int empty_count = 0;
  const bool dir_flipper_ok =
      RunWithProtectionFlipper(region, page_size, timeout_ms, [&] {
        for (int i = 0; i < kIterations; ++i) {
          const NTSTATUS st = RunDirectOverlappedQueryDirectory(
              h.value->get(), region->ptr, kBufBytes, L"missing_*", timeout_ms,
              &abandoned);
          if (abandoned) {
            region->abandoned.store(true, std::memory_order_release);
            break;
          }
          if (st == STATUS_ACCESS_VIOLATION) {
            ++av_count;
          } else if (st == STATUS_NO_SUCH_FILE || st == STATUS_NO_MORE_FILES) {
            ++empty_count;
          } else {
            ADD_FAILURE() << "iter=" << i
                          << " unexpected status=" << FormatNtStatus(st);
            break;
          }
        }
      });
  std::printf(
      "[  INFO    ] VirtualProtect NtQueryDirectoryFile race: "
      "access_violation=%d empty=%d\n",
      av_count, empty_count);
  ASSERT_TRUE(dir_flipper_ok);
  ASSERT_FALSE(abandoned);

  ASSERT_NO_FATAL_FAILURE(VerifyQuerySecurityReadOnlyProtection(
      mount.Path(L"mdl_file.bin"), sec_calls, region, kBufBytes, page_size,
      timeout_ms));

  h.value->reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// ---------------------------------------------------------------------------
// PFillFindData StructSize, Flags, ReservedPtr, and tail validation contract
// ---------------------------------------------------------------------------

enum class DirFillCase : int {
  kIdle = 0,
  kNullFindDataIgnoreError,
  kNullFileInfoAndZeroCtx,
  kStructSizeZero,
  kStructSizeShort,
  kStructSizeMisaligned4,
  kStructSizeMisaligned1,
  kNonZeroTailFirstByte,
  kNonZeroTailLastByte,
  kNonZeroFlags,
  kNonNullReservedPtr,
  kNullFileName,
  kEmptyFileName,
  kNameTooLongAndLatch,
  kZeroedExtendedTail,
};

constexpr size_t kFindDataExtTailBytes = 16u;

struct DirFillState {
  DOKAN_OPERATIONS orig{};
  DWORD self_pid = ::GetCurrentProcessId();
  std::atomic<DirFillCase> mode{DirFillCase::kIdle};
  std::atomic<PFillFindData> saved_fill{nullptr};
  std::atomic<bool> probe_fill_in_gfi{false};
  std::atomic<NTSTATUS> gfi_fill_rc{STATUS_SUCCESS};
  std::mutex mu;
  std::vector<NTSTATUS> fill_rcs;
};

NTSTATUS InvokeExtendedFindFill(PFillFindData fill,
                                const DOKAN_FIND_DATA &entry,
                                size_t dirty_tail_offset, uint8_t dirty_byte,
                                const DOKAN_FILE_INFO *info) {
  constexpr size_t kTotal = sizeof(DOKAN_FIND_DATA) + kFindDataExtTailBytes;
  static_assert((kTotal % sizeof(uint64_t)) == 0u);
  std::vector<uint64_t> words(kTotal / sizeof(uint64_t), 0u);
  auto *raw = reinterpret_cast<uint8_t *>(words.data());
  std::memcpy(raw, &entry, sizeof(entry));
  if (dirty_byte != 0u && dirty_tail_offset < kFindDataExtTailBytes) {
    raw[sizeof(DOKAN_FIND_DATA) + dirty_tail_offset] = dirty_byte;
  }
  return fill(reinterpret_cast<const DOKAN_FIND_DATA *>(raw), info);
}

NTSTATUS RunSingleInvalidDirFillCase(DirFillCase mode, PFillFindData fill,
                                     const DOKAN_FILE_INFO *info,
                                     std::vector<NTSTATUS> *rcs) {
  int sentinel = 0;
  DOKAN_FIND_DATA entry{};
  entry.StructSize = static_cast<ULONG>(sizeof(entry));
  entry.FileAttributes = FILE_ATTRIBUTE_NORMAL;
  entry.FileName = L"bad.txt";
  size_t dirty_off = 0u;
  uint8_t dirty_byte = 0u;

  switch (mode) {
    case DirFillCase::kStructSizeZero:
      entry.StructSize = 0u;
      break;
    case DirFillCase::kStructSizeShort:
      entry.StructSize = DOKAN_FIND_DATA_V3_0_SIZE - 8u;
      break;
    case DirFillCase::kStructSizeMisaligned4:
      entry.StructSize = DOKAN_FIND_DATA_V3_0_SIZE + 4u;
      break;
    case DirFillCase::kStructSizeMisaligned1:
      entry.StructSize = DOKAN_FIND_DATA_V3_0_SIZE + 1u;
      break;
    case DirFillCase::kNonZeroTailFirstByte:
      entry.StructSize =
          static_cast<ULONG>(sizeof(entry) + kFindDataExtTailBytes);
      dirty_byte = 0x01u;
      break;
    case DirFillCase::kNonZeroTailLastByte:
      entry.StructSize =
          static_cast<ULONG>(sizeof(entry) + kFindDataExtTailBytes);
      dirty_off = kFindDataExtTailBytes - 1u;
      dirty_byte = 0x80u;
      break;
    case DirFillCase::kNonZeroFlags:
      entry.Flags = 1u;
      break;
    case DirFillCase::kNonNullReservedPtr:
      entry.ReservedPtr = &sentinel;
      break;
    case DirFillCase::kNullFileName:
      entry.FileName = nullptr;
      break;
    case DirFillCase::kEmptyFileName:
      entry.FileName = L"";
      break;
    default:
      return STATUS_INTERNAL_ERROR;
  }
  const NTSTATUS rc =
      InvokeExtendedFindFill(fill, entry, dirty_off, dirty_byte, info);
  rcs->push_back(rc);
  return rc;
}

NTSTATUS RunDirFillCase(DirFillCase mode, PFillFindData fill,
                        const DOKAN_FILE_INFO *info,
                        std::vector<NTSTATUS> *rcs) {
  DOKAN_FIND_DATA valid{};
  valid.StructSize = static_cast<ULONG>(sizeof(valid));
  valid.FileAttributes = FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_READONLY;
  valid.CreationTime.QuadPart = 0x01D9000100000011LL;
  valid.LastAccessTime.QuadPart = 0x01D9000200000022LL;
  valid.LastWriteTime.QuadPart = 0x01D9000300000033LL;
  valid.ChangeTime.QuadPart = 0x01D9000400000044LL;
  valid.AllocationSize.QuadPart = DOKAN_ALLOCATION_SIZE_ZERO;
  valid.EndOfFile.QuadPart = 12345;
  valid.FileIndex = 0x1122334455667788ULL;
  valid.FileName = L"ext_ok.txt";

  if (mode == DirFillCase::kNullFindDataIgnoreError) {
    rcs->push_back(fill(nullptr, info));
    return STATUS_SUCCESS;
  }
  if (mode == DirFillCase::kNullFileInfoAndZeroCtx) {
    DOKAN_FILE_INFO zero_ctx = *info;
    zero_ctx.DokanContext = 0u;
    rcs->push_back(fill(&valid, nullptr));
    rcs->push_back(fill(&valid, &zero_ctx));
    const NTSTATUS ok_rc = fill(&valid, info);
    rcs->push_back(ok_rc);
    return ok_rc;
  }
  if (mode == DirFillCase::kNameTooLongAndLatch) {
    const std::wstring long_name(32768u, L'b');
    DOKAN_FIND_DATA too_long = valid;
    too_long.FileName = long_name.c_str();
    rcs->push_back(fill(&too_long, info));
    rcs->push_back(fill(&valid, info));
    return STATUS_SUCCESS;
  }
  if (mode == DirFillCase::kZeroedExtendedTail) {
    valid.StructSize =
        static_cast<ULONG>(sizeof(valid) + kFindDataExtTailBytes);
    const NTSTATUS rc = InvokeExtendedFindFill(fill, valid, 0u, 0u, info);
    rcs->push_back(rc);
    return rc;
  }
  return RunSingleInvalidDirFillCase(mode, fill, info, rcs);
}

NTSTATUS DOKAN_CALLBACK ContractFindFiles(LPCWSTR path, PFillFindData fill,
                                          ULONG flags,
                                          const DOKAN_FILE_INFO *info) {
  auto st = std::static_pointer_cast<DirFillState>(
      ControllableFs::UserDataFromInfo(info));
  st->saved_fill.store(fill, std::memory_order_release);
  if (info->ProcessId != st->self_pid ||
      ControllableFs::NormalizeKey(path) != L"\\FILL_DIR") {
    return st->orig.FindFiles(path, fill, flags, info);
  }
  const DirFillCase mode = st->mode.load(std::memory_order_acquire);
  if (mode == DirFillCase::kIdle) {
    return st->orig.FindFiles(path, fill, flags, info);
  }
  std::vector<NTSTATUS> rcs;
  const NTSTATUS ret = RunDirFillCase(mode, fill, info, &rcs);
  std::lock_guard<std::mutex> lock(st->mu);
  st->fill_rcs = std::move(rcs);
  return ret;
}

NTSTATUS DOKAN_CALLBACK DirProbeGetFileInfo(LPCWSTR path,
                                            PDOKAN_FILE_INFORMATION buf,
                                            const DOKAN_FILE_INFO *info) {
  auto st = std::static_pointer_cast<DirFillState>(
      ControllableFs::UserDataFromInfo(info));
  if (st->probe_fill_in_gfi.load(std::memory_order_acquire) &&
      info->ProcessId == st->self_pid &&
      ControllableFs::NormalizeKey(path) == L"\\FILL_DIR") {
    const PFillFindData fill = st->saved_fill.load(std::memory_order_acquire);
    if (fill != nullptr) {
      DOKAN_FIND_DATA entry{};
      entry.StructSize = static_cast<ULONG>(sizeof(entry));
      entry.FileAttributes = FILE_ATTRIBUTE_NORMAL;
      entry.FileName = L"outside.txt";
      st->gfi_fill_rc.store(fill(&entry, info), std::memory_order_release);
    }
  }
  return st->orig.GetFileInformation(path, buf, info);
}

bool FindBothDirEntry(const uint8_t *raw, size_t valid_bytes,
                      std::wstring_view target, nt::FileBothDirInfo *out) {
  constexpr size_t kHeaderBytes = offsetof(nt::FileBothDirInfo, file_name);
  size_t offset = 0u;
  while (offset < valid_bytes && valid_bytes - offset >= kHeaderBytes) {
    nt::FileBothDirInfo entry{};
    std::memcpy(&entry, raw + offset, kHeaderBytes);
    const size_t rem = valid_bytes - offset - kHeaderBytes;
    if (entry.file_name_length > rem ||
        (entry.file_name_length % sizeof(wchar_t)) != 0u) {
      return false;
    }
    std::wstring name(entry.file_name_length / sizeof(wchar_t), L'\0');
    if (!name.empty()) {
      std::memcpy(name.data(), raw + offset + kHeaderBytes,
                  entry.file_name_length);
    }
    if (name == target) {
      *out = entry;
      return true;
    }
    if (entry.next_entry_offset == 0u ||
        entry.next_entry_offset > valid_bytes - offset) {
      return false;
    }
    offset += entry.next_entry_offset;
  }
  return false;
}

OverlappedDirQueryResult QueryFreshDirFillCase(const std::wstring &nt_dir,
                                               DirFillState *st,
                                               DirFillCase mode,
                                               DWORD timeout_ms,
                                               std::vector<uint8_t> *buf_out,
                                               std::vector<NTSTATUS> *rcs_out) {
  // Fresh handle per case ensures openInfo->DirList is empty and prior latched
  // FillError / cached entries cannot mask the case under test.
  rcs_out->clear();
  auto h = OpenNtObject(nt_dir, FILE_LIST_DIRECTORY | SYNCHRONIZE, kShareAll,
                        FILE_DIRECTORY_FILE);
  if (!h.ok()) {
    OverlappedDirQueryResult failed;
    failed.status = h.status;
    return failed;
  }
  {
    std::lock_guard<std::mutex> lock(st->mu);
    st->fill_rcs.clear();
  }
  buf_out->assign(kQueryBufBytes, 0u);
  OverlappedDirQueryOptions opts;
  opts.restart_scan = TRUE;
  opts.timeout_ms = timeout_ms;
  st->mode.store(mode, std::memory_order_release);
  const OverlappedDirQueryResult res =
      RunOverlappedQueryDirectory(h.value->get(), buf_out->data(),
                                  static_cast<ULONG>(buf_out->size()), opts);
  st->mode.store(DirFillCase::kIdle, std::memory_order_release);
  std::lock_guard<std::mutex> lock(st->mu);
  *rcs_out = st->fill_rcs;
  return res;
}

TEST(DirectoryQuerySuite, FillFindDataValidationAndExtendedTailContract) {
  ASSERT_NE(Ntdll().NtQueryDirectoryFile, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"DirFillAbiVol");
  fs->SeedDirectory(L"\\fill_dir");

  auto st = std::make_shared<DirFillState>();
  fs->SetUserData(st);

  MountConfig cfg;
  cfg.customize_ops = [st](DOKAN_OPERATIONS *ops) {
    st->orig = *ops;
    ops->FindFiles = ContractFindFiles;
    ops->GetFileInformation = DirProbeGetFileInfo;
  };
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  std::wstring nt_dir = L"\\??\\" + mount.mount_point();
  while (!nt_dir.empty() && nt_dir.back() == L'\\') {
    nt_dir.pop_back();
  }
  nt_dir += L"\\fill_dir";

  std::vector<uint8_t> buf;
  std::vector<NTSTATUS> rcs;

  const DirFillCase kInvalidCases[] = {
      DirFillCase::kNullFindDataIgnoreError,
      DirFillCase::kStructSizeZero,
      DirFillCase::kStructSizeShort,
      DirFillCase::kStructSizeMisaligned4,
      DirFillCase::kStructSizeMisaligned1,
      DirFillCase::kNonZeroTailFirstByte,
      DirFillCase::kNonZeroTailLastByte,
      DirFillCase::kNonZeroFlags,
      DirFillCase::kNonNullReservedPtr,
      DirFillCase::kNullFileName,
      DirFillCase::kEmptyFileName,
  };
  for (const DirFillCase mode : kInvalidCases) {
    SCOPED_TRACE(static_cast<int>(mode));
    const auto res =
        QueryFreshDirFillCase(nt_dir, st.get(), mode, timeout_ms, &buf, &rcs);
    EXPECT_EQ(res.status, STATUS_INVALID_PARAMETER)
        << FormatNtStatus(res.status);
    ASSERT_EQ(rcs.size(), 1u);
    EXPECT_EQ(rcs[0], STATUS_INVALID_PARAMETER);
  }

  // NULL DokanFileInfo and DokanContext == 0 return STATUS_INVALID_PARAMETER
  // without poisoning the active dispatch's FillFindContext.
  {
    const auto res = QueryFreshDirFillCase(nt_dir, st.get(),
                                           DirFillCase::kNullFileInfoAndZeroCtx,
                                           timeout_ms, &buf, &rcs);
    ASSERT_EQ(res.status, STATUS_SUCCESS) << FormatNtStatus(res.status);
    ASSERT_EQ(rcs.size(), 3u);
    EXPECT_EQ(rcs[0], STATUS_INVALID_PARAMETER);
    EXPECT_EQ(rcs[1], STATUS_INVALID_PARAMETER);
    EXPECT_EQ(rcs[2], STATUS_SUCCESS);
    ASSERT_LE(static_cast<size_t>(res.information), buf.size());
    std::vector<std::wstring> names;
    ASSERT_TRUE(ParseBothDirNames(buf.data(), res.information, &names, &error))
        << error;
    const std::set<std::wstring> got(names.begin(), names.end());
    const std::set<std::wstring> expected = {L".", L"..", L"ext_ok.txt"};
    EXPECT_EQ(got, expected);
  }

  // Overlong FileName latches STATUS_NAME_TOO_LONG for subsequent calls and
  // overrides a STATUS_SUCCESS return from FindFiles.
  {
    const auto res = QueryFreshDirFillCase(nt_dir, st.get(),
                                           DirFillCase::kNameTooLongAndLatch,
                                           timeout_ms, &buf, &rcs);
    EXPECT_EQ(res.status, STATUS_NAME_TOO_LONG) << FormatNtStatus(res.status);
    ASSERT_EQ(rcs.size(), 2u);
    EXPECT_EQ(rcs[0], STATUS_NAME_TOO_LONG);
    EXPECT_EQ(rcs[1], STATUS_NAME_TOO_LONG);
  }

  // Zeroed extended 3.x tail is accepted and preserves all DOKAN_FIND_DATA
  // fields mapped into FileBothDirectoryInformation.
  {
    const auto res = QueryFreshDirFillCase(nt_dir, st.get(),
                                           DirFillCase::kZeroedExtendedTail,
                                           timeout_ms, &buf, &rcs);
    ASSERT_EQ(res.status, STATUS_SUCCESS) << FormatNtStatus(res.status);
    ASSERT_EQ(rcs.size(), 1u);
    EXPECT_EQ(rcs[0], STATUS_SUCCESS);
    ASSERT_LE(static_cast<size_t>(res.information), buf.size());
    nt::FileBothDirInfo entry{};
    ASSERT_TRUE(
        FindBothDirEntry(buf.data(), res.information, L"ext_ok.txt", &entry));
    EXPECT_EQ(
        entry.file_attributes,
        static_cast<ULONG>(FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_READONLY));
    EXPECT_EQ(entry.creation_time.QuadPart, 0x01D9000100000011LL);
    EXPECT_EQ(entry.last_access_time.QuadPart, 0x01D9000200000022LL);
    EXPECT_EQ(entry.last_write_time.QuadPart, 0x01D9000300000033LL);
    EXPECT_EQ(entry.change_time.QuadPart, 0x01D9000400000044LL);
    EXPECT_EQ(entry.allocation_size.QuadPart, 0);
    EXPECT_EQ(entry.end_of_file.QuadPart, 12345);
  }

  // Calling PFillFindData with a live non-FindFiles DOKAN_FILE_INFO
  // (FillFindContext == NULL) returns STATUS_INVALID_PARAMETER.
  ASSERT_NE(st->saved_fill.load(std::memory_order_acquire), nullptr);
  auto h_attr =
      OpenNtObject(nt_dir, FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                   FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(h_attr.ok()) << FormatNtStatus(h_attr.status);
  st->probe_fill_in_gfi.store(true, std::memory_order_release);
  const auto gfi = fstest::core::QueryFixedFileInfo<nt::FileBasicInfo>(
      h_attr.value->get(), nt::FileInfoClass::FileBasicInformation);
  st->probe_fill_in_gfi.store(false, std::memory_order_release);
  EXPECT_EQ(gfi.status, STATUS_SUCCESS) << FormatNtStatus(gfi.status);
  EXPECT_EQ(st->gfi_fill_rc.load(std::memory_order_acquire),
            STATUS_INVALID_PARAMETER);
  h_attr.value->reset();

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

}  // namespace
}  // namespace dokan_driver_test
