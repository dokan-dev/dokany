// SPDX-License-Identifier: MIT

#include "assertions.h"
#include "domain_fixtures.h"
#include "domain_helpers.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/ntdll.h"
#include "fstest/core/os_info.h"
#include "fstest/core/path.h"
#include "fstest/core/security.h"
#include "fstest/core/status.h"
#include "fstest/suite/register_suites.h"
#include "fstest/suite/test_fixture.h"

#include <winioctl.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fstest {
namespace {

::testing::AssertionResult CheckStreamsWithSizes(
    std::wstring_view path, const std::map<std::wstring, int64_t> &expected) {
  auto streams = core::ListStreamsWin32(path);
  if (!streams) {
    return ::testing::AssertionFailure()
           << "ListStreamsWin32('" << core::WideToUtf8(path)
           << "') failed: " << core::FormatWin32Error(streams.error);
  }
  std::map<std::wstring, int64_t> actual;
  for (const auto &entry : *streams.value) {
    if (!actual.emplace(entry.name, entry.size).second) {
      return ::testing::AssertionFailure()
             << "Duplicate stream '" << core::WideToUtf8(entry.name) << "' on '"
             << core::WideToUtf8(path) << "'";
    }
  }
  if (actual != expected) {
    return ::testing::AssertionFailure()
           << "Stream set/sizes mismatch on '" << core::WideToUtf8(path)
           << "' (actual count=" << actual.size()
           << ", expected count=" << expected.size() << ")";
  }
  return ::testing::AssertionSuccess();
}

// Worker state for ConcurrentRenameAndEnumerateStress. Everything a worker
// thread dereferences lives in heap objects co-owned through std::shared_ptr
// (by the test body, by the per-worker context, and by ScopedThread), so a
// worker that outlives a Join() timeout never touches a dead stack frame.
struct RenameEnumStressShared {
  fstest::ScopedCriticalSection cs;
  core::UniqueHandle start_event;
  std::atomic<int> parked{0};
  std::atomic<bool> stop{false};
  std::atomic<int> error_count{0};
  std::vector<std::string> errors;

  void RecordError(std::string msg) {
    error_count.fetch_add(1, std::memory_order_relaxed);
    fstest::ScopedCsLock lock(cs);
    if (errors.size() < 32) {
      errors.push_back(std::move(msg));
    }
  }

  std::string FormatErrors(std::string_view sep = "\n") {
    std::string combined;
    fstest::ScopedCsLock lock(cs);
    for (const auto &err : errors) {
      if (!combined.empty()) {
        combined += sep;
      }
      combined += err;
    }
    return combined;
  }
};

// Declared after ScopedThread instances so early ASSERT unwinds signal workers
// to exit before ~ScopedThread() joins them.
struct StressStopGuard {
  std::shared_ptr<RenameEnumStressShared> state;
  ~StressStopGuard() {
    if (state != nullptr) {
      state->stop.store(true, std::memory_order_release);
      if (state->start_event.valid()) {
        ::SetEvent(state->start_event.get());
      }
    }
  }
};

bool WaitForStressStart(RenameEnumStressShared &shared) {
  shared.parked.fetch_add(1, std::memory_order_release);
  if (shared.start_event.valid()) {
    const DWORD wait = ::WaitForSingleObject(shared.start_event.get(), 10000);
    if (wait != WAIT_OBJECT_0) {
      if (!shared.stop.load(std::memory_order_acquire)) {
        shared.RecordError("worker failed waiting for start_event: wait=" +
                           std::to_string(wait));
      }
      return false;
    }
  }
  return !shared.stop.load(std::memory_order_acquire);
}

bool WaitForWorkersParked(const RenameEnumStressShared &shared, int expected,
                          DWORD timeout_ms) noexcept {
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  while (shared.parked.load(std::memory_order_acquire) < expected) {
    if (::GetTickCount64() >= deadline) {
      return false;
    }
    ::Sleep(1);
  }
  return true;
}

// Vacates `path` immediately without relying on
// FILE_DISPOSITION_POSIX_SEMANTICS by renaming it to a unique path in a sibling
// directory (outside any racing opener's path list) and deleting the moved
// entry with DeleteFileW.
::testing::AssertionResult RenameAsideAndDeleteFile(
    const std::wstring &path, const std::wstring &aside_path,
    const std::wstring &aside_nt_path, bool ignore_missing) {
  auto h = core::CreateWin32File(path, DELETE | SYNCHRONIZE, core::kShareAll,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  if (!h) {
    if (ignore_missing &&
        (h.error == ERROR_FILE_NOT_FOUND || h.error == ERROR_PATH_NOT_FOUND)) {
      return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure()
           << "open for rename-aside failed on '" << core::WideToUtf8(path)
           << "': " << core::FormatWin32Error(h.error);
  }
  const auto ren =
      core::SetRenameInfoEx(h.value->get(), aside_nt_path, nullptr, 0);
  h.value->reset();
  if (ren.status != STATUS_SUCCESS) {
    return ::testing::AssertionFailure()
           << "rename-aside failed on '" << core::WideToUtf8(path)
           << "': " << core::FormatNtStatus(ren.status);
  }
  ::SetLastError(ERROR_SUCCESS);
  if (::DeleteFileW(aside_path.c_str()) == FALSE) {
    const DWORD err = ::GetLastError();
    return ::testing::AssertionFailure()
           << "DeleteFileW failed on '" << core::WideToUtf8(aside_path)
           << "': " << core::FormatWin32Error(err);
  }
  return ::testing::AssertionSuccess();
}

NTSTATUS QueryNotifyChangeStatus(HANDLE dir_handle, DWORD timeout_ms) {
  using FnNtNotifyChangeDirectoryFile =
      NTSTATUS(NTAPI *)(HANDLE, HANDLE, PVOID, PVOID, nt::IoStatusBlock *,
                        PVOID, ULONG, ULONG, BOOLEAN);
  HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
  if (ntdll == nullptr) {
    return STATUS_DLL_NOT_FOUND;
  }
  FARPROC proc = ::GetProcAddress(ntdll, "NtNotifyChangeDirectoryFile");
  if (proc == nullptr) {
    return STATUS_ENTRYPOINT_NOT_FOUND;
  }
  FnNtNotifyChangeDirectoryFile fn = nullptr;
  static_assert(sizeof(fn) == sizeof(proc));
  std::memcpy(&fn, &proc, sizeof(fn));
  core::UniqueHandle ev(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  if (!ev.valid()) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  struct NotifyState {
    nt::IoStatusBlock iosb{};
    std::array<uint64_t, 128> buf{};
  };
  auto state = std::make_unique<NotifyState>();
  const NTSTATUS st = fn(
      dir_handle, ev.get(), nullptr, nullptr, &state->iosb, state->buf.data(),
      static_cast<ULONG>(state->buf.size() * sizeof(uint64_t)),
      FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME, FALSE);
  if (st == STATUS_PENDING) {
    (void)::CancelIoEx(dir_handle, nullptr);
    const DWORD wait_res = ::WaitForSingleObject(ev.get(), timeout_ms);
    if (wait_res != WAIT_OBJECT_0) {
      const DWORD err = ::GetLastError();
      ADD_FAILURE() << "NtNotifyChangeDirectoryFile cancel drain returned "
                    << wait_res << " (" << core::FormatWin32Error(err) << ")";
      // Leak rather than free buffers still referenced by an in-flight IRP.
      (void)state.release();
    }
  }
  return st;
}

NTSTATUS RequestOplockLevel(HANDLE handle, DWORD level, DWORD timeout_ms) {
  const auto &ntdll = core::Ntdll();
  if (ntdll.NtFsControlFile == nullptr) {
    return STATUS_NOT_IMPLEMENTED;
  }
  core::UniqueHandle ev(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  if (!ev.valid()) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  struct OplockState {
    nt::IoStatusBlock iosb{};
    REQUEST_OPLOCK_INPUT_BUFFER in_buf{};
    REQUEST_OPLOCK_OUTPUT_BUFFER out_buf{};
  };
  auto state = std::make_unique<OplockState>();
  state->in_buf.StructureVersion = REQUEST_OPLOCK_CURRENT_VERSION;
  state->in_buf.StructureLength = sizeof(state->in_buf);
  state->in_buf.RequestedOplockLevel = level;
  state->in_buf.Flags = REQUEST_OPLOCK_INPUT_FLAG_REQUEST;
  const NTSTATUS st = ntdll.NtFsControlFile(
      handle, ev.get(), nullptr, nullptr, &state->iosb, FSCTL_REQUEST_OPLOCK,
      &state->in_buf, static_cast<ULONG>(sizeof(state->in_buf)),
      &state->out_buf, static_cast<ULONG>(sizeof(state->out_buf)));
  if (st == STATUS_PENDING) {
    (void)::CancelIoEx(handle, nullptr);
    const DWORD wait_res = ::WaitForSingleObject(ev.get(), timeout_ms);
    if (wait_res != WAIT_OBJECT_0) {
      const DWORD err = ::GetLastError();
      ADD_FAILURE() << "FSCTL_REQUEST_OPLOCK cancel drain returned " << wait_res
                    << " (" << core::FormatWin32Error(err) << ")";
      // Leak rather than free buffers still referenced by an in-flight IRP.
      (void)state.release();
    }
  }
  return st;
}

struct PendingOverlappedGuard {
  HANDLE handle = nullptr;
  OVERLAPPED *ov = nullptr;
  bool pending = false;

  ~PendingOverlappedGuard() {
    if (pending && handle != nullptr && ov != nullptr) {
      (void)::CancelIoEx(handle, ov);
      DWORD bytes = 0;
      (void)::GetOverlappedResult(handle, ov, &bytes, TRUE);
    }
  }
};

// OS-build threshold provenance: On Windows Server 2019 (build 17763.3650),
// NTFS rejects POSIX replace of a target open without FILE_SHARE_DELETE with
// STATUS_ACCESS_DENIED (or STATUS_DIRECTORY_NOT_EMPTY for an open non-empty
// directory), and allows replacing a base file when only a named alternate
// stream lacks FILE_SHARE_DELETE. On Windows 10 22H2 (build 19045.6456), Server
// 2022 (build 20348), and Windows 11 / Server 2025 (build 26100+), NTFS checks
// FILE_SHARE_DELETE first across the base file and open named streams and
// returns STATUS_SHARING_VIOLATION. Intermediate builds 18362-19044 have not
// been measured; kBuildWin10_22H2 is the lowest confirmed build. Below it,
// accept either STATUS_SHARING_VIOLATION (for filesystems enforcing the newer
// contract across OS builds) or the observed 17763 NTFS rejection status.
::testing::AssertionResult CheckPosixReplaceShareDeleteRejected(
    NTSTATUS actual, uint32_t os_build,
    NTSTATUS legacy_status = STATUS_ACCESS_DENIED) {
  if (actual == STATUS_SHARING_VIOLATION) {
    return ::testing::AssertionSuccess();
  }
  if (os_build < core::kBuildWin10_22H2 && actual == legacy_status) {
    return ::testing::AssertionSuccess();
  }
  if (os_build < core::kBuildWin10_22H2) {
    return ::testing::AssertionFailure()
           << "Expected " << core::FormatNtStatus(STATUS_SHARING_VIOLATION)
           << " or " << core::FormatNtStatus(legacy_status) << ", got "
           << core::FormatNtStatus(actual);
  }
  return ::testing::AssertionFailure()
         << "Expected " << core::FormatNtStatus(STATUS_SHARING_VIOLATION)
         << ", got " << core::FormatNtStatus(actual);
}

bool ScanNotifyBufferForSentinel(const uint8_t *base, DWORD bytes,
                                 std::wstring_view forbidden_name,
                                 std::wstring_view sentinel_name) {
  constexpr size_t kHeaderBytes = offsetof(FILE_NOTIFY_INFORMATION, FileName);
  bool saw_sentinel = false;
  size_t off = 0;
  while (off + kHeaderBytes <= bytes) {
    const auto *fni =
        reinterpret_cast<const FILE_NOTIFY_INFORMATION *>(base + off);
    const size_t avail_name = bytes - off - kHeaderBytes;
    if (fni->FileNameLength > avail_name) {
      ADD_FAILURE() << "truncated FILE_NOTIFY_INFORMATION entry";
      break;
    }
    const std::wstring_view name(fni->FileName,
                                 fni->FileNameLength / sizeof(wchar_t));
    EXPECT_NE(name, forbidden_name) << "unexpected action=" << fni->Action;
    if (name == sentinel_name) {
      saw_sentinel = true;
    }
    if (fni->NextEntryOffset == 0 || fni->NextEntryOffset > bytes - off) {
      break;
    }
    off += fni->NextEntryOffset;
  }
  return saw_sentinel;
}

struct RenameWorkerContext {
  std::shared_ptr<RenameEnumStressShared> shared;
  std::wstring path_a;
  std::wstring path_b;
  int worker_id = 0;
  int iterations = 0;
};

struct EnumReaderContext {
  std::shared_ptr<RenameEnumStressShared> shared;
  std::wstring dir_path;
  int iterations = 0;
  std::atomic<bool> saw_any_w0{false};
  std::atomic<bool> saw_any_w1{false};
};

DWORD WINAPI RenameStressWorkerProc(LPVOID param) {
  auto *ctx = static_cast<RenameWorkerContext *>(param);
  if (!WaitForStressStart(*ctx->shared)) {
    return 0;
  }
  auto move_step = [ctx](const std::wstring &src, const std::wstring &dst,
                         const std::string &step_label) -> bool {
    ::SetLastError(ERROR_SUCCESS);
    if (::MoveFileExW(src.c_str(), dst.c_str(), 0) == FALSE) {
      const DWORD err = ::GetLastError();
      ctx->shared->RecordError("worker " + std::to_string(ctx->worker_id) +
                               " " + step_label +
                               " failed: " + core::FormatWin32Error(err));
      return false;
    }
    return true;
  };
  for (int i = 0; i < ctx->iterations; ++i) {
    if (!move_step(ctx->path_a, ctx->path_b,
                   "iter " + std::to_string(i) + " a->b") ||
        !move_step(ctx->path_b, ctx->path_a,
                   "iter " + std::to_string(i) + " b->a")) {
      return 1;
    }
  }
  // Leave the file at path_b so post-loop checks cannot pass on a no-op.
  if (!move_step(ctx->path_a, ctx->path_b, "final a->b")) {
    return 1;
  }
  return 0;
}

DWORD WINAPI EnumStressReaderProc(LPVOID param) {
  auto *ctx = static_cast<EnumReaderContext *>(param);
  if (!WaitForStressStart(*ctx->shared)) {
    return 0;
  }
  for (int i = 0; i < ctx->iterations; ++i) {
    auto listing = core::ListDirectoryWin32(ctx->dir_path, L"*");
    if (!listing) {
      ctx->shared->RecordError("reader iter " + std::to_string(i) +
                               " ListDirectoryWin32 failed: " +
                               core::FormatWin32Error(listing.error));
      continue;
    }
    bool has_dot = false;
    bool has_dotdot = false;
    bool has_w0 = false;
    bool has_w1 = false;
    std::set<std::wstring> seen;
    for (const auto &entry : *listing.value) {
      if (entry == L".") {
        has_dot = true;
      } else if (entry == L"..") {
        has_dotdot = true;
      } else if (entry == L"ren_w0_a.dat" || entry == L"ren_w0_b.dat") {
        has_w0 = true;
      } else if (entry == L"ren_w1_a.dat" || entry == L"ren_w1_b.dat") {
        has_w1 = true;
      } else {
        ctx->shared->RecordError(
            "reader iter " + std::to_string(i) +
            " unexpected entry: " + core::WideToUtf8(entry));
      }
      if (!seen.insert(entry).second) {
        ctx->shared->RecordError(
            "reader iter " + std::to_string(i) +
            " duplicate entry: " + core::WideToUtf8(entry));
      }
    }
    if (has_w0) {
      ctx->saw_any_w0.store(true, std::memory_order_release);
    }
    if (has_w1) {
      ctx->saw_any_w1.store(true, std::memory_order_release);
    }
    if (!has_dot || !has_dotdot) {
      ctx->shared->RecordError("reader iter " + std::to_string(i) +
                               " missing '.' or '..' entry");
    }
    // FindFirstFileW/FindNextFileW is not atomic with concurrent MoveFileExW
    // (real NTFS can omit a renamed entry on an individual scan), so presence
    // of w0/w1 is asserted across the full loop via saw_any_w0/saw_any_w1.
  }
  return 0;
}

struct RenameExWorkerContext {
  std::shared_ptr<RenameEnumStressShared> shared;
  std::wstring path_a;
  std::wstring path_b;
  std::wstring nt_path_a;
  std::wstring nt_path_b;
  int worker_id = 0;
  int iterations = 0;
};

struct ConcurrentOpenWorkerContext {
  std::shared_ptr<RenameEnumStressShared> shared;
  std::vector<std::wstring> nt_paths;
  int worker_id = 0;
  int max_iterations = 0;
  bool allow_delete_pending = false;
  std::atomic<int> success_count{0};
  std::atomic<bool> done{false};
};

core::Win32Result<NTSTATUS> OpenAndRenameEx(
    std::wstring_view src_path, std::wstring_view nt_target, ULONG flags,
    DWORD open_flags = FILE_ATTRIBUTE_NORMAL) {
  core::Win32Result<NTSTATUS> res{};
  auto h_src =
      core::CreateWin32File(src_path, DELETE | SYNCHRONIZE, core::kShareAll,
                            OPEN_EXISTING, open_flags);
  if (!h_src) {
    res.error = h_src.error;
    return res;
  }
  auto ren =
      core::SetRenameInfoEx(h_src.value->get(), nt_target, nullptr, flags);
  res.error = ERROR_SUCCESS;
  res.value = ren.status;
  return res;
}

// Restores a permissive DACL (optional) and FILE_ATTRIBUTE_NORMAL on scope exit
// without holding an open handle, so non-POSIX replacing renames are not
// blocked by a live cleanup handle on the target.
struct PathCleanupGuard {
  std::wstring path;
  bool reset_dacl = false;
  bool armed = true;

  PathCleanupGuard(std::wstring target_path, bool restore_dacl)
      : path(std::move(target_path)), reset_dacl(restore_dacl) {}
  PathCleanupGuard(const PathCleanupGuard &) = delete;
  PathCleanupGuard &operator=(const PathCleanupGuard &) = delete;
  ~PathCleanupGuard() {
    if (!armed) {
      return;
    }
    if (reset_dacl) {
      (void)core::SetFileSddl(path, DACL_SECURITY_INFORMATION,
                              L"D:P(A;;FA;;;WD)");
    }
    (void)::SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
  }
};

struct RenameExFlagCase {
  const char *label;
  const wchar_t *stem;
  ULONG flags;
};

// Exercises same-directory and cross-directory FileRenameInformationEx moves of
// non-empty 4096-byte files in ordinary (non-storage-reserve) directories while
// impersonating a token stripped of SeManageVolumePrivilege.
void ExpectRenameExFlagsAcceptedWithoutManageVolume(
    const std::wstring &src_dir, const std::wstring &src_dir_nt,
    const std::wstring &dst_dir, const std::wstring &dst_dir_nt,
    const std::vector<RenameExFlagCase> &cases) {
  auto unpriv_token = core::CreateTokenWithoutPrivilege(SE_MANAGE_VOLUME_NAME);
  ASSERT_WIN32_OK(unpriv_token);

  const std::string payload(4096, 'R');
  for (const RenameExFlagCase &tc : cases) {
    SCOPED_TRACE(tc.label);
    const std::wstring src_leaf = std::wstring(tc.stem) + L"_src.dat";
    const std::wstring same_leaf = std::wstring(tc.stem) + L"_same.dat";
    const std::wstring cross_leaf = std::wstring(tc.stem) + L"_cross.dat";
    const std::wstring src = src_dir + L"\\" + src_leaf;
    const std::wstring same_dst = src_dir + L"\\" + same_leaf;
    const std::wstring cross_dst = dst_dir + L"\\" + cross_leaf;

    ASSERT_WIN32_OK(core::WriteFileContents(src, payload));
    auto orig_idx = core::QueryPathFileIndex(src);
    ASSERT_WIN32_OK(orig_idx);

    {
      // Impersonate across both open and rename so open-time and call-time
      // privilege checks both observe the stripped token.
      core::ScopedImpersonation imp(unpriv_token.value->get());
      ASSERT_TRUE(imp) << core::FormatWin32Error(imp.error());

      auto same_ren =
          OpenAndRenameEx(src, src_dir_nt + L"\\" + same_leaf, tc.flags);
      ASSERT_WIN32_OK(same_ren);
      ASSERT_NT_STATUS(*same_ren.value, STATUS_SUCCESS);

      auto cross_ren =
          OpenAndRenameEx(same_dst, dst_dir_nt + L"\\" + cross_leaf, tc.flags);
      ASSERT_WIN32_OK(cross_ren);
      ASSERT_NT_STATUS(*cross_ren.value, STATUS_SUCCESS);
    }

    EXPECT_TRUE(helpers::CheckFileNotFound(src));
    EXPECT_TRUE(helpers::CheckFileNotFound(same_dst));
    EXPECT_TRUE(helpers::CheckFileContents(cross_dst, payload));
    auto final_idx = core::QueryPathFileIndex(cross_dst);
    ASSERT_WIN32_OK(final_idx);
    EXPECT_EQ(*final_idx.value, *orig_idx.value);
  }
}

DWORD WINAPI RenameExStressWorkerProc(LPVOID param) {
  auto *ctx = static_cast<RenameExWorkerContext *>(param);
  if (!WaitForStressStart(*ctx->shared)) {
    return 0;
  }
  auto run_step = [ctx](const std::wstring &src, const std::wstring &nt_dst,
                        const std::string &step_label) -> bool {
    auto ren = OpenAndRenameEx(src, nt_dst, /*flags=*/0);
    if (!ren) {
      ctx->shared->RecordError(
          "renex worker " + std::to_string(ctx->worker_id) + " " + step_label +
          " open failed: " + core::FormatWin32Error(ren.error));
      return false;
    }
    if (*ren.value != STATUS_SUCCESS) {
      ctx->shared->RecordError(
          "renex worker " + std::to_string(ctx->worker_id) + " " + step_label +
          " failed: " + core::FormatNtStatus(*ren.value));
      return false;
    }
    return true;
  };
  for (int i = 0; i < ctx->iterations; ++i) {
    if (ctx->shared->stop.load(std::memory_order_acquire)) {
      return 0;
    }
    if (!run_step(ctx->path_a, ctx->nt_path_b,
                  "iter " + std::to_string(i) + " a->b") ||
        !run_step(ctx->path_b, ctx->nt_path_a,
                  "iter " + std::to_string(i) + " b->a")) {
      return 1;
    }
  }
  if (!ctx->shared->stop.load(std::memory_order_acquire) &&
      !run_step(ctx->path_a, ctx->nt_path_b, "final a->b")) {
    return 1;
  }
  return 0;
}

DWORD WINAPI ConcurrentOpenWorkerProc(LPVOID param) {
  auto *ctx = static_cast<ConcurrentOpenWorkerContext *>(param);
  if (!WaitForStressStart(*ctx->shared)) {
    ctx->done.store(true, std::memory_order_release);
    return 0;
  }
  for (int i = 0; i < ctx->max_iterations &&
                  !ctx->shared->stop.load(std::memory_order_acquire);
       ++i) {
    for (const auto &nt_path : ctx->nt_paths) {
      auto h = core::NtOpenFilePath(nt_path, FILE_READ_ATTRIBUTES,
                                    core::kShareAll, nt::kFileNonDirectoryFile);
      if (h) {
        ctx->success_count.fetch_add(1, std::memory_order_release);
        continue;
      }
      const bool tolerated =
          h.status == STATUS_OBJECT_NAME_NOT_FOUND ||
          (ctx->allow_delete_pending && h.status == STATUS_DELETE_PENDING);
      if (!tolerated) {
        ctx->shared->RecordError(
            "opener " + std::to_string(ctx->worker_id) + " iter " +
            std::to_string(i) + " '" + core::WideToUtf8(nt_path) +
            "' unexpected status: " + core::FormatNtStatus(h.status));
      }
    }
  }
  ctx->done.store(true, std::memory_order_release);
  return 0;
}

void WaitForOpenerParticipation(
    const RenameEnumStressShared &shared,
    const std::vector<std::shared_ptr<ConcurrentOpenWorkerContext>> &openers,
    DWORD timeout_ms) noexcept {
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  while (::GetTickCount64() < deadline &&
         shared.error_count.load(std::memory_order_acquire) == 0) {
    bool all_ready = true;
    for (const auto &ctx : openers) {
      if (ctx->success_count.load(std::memory_order_acquire) < 1 &&
          !ctx->done.load(std::memory_order_acquire)) {
        all_ready = false;
        break;
      }
    }
    if (all_ready) {
      return;
    }
    ::Sleep(1);
  }
}

// Layout shared by the cross-directory rename timestamp tests:
// <src_parent>\item.dat is moved to <dst_parent>\moved.dat after the file and
// both parents have had all four timestamps backdated to `backdate`.
struct BackdatedRenameLayout {
  std::wstring src_parent;
  std::wstring dst_parent;
  std::wstring src_file;
  std::wstring dst_file;
  int64_t backdate = 0;
};

::testing::AssertionResult PrepareBackdatedCrossDirRename(
    std::wstring_view src_parent, std::wstring_view dst_parent,
    BackdatedRenameLayout *out) {
  out->src_parent = std::wstring(src_parent);
  out->dst_parent = std::wstring(dst_parent);
  out->src_file = out->src_parent + L"\\item.dat";
  out->dst_file = out->dst_parent + L"\\moved.dat";
  out->backdate = core::MakeUtcFileTimeInt64(2020, 1, 1);

  for (const std::wstring *dir : {&out->src_parent, &out->dst_parent}) {
    ::SetLastError(ERROR_SUCCESS);
    if (::CreateDirectoryW(dir->c_str(), nullptr) == FALSE) {
      const DWORD err = ::GetLastError();
      return ::testing::AssertionFailure()
             << "CreateDirectoryW('" << core::WideToUtf8(*dir)
             << "') failed: " << core::FormatWin32Error(err);
    }
  }
  if (auto wr = core::WriteFileContents(out->src_file, "ts_payload"); !wr) {
    return ::testing::AssertionFailure() << "Failed to write source file: "
                                         << core::FormatWin32Error(wr.error);
  }
  // Backdate the file first, then both parents, closing every handle so NTFS
  // does not freeze automatic timestamp updates on subsequent operations.
  if (!fstest::BackdateAllTimes(out->src_file, out->backdate)) {
    return ::testing::AssertionFailure() << "Failed to backdate source file";
  }
  if (!fstest::BackdateAllTimes(out->src_parent, out->backdate,
                                /*is_dir=*/true)) {
    return ::testing::AssertionFailure() << "Failed to backdate source parent";
  }
  if (!fstest::BackdateAllTimes(out->dst_parent, out->backdate,
                                /*is_dir=*/true)) {
    return ::testing::AssertionFailure() << "Failed to backdate target parent";
  }
  return ::testing::AssertionSuccess();
}

enum class OtherVolumeStatus {
  kReady,
  kSkip,
  kError,
};

// Creates a scratch directory under the host temp directory when that
// directory is provably on a different volume than `test_dir` (different
// volume serial number). Returns kError when querying `test_dir` itself fails
// (target volume defect), kSkip when no distinct second volume is available,
// and kReady on success.
OtherVolumeStatus AcquireOtherVolumeScratch(std::wstring_view test_dir,
                                            core::ScopedTempDir *out,
                                            std::string *reason) {
  auto test_info = core::QueryInfoByPath(test_dir, /*backup_semantics=*/true);
  if (!test_info) {
    *reason = "Cannot query the volume serial number of the test directory: " +
              core::FormatWin32Error(test_info.error);
    return OtherVolumeStatus::kError;
  }

  wchar_t temp_buf[MAX_PATH + 2] = {};
  ::SetLastError(ERROR_SUCCESS);
  const DWORD temp_len = ::GetTempPathW(
      static_cast<DWORD>(sizeof(temp_buf) / sizeof(temp_buf[0])), temp_buf);
  const DWORD temp_err = ::GetLastError();
  if (temp_len == 0 || temp_len >= sizeof(temp_buf) / sizeof(temp_buf[0])) {
    *reason = "GetTempPathW failed: " + core::FormatWin32Error(temp_err);
    return OtherVolumeStatus::kSkip;
  }
  std::wstring temp_root(temp_buf, temp_len);
  while (temp_root.size() > 3 && temp_root.back() == L'\\') {
    temp_root.pop_back();
  }

  auto temp_info = core::QueryInfoByPath(temp_root, /*backup_semantics=*/true);
  if (!temp_info) {
    *reason =
        "Cannot query the volume serial number of the host temp "
        "directory: " +
        core::FormatWin32Error(temp_info.error);
    return OtherVolumeStatus::kSkip;
  }
  if (temp_info.value->dwVolumeSerialNumber ==
      test_info.value->dwVolumeSerialNumber) {
    *reason = "Requires a second volume: the host temp directory '" +
              core::WideToUtf8(temp_root) +
              "' has the same volume serial number as the test directory.";
    return OtherVolumeStatus::kSkip;
  }

  auto dir_res = core::ScopedTempDir::Create(temp_root, L"fstxvol");
  if (!dir_res) {
    *reason = "Cannot create a scratch directory on the second volume under '" +
              core::WideToUtf8(temp_root) +
              "': " + core::FormatWin32Error(dir_res.error);
    return OtherVolumeStatus::kSkip;
  }
  *out = std::move(*dir_res.value);
  return OtherVolumeStatus::kReady;
}

::testing::AssertionResult CheckIsDirectory(std::wstring_view path) {
  auto attrs = core::QueryWin32Attributes(path);
  if (!attrs) {
    return ::testing::AssertionFailure()
           << "Expected directory '" << core::WideToUtf8(path)
           << "' to exist: " << core::FormatWin32Error(attrs.error);
  }
  if ((*attrs.value & FILE_ATTRIBUTE_DIRECTORY) == 0UL) {
    return ::testing::AssertionFailure()
           << "Expected FILE_ATTRIBUTE_DIRECTORY on '" << core::WideToUtf8(path)
           << "'";
  }
  return ::testing::AssertionSuccess();
}

}  // namespace

void ForceLink_RenameMove() {}

// Spec: Win32 MoveFileExW / [MS-FSA] 2.1.5.15.12 -- renames files, rejects
// collisions without REPLACE_EXISTING, and blocks replacing READONLY targets.
TEST_F(RenameMoveTest, MoveFileBasicReplaceAndReadOnlyTarget) {
  const std::wstring dir = TestPath(L"move_basic");
  const std::wstring foo = TestPath(L"move_basic\\foo.dat");
  const std::wstring bar = TestPath(L"move_basic\\bar.dat");
  const std::wstring baz = TestPath(L"move_basic\\baz.dat");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(foo, "foo_payload"));
  ASSERT_WIN32_OK(
      core::WriteFileContents(baz, "baz_payload", FILE_ATTRIBUTE_READONLY));

  ASSERT_WIN32_TRUE(::MoveFileExW(foo.c_str(), bar.c_str(), 0));
  EXPECT_TRUE(helpers::CheckFileNotFound(foo));
  EXPECT_WIN32_OK(core::QueryWin32Attributes(bar));

  // Colliding without MOVEFILE_REPLACE_EXISTING fails ERROR_ALREADY_EXISTS.
  EXPECT_WIN32_ERROR(::MoveFileExW(bar.c_str(), baz.c_str(), 0),
                     ERROR_ALREADY_EXISTS);
  EXPECT_TRUE(helpers::CheckFileContents(bar, "foo_payload"));
  EXPECT_TRUE(helpers::CheckFileContents(baz, "baz_payload"));

  // Replacing a READONLY target fails ERROR_ACCESS_DENIED.
  EXPECT_WIN32_ERROR(
      ::MoveFileExW(bar.c_str(), baz.c_str(), MOVEFILE_REPLACE_EXISTING),
      ERROR_ACCESS_DENIED);
  EXPECT_TRUE(helpers::CheckFileContents(bar, "foo_payload"));
  EXPECT_TRUE(helpers::CheckFileContents(baz, "baz_payload"));
  auto baz_attrs = core::QueryWin32Attributes(baz);
  ASSERT_WIN32_OK(baz_attrs);
  EXPECT_NE(*baz_attrs.value & FILE_ATTRIBUTE_READONLY, 0UL);

  ASSERT_WIN32_TRUE(::SetFileAttributesW(baz.c_str(), FILE_ATTRIBUTE_NORMAL));
  ASSERT_WIN32_TRUE(
      ::MoveFileExW(bar.c_str(), baz.c_str(), MOVEFILE_REPLACE_EXISTING));

  EXPECT_TRUE(helpers::CheckFileNotFound(bar));
  EXPECT_TRUE(helpers::CheckFileContents(baz, "foo_payload"));

  EXPECT_WIN32_TRUE(::DeleteFileW(baz.c_str()));
  EXPECT_WIN32_TRUE(::RemoveDirectoryW(dir.c_str()));
}

// Spec: Win32 MoveFileExW / [MS-FSA] 2.1.5.15.12 -- renaming a directory over
// an existing directory fails even with REPLACE_EXISTING until removed.
TEST_F(RenameMoveTest, MoveDirectoryReplaceFailsAndAfterRemoveSucceeds) {
  const std::wstring dir = TestPath(L"move_dir_basic");
  const std::wstring foo = TestPath(L"move_dir_basic\\foo");
  const std::wstring bar = TestPath(L"move_dir_basic\\bar");
  const std::wstring baz = TestPath(L"move_dir_basic\\baz");
  const std::wstring foo_child =
      TestPath(L"move_dir_basic\\foo\\src_child.dat");
  const std::wstring bar_child =
      TestPath(L"move_dir_basic\\bar\\src_child.dat");
  const std::wstring baz_child =
      TestPath(L"move_dir_basic\\baz\\src_child.dat");
  const std::wstring baz_keep = TestPath(L"move_dir_basic\\baz\\keep.dat");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(foo.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(baz.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(foo_child, "src_dir_child"));
  ASSERT_WIN32_OK(core::WriteFileContents(baz_keep, "target_dir_child"));

  ASSERT_WIN32_TRUE(::MoveFileExW(foo.c_str(), bar.c_str(), 0));
  EXPECT_TRUE(helpers::CheckFileNotFound(foo));
  EXPECT_TRUE(CheckIsDirectory(bar));
  EXPECT_TRUE(helpers::CheckFileContents(bar_child, "src_dir_child"));

  // Non-empty target directory rejects both plain and REPLACE_EXISTING moves.
  EXPECT_WIN32_ERROR(::MoveFileExW(bar.c_str(), baz.c_str(), 0),
                     ERROR_ALREADY_EXISTS);
  EXPECT_TRUE(CheckIsDirectory(bar));
  EXPECT_TRUE(CheckIsDirectory(baz));
  EXPECT_TRUE(helpers::CheckFileContents(baz_keep, "target_dir_child"));

  EXPECT_WIN32_ERROR(
      ::MoveFileExW(bar.c_str(), baz.c_str(), MOVEFILE_REPLACE_EXISTING),
      ERROR_ACCESS_DENIED);
  EXPECT_TRUE(CheckIsDirectory(bar));
  EXPECT_TRUE(CheckIsDirectory(baz));
  EXPECT_TRUE(helpers::CheckFileContents(bar_child, "src_dir_child"));
  EXPECT_TRUE(helpers::CheckFileContents(baz_keep, "target_dir_child"));

  // Empty target directory still rejects MOVEFILE_REPLACE_EXISTING.
  ASSERT_WIN32_TRUE(::DeleteFileW(baz_keep.c_str()));
  EXPECT_WIN32_ERROR(
      ::MoveFileExW(bar.c_str(), baz.c_str(), MOVEFILE_REPLACE_EXISTING),
      ERROR_ACCESS_DENIED);
  EXPECT_TRUE(CheckIsDirectory(bar));
  EXPECT_TRUE(CheckIsDirectory(baz));

  ASSERT_WIN32_TRUE(::RemoveDirectoryW(baz.c_str()));
  ASSERT_WIN32_TRUE(
      ::MoveFileExW(bar.c_str(), baz.c_str(), MOVEFILE_REPLACE_EXISTING));
  EXPECT_TRUE(helpers::CheckFileNotFound(bar));
  EXPECT_TRUE(CheckIsDirectory(baz));
  EXPECT_TRUE(helpers::CheckFileContents(baz_child, "src_dir_child"));

  EXPECT_WIN32_TRUE(::DeleteFileW(baz_child.c_str()));
  EXPECT_WIN32_TRUE(::RemoveDirectoryW(baz.c_str()));
  EXPECT_WIN32_TRUE(::RemoveDirectoryW(dir.c_str()));
}

// Spec: Win32 MoveFileExW / [MS-FSA] 2.1.5.15.12 -- moving a file across
// sibling subdirectories preserves data and removes the source entry.
TEST_F(RenameMoveTest, MoveFileAcrossSubdirectories) {
  const std::wstring dir = TestPath(L"cross_dir");
  const std::wstring foo = TestPath(L"cross_dir\\foo");
  const std::wstring bar = TestPath(L"cross_dir\\bar");
  const std::wstring src = TestPath(L"cross_dir\\foo\\hello.dat");
  const std::wstring dst = TestPath(L"cross_dir\\bar\\world.dat");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(foo.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(bar.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(src, "cross_dir_payload"));

  ASSERT_WIN32_TRUE(::MoveFileExW(src.c_str(), dst.c_str(), 0));

  EXPECT_TRUE(helpers::CheckFileNotFound(src));
  EXPECT_TRUE(helpers::CheckFileContents(dst, "cross_dir_payload"));

  EXPECT_WIN32_TRUE(::DeleteFileW(dst.c_str()));
  EXPECT_WIN32_TRUE(::RemoveDirectoryW(bar.c_str()));
  EXPECT_WIN32_TRUE(::RemoveDirectoryW(foo.c_str()));
  EXPECT_WIN32_TRUE(::RemoveDirectoryW(dir.c_str()));
}

// Spec: [MS-FSA] 2.1.5.15.12 -- case-only renames of files and directories
// update stored casing while preserving FileIndex and contents.
TEST_F(RenameMoveTest, CaseOnlyRenameFileAndDirectory) {
  REQUIRE_FS_CAPABILITY(FsCapability::kCasePreservedNames);

  // Case-only file rename with flags=0 and with MOVEFILE_REPLACE_EXISTING.
  {
    const std::wstring sub = TestPath(L"case_file_dir");
    const std::wstring p_low = TestPath(L"case_file_dir\\foo.dat");
    const std::wstring p_mix = TestPath(L"case_file_dir\\Foo.DAT");
    const std::wstring p_alt = TestPath(L"case_file_dir\\fOo.DaT");
    ASSERT_WIN32_TRUE(::CreateDirectoryW(sub.c_str(), nullptr));
    ASSERT_WIN32_OK(core::WriteFileContents(p_low, "case_data"));

    auto orig_idx = core::QueryPathFileIndex(p_low);
    ASSERT_WIN32_OK(orig_idx);

    ASSERT_WIN32_TRUE(::MoveFileExW(p_low.c_str(), p_mix.c_str(), 0));
    EXPECT_TRUE(helpers::CheckDirEntries(sub, {L".", L"..", L"Foo.DAT"}));

    {
      auto h = core::CreateWin32File(p_mix, GENERIC_READ, core::kShareAll,
                                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
      ASSERT_WIN32_OK(h);
      auto idx1 = core::GetFileIndex(h.value->get());
      ASSERT_WIN32_OK(idx1);
      EXPECT_EQ(*idx1.value, *orig_idx.value);

      auto fp1 = core::QueryFinalPath(h.value->get(),
                                      VOLUME_NAME_NONE | FILE_NAME_NORMALIZED);
      ASSERT_WIN32_OK(fp1);
      EXPECT_TRUE(fp1.value->ends_with(L"\\Foo.DAT"))
          << "Final path: " << core::WideToUtf8(*fp1.value);

      auto data = core::ReadAllBytes(h.value->get());
      ASSERT_WIN32_OK(data);
      EXPECT_EQ(*data.value, "case_data");
    }

    ASSERT_WIN32_TRUE(
        ::MoveFileExW(p_mix.c_str(), p_alt.c_str(), MOVEFILE_REPLACE_EXISTING));
    EXPECT_TRUE(helpers::CheckDirEntries(sub, {L".", L"..", L"fOo.DaT"}));

    {
      auto h = core::CreateWin32File(p_alt, GENERIC_READ, core::kShareAll,
                                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
      ASSERT_WIN32_OK(h);
      auto idx2 = core::GetFileIndex(h.value->get());
      ASSERT_WIN32_OK(idx2);
      EXPECT_EQ(*idx2.value, *orig_idx.value);

      auto fp2 = core::QueryFinalPath(h.value->get(),
                                      VOLUME_NAME_NONE | FILE_NAME_NORMALIZED);
      ASSERT_WIN32_OK(fp2);
      EXPECT_TRUE(fp2.value->ends_with(L"\\fOo.DaT"))
          << "Final path: " << core::WideToUtf8(*fp2.value);

      auto data = core::ReadAllBytes(h.value->get());
      ASSERT_WIN32_OK(data);
      EXPECT_EQ(*data.value, "case_data");
    }
  }

  // Case-only directory rename with flags=0 and with MOVEFILE_REPLACE_EXISTING.
  {
    const std::wstring parent = TestPath(L"case_dir_parent");
    const std::wstring d_low = TestPath(L"case_dir_parent\\sub");
    const std::wstring d_up = TestPath(L"case_dir_parent\\SUB");
    const std::wstring d_mix = TestPath(L"case_dir_parent\\Sub");
    ASSERT_WIN32_TRUE(::CreateDirectoryW(parent.c_str(), nullptr));
    ASSERT_WIN32_TRUE(::CreateDirectoryW(d_low.c_str(), nullptr));

    auto orig_idx = core::QueryPathFileIndex(d_low, /*backup_semantics=*/true);
    ASSERT_WIN32_OK(orig_idx);

    ASSERT_WIN32_TRUE(::MoveFileExW(d_low.c_str(), d_up.c_str(), 0));
    EXPECT_TRUE(helpers::CheckDirEntries(parent, {L".", L"..", L"SUB"}));

    {
      auto h =
          core::CreateWin32File(d_up, FILE_READ_ATTRIBUTES, core::kShareAll,
                                OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
      ASSERT_WIN32_OK(h);
      auto fp = core::QueryFinalPath(h.value->get(),
                                     VOLUME_NAME_NONE | FILE_NAME_NORMALIZED);
      ASSERT_WIN32_OK(fp);
      EXPECT_TRUE(fp.value->ends_with(L"\\SUB"))
          << "Final path: " << core::WideToUtf8(*fp.value);
    }

    ASSERT_WIN32_TRUE(
        ::MoveFileExW(d_up.c_str(), d_mix.c_str(), MOVEFILE_REPLACE_EXISTING));
    EXPECT_TRUE(helpers::CheckDirEntries(parent, {L".", L"..", L"Sub"}));

    {
      auto h =
          core::CreateWin32File(d_mix, FILE_READ_ATTRIBUTES, core::kShareAll,
                                OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
      ASSERT_WIN32_OK(h);
      auto idx2 = core::GetFileIndex(h.value->get());
      ASSERT_WIN32_OK(idx2);
      EXPECT_EQ(*idx2.value, *orig_idx.value);

      auto fp = core::QueryFinalPath(h.value->get(),
                                     VOLUME_NAME_NONE | FILE_NAME_NORMALIZED);
      ASSERT_WIN32_OK(fp);
      EXPECT_TRUE(fp.value->ends_with(L"\\Sub"))
          << "Final path: " << core::WideToUtf8(*fp.value);
    }
  }
}

// Spec: [MS-FSA] 2.1.5.15.12 -- same-directory and cross-directory renames
// preserve FileIndex, file attributes, and file data.
TEST_F(RenameMoveTest, RenamePreservesFileIndexAndData) {
  const std::wstring dir_a = TestPath(L"idx_dir_a");
  const std::wstring dir_b = TestPath(L"idx_dir_b");
  const std::wstring p1 = TestPath(L"idx_dir_a\\orig.dat");
  const std::wstring p2 = TestPath(L"idx_dir_a\\same_dir.dat");
  const std::wstring p3 = TestPath(L"idx_dir_b\\other_dir.dat");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir_a.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir_b.c_str(), nullptr));
  ASSERT_WIN32_OK(
      core::WriteFileContents(p1, "preserve_me_12345", FILE_ATTRIBUTE_HIDDEN));

  auto orig_idx = core::QueryPathFileIndex(p1);
  ASSERT_WIN32_OK(orig_idx);
  auto orig_attrs = core::QueryWin32Attributes(p1);
  ASSERT_WIN32_OK(orig_attrs);

  // Same-directory rename.
  ASSERT_WIN32_TRUE(::MoveFileExW(p1.c_str(), p2.c_str(), 0));
  EXPECT_TRUE(helpers::CheckFileNotFound(p1));
  auto idx2 = core::QueryPathFileIndex(p2);
  ASSERT_WIN32_OK(idx2);
  EXPECT_EQ(*idx2.value, *orig_idx.value);
  auto attrs2 = core::QueryWin32Attributes(p2);
  ASSERT_WIN32_OK(attrs2);
  EXPECT_EQ(MaskPolicyAttributes(*attrs2.value),
            MaskPolicyAttributes(*orig_attrs.value));
  EXPECT_TRUE(helpers::CheckFileContents(p2, "preserve_me_12345"));

  // Cross-directory move.
  ASSERT_WIN32_TRUE(::MoveFileExW(p2.c_str(), p3.c_str(), 0));
  EXPECT_TRUE(helpers::CheckFileNotFound(p2));
  auto idx3 = core::QueryPathFileIndex(p3);
  ASSERT_WIN32_OK(idx3);
  EXPECT_EQ(*idx3.value, *orig_idx.value);
  auto attrs3 = core::QueryWin32Attributes(p3);
  ASSERT_WIN32_OK(attrs3);
  EXPECT_EQ(MaskPolicyAttributes(*attrs3.value),
            MaskPolicyAttributes(*orig_attrs.value));
  EXPECT_TRUE(helpers::CheckFileContents(p3, "preserve_me_12345"));
}

// Spec: [MS-FSA] 2.1.5.15.12 -- a file open with FILE_SHARE_DELETE can be
// renamed while open, updating its final path and keeping the handle usable.
TEST_F(RenameMoveTest, RenameWhileOpenWithShareDelete) {
  const std::wstring src = TestPath(L"open_src.dat");
  const std::wstring dst = TestPath(L"open_dst.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(src, "hello"));

  auto h1 =
      core::CreateWin32File(src, GENERIC_READ | GENERIC_WRITE, core::kShareAll,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h1);

  ASSERT_WIN32_TRUE(::MoveFileExW(src.c_str(), dst.c_str(), 0));
  EXPECT_TRUE(helpers::CheckFileNotFound(src));

  auto fp = core::QueryFinalPath(h1.value->get(),
                                 VOLUME_NAME_NONE | FILE_NAME_NORMALIZED);
  ASSERT_WIN32_OK(fp);
  EXPECT_TRUE(fp.value->ends_with(L"\\open_dst.dat"))
      << "Final path: " << core::WideToUtf8(*fp.value);

  // Handle remains usable for read/write after rename.
  LARGE_INTEGER zero{};
  ASSERT_WIN32_TRUE(
      ::SetFilePointerEx(h1.value->get(), zero, nullptr, FILE_END));
  ASSERT_WIN32_OK(core::WriteAllBytes(h1.value->get(), "_world", 6));
  ASSERT_WIN32_TRUE(
      ::SetFilePointerEx(h1.value->get(), zero, nullptr, FILE_BEGIN));
  auto data = core::ReadAllBytes(h1.value->get());
  ASSERT_WIN32_OK(data);
  EXPECT_EQ(*data.value, "hello_world");

  h1.value->reset();
  EXPECT_TRUE(helpers::CheckFileContents(dst, "hello_world"));
}

// Spec: [MS-FSA] 2.1.5.1.2.2 & 2.1.5.15.12 -- an open handle lacking
// FILE_SHARE_DELETE blocks MoveFileExW with ERROR_SHARING_VIOLATION.
TEST_F(RenameMoveTest, RenameWhileOpenWithoutShareDeleteFails) {
  const std::wstring src = TestPath(L"noshare_src.dat");
  const std::wstring dst = TestPath(L"noshare_dst.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(src, "locked"));

  auto h1 = core::CreateWin32File(src, GENERIC_READ,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h1);

  EXPECT_WIN32_ERROR(::MoveFileExW(src.c_str(), dst.c_str(), 0),
                     ERROR_SHARING_VIOLATION);

  EXPECT_WIN32_OK(core::QueryWin32Attributes(src));
  EXPECT_TRUE(helpers::CheckFileNotFound(dst));

  h1.value->reset();
  EXPECT_WIN32_TRUE(::MoveFileExW(src.c_str(), dst.c_str(), 0));
}

// Spec: [MS-FSA] 2.1.5.15.12 -- renaming a directory with an open descendant
// file handle fails ERROR_ACCESS_DENIED until the descendant handle closes.
TEST_F(RenameMoveTest, RenameDirectoryWithOpenDescendantFails) {
  const std::wstring top = TestPath(L"desc_top");
  const std::wstring sub = TestPath(L"desc_top\\sub");
  const std::wstring child = TestPath(L"desc_top\\sub\\child.dat");
  const std::wstring renamed = TestPath(L"desc_top_renamed");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(top.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(sub.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(child, "descendant_data"));

  auto h_child = core::CreateWin32File(child, GENERIC_READ, core::kShareAll,
                                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_child);

  EXPECT_WIN32_ERROR(::MoveFileExW(top.c_str(), renamed.c_str(), 0),
                     ERROR_ACCESS_DENIED);
  EXPECT_WIN32_OK(core::QueryWin32Attributes(top));
  EXPECT_TRUE(helpers::CheckFileNotFound(renamed));

  h_child.value->reset();

  ASSERT_WIN32_TRUE(::MoveFileExW(top.c_str(), renamed.c_str(), 0));
  EXPECT_TRUE(helpers::CheckFileContents(
      TestPath(L"desc_top_renamed\\sub\\child.dat"), "descendant_data"));
}

// Spec: [MS-FSA] 2.1.5.15.12 -- moving a directory into itself or a descendant
// fails (ACCESS_DENIED / SHARING_VIOLATION, or INVALID_PARAMETER on 24H2+).
TEST_F(RenameMoveTest, RenameDirectoryIntoOwnSubtreeFails) {
  const std::wstring tree = TestPath(L"self_tree");
  const std::wstring sub = TestPath(L"self_tree\\sub");
  const std::wstring keep = TestPath(L"self_tree\\sub\\keep.dat");
  const std::wstring bad_deep = TestPath(L"self_tree\\sub\\moved");
  const std::wstring bad_direct = TestPath(L"self_tree\\moved");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(tree.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(sub.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(keep, "intact"));

  // On NTFS, moving a directory into a deeper descendant fails
  // ERROR_ACCESS_DENIED (open target-parent descendant), and moving into itself
  // as a direct child fails ERROR_SHARING_VIOLATION (Win10/Server 2022) or
  // ERROR_INVALID_PARAMETER (Win11 24H2/Server 2025, per [MS-FSA]
  // STATUS_INVALID_PARAMETER).
  //
  // OS-build threshold provenance: ERROR_SHARING_VIOLATION was observed on
  // Windows Server 2022 (build 20348) and ERROR_INVALID_PARAMETER on Windows
  // Server 2025 / Windows 11 24H2 (build 26100), the two NTFS hosts this suite
  // runs on in CI. The change is undocumented and builds in between (Windows 11
  // 21H2-23H2, 22000-22631) have not been measured; kBuildWin11_24H2 is the
  // lowest build on which the new status is confirmed. If a 22xxx host fails
  // here, lower the threshold rather than accepting both codes.
  EXPECT_WIN32_ERROR(::MoveFileExW(tree.c_str(), bad_deep.c_str(), 0),
                     ERROR_ACCESS_DENIED);
  const DWORD expected_direct_err =
      (Os().build >= core::kBuildWin11_24H2)
          ? static_cast<DWORD>(ERROR_INVALID_PARAMETER)
          : static_cast<DWORD>(ERROR_SHARING_VIOLATION);
  EXPECT_WIN32_ERROR(::MoveFileExW(tree.c_str(), bad_direct.c_str(), 0),
                     expected_direct_err);

  EXPECT_TRUE(helpers::CheckFileContents(keep, "intact"));
}

// Spec: [MS-FSA] 2.1.5.15.12 -- replacing an existing empty or non-empty
// directory with a regular file fails ERROR_ACCESS_DENIED.
TEST_F(RenameMoveTest, RenameFileOverExistingDirectoryFails) {
  const std::wstring file = TestPath(L"src_file.dat");
  const std::wstring existing_dir = TestPath(L"target_dir");
  const std::wstring inside = TestPath(L"target_dir\\inside.dat");
  const std::wstring empty_dir = TestPath(L"empty_target_dir");
  ASSERT_WIN32_OK(core::WriteFileContents(file, "file_bytes"));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(existing_dir.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(inside, "dir_child"));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(empty_dir.c_str(), nullptr));

  EXPECT_WIN32_ERROR(::MoveFileExW(file.c_str(), existing_dir.c_str(), 0),
                     ERROR_ALREADY_EXISTS);
  EXPECT_WIN32_ERROR(::MoveFileExW(file.c_str(), empty_dir.c_str(), 0),
                     ERROR_ALREADY_EXISTS);
  EXPECT_WIN32_ERROR(::MoveFileExW(file.c_str(), existing_dir.c_str(),
                                   MOVEFILE_REPLACE_EXISTING),
                     ERROR_ACCESS_DENIED);
  EXPECT_WIN32_ERROR(
      ::MoveFileExW(file.c_str(), empty_dir.c_str(), MOVEFILE_REPLACE_EXISTING),
      ERROR_ACCESS_DENIED);

  EXPECT_TRUE(helpers::CheckFileContents(file, "file_bytes"));
  EXPECT_TRUE(CheckIsDirectory(existing_dir));
  EXPECT_TRUE(helpers::CheckFileContents(inside, "dir_child"));
  EXPECT_TRUE(CheckIsDirectory(empty_dir));
  EXPECT_TRUE(helpers::CheckDirEntries(empty_dir, {L".", L".."}));
}

// Spec: [MS-FSA] 2.1.5.15.12 -- replacing a file with a directory fails if
// REPLACE_EXISTING is unset or target is READONLY, and succeeds when writable.
TEST_F(RenameMoveTest, RenameDirectoryOverExistingFileSemantics) {
  const std::wstring src_dir = TestPath(L"src_dir");
  const std::wstring dir_item = TestPath(L"src_dir\\item.dat");
  const std::wstring target_file = TestPath(L"existing_file.dat");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(src_dir.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(dir_item, "dir_item"));
  ASSERT_WIN32_OK(core::WriteFileContents(target_file, "file_stays"));
  auto src_idx = core::QueryPathFileIndex(src_dir, /*backup_semantics=*/true);
  ASSERT_WIN32_OK(src_idx);

  // Without MOVEFILE_REPLACE_EXISTING, colliding with an existing file fails
  // ERROR_ALREADY_EXISTS and leaves both intact.
  EXPECT_WIN32_ERROR(::MoveFileExW(src_dir.c_str(), target_file.c_str(), 0),
                     ERROR_ALREADY_EXISTS);
  EXPECT_TRUE(helpers::CheckFileContents(target_file, "file_stays"));
  EXPECT_TRUE(helpers::CheckFileContents(dir_item, "dir_item"));

  // Over a READONLY target file, even MOVEFILE_REPLACE_EXISTING fails
  // ERROR_ACCESS_DENIED.
  ASSERT_WIN32_TRUE(
      ::SetFileAttributesW(target_file.c_str(), FILE_ATTRIBUTE_READONLY));
  EXPECT_WIN32_ERROR(::MoveFileExW(src_dir.c_str(), target_file.c_str(),
                                   MOVEFILE_REPLACE_EXISTING),
                     ERROR_ACCESS_DENIED);
  EXPECT_TRUE(helpers::CheckFileContents(target_file, "file_stays"));
  EXPECT_TRUE(helpers::CheckFileContents(dir_item, "dir_item"));
  ASSERT_WIN32_TRUE(
      ::SetFileAttributesW(target_file.c_str(), FILE_ATTRIBUTE_NORMAL));

  // Per [MS-FSA] 2.1.5.15.12, NTFS allows replacing a writable regular file
  // with a directory when MOVEFILE_REPLACE_EXISTING is set.
  ASSERT_WIN32_TRUE(::MoveFileExW(src_dir.c_str(), target_file.c_str(),
                                  MOVEFILE_REPLACE_EXISTING));
  EXPECT_TRUE(helpers::CheckFileNotFound(src_dir));
  EXPECT_TRUE(CheckIsDirectory(target_file));
  auto moved_idx =
      core::QueryPathFileIndex(target_file, /*backup_semantics=*/true);
  ASSERT_WIN32_OK(moved_idx);
  EXPECT_EQ(*moved_idx.value, *src_idx.value);
  EXPECT_TRUE(
      helpers::CheckFileContents(target_file + L"\\item.dat", "dir_item"));
}

// Spec: [MS-FSA] 2.1.5.15.12 -- renaming a file to its own existing path is a
// no-op preserving FileIndex and data with or without REPLACE_EXISTING.
TEST_F(RenameMoveTest, RenameSameNameNoOp) {
  const std::wstring path = TestPath(L"same_name.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "same_content"));

  auto orig_idx = core::QueryPathFileIndex(path);
  ASSERT_WIN32_OK(orig_idx);

  ASSERT_WIN32_TRUE(::MoveFileExW(path.c_str(), path.c_str(), 0));
  auto idx1 = core::QueryPathFileIndex(path);
  ASSERT_WIN32_OK(idx1);
  EXPECT_EQ(*idx1.value, *orig_idx.value);
  EXPECT_TRUE(helpers::CheckFileContents(path, "same_content"));

  ASSERT_WIN32_TRUE(
      ::MoveFileExW(path.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING));
  auto idx2 = core::QueryPathFileIndex(path);
  ASSERT_WIN32_OK(idx2);
  EXPECT_EQ(*idx2.value, *orig_idx.value);
  EXPECT_TRUE(helpers::CheckFileContents(path, "same_content"));
}

// Spec: [MS-FSA] 2.1.5.15.12 / [MS-FSCC] 2.4.42 -- FileRenameInformation with
// non-null RootDirectory moves the file relative to that directory handle.
TEST_F(RenameMoveTest, NtFileRenameInfoRootDirectoryRelative) {
  const std::wstring src_dir = TestPath(L"nt_ren_src");
  const std::wstring dst_dir = TestPath(L"nt_ren_dst");
  const std::wstring src_file = TestPath(L"nt_ren_src\\item.dat");
  const std::wstring dst_file = TestPath(L"nt_ren_dst\\moved_rel.dat");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(src_dir.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dst_dir.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(src_file, "relative_rename_bytes"));

  auto orig_idx = core::QueryPathFileIndex(src_file);
  ASSERT_WIN32_OK(orig_idx);

  auto h_dst_dir = core::CreateWin32File(
      dst_dir,
      FILE_ADD_FILE | FILE_LIST_DIRECTORY | FILE_TRAVERSE | SYNCHRONIZE,
      core::kShareAll, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  ASSERT_WIN32_OK(h_dst_dir);

  auto h_src =
      core::CreateWin32File(src_file, DELETE | SYNCHRONIZE, core::kShareAll,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_src);

  auto ren = core::SetRenameInfo(h_src.value->get(), L"moved_rel.dat",
                                 h_dst_dir.value->get(),
                                 /*replace_if_exists=*/false);
  ASSERT_NT_STATUS(ren.status, STATUS_SUCCESS);

  h_src.value->reset();
  h_dst_dir.value->reset();

  EXPECT_TRUE(helpers::CheckFileNotFound(src_file));

  auto dst_idx = core::QueryPathFileIndex(dst_file);
  ASSERT_WIN32_OK(dst_idx);
  EXPECT_EQ(*dst_idx.value, *orig_idx.value);
  EXPECT_TRUE(helpers::CheckFileContents(dst_file, "relative_rename_bytes"));
}

// Spec: [MS-FSA] 2.1.5.15.12 / [MS-FSCC] 2.4.42 -- FileRenameInformation with
// RootDirectory == NULL and a bare filename renames a file or directory within
// its existing parent directory, preserving FileIndex and contents.
TEST_F(RenameMoveTest, NtFileRenameInfoBareFilenameSameDir) {
  const std::wstring parent = TestPath(L"bare_ren_parent");
  const std::wstring src_file = TestPath(L"bare_ren_parent\\orig.dat");
  const std::wstring dst_file = TestPath(L"bare_ren_parent\\renamed.dat");
  const std::wstring src_dir = TestPath(L"bare_ren_parent\\orig_dir");
  const std::wstring dst_dir = TestPath(L"bare_ren_parent\\renamed_dir");
  const std::wstring src_child =
      TestPath(L"bare_ren_parent\\orig_dir\\child.dat");
  const std::wstring dst_child =
      TestPath(L"bare_ren_parent\\renamed_dir\\child.dat");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(parent.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(src_file, "bare_file_payload"));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(src_dir.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(src_child, "bare_dir_child"));

  auto file_idx = core::QueryPathFileIndex(src_file);
  auto dir_idx = core::QueryPathFileIndex(src_dir, /*backup_semantics=*/true);
  ASSERT_WIN32_OK(file_idx);
  ASSERT_WIN32_OK(dir_idx);

  {
    auto h_file =
        core::CreateWin32File(src_file, DELETE | SYNCHRONIZE, core::kShareAll,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h_file);
    auto ren = core::SetRenameInfo(h_file.value->get(), L"renamed.dat",
                                   /*root_dir=*/nullptr,
                                   /*replace_if_exists=*/false);
    ASSERT_NT_STATUS(ren.status, STATUS_SUCCESS);
  }
  EXPECT_TRUE(helpers::CheckFileNotFound(src_file));
  EXPECT_TRUE(helpers::CheckFileContents(dst_file, "bare_file_payload"));
  auto new_file_idx = core::QueryPathFileIndex(dst_file);
  ASSERT_WIN32_OK(new_file_idx);
  EXPECT_EQ(*new_file_idx.value, *file_idx.value);

  {
    auto h_dir =
        core::CreateWin32File(src_dir, DELETE | SYNCHRONIZE, core::kShareAll,
                              OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    ASSERT_WIN32_OK(h_dir);
    auto ren = core::SetRenameInfo(h_dir.value->get(), L"renamed_dir",
                                   /*root_dir=*/nullptr,
                                   /*replace_if_exists=*/false);
    ASSERT_NT_STATUS(ren.status, STATUS_SUCCESS);
  }
  EXPECT_TRUE(helpers::CheckFileNotFound(src_dir));
  EXPECT_TRUE(CheckIsDirectory(dst_dir));
  EXPECT_TRUE(helpers::CheckFileContents(dst_child, "bare_dir_child"));
  auto new_dir_idx =
      core::QueryPathFileIndex(dst_dir, /*backup_semantics=*/true);
  ASSERT_WIN32_OK(new_dir_idx);
  EXPECT_EQ(*new_dir_idx.value, *dir_idx.value);
}

// Spec: [MS-FSA] 2.1.5.15.12 / [MS-FSCC] 2.4.42 -- non-POSIX rename with
// ReplaceIfExists=TRUE fails STATUS_ACCESS_DENIED when target is open.
TEST_F(RenameMoveTest, FileRenameInfoReplaceOpenTargetNonPosixFails) {
  const std::wstring src = TestPath(L"nonposix_src.dat");
  const std::wstring dst = TestPath(L"nonposix_dst.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(src, "new_payload"));
  ASSERT_WIN32_OK(core::WriteFileContents(dst, "old_payload"));

  auto h_target = core::CreateWin32File(dst, GENERIC_READ, core::kShareAll,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_target);

  auto h_src = core::CreateWin32File(src, DELETE | SYNCHRONIZE, core::kShareAll,
                                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_src);

  auto ren =
      core::SetRenameInfo(h_src.value->get(), TestNtPath(L"nonposix_dst.dat"),
                          nullptr, /*replace_if_exists=*/true);
  EXPECT_NT_STATUS(ren.status, STATUS_ACCESS_DENIED);

  h_src.value->reset();
  h_target.value->reset();

  EXPECT_TRUE(helpers::CheckFileContents(src, "new_payload"));
  EXPECT_TRUE(helpers::CheckFileContents(dst, "old_payload"));
}

// Spec: [MS-FSA] 2.1.5.15.12 / [MS-FSCC] 2.4.43 (Win10 1709+) -- POSIX rename
// replaces an open target while its existing handle retains original bytes.
TEST_F(RenameMoveTest, FileRenameInfoExPosixReplaceOpenTarget) {
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1709);
  REQUIRE_FS_CAPABILITY(FsCapability::kPosixUnlinkRename);

  const std::wstring src = TestPath(L"posix_ren_src.dat");
  const std::wstring dst = TestPath(L"posix_ren_dst.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(src, "replacement_bytes"));
  ASSERT_WIN32_OK(core::WriteFileContents(dst, "original_open_bytes"));

  auto h_target = core::CreateWin32File(dst, GENERIC_READ, core::kShareAll,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_target);
  auto orig_idx = core::GetFileIndex(h_target.value->get());
  ASSERT_WIN32_OK(orig_idx);

  auto h_src = core::CreateWin32File(
      src, DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE, core::kShareAll,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_src);
  auto src_idx = core::GetFileIndex(h_src.value->get());
  ASSERT_WIN32_OK(src_idx);

  auto ren = core::SetRenameInfoEx(
      h_src.value->get(), TestNtPath(L"posix_ren_dst.dat"), nullptr,
      nt::kFileRenameReplaceIfExists | nt::kFileRenamePosixSemantics);
  ASSERT_NT_STATUS(ren.status, STATUS_SUCCESS);
  h_src.value->reset();

  EXPECT_TRUE(helpers::CheckFileNotFound(src));

  // New opens observe replacement bytes and source FileIndex.
  auto new_idx = core::QueryPathFileIndex(dst);
  ASSERT_WIN32_OK(new_idx);
  EXPECT_EQ(*new_idx.value, *src_idx.value);
  EXPECT_NE(*new_idx.value, *orig_idx.value);
  EXPECT_TRUE(helpers::CheckFileContents(dst, "replacement_bytes"));

  // Already-open handle to replaced target still reads original bytes.
  auto old_data = core::ReadAllBytes(h_target.value->get());
  ASSERT_WIN32_OK(old_data);
  EXPECT_EQ(*old_data.value, "original_open_bytes");

  h_target.value->reset();
  EXPECT_TRUE(helpers::CheckFileContents(dst, "replacement_bytes"));
}

// Spec: [MS-FSA] 2.1.5.15.12 / [MS-FSCC] 2.4.43 (Win10 1809+) --
// FileRenameInformationEx with FILE_RENAME_REPLACE_IF_EXISTS alone rejects a
// READONLY target with STATUS_ACCESS_DENIED and leaves both files intact.
TEST_F(RenameMoveTest, FileRenameInfoExReplaceReadOnlyWithoutIgnoreFails) {
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1809);

  const std::wstring src = TestPath(L"no_ign_ro_src.dat");
  const std::wstring dst = TestPath(L"no_ign_ro_dst.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(src, "keep_source_bytes"));
  ASSERT_WIN32_OK(
      core::WriteFileContents(dst, "readonly_old", FILE_ATTRIBUTE_READONLY));

  auto h_src = core::CreateWin32File(src, DELETE | SYNCHRONIZE, core::kShareAll,
                                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_src);

  auto fail_ren = core::SetRenameInfoEx(
      h_src.value->get(), TestNtPath(L"no_ign_ro_dst.dat"), nullptr,
      nt::kFileRenameReplaceIfExists);
  EXPECT_NT_STATUS(fail_ren.status, STATUS_ACCESS_DENIED);
  h_src.value->reset();

  EXPECT_TRUE(helpers::CheckFileContents(src, "keep_source_bytes"));
  EXPECT_TRUE(helpers::CheckFileContents(dst, "readonly_old"));
  auto dst_attrs = core::QueryWin32Attributes(dst);
  ASSERT_WIN32_OK(dst_attrs);
  EXPECT_NE(*dst_attrs.value & FILE_ATTRIBUTE_READONLY, 0u);
}

// Spec: [MS-FSA] 2.1.5.15.12 / [MS-FSCC] 2.4.43 (Win10 1809+) --
// FILE_RENAME_IGNORE_READONLY_ATTRIBUTE replaces a READONLY target directly,
// transferring the source FileIndex and not inheriting FILE_ATTRIBUTE_READONLY.
TEST_F(RenameMoveTest, FileRenameInfoExIgnoreReadOnlyTarget) {
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1809);

  const std::wstring src = TestPath(L"ign_ro_src.dat");
  const std::wstring dst = TestPath(L"ign_ro_dst.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(src, "overwrite_ro_bytes"));
  ASSERT_WIN32_OK(
      core::WriteFileContents(dst, "readonly_old", FILE_ATTRIBUTE_READONLY));
  auto src_idx = core::QueryPathFileIndex(src);
  ASSERT_WIN32_OK(src_idx);

  auto h_src = core::CreateWin32File(src, DELETE | SYNCHRONIZE, core::kShareAll,
                                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_src);

  // FILE_RENAME_IGNORE_READONLY_ATTRIBUTE alone (without
  // FILE_RENAME_REPLACE_IF_EXISTS) must still fail with a name collision.
  auto collide_ren =
      core::SetRenameInfoEx(h_src.value->get(), TestNtPath(L"ign_ro_dst.dat"),
                            nullptr, nt::kFileRenameIgnoreReadonlyAttribute);
  EXPECT_NT_STATUS(collide_ren.status, STATUS_OBJECT_NAME_COLLISION);
  EXPECT_TRUE(helpers::CheckFileContents(dst, "readonly_old"));

  auto ok_ren = core::SetRenameInfoEx(
      h_src.value->get(), TestNtPath(L"ign_ro_dst.dat"), nullptr,
      nt::kFileRenameReplaceIfExists | nt::kFileRenameIgnoreReadonlyAttribute);
  ASSERT_NT_STATUS(ok_ren.status, STATUS_SUCCESS);
  h_src.value->reset();

  EXPECT_TRUE(helpers::CheckFileNotFound(src));
  EXPECT_TRUE(helpers::CheckFileContents(dst, "overwrite_ro_bytes"));
  auto dst_idx = core::QueryPathFileIndex(dst);
  ASSERT_WIN32_OK(dst_idx);
  EXPECT_EQ(*dst_idx.value, *src_idx.value);
  auto dst_attrs = core::QueryWin32Attributes(dst);
  ASSERT_WIN32_OK(dst_attrs);
  EXPECT_EQ(*dst_attrs.value & FILE_ATTRIBUTE_READONLY, 0u);
}

// Spec: WDK FILE_RENAME_INFORMATION / [MS-FSCC] 2.4.43 (Win10 1809+) --
// replacing a READONLY target with FILE_RENAME_IGNORE_READONLY_ATTRIBUTE
// requires FILE_WRITE_ATTRIBUTES on the replaced target; replacing a writable
// target with the same DACL succeeds, and restoring FILE_WRITE_ATTRIBUTES lets
// the READONLY replacement succeed.
TEST_F(RenameMoveTest, FileRenameInfoExIgnoreReadOnlyRequiresWriteAttributes) {
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1809);
  REQUIRE_FS_CAPABILITY(FsCapability::kPersistentAcls);

  static_assert((FILE_ALL_ACCESS &
                 ~static_cast<DWORD>(FILE_WRITE_ATTRIBUTES)) == 0x001F00FFUL);
  constexpr wchar_t kDenyWriteAttrsSddl[] =
      L"D:P(D;;0x00000100;;;WD)(A;;0x001F00FF;;;WD)";
  constexpr ULONG kReplaceIgnoreRo =
      nt::kFileRenameReplaceIfExists | nt::kFileRenameIgnoreReadonlyAttribute;

  const std::wstring src = TestPath(L"ign_ro_acl_src.dat");
  const std::wstring ro_dst = TestPath(L"ign_ro_acl_dst.dat");
  const std::wstring nt_ro_dst = TestNtPath(L"ign_ro_acl_dst.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(src, "new_ro_bytes"));
  ASSERT_WIN32_OK(
      core::WriteFileContents(ro_dst, "old_ro_bytes", FILE_ATTRIBUTE_READONLY));
  PathCleanupGuard ro_guard(ro_dst, /*restore_dacl=*/true);

  ASSERT_WIN32_OK(core::SetFileSddl(ro_dst, DACL_SECURITY_INFORMATION,
                                    kDenyWriteAttrsSddl));

  auto denied = OpenAndRenameEx(src, nt_ro_dst, kReplaceIgnoreRo);
  ASSERT_WIN32_OK(denied);
  EXPECT_NT_STATUS(*denied.value, STATUS_ACCESS_DENIED);
  EXPECT_TRUE(helpers::CheckFileContents(src, "new_ro_bytes"));
  EXPECT_TRUE(helpers::CheckFileContents(ro_dst, "old_ro_bytes"));
  auto ro_attrs = core::QueryWin32Attributes(ro_dst);
  ASSERT_WIN32_OK(ro_attrs);
  EXPECT_NE(*ro_attrs.value & FILE_ATTRIBUTE_READONLY, 0UL);

  // Control: a non-READONLY target with the same deny-FILE_WRITE_ATTRIBUTES
  // DACL is still replaceable because FILE_ATTRIBUTE_READONLY is not bypassed.
  const std::wstring rw_src = TestPath(L"ign_rw_acl_src.dat");
  const std::wstring rw_dst = TestPath(L"ign_rw_acl_dst.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(rw_src, "new_rw_bytes"));
  ASSERT_WIN32_OK(core::WriteFileContents(rw_dst, "old_rw_bytes"));
  PathCleanupGuard rw_guard(rw_dst, /*restore_dacl=*/true);
  ASSERT_WIN32_OK(core::SetFileSddl(rw_dst, DACL_SECURITY_INFORMATION,
                                    kDenyWriteAttrsSddl));

  auto rw_ok = OpenAndRenameEx(rw_src, TestNtPath(L"ign_rw_acl_dst.dat"),
                               kReplaceIgnoreRo);
  ASSERT_WIN32_OK(rw_ok);
  ASSERT_NT_STATUS(*rw_ok.value, STATUS_SUCCESS);
  rw_guard.armed = false;
  EXPECT_TRUE(helpers::CheckFileNotFound(rw_src));
  EXPECT_TRUE(helpers::CheckFileContents(rw_dst, "new_rw_bytes"));

  // Restoring FILE_WRITE_ATTRIBUTES on the READONLY target allows replacement.
  ASSERT_WIN32_OK(
      core::SetFileSddl(ro_dst, DACL_SECURITY_INFORMATION, L"D:P(A;;FA;;;WD)"));
  auto allowed = OpenAndRenameEx(src, nt_ro_dst, kReplaceIgnoreRo);
  ASSERT_WIN32_OK(allowed);
  ASSERT_NT_STATUS(*allowed.value, STATUS_SUCCESS);
  ro_guard.armed = false;
  EXPECT_TRUE(helpers::CheckFileNotFound(src));
  EXPECT_TRUE(helpers::CheckFileContents(ro_dst, "new_ro_bytes"));
}

// Spec: [MS-FSA] 2.1.5.15.12 -- moving a non-empty directory subtree across
// parents preserves all descendant FileIndex values and file contents.
TEST_F(RenameMoveTest, MoveNonEmptyDirectorySubtreeAcrossParents) {
  const std::wstring parent_a = TestPath(L"sub_parent_a");
  const std::wstring parent_b = TestPath(L"sub_parent_b");
  const std::wstring tree = TestPath(L"sub_parent_a\\tree");
  const std::wstring nested = TestPath(L"sub_parent_a\\tree\\nested");
  const std::wstring root_file = TestPath(L"sub_parent_a\\tree\\root.dat");
  const std::wstring deep_file =
      TestPath(L"sub_parent_a\\tree\\nested\\deep.dat");

  ASSERT_WIN32_TRUE(::CreateDirectoryW(parent_a.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(parent_b.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(tree.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(nested.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(root_file, "root_payload"));
  ASSERT_WIN32_OK(core::WriteFileContents(deep_file, "deep_payload"));

  auto idx_tree = core::QueryPathFileIndex(tree, /*backup_semantics=*/true);
  auto idx_nested = core::QueryPathFileIndex(nested, /*backup_semantics=*/true);
  auto idx_root = core::QueryPathFileIndex(root_file);
  auto idx_deep = core::QueryPathFileIndex(deep_file);
  ASSERT_WIN32_OK(idx_tree);
  ASSERT_WIN32_OK(idx_nested);
  ASSERT_WIN32_OK(idx_root);
  ASSERT_WIN32_OK(idx_deep);

  const std::wstring moved_tree = TestPath(L"sub_parent_b\\moved_tree");
  const std::wstring moved_nested =
      TestPath(L"sub_parent_b\\moved_tree\\nested");
  const std::wstring moved_root =
      TestPath(L"sub_parent_b\\moved_tree\\root.dat");
  const std::wstring moved_deep =
      TestPath(L"sub_parent_b\\moved_tree\\nested\\deep.dat");

  ASSERT_WIN32_TRUE(::MoveFileExW(tree.c_str(), moved_tree.c_str(), 0));

  EXPECT_TRUE(helpers::CheckFileNotFound(tree));
  EXPECT_TRUE(helpers::CheckDirEntries(parent_a, {L".", L".."}));
  EXPECT_TRUE(helpers::CheckDirEntries(parent_b, {L".", L"..", L"moved_tree"}));
  EXPECT_TRUE(helpers::CheckFileContents(moved_root, "root_payload"));
  EXPECT_TRUE(helpers::CheckFileContents(moved_deep, "deep_payload"));

  auto new_idx_tree =
      core::QueryPathFileIndex(moved_tree, /*backup_semantics=*/true);
  auto new_idx_nested =
      core::QueryPathFileIndex(moved_nested, /*backup_semantics=*/true);
  auto new_idx_root = core::QueryPathFileIndex(moved_root);
  auto new_idx_deep = core::QueryPathFileIndex(moved_deep);
  ASSERT_WIN32_OK(new_idx_tree);
  ASSERT_WIN32_OK(new_idx_nested);
  ASSERT_WIN32_OK(new_idx_root);
  ASSERT_WIN32_OK(new_idx_deep);
  EXPECT_EQ(*new_idx_tree.value, *idx_tree.value);
  EXPECT_EQ(*new_idx_nested.value, *idx_nested.value);
  EXPECT_EQ(*new_idx_root.value, *idx_root.value);
  EXPECT_EQ(*new_idx_deep.value, *idx_deep.value);
}

// Spec: [MS-FSA] 2.1.5.15.12 -- an open handle on a directory blocks rename
// without FILE_SHARE_DELETE and tracks the new path with FILE_SHARE_DELETE.
TEST_F(RenameMoveTest, RenameDirectoryWhileDirectoryHandleOpen) {
  const std::wstring dir = TestPath(L"dir_self_open");
  const std::wstring child = TestPath(L"dir_self_open\\child.dat");
  const std::wstring dst1 = TestPath(L"dir_self_blocked");
  const std::wstring dst2 = TestPath(L"dir_self_moved");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(child, "still_here"));

  // Open handle on directory itself WITHOUT FILE_SHARE_DELETE blocks rename.
  {
    auto h_locked =
        core::CreateWin32File(dir, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING,
                              FILE_FLAG_BACKUP_SEMANTICS);
    ASSERT_WIN32_OK(h_locked);

    EXPECT_WIN32_ERROR(::MoveFileExW(dir.c_str(), dst1.c_str(), 0),
                       ERROR_SHARING_VIOLATION);
  }

  // Open handle on directory itself WITH FILE_SHARE_DELETE allows rename.
  {
    auto h_shared = core::CreateWin32File(
        dir, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, core::kShareAll,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    ASSERT_WIN32_OK(h_shared);

    ASSERT_WIN32_TRUE(::MoveFileExW(dir.c_str(), dst2.c_str(), 0));

    auto fp = core::QueryFinalPath(h_shared.value->get(),
                                   VOLUME_NAME_NONE | FILE_NAME_NORMALIZED);
    ASSERT_WIN32_OK(fp);
    EXPECT_TRUE(fp.value->ends_with(L"\\dir_self_moved"))
        << "Final path: " << core::WideToUtf8(*fp.value);
  }

  EXPECT_TRUE(helpers::CheckFileNotFound(dir));
  EXPECT_TRUE(helpers::CheckFileContents(TestPath(L"dir_self_moved\\child.dat"),
                                         "still_here"));
}

// Spec: [MS-FSA] 2.1.5.15.12 -- renaming a delete-pending file fails via Win32
// (ERROR_ACCESS_DENIED) and NT FileRenameInformation (STATUS_ACCESS_DENIED).
TEST_F(RenameMoveTest, RenameDeletePendingFileFails) {
  const std::wstring src = TestPath(L"del_pend_src.dat");
  const std::wstring dst_a = TestPath(L"del_pend_dst_a.dat");
  const std::wstring dst_b = TestPath(L"del_pend_dst_b.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(src, "doomed"));

  auto h1 = core::CreateWin32File(src, DELETE | SYNCHRONIZE, core::kShareAll,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h1);

  auto disp = core::SetDisposition(h1.value->get(), /*delete_file=*/true);
  ASSERT_NT_STATUS(disp.status, STATUS_SUCCESS);

  EXPECT_WIN32_ERROR(::MoveFileExW(src.c_str(), dst_a.c_str(), 0),
                     ERROR_ACCESS_DENIED);

  auto nt_ren = core::SetRenameInfo(
      h1.value->get(), TestNtPath(L"del_pend_dst_b.dat"), nullptr, false);
  EXPECT_NT_STATUS(nt_ren.status, STATUS_ACCESS_DENIED);

  h1.value->reset();

  EXPECT_TRUE(helpers::CheckFileNotFound(src));
  EXPECT_TRUE(helpers::CheckFileNotFound(dst_a));
  EXPECT_TRUE(helpers::CheckFileNotFound(dst_b));
}

// Spec: [MS-FSA] 2.1.5.15.12 / [MS-FSCC] 2.4.7 -- a cross-directory move
// updates LastWriteTime of both the source and the target parent directory.
TEST_F(RenameMoveTest, RenameUpdatesBothParentDirLastWriteTimes) {
  BackdatedRenameLayout layout;
  ASSERT_TRUE(PrepareBackdatedCrossDirRename(
      TestPath(L"ts_parent_src"), TestPath(L"ts_parent_dst"), &layout));

  auto pre_src_parent = helpers::QueryPathBasicInfo(layout.src_parent);
  ASSERT_TRUE(pre_src_parent) << pre_src_parent.Describe();
  ASSERT_EQ(pre_src_parent.value->last_write_time.QuadPart, layout.backdate);
  auto pre_dst_parent = helpers::QueryPathBasicInfo(layout.dst_parent);
  ASSERT_TRUE(pre_dst_parent) << pre_dst_parent.Describe();
  ASSERT_EQ(pre_dst_parent.value->last_write_time.QuadPart, layout.backdate);

  ASSERT_WIN32_TRUE(
      ::MoveFileExW(layout.src_file.c_str(), layout.dst_file.c_str(), 0));

  auto post_src_parent = helpers::QueryPathBasicInfo(layout.src_parent);
  ASSERT_TRUE(post_src_parent) << post_src_parent.Describe();
  EXPECT_GT(post_src_parent.value->last_write_time.QuadPart, layout.backdate);

  auto post_dst_parent = helpers::QueryPathBasicInfo(layout.dst_parent);
  ASSERT_TRUE(post_dst_parent) << post_dst_parent.Describe();
  EXPECT_GT(post_dst_parent.value->last_write_time.QuadPart, layout.backdate);
}

// Spec: [MS-FSA] 2.1.5.15.12 / [MS-FSCC] 2.4.7 -- renaming a file updates its
// ChangeTime.
TEST_F(RenameMoveTest, RenameUpdatesFileChangeTime) {
  BackdatedRenameLayout layout;
  ASSERT_TRUE(PrepareBackdatedCrossDirRename(
      TestPath(L"ts_change_src"), TestPath(L"ts_change_dst"), &layout));

  auto pre_file = helpers::QueryPathBasicInfo(layout.src_file);
  ASSERT_TRUE(pre_file) << pre_file.Describe();
  ASSERT_EQ(pre_file.value->change_time.QuadPart, layout.backdate);

  ASSERT_WIN32_TRUE(
      ::MoveFileExW(layout.src_file.c_str(), layout.dst_file.c_str(), 0));

  auto post_file = helpers::QueryPathBasicInfo(layout.dst_file);
  ASSERT_TRUE(post_file) << post_file.Describe();
  EXPECT_GT(post_file.value->change_time.QuadPart, layout.backdate);
}

// Spec: [MS-FSA] 2.1.5.15.12 / [MS-FSCC] 2.4.7 -- renaming a file preserves
// its CreationTime and LastWriteTime.
TEST_F(RenameMoveTest, RenamePreservesFileCreationAndLastWriteTimes) {
  BackdatedRenameLayout layout;
  ASSERT_TRUE(PrepareBackdatedCrossDirRename(
      TestPath(L"ts_keep_src"), TestPath(L"ts_keep_dst"), &layout));

  auto pre_file = helpers::QueryPathBasicInfo(layout.src_file);
  ASSERT_TRUE(pre_file) << pre_file.Describe();
  ASSERT_EQ(pre_file.value->last_write_time.QuadPart, layout.backdate);
  ASSERT_EQ(pre_file.value->creation_time.QuadPart, layout.backdate);

  ASSERT_WIN32_TRUE(
      ::MoveFileExW(layout.src_file.c_str(), layout.dst_file.c_str(), 0));

  auto post_file = helpers::QueryPathBasicInfo(layout.dst_file);
  ASSERT_TRUE(post_file) << post_file.Describe();
  EXPECT_EQ(post_file.value->last_write_time.QuadPart, layout.backdate);
  EXPECT_EQ(post_file.value->creation_time.QuadPart, layout.backdate);
}

namespace {

void MapWritableAndCloseHandle(const std::wstring &target,
                               core::UniqueHandle *map_out,
                               core::UniqueViewOfFile *view_out) {
  auto h_target = core::CreateWin32File(target, GENERIC_READ | GENERIC_WRITE,
                                        core::kShareAll, OPEN_EXISTING,
                                        FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_target);

  ::SetLastError(ERROR_SUCCESS);
  core::UniqueHandle h_map(::CreateFileMappingW(h_target.value->get(), nullptr,
                                                PAGE_READWRITE, 0, 0, nullptr));
  const DWORD map_err = ::GetLastError();
  ASSERT_TRUE(h_map.valid()) << core::FormatWin32Error(map_err);

  ::SetLastError(ERROR_SUCCESS);
  core::UniqueViewOfFile view(
      ::MapViewOfFile(h_map.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0));
  const DWORD view_err = ::GetLastError();
  ASSERT_TRUE(view) << core::FormatWin32Error(view_err);

  // Close file handle so only the active data-mapped view pins the old target.
  h_target.value->reset();
  *map_out = std::move(h_map);
  *view_out = std::move(view);
}

}  // namespace

// Spec: Win32 MoveFileExW / [MS-FSA] 2.1.5.15.12 -- replacing a data-mapped
// target with no open file handles succeeds and transfers the source FileIndex
// and bytes to target (displaced-view read isolation is tested separately in
// RenameOverDataMappedTargetPreservesMappedView).
TEST_F(RenameMoveTest, RenameOverDataMappedTargetSucceeds) {
  const std::wstring src = TestPath(L"map_ren_ok_src.dat");
  const std::wstring target = TestPath(L"map_ren_ok_target.dat");
  const std::string src_bytes = "replacement_content";
  const std::string tgt_bytes = "mapped_target_content";
  ASSERT_WIN32_OK(core::WriteFileContents(src, src_bytes));
  ASSERT_WIN32_OK(core::WriteFileContents(target, tgt_bytes));
  auto src_idx = core::QueryPathFileIndex(src);
  ASSERT_WIN32_OK(src_idx);

  // Declare h_map before view so RAII unmaps view before closing h_map.
  core::UniqueHandle h_map;
  core::UniqueViewOfFile view;
  ASSERT_NO_FATAL_FAILURE(MapWritableAndCloseHandle(target, &h_map, &view));

  ASSERT_WIN32_TRUE(
      ::MoveFileExW(src.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING));

  EXPECT_TRUE(helpers::CheckFileNotFound(src));
  EXPECT_TRUE(helpers::CheckFileContents(target, src_bytes));
  auto dst_idx = core::QueryPathFileIndex(target);
  ASSERT_WIN32_OK(dst_idx);
  EXPECT_EQ(*dst_idx.value, *src_idx.value);
}

// Spec: Win32 MoveFileExW / [MS-FSA] 2.1.5.15.12 -- replacing a data-mapped
// target with no open file handles keeps the displaced view reading old bytes.
TEST_F(RenameMoveTest, RenameOverDataMappedTargetPreservesMappedView) {
  const std::wstring src = TestPath(L"map_ren_src.dat");
  const std::wstring target = TestPath(L"map_ren_target.dat");
  const std::string src_bytes = "replacement_content";
  const std::string tgt_bytes = "mapped_target_content";
  ASSERT_WIN32_OK(core::WriteFileContents(src, src_bytes));
  ASSERT_WIN32_OK(core::WriteFileContents(target, tgt_bytes));

  // Declare h_map before view so RAII unmaps view before closing h_map.
  core::UniqueHandle h_map;
  core::UniqueViewOfFile view;
  ASSERT_NO_FATAL_FAILURE(MapWritableAndCloseHandle(target, &h_map, &view));

  ASSERT_WIN32_TRUE(
      ::MoveFileExW(src.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING));

  const std::string mapped_bytes(static_cast<const char *>(view.get()),
                                 tgt_bytes.size());
  EXPECT_EQ(mapped_bytes, tgt_bytes);
}

// Spec: Win32 ReplaceFileW -- atomically swaps replacement over target, writes
// old target content to backup, and preserves the target's CreationTime.
TEST_F(RenameMoveTest, ReplaceFileWAtomicSwapPreservesCreationTimeAndBackup) {
  const std::wstring target = TestPath(L"replace_target.dat");
  const std::wstring replacement = TestPath(L"replace_new.dat");
  const std::wstring backup = TestPath(L"replace_backup.dat");

  ASSERT_WIN32_OK(core::WriteFileContents(target, "original_target_v1"));
  ASSERT_WIN32_OK(core::WriteFileContents(replacement, "new_replacement_v2"));

  const int64_t orig_ctime = core::MakeUtcFileTimeInt64(2020, 1, 1);
  const int64_t repl_ctime = core::MakeUtcFileTimeInt64(2021, 6, 15, 12, 0, 0);
  ASSERT_TRUE(fstest::BackdateAllTimes(target, orig_ctime));
  ASSERT_TRUE(fstest::BackdateAllTimes(replacement, repl_ctime));

  ASSERT_WIN32_TRUE(::ReplaceFileW(target.c_str(), replacement.c_str(),
                                   backup.c_str(), 0, nullptr, nullptr));

  EXPECT_TRUE(helpers::CheckFileNotFound(replacement));
  EXPECT_TRUE(helpers::CheckFileContents(target, "new_replacement_v2"));
  EXPECT_TRUE(helpers::CheckFileContents(backup, "original_target_v1"));

  auto target_info = helpers::QueryPathBasicInfo(target);
  ASSERT_TRUE(target_info) << target_info.Describe();
  EXPECT_EQ(target_info.value->creation_time.QuadPart, orig_ctime);
}

// Spec: [MS-FSA] 2.1.5.15.12 & directory enumeration -- concurrent MoveFileExW
// renames and FindFirstFile/FindNextFile scans yield no errors or duplicates.
TEST_F(RenameMoveTest, ConcurrentRenameAndEnumerateStress) {
  const std::wstring sub = TestPath(L"concurrent_ren_enum");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(sub.c_str(), nullptr));

  const std::wstring w0_a = TestPath(L"concurrent_ren_enum\\ren_w0_a.dat");
  const std::wstring w0_b = TestPath(L"concurrent_ren_enum\\ren_w0_b.dat");
  const std::wstring w1_a = TestPath(L"concurrent_ren_enum\\ren_w1_a.dat");
  const std::wstring w1_b = TestPath(L"concurrent_ren_enum\\ren_w1_b.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(w0_a, "w0_payload"));
  ASSERT_WIN32_OK(core::WriteFileContents(w1_a, "w1_payload"));
  auto init_id0 = core::QueryPathFileIndex(w0_a);
  auto init_id1 = core::QueryPathFileIndex(w1_a);
  ASSERT_WIN32_OK(init_id0);
  ASSERT_WIN32_OK(init_id1);

  // All worker state is heap-allocated and co-owned by each ScopedThread, so a
  // worker that is still running after a Join() timeout keeps its context (and
  // the start event) alive instead of reading this stack frame.
  auto shared = std::make_shared<RenameEnumStressShared>();
  ::SetLastError(ERROR_SUCCESS);
  shared->start_event.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                           /*bInitialState=*/FALSE, nullptr));
  const DWORD event_err = ::GetLastError();
  ASSERT_TRUE(shared->start_event.valid()) << core::FormatWin32Error(event_err);

  auto make_worker_ctx = [&shared](const std::wstring &path_a,
                                   const std::wstring &path_b, int worker_id) {
    auto ctx = std::make_shared<RenameWorkerContext>();
    ctx->shared = shared;
    ctx->path_a = path_a;
    ctx->path_b = path_b;
    ctx->worker_id = worker_id;
    ctx->iterations = 25;
    return ctx;
  };
  auto reader_ctx = std::make_shared<EnumReaderContext>();
  reader_ctx->shared = shared;
  reader_ctx->dir_path = sub;
  reader_ctx->iterations = 40;

  ScopedThread worker0;
  ScopedThread worker1;
  ScopedThread reader;
  StressStopGuard stop_guard{shared};

  const bool ok0 =
      worker0.Start(&RenameStressWorkerProc, make_worker_ctx(w0_a, w0_b, 0));
  const bool ok1 =
      worker1.Start(&RenameStressWorkerProc, make_worker_ctx(w1_a, w1_b, 1));
  const bool okr = reader.Start(&EnumStressReaderProc, reader_ctx);
  // On early ASSERT unwind, stop_guard sets stop and start_event before
  // ScopedThread destructors join started workers.
  ASSERT_TRUE(ok0) << core::FormatWin32Error(worker0.LastError());
  ASSERT_TRUE(ok1) << core::FormatWin32Error(worker1.LastError());
  ASSERT_TRUE(okr) << core::FormatWin32Error(reader.LastError());
  EXPECT_TRUE(WaitForWorkersParked(*shared, /*expected=*/3, 5000))
      << "Not all rename/enum workers parked before start";
  ASSERT_WIN32_TRUE(::SetEvent(shared->start_event.get()));

  // Explicitly join every worker, and only inspect results once all three
  // have exited: a worker that is still running may still be recording errors
  // and renaming files.
  const bool joined0 = worker0.Join(30000);
  const DWORD join_err0 = worker0.LastError();
  const bool joined1 = worker1.Join(30000);
  const DWORD join_err1 = worker1.LastError();
  const bool joinedr = reader.Join(30000);
  const DWORD join_errr = reader.LastError();
  ASSERT_TRUE(joined0) << "rename worker 0 did not exit: "
                       << core::FormatWin32Error(join_err0);
  ASSERT_TRUE(joined1) << "rename worker 1 did not exit: "
                       << core::FormatWin32Error(join_err1);
  ASSERT_TRUE(joinedr) << "enumeration reader did not exit: "
                       << core::FormatWin32Error(join_errr);

  EXPECT_EQ(shared->error_count.load(std::memory_order_acquire), 0)
      << shared->FormatErrors("\n");
  EXPECT_TRUE(reader_ctx->saw_any_w0.load(std::memory_order_acquire))
      << "reader never observed ren_w0_a.dat or ren_w0_b.dat across all scans";
  EXPECT_TRUE(reader_ctx->saw_any_w1.load(std::memory_order_acquire))
      << "reader never observed ren_w1_a.dat or ren_w1_b.dat across all scans";

  EXPECT_TRUE(helpers::CheckDirEntries(
      sub, {L".", L"..", L"ren_w0_b.dat", L"ren_w1_b.dat"}));
  EXPECT_TRUE(helpers::CheckFileNotFound(w0_a));
  EXPECT_TRUE(helpers::CheckFileNotFound(w1_a));
  EXPECT_TRUE(helpers::CheckFileContents(w0_b, "w0_payload"));
  EXPECT_TRUE(helpers::CheckFileContents(w1_b, "w1_payload"));
  auto final_id0 = core::QueryPathFileIndex(w0_b);
  auto final_id1 = core::QueryPathFileIndex(w1_b);
  ASSERT_WIN32_OK(final_id0);
  ASSERT_WIN32_OK(final_id1);
  EXPECT_EQ(*final_id0.value, *init_id0.value);
  EXPECT_EQ(*final_id1.value, *init_id1.value);
}

// Spec: [MS-FSA] 2.1.5.15.12 / Win32 MoveFileExW & CreateHardLinkW -- renaming
// one hard link onto a sibling hard link of the same file (with or without
// MOVEFILE_REPLACE_EXISTING) unlinks the source link and decrements
// NumberOfLinks to 1 while preserving FileIndex and data.
TEST_F(RenameMoveTest, RenameHardLinkOntoSiblingHardLink) {
  REQUIRE_FS_CAPABILITY(FsCapability::kHardLinks);

  // Part 1: MOVEFILE_REPLACE_EXISTING on sibling hard links.
  {
    const std::wstring link_a = TestPath(L"hl_ren_a.dat");
    const std::wstring link_b = TestPath(L"hl_ren_b.dat");
    ASSERT_WIN32_OK(core::WriteFileContents(link_a, "hardlink_rename_payload"));
    ASSERT_WIN32_TRUE(
        ::CreateHardLinkW(link_b.c_str(), link_a.c_str(), nullptr));

    auto info_a = core::QueryInfoByPath(link_a);
    auto info_b = core::QueryInfoByPath(link_b);
    ASSERT_WIN32_OK(info_a);
    ASSERT_WIN32_OK(info_b);
    const uint64_t orig_index = core::FileIndexOf(*info_a.value);
    EXPECT_EQ(core::FileIndexOf(*info_b.value), orig_index);
    EXPECT_EQ(info_a.value->nNumberOfLinks, 2UL);

    ASSERT_WIN32_TRUE(::MoveFileExW(link_a.c_str(), link_b.c_str(),
                                    MOVEFILE_REPLACE_EXISTING));

    EXPECT_TRUE(helpers::CheckFileNotFound(link_a));
    auto info_after = core::QueryInfoByPath(link_b);
    ASSERT_WIN32_OK(info_after);
    EXPECT_EQ(core::FileIndexOf(*info_after.value), orig_index);
    EXPECT_EQ(info_after.value->nNumberOfLinks, 1UL);
    EXPECT_TRUE(helpers::CheckFileContents(link_b, "hardlink_rename_payload"));
  }

  // Part 2: Without MOVEFILE_REPLACE_EXISTING, NTFS still allows renaming a
  // link onto another link of the same file (same FCB), unlinking the source.
  {
    const std::wstring link_c = TestPath(L"hl_ren_c.dat");
    const std::wstring link_d = TestPath(L"hl_ren_d.dat");
    ASSERT_WIN32_OK(
        core::WriteFileContents(link_c, "hardlink_same_fcb_payload"));
    ASSERT_WIN32_TRUE(
        ::CreateHardLinkW(link_d.c_str(), link_c.c_str(), nullptr));

    auto info_c = core::QueryInfoByPath(link_c);
    ASSERT_WIN32_OK(info_c);
    const uint64_t orig_index = core::FileIndexOf(*info_c.value);

    ASSERT_WIN32_TRUE(::MoveFileExW(link_c.c_str(), link_d.c_str(), 0));
    EXPECT_TRUE(helpers::CheckFileNotFound(link_c));
    auto info_after = core::QueryInfoByPath(link_d);
    ASSERT_WIN32_OK(info_after);
    EXPECT_EQ(core::FileIndexOf(*info_after.value), orig_index);
    EXPECT_EQ(info_after.value->nNumberOfLinks, 1UL);
    EXPECT_TRUE(
        helpers::CheckFileContents(link_d, "hardlink_same_fcb_payload"));
  }
}

// Spec: [MS-FSA] 2.1.5.15.12 / Win32 MoveFileExW & FileRenameInformation --
// renaming a file preserves its default stream and all alternate data streams.
TEST_F(RenameMoveTest, RenamePreservesAlternateDataStreams) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring sub = TestPath(L"ads_ren_sub");
  const std::wstring src = TestPath(L"ads_ren_src.dat");
  const std::wstring mid = TestPath(L"ads_ren_mid.dat");
  const std::wstring final_path = TestPath(L"ads_ren_sub\\ads_ren_final.dat");
  const std::string main_data = "default_stream_data";
  const std::string ads1_data = "first_ads_payload";
  const std::string ads2_data = "second_ads_longer_payload";
  const std::map<std::wstring, int64_t> expected_streams = {
      {L"::$DATA", static_cast<int64_t>(main_data.size())},
      {L":ads1:$DATA", static_cast<int64_t>(ads1_data.size())},
      {L":ads2:$DATA", static_cast<int64_t>(ads2_data.size())},
  };

  ASSERT_WIN32_TRUE(::CreateDirectoryW(sub.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(src, main_data));
  ASSERT_WIN32_OK(core::WriteFileContents(src + L":ads1", ads1_data));
  ASSERT_WIN32_OK(core::WriteFileContents(src + L":ads2", ads2_data));
  ASSERT_TRUE(CheckStreamsWithSizes(src, expected_streams));

  // Same-directory rename via Win32 MoveFileExW preserves all streams.
  ASSERT_WIN32_TRUE(::MoveFileExW(src.c_str(), mid.c_str(), 0));
  EXPECT_TRUE(helpers::CheckFileNotFound(src));
  EXPECT_TRUE(helpers::CheckFileContents(mid, main_data));
  EXPECT_TRUE(helpers::CheckFileContents(mid + L":ads1", ads1_data));
  EXPECT_TRUE(helpers::CheckFileContents(mid + L":ads2", ads2_data));
  EXPECT_TRUE(CheckStreamsWithSizes(mid, expected_streams));

  // Cross-directory move via native NT FileRenameInformation preserves all
  // streams.
  {
    auto h_mid =
        core::CreateWin32File(mid, DELETE | SYNCHRONIZE, core::kShareAll,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h_mid);
    auto ren = core::SetRenameInfo(
        h_mid.value->get(), TestNtPath(L"ads_ren_sub\\ads_ren_final.dat"),
        nullptr, /*replace_if_exists=*/false);
    ASSERT_NT_STATUS(ren.status, STATUS_SUCCESS);
  }

  EXPECT_TRUE(helpers::CheckFileNotFound(mid));
  EXPECT_TRUE(helpers::CheckFileContents(final_path, main_data));
  EXPECT_TRUE(helpers::CheckFileContents(final_path + L":ads1", ads1_data));
  EXPECT_TRUE(helpers::CheckFileContents(final_path + L":ads2", ads2_data));
  EXPECT_TRUE(CheckStreamsWithSizes(final_path, expected_streams));
}

// Spec: [MS-FSA] 2.1.5.15.12 / [MS-FSCC] 2.4.42 -- non-POSIX rename with
// ReplaceIfExists=TRUE fails STATUS_ACCESS_DENIED when the target has both an
// open handle and an active data-mapped view, leaving both files and the view
// intact.
TEST_F(RenameMoveTest, FileRenameInfoReplaceMappedTargetNonPosixFails) {
  const std::wstring src = TestPath(L"nonposix_map_src.dat");
  const std::wstring target = TestPath(L"nonposix_map_target.dat");
  const std::wstring nt_target = TestNtPath(L"nonposix_map_target.dat");
  const std::string src_bytes = "nonposix_replacement_bytes";
  const std::string tgt_bytes = "nonposix_mapped_old_target";
  ASSERT_WIN32_OK(core::WriteFileContents(src, src_bytes));
  ASSERT_WIN32_OK(core::WriteFileContents(target, tgt_bytes));

  auto h_target = core::CreateWin32File(target, GENERIC_READ | GENERIC_WRITE,
                                        core::kShareAll, OPEN_EXISTING,
                                        FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_target);

  // Declare h_map before view so RAII unmaps view before closing h_map.
  ::SetLastError(ERROR_SUCCESS);
  core::UniqueHandle h_map(::CreateFileMappingW(h_target.value->get(), nullptr,
                                                PAGE_READWRITE, 0, 0, nullptr));
  const DWORD map_err = ::GetLastError();
  ASSERT_TRUE(h_map.valid()) << core::FormatWin32Error(map_err);

  ::SetLastError(ERROR_SUCCESS);
  core::UniqueViewOfFile view(
      ::MapViewOfFile(h_map.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0));
  const DWORD view_err = ::GetLastError();
  ASSERT_TRUE(view) << core::FormatWin32Error(view_err);

  auto h_src = core::CreateWin32File(src, DELETE | SYNCHRONIZE, core::kShareAll,
                                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_src);

  auto non_posix = core::SetRenameInfo(h_src.value->get(), nt_target, nullptr,
                                       /*replace_if_exists=*/true);
  EXPECT_NT_STATUS(non_posix.status, STATUS_ACCESS_DENIED);

  const std::string mapped_bytes(static_cast<const char *>(view.get()),
                                 tgt_bytes.size());
  EXPECT_EQ(mapped_bytes, tgt_bytes);

  h_src.value->reset();
  view.reset();
  h_map.reset();
  h_target.value->reset();

  EXPECT_TRUE(helpers::CheckFileContents(src, src_bytes));
  EXPECT_TRUE(helpers::CheckFileContents(target, tgt_bytes));
}

// Spec: [MS-FSA] 2.1.5.15.12 / [MS-FSCC] 2.4.43 (Win10 1809+) --
// FileRenameInformationEx with POSIX_SEMANTICS | REPLACE_IF_EXISTS replaces a
// target that has both an open handle and an active data-mapped view while
// keeping the old mapped view and open handle intact.
TEST_F(RenameMoveTest, PosixRenameReplacesDataMappedTarget) {
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1809);
  REQUIRE_FS_CAPABILITY(FsCapability::kPosixUnlinkRename);

  const std::wstring src = TestPath(L"posix_map_src.dat");
  const std::wstring target = TestPath(L"posix_map_target.dat");
  const std::wstring nt_target = TestNtPath(L"posix_map_target.dat");
  const std::string src_bytes = "posix_replacement_bytes";
  const std::string tgt_bytes = "posix_mapped_old_target";
  ASSERT_WIN32_OK(core::WriteFileContents(src, src_bytes));
  ASSERT_WIN32_OK(core::WriteFileContents(target, tgt_bytes));

  auto h_target = core::CreateWin32File(target, GENERIC_READ | GENERIC_WRITE,
                                        core::kShareAll, OPEN_EXISTING,
                                        FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_target);
  auto orig_idx = core::GetFileIndex(h_target.value->get());
  ASSERT_WIN32_OK(orig_idx);

  // Declare h_map before view so RAII unmaps view before closing h_map.
  ::SetLastError(ERROR_SUCCESS);
  core::UniqueHandle h_map(::CreateFileMappingW(h_target.value->get(), nullptr,
                                                PAGE_READWRITE, 0, 0, nullptr));
  const DWORD map_err = ::GetLastError();
  ASSERT_TRUE(h_map.valid()) << core::FormatWin32Error(map_err);

  ::SetLastError(ERROR_SUCCESS);
  core::UniqueViewOfFile view(
      ::MapViewOfFile(h_map.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0));
  const DWORD view_err = ::GetLastError();
  ASSERT_TRUE(view) << core::FormatWin32Error(view_err);

  auto h_src = core::CreateWin32File(
      src, DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE, core::kShareAll,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_src);
  auto src_idx = core::GetFileIndex(h_src.value->get());
  ASSERT_WIN32_OK(src_idx);

  // POSIX rename replaces the open + data-mapped target cleanly.
  auto posix_ren = core::SetRenameInfoEx(
      h_src.value->get(), nt_target, nullptr,
      nt::kFileRenameReplaceIfExists | nt::kFileRenamePosixSemantics);
  ASSERT_NT_STATUS(posix_ren.status, STATUS_SUCCESS);
  h_src.value->reset();

  EXPECT_TRUE(helpers::CheckFileNotFound(src));
  auto new_idx = core::QueryPathFileIndex(target);
  ASSERT_WIN32_OK(new_idx);
  EXPECT_EQ(*new_idx.value, *src_idx.value);
  EXPECT_NE(*new_idx.value, *orig_idx.value);
  EXPECT_TRUE(helpers::CheckFileContents(target, src_bytes));

  // Existing mapped view and open handle retain the unlinked original bytes.
  const std::string mapped_bytes(static_cast<const char *>(view.get()),
                                 tgt_bytes.size());
  EXPECT_EQ(mapped_bytes, tgt_bytes);

  ::SetLastError(ERROR_SUCCESS);
  const bool sought = fstest::SeekBegin(h_target.value->get(), 0);
  const DWORD seek_err = ::GetLastError();
  ASSERT_TRUE(sought) << core::FormatWin32Error(seek_err);
  auto old_read = core::ReadAllBytes(h_target.value->get());
  ASSERT_WIN32_OK(old_read);
  EXPECT_EQ(*old_read.value, tgt_bytes);

  view.reset();
  h_map.reset();
  h_target.value->reset();
  EXPECT_TRUE(helpers::CheckFileContents(target, src_bytes));
}

// Spec: Win32 MoveFileExW / [MS-FSA] 2.1.5.1 -- renaming a source whose final
// component does not exist fails ERROR_FILE_NOT_FOUND, a source below a
// missing directory fails ERROR_PATH_NOT_FOUND, and no target is created.
TEST_F(RenameMoveTest, RenameMissingSourceFailsNotFound) {
  const std::wstring dir = TestPath(L"missing_src_dir");
  const std::wstring missing_file = TestPath(L"missing_src_dir\\absent.dat");
  const std::wstring missing_parent_file =
      TestPath(L"missing_src_dir\\absent_sub\\absent.dat");
  const std::wstring dst = TestPath(L"missing_src_dir\\dst.dat");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir.c_str(), nullptr));

  EXPECT_WIN32_ERROR(::MoveFileExW(missing_file.c_str(), dst.c_str(), 0),
                     ERROR_FILE_NOT_FOUND);
  EXPECT_WIN32_ERROR(::MoveFileExW(missing_parent_file.c_str(), dst.c_str(), 0),
                     ERROR_PATH_NOT_FOUND);

  EXPECT_TRUE(helpers::CheckFileNotFound(dst));
  EXPECT_TRUE(helpers::CheckDirEntries(dir, {L".", L".."}));
}

// Spec: Win32 MoveFileExW / [MS-FSA] 2.1.5.15.12 -- renaming into a target
// parent directory that does not exist fails ERROR_PATH_NOT_FOUND
// (STATUS_OBJECT_PATH_NOT_FOUND), creates nothing, and leaves the source
// intact.
TEST_F(RenameMoveTest, RenameMissingTargetParentFailsPathNotFound) {
  const std::wstring src = TestPath(L"no_parent_src.dat");
  const std::wstring missing_parent = TestPath(L"no_such_parent");
  const std::wstring dst = TestPath(L"no_such_parent\\moved.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(src, "stay_put"));

  EXPECT_WIN32_ERROR(::MoveFileExW(src.c_str(), dst.c_str(), 0),
                     ERROR_PATH_NOT_FOUND);
  EXPECT_WIN32_ERROR(
      ::MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING),
      ERROR_PATH_NOT_FOUND);

  {
    auto h_src =
        core::CreateWin32File(src, DELETE | SYNCHRONIZE, core::kShareAll,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h_src);
    auto nt_ren = core::SetRenameInfo(h_src.value->get(),
                                      TestNtPath(L"no_such_parent\\moved.dat"),
                                      nullptr, /*replace_if_exists=*/false);
    EXPECT_NT_STATUS(nt_ren.status, STATUS_OBJECT_PATH_NOT_FOUND);
  }

  EXPECT_TRUE(helpers::CheckFileNotFound(missing_parent));
  EXPECT_TRUE(helpers::CheckFileContents(src, "stay_put"));
}

// Spec: [MS-FSA] 2.1.5.15.12 -- FILE_ATTRIBUTE_READONLY on the source does not
// block a rename: the file moves, keeps READONLY, its FileIndex, and its data.
TEST_F(RenameMoveTest, RenameReadOnlySourceSucceedsAndKeepsReadOnly) {
  const std::wstring dir = TestPath(L"ro_src_dir");
  const std::wstring other_dir = TestPath(L"ro_src_other_dir");
  const std::wstring src = TestPath(L"ro_src_dir\\readonly.dat");
  const std::wstring same_dir_dst = TestPath(L"ro_src_dir\\renamed.dat");
  const std::wstring cross_dir_dst = TestPath(L"ro_src_other_dir\\moved.dat");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(other_dir.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(src, "readonly_payload",
                                          FILE_ATTRIBUTE_READONLY));

  auto orig_idx = core::QueryPathFileIndex(src);
  ASSERT_WIN32_OK(orig_idx);

  // Same-directory rename.
  ASSERT_WIN32_TRUE(::MoveFileExW(src.c_str(), same_dir_dst.c_str(), 0));
  EXPECT_TRUE(helpers::CheckFileNotFound(src));
  auto attrs1 = core::QueryWin32Attributes(same_dir_dst);
  ASSERT_WIN32_OK(attrs1);
  EXPECT_NE(*attrs1.value & FILE_ATTRIBUTE_READONLY, 0UL);

  // Cross-directory move.
  ASSERT_WIN32_TRUE(
      ::MoveFileExW(same_dir_dst.c_str(), cross_dir_dst.c_str(), 0));
  EXPECT_TRUE(helpers::CheckFileNotFound(same_dir_dst));
  auto attrs2 = core::QueryWin32Attributes(cross_dir_dst);
  ASSERT_WIN32_OK(attrs2);
  EXPECT_NE(*attrs2.value & FILE_ATTRIBUTE_READONLY, 0UL);

  auto new_idx = core::QueryPathFileIndex(cross_dir_dst);
  ASSERT_WIN32_OK(new_idx);
  EXPECT_EQ(*new_idx.value, *orig_idx.value);
  EXPECT_TRUE(helpers::CheckFileContents(cross_dir_dst, "readonly_payload"));

  ASSERT_WIN32_TRUE(
      ::SetFileAttributesW(cross_dir_dst.c_str(), FILE_ATTRIBUTE_NORMAL));
}

// Spec: [MS-FSA] 2.1.5.15.12 -- a legacy MoveFileExW(REPLACE_EXISTING) onto an
// open delete-pending target fails ERROR_ACCESS_DENIED (legacy rename cannot
// overwrite any open target, whether delete-pending or not) and leaves the
// source intact; once the last handle closes, the pending delete completes and
// frees the name so a subsequent rename succeeds. See
// PosixRenameOntoDeletePendingTargetFailsDeletePending for the POSIX rename
// test that specifically isolates the delete-pending target rejection.
TEST_F(RenameMoveTest, RenameOntoDeletePendingTargetFailsAccessDenied) {
  const std::wstring src = TestPath(L"dp_target_src.dat");
  const std::wstring target = TestPath(L"dp_target_dst.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(src, "replacement_payload"));
  ASSERT_WIN32_OK(core::WriteFileContents(target, "doomed_target"));

  auto h_target =
      core::CreateWin32File(target, DELETE | SYNCHRONIZE, core::kShareAll,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_target);
  auto disp = core::SetDisposition(h_target.value->get(), /*delete_file=*/true);
  ASSERT_NT_STATUS(disp.status, STATUS_SUCCESS);

  EXPECT_WIN32_ERROR(
      ::MoveFileExW(src.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING),
      ERROR_ACCESS_DENIED);
  EXPECT_TRUE(helpers::CheckFileContents(src, "replacement_payload"));

  // Closing the last handle completes the pending delete and frees the name.
  h_target.value->reset();
  EXPECT_TRUE(helpers::CheckFileNotFound(target));

  ASSERT_WIN32_TRUE(::MoveFileExW(src.c_str(), target.c_str(), 0));
  EXPECT_TRUE(helpers::CheckFileNotFound(src));
  EXPECT_TRUE(helpers::CheckFileContents(target, "replacement_payload"));
}

// Spec: [MS-FSA] 2.1.5.15.12 / [MS-FSCC] 2.4.43 -- FileRenameInformationEx
// with FILE_RENAME_REPLACE_IF_EXISTS | FILE_RENAME_POSIX_SEMANTICS succeeds
// over an ordinary open target (control), but fails STATUS_DELETE_PENDING when
// the open target is already marked legacy delete-pending; once that target
// handle closes and completes the pending delete, the rename succeeds.
TEST_F(RenameMoveTest, PosixRenameOntoDeletePendingTargetFailsDeletePending) {
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1709);
  REQUIRE_FS_CAPABILITY(FsCapability::kPosixUnlinkRename);

  const ULONG posix_replace =
      nt::kFileRenameReplaceIfExists | nt::kFileRenamePosixSemantics;

  // Control: POSIX replace onto a normal (non-delete-pending) open target
  // succeeds.
  {
    const std::wstring ctrl_src = TestPath(L"posix_dp_ctrl_src.dat");
    const std::wstring ctrl_tgt = TestPath(L"posix_dp_ctrl_tgt.dat");
    ASSERT_WIN32_OK(core::WriteFileContents(ctrl_src, "ctrl_src_payload"));
    ASSERT_WIN32_OK(core::WriteFileContents(ctrl_tgt, "ctrl_tgt_payload"));

    auto h_ctrl_tgt =
        core::CreateWin32File(ctrl_tgt, GENERIC_READ, core::kShareAll,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h_ctrl_tgt);
    auto ctrl_ren = OpenAndRenameEx(
        ctrl_src, TestNtPath(L"posix_dp_ctrl_tgt.dat"), posix_replace);
    ASSERT_WIN32_OK(ctrl_ren);
    ASSERT_NT_STATUS(*ctrl_ren.value, STATUS_SUCCESS);
    h_ctrl_tgt.value->reset();
    EXPECT_TRUE(helpers::CheckFileNotFound(ctrl_src));
    EXPECT_TRUE(helpers::CheckFileContents(ctrl_tgt, "ctrl_src_payload"));
  }

  // Target marked legacy delete-pending: POSIX rename must fail
  // STATUS_DELETE_PENDING instead of overwriting the doomed target.
  const std::wstring src = TestPath(L"posix_dp_src.dat");
  const std::wstring target = TestPath(L"posix_dp_tgt.dat");
  const std::wstring nt_target = TestNtPath(L"posix_dp_tgt.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(src, "posix_dp_replacement"));
  ASSERT_WIN32_OK(core::WriteFileContents(target, "posix_dp_doomed"));

  auto h_target =
      core::CreateWin32File(target, DELETE | SYNCHRONIZE, core::kShareAll,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_target);
  auto disp = core::SetDisposition(h_target.value->get(), /*delete_file=*/true);
  ASSERT_NT_STATUS(disp.status, STATUS_SUCCESS);

  auto dp_ren = OpenAndRenameEx(src, nt_target, posix_replace);
  ASSERT_WIN32_OK(dp_ren);
  EXPECT_NT_STATUS(*dp_ren.value, STATUS_DELETE_PENDING);
  EXPECT_TRUE(helpers::CheckFileContents(src, "posix_dp_replacement"));

  // Closing the last handle completes the pending delete and frees the name.
  h_target.value->reset();
  EXPECT_TRUE(helpers::CheckFileNotFound(target));

  auto after_ren = OpenAndRenameEx(src, nt_target, posix_replace);
  ASSERT_WIN32_OK(after_ren);
  ASSERT_NT_STATUS(*after_ren.value, STATUS_SUCCESS);
  EXPECT_TRUE(helpers::CheckFileNotFound(src));
  EXPECT_TRUE(helpers::CheckFileContents(target, "posix_dp_replacement"));
}

// Spec: [MS-FSA] 2.1.5.15.12 / [MS-FSCC] 2.4.43 -- FileRenameInformationEx
// (class 65) with non-POSIX flags supports basic rename (Flags=0), rejects
// collisions without FILE_RENAME_REPLACE_IF_EXISTS with
// STATUS_OBJECT_NAME_COLLISION, replaces closed targets when
// FILE_RENAME_REPLACE_IF_EXISTS is set, and rejects open targets with
// STATUS_ACCESS_DENIED when FILE_RENAME_POSIX_SEMANTICS is not set.
TEST_F(RenameMoveTest, FileRenameInfoExNonPosixBasicAndReplace) {
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1709);

  const std::wstring src = TestPath(L"renex_nonposix_src.dat");
  const std::wstring dst = TestPath(L"renex_nonposix_dst.dat");
  const std::wstring other = TestPath(L"renex_nonposix_other.dat");
  const std::wstring open_tgt = TestPath(L"renex_nonposix_open.dat");
  const std::wstring nt_dst = TestNtPath(L"renex_nonposix_dst.dat");
  const std::wstring nt_other = TestNtPath(L"renex_nonposix_other.dat");
  const std::wstring nt_open_tgt = TestNtPath(L"renex_nonposix_open.dat");

  ASSERT_WIN32_OK(core::WriteFileContents(src, "renex_basic_payload"));
  auto orig_idx = core::QueryPathFileIndex(src);
  ASSERT_WIN32_OK(orig_idx);

  // 1. Flags = 0 basic rename preserves data and FileIndex.
  auto basic_ren = OpenAndRenameEx(src, nt_dst, /*flags=*/0);
  ASSERT_WIN32_OK(basic_ren);
  ASSERT_NT_STATUS(*basic_ren.value, STATUS_SUCCESS);
  EXPECT_TRUE(helpers::CheckFileNotFound(src));
  EXPECT_TRUE(helpers::CheckFileContents(dst, "renex_basic_payload"));
  auto dst_idx = core::QueryPathFileIndex(dst);
  ASSERT_WIN32_OK(dst_idx);
  EXPECT_EQ(*dst_idx.value, *orig_idx.value);

  // 2. Flags = 0 onto an existing file fails STATUS_OBJECT_NAME_COLLISION.
  ASSERT_WIN32_OK(core::WriteFileContents(other, "renex_other_payload"));
  auto collide_ren = OpenAndRenameEx(dst, nt_other, /*flags=*/0);
  ASSERT_WIN32_OK(collide_ren);
  EXPECT_NT_STATUS(*collide_ren.value, STATUS_OBJECT_NAME_COLLISION);
  EXPECT_TRUE(helpers::CheckFileContents(dst, "renex_basic_payload"));
  EXPECT_TRUE(helpers::CheckFileContents(other, "renex_other_payload"));

  // 3. Flags = FILE_RENAME_REPLACE_IF_EXISTS replaces a closed target.
  auto replace_ren =
      OpenAndRenameEx(dst, nt_other, nt::kFileRenameReplaceIfExists);
  ASSERT_WIN32_OK(replace_ren);
  ASSERT_NT_STATUS(*replace_ren.value, STATUS_SUCCESS);
  EXPECT_TRUE(helpers::CheckFileNotFound(dst));
  EXPECT_TRUE(helpers::CheckFileContents(other, "renex_basic_payload"));
  auto replaced_idx = core::QueryPathFileIndex(other);
  ASSERT_WIN32_OK(replaced_idx);
  EXPECT_EQ(*replaced_idx.value, *orig_idx.value);

  // 4. Flags = FILE_RENAME_REPLACE_IF_EXISTS (non-POSIX) onto an open target
  // fails STATUS_ACCESS_DENIED and leaves both files intact.
  ASSERT_WIN32_OK(core::WriteFileContents(open_tgt, "renex_open_payload"));
  {
    auto h_open = core::CreateWin32File(open_tgt, GENERIC_READ, core::kShareAll,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h_open);
    auto open_ren =
        OpenAndRenameEx(other, nt_open_tgt, nt::kFileRenameReplaceIfExists);
    ASSERT_WIN32_OK(open_ren);
    EXPECT_NT_STATUS(*open_ren.value, STATUS_ACCESS_DENIED);
  }
  EXPECT_TRUE(helpers::CheckFileContents(other, "renex_basic_payload"));
  EXPECT_TRUE(helpers::CheckFileContents(open_tgt, "renex_open_payload"));
}

// Spec: [MS-FSA] 2.1.5.15.12 / [MS-FSCC] 2.4.43 (Win10 1709+) --
// FileRenameInformationEx rejects reserved/undefined flag bits with
// STATUS_NOT_SUPPORTED without moving the source file.
TEST_F(RenameMoveTest, FileRenameInfoExInvalidFlagsRejected) {
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1709);

  struct FlagCase {
    const char *label;
    const wchar_t *src_name;
    const wchar_t *dst_name;
    ULONG flags;
  };
  constexpr std::array<FlagCase, 3> kCases = {{
      {"bit_0x200", L"renex_inv_200_src.dat", L"renex_inv_200_dst.dat",
       0x00000200UL},
      {"bit_0x400", L"renex_inv_400_src.dat", L"renex_inv_400_dst.dat",
       0x00000400UL},
      {"bit_0x80000000", L"renex_inv_hi_src.dat", L"renex_inv_hi_dst.dat",
       0x80000000UL},
  }};
  for (const FlagCase &tc : kCases) {
    SCOPED_TRACE(tc.label);
    const std::wstring src = TestPath(tc.src_name);
    const std::wstring dst = TestPath(tc.dst_name);
    ASSERT_WIN32_OK(core::WriteFileContents(src, "renex_inv_payload"));

    auto res = OpenAndRenameEx(src, TestNtPath(tc.dst_name), tc.flags);
    ASSERT_WIN32_OK(res);
    EXPECT_NT_STATUS(*res.value, STATUS_NOT_SUPPORTED);
    EXPECT_TRUE(helpers::CheckFileContents(src, "renex_inv_payload"));
    EXPECT_TRUE(helpers::CheckFileNotFound(dst));
  }
}

// Spec: WDK FILE_RENAME_INFORMATION / [MS-FSCC] 2.4.43 (Win10 1709+) --
// FILE_RENAME_SUPPRESS_PIN_STATE_INHERITANCE (0x04) is accepted on same-dir
// and cross-dir moves into an ordinary unpinned directory and preserves data
// and FileIndex.
TEST_F(RenameMoveTest, FileRenameInfoExSuppressPinStateAcceptedOnPlainDir) {
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1709);

  const std::wstring dst_dir = TestPath(L"renex_pin_plain_dir");
  const std::wstring src = TestPath(L"renex_pin_plain_src.dat");
  const std::wstring same_dst = TestPath(L"renex_pin_plain_same.dat");
  const std::wstring cross_dst = dst_dir + L"\\moved.dat";
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dst_dir.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(src, "pin_plain_payload"));
  auto orig_idx = core::QueryPathFileIndex(src);
  ASSERT_WIN32_OK(orig_idx);

  auto same_ren = OpenAndRenameEx(src, TestNtPath(L"renex_pin_plain_same.dat"),
                                  nt::kFileRenameSuppressPinStateInheritance);
  ASSERT_WIN32_OK(same_ren);
  ASSERT_NT_STATUS(*same_ren.value, STATUS_SUCCESS);

  auto cross_ren =
      OpenAndRenameEx(same_dst, TestNtPath(L"renex_pin_plain_dir\\moved.dat"),
                      nt::kFileRenameSuppressPinStateInheritance);
  ASSERT_WIN32_OK(cross_ren);
  ASSERT_NT_STATUS(*cross_ren.value, STATUS_SUCCESS);

  EXPECT_TRUE(helpers::CheckFileNotFound(src));
  EXPECT_TRUE(helpers::CheckFileNotFound(same_dst));
  EXPECT_TRUE(helpers::CheckFileContents(cross_dst, "pin_plain_payload"));
  auto final_idx = core::QueryPathFileIndex(cross_dst);
  ASSERT_WIN32_OK(final_idx);
  EXPECT_EQ(*final_idx.value, *orig_idx.value);
  auto attrs = core::QueryWin32Attributes(cross_dst);
  ASSERT_WIN32_OK(attrs);
  EXPECT_EQ(*attrs.value & nt::kFileAttributePinned, 0UL);
}

// Spec: WDK FILE_RENAME_INFORMATION / [MS-FSCC] 2.4.43 (Win10 1709+) --
// moving a file into a FILE_ATTRIBUTE_PINNED directory inherits
// FILE_ATTRIBUTE_PINNED when Flags is 0, and suppresses inheritance when
// FILE_RENAME_SUPPRESS_PIN_STATE_INHERITANCE (0x04) is set.
TEST_F(RenameMoveTest, FileRenameInfoExSuppressPinStateInheritance) {
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1709);

  const std::wstring pinned_dir = TestPath(L"renex_pinned_dir");
  const std::wstring src_inherit = TestPath(L"renex_pin_inherit_src.dat");
  const std::wstring dst_inherit = pinned_dir + L"\\inherited.dat";
  const std::wstring src_suppress = TestPath(L"renex_pin_suppress_src.dat");
  const std::wstring dst_suppress = pinned_dir + L"\\suppressed.dat";

  ASSERT_WIN32_TRUE(::CreateDirectoryW(pinned_dir.c_str(), nullptr));
  PathCleanupGuard dir_guard(pinned_dir, /*restore_dacl=*/false);
  ASSERT_WIN32_TRUE(::SetFileAttributesW(
      pinned_dir.c_str(), FILE_ATTRIBUTE_DIRECTORY | nt::kFileAttributePinned));
  auto dir_attrs = core::QueryWin32Attributes(pinned_dir);
  ASSERT_WIN32_OK(dir_attrs);
  ASSERT_NE(*dir_attrs.value & nt::kFileAttributePinned, 0UL);

  ASSERT_WIN32_OK(core::WriteFileContents(src_inherit, "inherit_payload"));
  PathCleanupGuard inherit_guard(dst_inherit, /*restore_dacl=*/false);
  auto inherit_ren = OpenAndRenameEx(
      src_inherit, TestNtPath(L"renex_pinned_dir\\inherited.dat"), /*flags=*/0);
  ASSERT_WIN32_OK(inherit_ren);
  ASSERT_NT_STATUS(*inherit_ren.value, STATUS_SUCCESS);
  auto inherit_attrs = core::QueryWin32Attributes(dst_inherit);
  ASSERT_WIN32_OK(inherit_attrs);
  EXPECT_NE(*inherit_attrs.value & nt::kFileAttributePinned, 0UL);
  EXPECT_TRUE(helpers::CheckFileContents(dst_inherit, "inherit_payload"));

  ASSERT_WIN32_OK(core::WriteFileContents(src_suppress, "suppress_payload"));
  auto suppress_idx = core::QueryPathFileIndex(src_suppress);
  ASSERT_WIN32_OK(suppress_idx);
  PathCleanupGuard suppress_guard(dst_suppress, /*restore_dacl=*/false);
  auto suppress_ren = OpenAndRenameEx(
      src_suppress, TestNtPath(L"renex_pinned_dir\\suppressed.dat"),
      nt::kFileRenameSuppressPinStateInheritance);
  ASSERT_WIN32_OK(suppress_ren);
  ASSERT_NT_STATUS(*suppress_ren.value, STATUS_SUCCESS);
  auto suppress_attrs = core::QueryWin32Attributes(dst_suppress);
  ASSERT_WIN32_OK(suppress_attrs);
  EXPECT_EQ(*suppress_attrs.value & nt::kFileAttributePinned, 0UL);
  EXPECT_TRUE(helpers::CheckFileNotFound(src_suppress));
  EXPECT_TRUE(helpers::CheckFileContents(dst_suppress, "suppress_payload"));
  auto final_idx = core::QueryPathFileIndex(dst_suppress);
  ASSERT_WIN32_OK(final_idx);
  EXPECT_EQ(*final_idx.value, *suppress_idx.value);
}

// Spec: WDK FILE_RENAME_INFORMATION / [MS-FSCC] 2.4.43 (Win10 1809+) --
// RS5 storage-reserve rename flags (0x08..0x30) succeed on ordinary
// non-storage-reserve directories even without SeManageVolumePrivilege.
TEST_F(RenameMoveTest, FileRenameInfoExStorageReserveFlagsOutsideReserve) {
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1809);

  const std::wstring src_dir = TestPath(L"renex_sr_rs5_src");
  const std::wstring dst_dir = TestPath(L"renex_sr_rs5_dst");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(src_dir.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dst_dir.c_str(), nullptr));

  const std::vector<RenameExFlagCase> cases = {
      {"suppress_sr_0x08", L"sr_08",
       nt::kFileRenameSuppressStorageReserveInheritance},
      {"no_increase_0x10", L"sr_10", nt::kFileRenameNoIncreaseAvailableSpace},
      {"no_decrease_0x20", L"sr_20", nt::kFileRenameNoDecreaseAvailableSpace},
      {"preserve_0x30", L"sr_30", nt::kFileRenamePreserveAvailableSpace},
      {"suppress_and_no_increase_0x18", L"sr_18",
       nt::kFileRenameSuppressStorageReserveInheritance |
           nt::kFileRenameNoIncreaseAvailableSpace},
  };
  ExpectRenameExFlagsAcceptedWithoutManageVolume(
      src_dir, TestNtPath(L"renex_sr_rs5_src"), dst_dir,
      TestNtPath(L"renex_sr_rs5_dst"), cases);
}

// Spec: WDK FILE_RENAME_INFORMATION / [MS-FSCC] 2.4.43 (Win10 1903+) --
// 19H1 storage-reserve force-resize flags (0x80..0x180) and the full non-POSIX
// defined mask (0x1FD) succeed on ordinary non-storage-reserve directories
// even without SeManageVolumePrivilege.
TEST_F(RenameMoveTest, FileRenameInfoExForceResizeSrFlagsOutsideReserve) {
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1903);

  const std::wstring src_dir = TestPath(L"renex_sr_19h1_src");
  const std::wstring dst_dir = TestPath(L"renex_sr_19h1_dst");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(src_dir.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dst_dir.c_str(), nullptr));

  constexpr ULONG kAllNonPosixFlags =
      nt::kFileRenameReplaceIfExists |
      nt::kFileRenameSuppressPinStateInheritance |
      nt::kFileRenameSuppressStorageReserveInheritance |
      nt::kFileRenamePreserveAvailableSpace |
      nt::kFileRenameIgnoreReadonlyAttribute | nt::kFileRenameForceResizeSr;
  static_assert(kAllNonPosixFlags == 0x000001FDUL);

  const std::vector<RenameExFlagCase> cases = {
      {"force_target_0x80", L"sr_80", nt::kFileRenameForceResizeTargetSr},
      {"force_source_0x100", L"sr_100", nt::kFileRenameForceResizeSourceSr},
      {"force_both_0x180", L"sr_180", nt::kFileRenameForceResizeSr},
      {"all_non_posix_0x1fd", L"sr_1fd", kAllNonPosixFlags},
  };
  ExpectRenameExFlagsAcceptedWithoutManageVolume(
      src_dir, TestNtPath(L"renex_sr_19h1_src"), dst_dir,
      TestNtPath(L"renex_sr_19h1_dst"), cases);
}

// Spec: [MS-FSA] 2.1.5.15.12 & WDK FILE_RENAME_INFORMATION -- a simple
// same-directory rename (RootDirectory == NULL) of a regular file whose target
// ends with a trailing backslash fails with STATUS_OBJECT_NAME_INVALID and
// leaves the source intact (unlike MoveFileExW and RootDirectory-relative
// targets, where NTFS accepts a stripped trailing backslash).
TEST_F(RenameMoveTest, RenameRegularFileBareTrailingBackslashFails) {
  const std::wstring src = TestPath(L"trail_bare_src.dat");
  const std::wstring dst = TestPath(L"trail_bare_dst.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(src, "trail-payload"));
  {
    auto h_src =
        core::CreateWin32File(src, DELETE | SYNCHRONIZE, core::kShareAll,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h_src);
    auto res = core::SetRenameInfo(h_src.value->get(), L"trail_bare_dst.dat\\",
                                   /*root_dir=*/nullptr,
                                   /*replace_if_exists=*/false);
    EXPECT_NT_STATUS(res.status, STATUS_OBJECT_NAME_INVALID);
  }
  EXPECT_TRUE(helpers::CheckFileContents(src, "trail-payload"));
  EXPECT_TRUE(helpers::CheckFileNotFound(dst));
}

// Spec: [MS-FSA] 2.1.5.15.12 / [MS-FSCC] 2.4.43 -- concurrent
// FileRenameInformationEx (class 65) renames racing against concurrent opens
// on the same paths serialize cleanly without kernel corruption, spurious
// errors, or lost data.
TEST_F(RenameMoveTest, ConcurrentFileRenameInfoExAndCreateStress) {
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1709);

  const std::wstring dir = TestPath(L"renex_stress_dir");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir.c_str(), nullptr));

  const std::wstring rel_a[2] = {L"renex_stress_dir\\renex_w0_a.dat",
                                 L"renex_stress_dir\\renex_w1_a.dat"};
  const std::wstring rel_b[2] = {L"renex_stress_dir\\renex_w0_b.dat",
                                 L"renex_stress_dir\\renex_w1_b.dat"};
  const std::wstring paths_a[2] = {TestPath(rel_a[0]), TestPath(rel_a[1])};
  const std::wstring paths_b[2] = {TestPath(rel_b[0]), TestPath(rel_b[1])};
  const char *payloads[2] = {"renex_stress_0", "renex_stress_1"};
  uint64_t init_ids[2] = {0, 0};
  for (int i = 0; i < 2; ++i) {
    ASSERT_WIN32_OK(core::WriteFileContents(paths_a[i], payloads[i]));
    auto id = core::QueryPathFileIndex(paths_a[i]);
    ASSERT_WIN32_OK(id);
    init_ids[i] = *id.value;
  }

  auto shared = std::make_shared<RenameEnumStressShared>();
  shared->start_event.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(shared->start_event.valid());

  constexpr int kRenameIterations = 40;
  constexpr int kMaxOpenIterations = 4000;
  const DWORD timeout_ms = Config().timing.async_timeout_ms * 4;

  const std::wstring nt_a[2] = {TestNtPath(rel_a[0]), TestNtPath(rel_a[1])};
  const std::wstring nt_b[2] = {TestNtPath(rel_b[0]), TestNtPath(rel_b[1])};
  const std::vector<std::wstring> open_orders[2] = {
      {nt_a[0], nt_b[0], nt_a[1], nt_b[1]},
      {nt_b[1], nt_a[1], nt_b[0], nt_a[0]},
  };

  std::vector<std::shared_ptr<ConcurrentOpenWorkerContext>> opener_ctxs;
  opener_ctxs.reserve(2);
  ScopedThread ren[2];
  ScopedThread openers[2];

  // Declared after the ScopedThreads so early ASSERT unwinds unblock and stop
  // workers before ~ScopedThread() joins them.
  StressStopGuard stop_guard{shared};

  for (int i = 0; i < 2; ++i) {
    auto r_ctx = std::make_shared<RenameExWorkerContext>();
    r_ctx->shared = shared;
    r_ctx->path_a = paths_a[i];
    r_ctx->path_b = paths_b[i];
    r_ctx->nt_path_a = nt_a[i];
    r_ctx->nt_path_b = nt_b[i];
    r_ctx->worker_id = i;
    r_ctx->iterations = kRenameIterations;
    ASSERT_TRUE(ren[i].Start(&RenameExStressWorkerProc, std::move(r_ctx)))
        << core::FormatWin32Error(ren[i].LastError());

    auto o_ctx = std::make_shared<ConcurrentOpenWorkerContext>();
    o_ctx->shared = shared;
    o_ctx->nt_paths = open_orders[i];
    o_ctx->worker_id = i;
    o_ctx->max_iterations = kMaxOpenIterations;
    opener_ctxs.push_back(o_ctx);
    ASSERT_TRUE(openers[i].Start(&ConcurrentOpenWorkerProc, std::move(o_ctx)))
        << core::FormatWin32Error(openers[i].LastError());
  }

  EXPECT_TRUE(WaitForWorkersParked(*shared, /*expected=*/4, 5000))
      << "Not all renex/opener workers parked before start";
  ASSERT_WIN32_TRUE(::SetEvent(shared->start_event.get()));

  for (int i = 0; i < 2; ++i) {
    ASSERT_TRUE(ren[i].Join(timeout_ms))
        << core::FormatWin32Error(ren[i].LastError());
  }
  WaitForOpenerParticipation(*shared, opener_ctxs, timeout_ms);
  shared->stop.store(true, std::memory_order_release);
  for (int i = 0; i < 2; ++i) {
    ASSERT_TRUE(openers[i].Join(timeout_ms))
        << core::FormatWin32Error(openers[i].LastError());
  }

  EXPECT_EQ(shared->error_count.load(std::memory_order_acquire), 0)
      << shared->FormatErrors("; ");

  for (int i = 0; i < 2; ++i) {
    EXPECT_GT(opener_ctxs[i]->success_count.load(std::memory_order_acquire), 0)
        << "opener " << i << " completed zero successful opens";
    EXPECT_TRUE(helpers::CheckFileNotFound(paths_a[i]));
    EXPECT_TRUE(helpers::CheckFileContents(paths_b[i], payloads[i]));
    auto final_id = core::QueryPathFileIndex(paths_b[i]);
    ASSERT_WIN32_OK(final_id);
    EXPECT_EQ(*final_id.value, init_ids[i]);
  }
}

// Spec: Win32 MoveFileExW / [MS-FSA] 2.1.5.15.12 -- a rename whose target is
// on another volume fails ERROR_NOT_SAME_DEVICE (STATUS_NOT_SAME_DEVICE) when
// MOVEFILE_COPY_ALLOWED is not set, leaving the source intact and creating no
// target. (The cross-device check itself is made by the I/O manager; this is
// the control for the MOVEFILE_COPY_ALLOWED tests below.)
TEST_F(RenameMoveTest, CrossVolumeMoveWithoutCopyAllowedFailsNotSameDevice) {
  core::ScopedTempDir other;
  std::string reason;
  const OtherVolumeStatus other_st =
      AcquireOtherVolumeScratch(TempDir().Path(), &other, &reason);
  ASSERT_NE(other_st, OtherVolumeStatus::kError) << reason;
  if (other_st == OtherVolumeStatus::kSkip) {
    RecordSkipCategory("volume_policy");
    GTEST_SKIP() << reason;
  }

  const std::wstring src = TestPath(L"xvol_plain_src.dat");
  const std::wstring dst = other.ChildPath(L"xvol_plain_dst.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(src, "cross_volume_payload"));

  EXPECT_WIN32_ERROR(::MoveFileExW(src.c_str(), dst.c_str(), 0),
                     ERROR_NOT_SAME_DEVICE);
  EXPECT_WIN32_ERROR(
      ::MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING),
      ERROR_NOT_SAME_DEVICE);

  {
    auto h_src =
        core::CreateWin32File(src, DELETE | SYNCHRONIZE, core::kShareAll,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h_src);
    auto dst_nt = core::DosPathToNtPath(dst);
    ASSERT_NT_STATUS(dst_nt.status, STATUS_SUCCESS);
    ASSERT_TRUE(dst_nt.value.has_value());
    auto nt_ren = core::SetRenameInfo(h_src.value->get(), *dst_nt.value,
                                      nullptr, /*replace_if_exists=*/false);
    EXPECT_NT_STATUS(nt_ren.status, STATUS_NOT_SAME_DEVICE);
  }

  EXPECT_TRUE(helpers::CheckFileContents(src, "cross_volume_payload"));
  EXPECT_TRUE(helpers::CheckFileNotFound(dst));
}

// Spec: Win32 MoveFileExW(MOVEFILE_COPY_ALLOWED) -- moving a file off the
// volume under test copies it to the other volume and then deletes the source.
TEST_F(RenameMoveTest, CrossVolumeMoveCopyAllowedOutOfVolumeDeletesSource) {
  core::ScopedTempDir other;
  std::string reason;
  const OtherVolumeStatus other_st =
      AcquireOtherVolumeScratch(TempDir().Path(), &other, &reason);
  ASSERT_NE(other_st, OtherVolumeStatus::kError) << reason;
  if (other_st == OtherVolumeStatus::kSkip) {
    RecordSkipCategory("volume_policy");
    GTEST_SKIP() << reason;
  }

  const std::wstring src = TestPath(L"xvol_out_src.dat");
  const std::wstring dst = other.ChildPath(L"xvol_out_dst.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(src, "moved_out_payload"));

  ASSERT_WIN32_TRUE(
      ::MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_COPY_ALLOWED));

  EXPECT_TRUE(helpers::CheckFileNotFound(src));
  EXPECT_TRUE(helpers::CheckFileContents(dst, "moved_out_payload"));
}

// Spec: Win32 MoveFileExW(MOVEFILE_COPY_ALLOWED) -- moving a file from another
// volume onto the volume under test creates the target with the full contents
// and removes the source.
TEST_F(RenameMoveTest, CrossVolumeMoveCopyAllowedIntoVolumeCreatesTarget) {
  core::ScopedTempDir other;
  std::string reason;
  const OtherVolumeStatus other_st =
      AcquireOtherVolumeScratch(TempDir().Path(), &other, &reason);
  ASSERT_NE(other_st, OtherVolumeStatus::kError) << reason;
  if (other_st == OtherVolumeStatus::kSkip) {
    RecordSkipCategory("volume_policy");
    GTEST_SKIP() << reason;
  }

  const std::wstring src = other.ChildPath(L"xvol_in_src.dat");
  const std::wstring dst = TestPath(L"xvol_in_dst.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(src, "moved_in_payload"));

  ASSERT_WIN32_TRUE(
      ::MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_COPY_ALLOWED));

  EXPECT_TRUE(helpers::CheckFileNotFound(src));
  EXPECT_TRUE(helpers::CheckFileContents(dst, "moved_in_payload"));
}

// Spec: Win32 MoveFileExW / [MS-FSA] 2.1.5.15.12 -- renaming a directory
// subtree whose descendant files hold cached dirty writes and unmapped dirty
// sections concurrently with sibling creates/opens/closes succeeds and
// preserves every descendant's modified bytes.
TEST_F(RenameMoveTest, RenameSubtreeWithDirtyCachedAndUnmappedSections) {
  const std::wstring sub_a = TestPath(L"dirty_tree_a");
  const std::wstring sub_b = TestPath(L"dirty_tree_b");
  const std::wstring sib_dir = TestPath(L"dirty_tree_sib");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(sub_a.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW((sub_a + L"\\nested").c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(sib_dir.c_str(), nullptr));

  constexpr int kFilesPerKind = 3;
  constexpr size_t kMappedSize = 8192;
  std::vector<std::pair<std::wstring, std::string>> expected;
  for (int i = 0; i < kFilesPerKind; ++i) {
    const std::wstring cached_rel =
        L"nested\\cached_" + std::to_wstring(i) + L".dat";
    const std::string cached_data(4096, static_cast<char>('C' + i));
    ASSERT_WIN32_OK(
        core::WriteFileContents(sub_a + L"\\" + cached_rel, cached_data));
    expected.emplace_back(cached_rel, cached_data);

    const std::wstring mapped_rel =
        L"nested\\mapped_" + std::to_wstring(i) + L".dat";
    const std::wstring mapped_path = sub_a + L"\\" + mapped_rel;
    const std::string mapped_data(kMappedSize, static_cast<char>('M' + i));
    ASSERT_WIN32_OK(
        core::WriteFileContents(mapped_path, std::string(kMappedSize, '0')));
    auto fh = core::CreateWin32File(mapped_path, GENERIC_READ | GENERIC_WRITE,
                                    core::kShareAll, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(fh);
    core::UniqueHandle mapping(::CreateFileMappingW(
        fh.value->get(), nullptr, PAGE_READWRITE, 0, kMappedSize, nullptr));
    ASSERT_TRUE(mapping.valid()) << core::FormatWin32Error(::GetLastError());
    core::UniqueViewOfFile view(::MapViewOfFile(
        mapping.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, kMappedSize));
    ASSERT_TRUE(view.valid()) << core::FormatWin32Error(::GetLastError());
    // Close the file handle before dirtying and unmapping so cleanup cannot
    // flush and purge the section prior to the directory rename.
    fh.value->reset();
    std::memcpy(view.get(), mapped_data.data(), mapped_data.size());
    view.reset();
    mapping.reset();
    expected.emplace_back(mapped_rel, mapped_data);
  }

  auto shared = std::make_shared<RenameEnumStressShared>();
  shared->start_event.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(shared->start_event.valid());

  struct SiblingWorkerCtx {
    std::shared_ptr<RenameEnumStressShared> shared;
    std::wstring dir;
    int worker_id = 0;
  };
  auto sib_proc = [](LPVOID param) -> DWORD {
    auto *ctx = static_cast<SiblingWorkerCtx *>(param);
    if (!WaitForStressStart(*ctx->shared)) {
      return 0;
    }
    for (int i = 0;
         i < 2000 && !ctx->shared->stop.load(std::memory_order_acquire); ++i) {
      const std::wstring p = ctx->dir + L"\\w" +
                             std::to_wstring(ctx->worker_id) + L"_" +
                             std::to_wstring(i % 8) + L".tmp";
      auto h = core::CreateWin32File(p, GENERIC_READ | GENERIC_WRITE | DELETE,
                                     core::kShareAll, CREATE_ALWAYS,
                                     FILE_ATTRIBUTE_NORMAL);
      if (!h) {
        ctx->shared->RecordError("sibling create failed: " +
                                 core::FormatWin32Error(h.error));
        return 1;
      }
    }
    return 0;
  };

  ScopedThread workers[2];
  StressStopGuard stop_guard{shared};

  for (int i = 0; i < 2; ++i) {
    auto ctx = std::make_shared<SiblingWorkerCtx>();
    ctx->shared = shared;
    ctx->dir = sib_dir;
    ctx->worker_id = i;
    ASSERT_TRUE(workers[i].Start(sib_proc, std::move(ctx)));
  }

  EXPECT_TRUE(WaitForWorkersParked(*shared, /*expected=*/2, 5000))
      << "Not all sibling create workers parked before start";
  ASSERT_WIN32_TRUE(::SetEvent(shared->start_event.get()));
  for (int i = 0; i < 10; ++i) {
    ASSERT_WIN32_TRUE(::MoveFileExW(sub_a.c_str(), sub_b.c_str(), 0))
        << "iter=" << i;
    ASSERT_WIN32_TRUE(::MoveFileExW(sub_b.c_str(), sub_a.c_str(), 0))
        << "iter=" << i;
  }
  ASSERT_WIN32_TRUE(::MoveFileExW(sub_a.c_str(), sub_b.c_str(), 0));

  shared->stop.store(true, std::memory_order_release);
  const DWORD timeout_ms = Config().timing.async_timeout_ms * 4;
  for (int i = 0; i < 2; ++i) {
    ASSERT_TRUE(workers[i].Join(timeout_ms));
  }
  EXPECT_EQ(shared->error_count.load(std::memory_order_relaxed), 0)
      << shared->FormatErrors("; ");

  EXPECT_TRUE(helpers::CheckFileNotFound(sub_a));
  for (const auto &[rel, data] : expected) {
    EXPECT_TRUE(helpers::CheckFileContents(sub_b + L"\\" + rel, data))
        << core::WideToUtf8(rel);
  }
}

// Spec: Win32 MoveFileExW / [MS-FSA] 2.1.5.15.12 -- on a case-insensitive
// mount, moving a directory by its original casing to a different parent
// preserves dirty unmapped data-section writes on descendants opened through
// a different casing.
TEST_F(RenameMoveTest, RenameSubtreeWithMixedCaseDirtyUnmappedSection) {
  const std::wstring src_parent = TestPath(L"mixed_src");
  const std::wstring dst_parent = TestPath(L"mixed_dst");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(src_parent.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dst_parent.c_str(), nullptr));
  const std::wstring sub_upper = src_parent + L"\\DIRTY_TREE_A";
  const std::wstring sub_lower = src_parent + L"\\dirty_tree_a";
  const std::wstring sub_dst = dst_parent + L"\\dirty_tree_b";
  // Create the directory under lowercase casing so its cached directory FCB
  // carries lowercase while descendants are opened and dirtied via uppercase,
  // and move across distinct parent directories so flushing the destination
  // parent does not mask flushing the renamed source subtree.
  ASSERT_WIN32_TRUE(::CreateDirectoryW(sub_lower.c_str(), nullptr));
  const auto upper_attrs = core::QueryWin32Attributes(sub_upper);
  if (!upper_attrs && upper_attrs.error == ERROR_FILE_NOT_FOUND) {
    RecordSkipCategory("volume_policy");
    GTEST_SKIP() << "Requires a case-insensitive test directory.";
  }
  ASSERT_WIN32_OK(upper_attrs);
  ASSERT_WIN32_TRUE(
      ::CreateDirectoryW((sub_upper + L"\\nested").c_str(), nullptr));

  constexpr int kFileCount = 3;
  constexpr size_t kMappedSize = 8192;
  std::vector<std::pair<std::wstring, std::string>> expected;
  for (int i = 0; i < kFileCount; ++i) {
    const std::wstring rel = L"nested\\mapped_" + std::to_wstring(i) + L".dat";
    const std::wstring path = sub_upper + L"\\" + rel;
    const std::string data(kMappedSize, static_cast<char>('M' + i));
    ASSERT_WIN32_OK(
        core::WriteFileContents(path, std::string(kMappedSize, '0')));
    auto fh = core::CreateWin32File(path, GENERIC_READ | GENERIC_WRITE,
                                    core::kShareAll, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(fh);
    core::UniqueHandle mapping(::CreateFileMappingW(
        fh.value->get(), nullptr, PAGE_READWRITE, 0, kMappedSize, nullptr));
    ASSERT_TRUE(mapping.valid()) << core::FormatWin32Error(::GetLastError());
    core::UniqueViewOfFile view(::MapViewOfFile(
        mapping.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, kMappedSize));
    ASSERT_TRUE(view.valid()) << core::FormatWin32Error(::GetLastError());
    fh.value->reset();
    std::memcpy(view.get(), data.data(), data.size());
    view.reset();
    mapping.reset();
    expected.emplace_back(rel, data);
  }

  ASSERT_WIN32_TRUE(::MoveFileExW(sub_lower.c_str(), sub_dst.c_str(), 0));
  EXPECT_TRUE(helpers::CheckFileNotFound(sub_upper));
  for (const auto &[rel, data] : expected) {
    EXPECT_TRUE(helpers::CheckFileContents(sub_dst + L"\\" + rel, data))
        << core::WideToUtf8(rel);
  }
}

// Spec: [MS-FSA] 2.1.5.15.12 / FileRenameInformationEx -- chained POSIX
// renames over open handles detach displaced targets without invalidating open
// handle reads/queries, and concurrent creates at the old and new paths
// complete cleanly across handle close.
TEST_F(RenameMoveTest, PosixRenameReplaceChainOverOpenHandlesAndCreates) {
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1709);
  REQUIRE_FS_CAPABILITY(FsCapability::kPosixUnlinkRename);

  constexpr int kIterations = 15;
  const std::wstring dir = TestPath(L"replace_chain_dir");
  const std::wstring trash_dir = TestPath(L"replace_chain_trash");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(trash_dir.c_str(), nullptr));
  const std::wstring path_a = dir + L"\\a.dat";
  const std::wstring path_b = dir + L"\\b.dat";
  const std::wstring path_c = dir + L"\\c.dat";
  const std::wstring path_d = dir + L"\\d.dat";
  const std::wstring nt_a = TestNtPath(L"replace_chain_dir\\a.dat");
  const std::wstring nt_b = TestNtPath(L"replace_chain_dir\\b.dat");
  const std::wstring nt_c = TestNtPath(L"replace_chain_dir\\c.dat");
  const std::wstring nt_d = TestNtPath(L"replace_chain_dir\\d.dat");
  const ULONG kPosixReplace =
      nt::kFileRenameReplaceIfExists | nt::kFileRenamePosixSemantics;

  auto create_new_file = [](const std::wstring &p, std::string_view data) {
    auto h = core::CreateWin32File(p, GENERIC_WRITE, core::kShareAll,
                                   CREATE_NEW, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h) << core::WideToUtf8(p);
    ASSERT_WIN32_OK(
        core::WriteAllBytes(h.value->get(), data.data(), data.size()));
  };

  auto shared = std::make_shared<RenameEnumStressShared>();
  shared->start_event.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(shared->start_event.valid());

  auto opener_ctx = std::make_shared<ConcurrentOpenWorkerContext>();
  opener_ctx->shared = shared;
  opener_ctx->nt_paths = {nt_a, nt_b, nt_c, nt_d};
  opener_ctx->worker_id = 0;
  opener_ctx->max_iterations = 4000;
  // Unlinking/deleting files with open handles can transiently return
  // STATUS_DELETE_PENDING on concurrent opens; keep STATUS_ACCESS_DENIED and
  // STATUS_CANNOT_DELETE rejected.
  opener_ctx->allow_delete_pending = true;

  ScopedThread opener;
  StressStopGuard stop_guard{shared};

  ASSERT_TRUE(opener.Start(&ConcurrentOpenWorkerProc, opener_ctx));
  EXPECT_TRUE(WaitForWorkersParked(*shared, /*expected=*/1, 5000))
      << "Opener worker did not park before start";
  ASSERT_WIN32_TRUE(::SetEvent(shared->start_event.get()));

  for (int i = 0; i < kIterations; ++i) {
    ASSERT_NO_FATAL_FAILURE(create_new_file(path_a, "payload_a"));
    ASSERT_NO_FATAL_FAILURE(create_new_file(path_b, "payload_b"));
    ASSERT_NO_FATAL_FAILURE(create_new_file(path_c, "payload_c"));

    auto h_b = core::CreateWin32File(
        path_b, FILE_READ_DATA | FILE_READ_ATTRIBUTES | DELETE | SYNCHRONIZE,
        core::kShareAll, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h_b);
    auto h_c = core::CreateWin32File(
        path_c, FILE_READ_DATA | FILE_READ_ATTRIBUTES | DELETE | SYNCHRONIZE,
        core::kShareAll, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h_c);

    auto r1 = OpenAndRenameEx(path_a, nt_b, kPosixReplace);
    ASSERT_WIN32_OK(r1);
    ASSERT_NT_STATUS(*r1.value, STATUS_SUCCESS) << "iter=" << i;

    auto r2 = OpenAndRenameEx(path_b, nt_c, kPosixReplace);
    ASSERT_WIN32_OK(r2);
    ASSERT_NT_STATUS(*r2.value, STATUS_SUCCESS) << "iter=" << i;

    // Displaced single-link handles remain readable and queryable until closed.
    auto std_b = core::QueryStandardInfo(h_b.value->get());
    ASSERT_NT_STATUS(std_b.status, STATUS_SUCCESS);
    EXPECT_EQ(std_b.value->delete_pending, TRUE);
    EXPECT_EQ(std_b.value->number_of_links, 0UL);
    auto std_c = core::QueryStandardInfo(h_c.value->get());
    ASSERT_NT_STATUS(std_c.status, STATUS_SUCCESS);
    EXPECT_EQ(std_c.value->delete_pending, TRUE);
    EXPECT_EQ(std_c.value->number_of_links, 0UL);

    auto rd_b = core::ReadAllBytes(h_b.value->get());
    ASSERT_WIN32_OK(rd_b);
    EXPECT_EQ(*rd_b.value, "payload_b");
    auto rd_c = core::ReadAllBytes(h_c.value->get());
    ASSERT_WIN32_OK(rd_c);
    EXPECT_EQ(*rd_c.value, "payload_c");

    // Re-create at the vacated source path while replaced handles remain open.
    ASSERT_NO_FATAL_FAILURE(create_new_file(path_a, "fresh_a"));

    // Attempt re-renaming the displaced 0-link handle; NTFS rejects with
    // STATUS_ACCESS_DENIED.
    const auto re_ren =
        core::SetRenameInfoEx(h_b.value->get(), nt_d, nullptr, kPosixReplace);
    EXPECT_NT_STATUS(re_ren.status, STATUS_ACCESS_DENIED);

    h_b.value->reset();
    h_c.value->reset();
    EXPECT_TRUE(helpers::CheckFileNotFound(path_b));
    EXPECT_TRUE(helpers::CheckFileNotFound(path_d));
    EXPECT_TRUE(
        helpers::CheckDirEntries(dir, {L".", L"..", L"a.dat", L"c.dat"}));
    EXPECT_TRUE(helpers::CheckFileContents(path_c, "payload_a"));
    EXPECT_TRUE(helpers::CheckFileContents(path_a, "fresh_a"));
    if (i == kIterations - 1) {
      // Wait before unlinking path_a and path_c so the opener still has live
      // targets if the loop outran it.
      WaitForOpenerParticipation(*shared, {opener_ctx},
                                 Config().timing.async_timeout_ms * 4);
    }
    const std::wstring prefix = L"iter_" + std::to_wstring(i) + L"_";
    const auto aside_delete = [&](const std::wstring &p, const wchar_t *leaf,
                                  bool ignore_missing) {
      const std::wstring rel = L"replace_chain_trash\\" + prefix + leaf;
      return RenameAsideAndDeleteFile(p, TestPath(rel), TestNtPath(rel),
                                      ignore_missing);
    };
    ASSERT_TRUE(aside_delete(path_a, L"a.dat", /*ignore_missing=*/false));
    ASSERT_TRUE(aside_delete(path_c, L"c.dat", /*ignore_missing=*/false));
    ASSERT_TRUE(aside_delete(path_d, L"d.dat", /*ignore_missing=*/true));
    EXPECT_TRUE(helpers::CheckFileNotFound(path_a));
    EXPECT_TRUE(helpers::CheckFileNotFound(path_c));
  }

  shared->stop.store(true, std::memory_order_release);
  ASSERT_TRUE(opener.Join(Config().timing.async_timeout_ms * 4));
  EXPECT_EQ(shared->error_count.load(std::memory_order_acquire), 0)
      << shared->FormatErrors("; ");
  EXPECT_GT(opener_ctx->success_count.load(std::memory_order_acquire), 0)
      << "opener completed zero successful opens";
}

// Spec: [MS-FSCC] 2.4.43 / [MS-FSA] 2.1.5.15.12 -- FILE_RENAME_POSIX_SEMANTICS
// without FILE_RENAME_REPLACE_IF_EXISTS renames onto missing names and allows
// same-file exact or case-only renames (even with share=0), while rejecting
// any existing distinct target with STATUS_OBJECT_NAME_COLLISION.
TEST_F(RenameMoveTest, PosixRenameWithoutReplaceFlagDoesNotOverwrite) {
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1709);
  REQUIRE_FS_CAPABILITY(FsCapability::kPosixUnlinkRename);

  constexpr ULONG kPosixOnly = nt::kFileRenamePosixSemantics;
  constexpr ULONG kPosixReplace =
      nt::kFileRenameReplaceIfExists | nt::kFileRenamePosixSemantics;

  const std::wstring s1 = TestPath(L"p02_s1.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(s1, "one"));
  auto r_simple = OpenAndRenameEx(s1, L"p02_m1.dat", kPosixOnly);
  ASSERT_WIN32_OK(r_simple);
  EXPECT_NT_STATUS(*r_simple.value, STATUS_SUCCESS);
  EXPECT_TRUE(helpers::CheckFileContents(TestPath(L"p02_m1.dat"), "one"));

  const std::wstring s2 = TestPath(L"p02_s2.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(s2, "two"));
  auto r_qual = OpenAndRenameEx(s2, TestNtPath(L"p02_m2.dat"), kPosixOnly);
  ASSERT_WIN32_OK(r_qual);
  EXPECT_NT_STATUS(*r_qual.value, STATUS_SUCCESS);
  EXPECT_TRUE(helpers::CheckFileContents(TestPath(L"p02_m2.dat"), "two"));

  const std::wstring src = TestPath(L"p02_src.dat");
  const std::wstring dst = TestPath(L"p02_dst.dat");
  const std::wstring nt_dst = TestNtPath(L"p02_dst.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(src, "src"));
  ASSERT_WIN32_OK(core::WriteFileContents(dst, "dst"));

  auto r_closed = OpenAndRenameEx(src, nt_dst, kPosixOnly);
  ASSERT_WIN32_OK(r_closed);
  EXPECT_NT_STATUS(*r_closed.value, STATUS_OBJECT_NAME_COLLISION);

  {
    auto h = core::CreateWin32File(dst, FILE_READ_DATA | SYNCHRONIZE,
                                   core::kShareAll, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h);
    auto r = OpenAndRenameEx(src, nt_dst, kPosixOnly);
    ASSERT_WIN32_OK(r);
    EXPECT_NT_STATUS(*r.value, STATUS_OBJECT_NAME_COLLISION);
  }
  {
    auto h = core::CreateWin32File(dst, FILE_READ_DATA | SYNCHRONIZE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h);
    auto r = OpenAndRenameEx(src, nt_dst, kPosixOnly);
    ASSERT_WIN32_OK(r);
    EXPECT_NT_STATUS(*r.value, STATUS_OBJECT_NAME_COLLISION);
  }
  {
    auto h = core::CreateWin32File(dst, DELETE | SYNCHRONIZE, core::kShareAll,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h);
    ASSERT_NT_STATUS(core::SetDisposition(h.value->get(), true).status,
                     STATUS_SUCCESS);
    auto rq = OpenAndRenameEx(src, nt_dst, kPosixOnly);
    ASSERT_WIN32_OK(rq);
    EXPECT_NT_STATUS(*rq.value, STATUS_OBJECT_NAME_COLLISION);
    auto rs = OpenAndRenameEx(src, L"p02_dst.dat", kPosixOnly);
    ASSERT_WIN32_OK(rs);
    EXPECT_NT_STATUS(*rs.value, STATUS_OBJECT_NAME_COLLISION);
  }

  // Same-file exact and case-only renames succeed even with share_access == 0.
  const std::wstring same = TestPath(L"p02_same.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(same, "same"));
  auto hs = core::CreateWin32File(same, DELETE | SYNCHRONIZE, 0, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(hs);
  EXPECT_NT_STATUS(
      core::SetRenameInfoEx(hs.value->get(), TestNtPath(L"p02_same.dat"),
                            nullptr, kPosixOnly)
          .status,
      STATUS_SUCCESS);
  EXPECT_NT_STATUS(
      core::SetRenameInfoEx(hs.value->get(), TestNtPath(L"P02_SAME.DAT"),
                            nullptr, kPosixOnly)
          .status,
      STATUS_SUCCESS);
  EXPECT_NT_STATUS(
      core::SetRenameInfoEx(hs.value->get(), TestNtPath(L"P02_SaMe.DaT"),
                            nullptr, kPosixReplace)
          .status,
      STATUS_SUCCESS);
  EXPECT_NT_STATUS(core::SetRenameInfoEx(hs.value->get(), L"P02_SaMe.DaT",
                                         nullptr, kPosixReplace)
                       .status,
                   STATUS_SUCCESS);
}

// Spec: [MS-FSCC] 2.4.43 / [MS-FSA] 2.1.5.15.12 -- POSIX replace requires
// FILE_SHARE_DELETE on every data/execute/delete open (checked before legacy
// delete-pending), ignores pure metadata-only opens with share=0, allows
// replacing an open FILE_DELETE_ON_CLOSE handle without deleting the
// replacement on close, and rejects once delete-on-close transfers on close.
TEST_F(RenameMoveTest, PosixRenameShareDeleteAndMetadataOnlyOpens) {
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1709);
  REQUIRE_FS_CAPABILITY(FsCapability::kPosixUnlinkRename);

  constexpr ULONG kPosixReplace =
      nt::kFileRenameReplaceIfExists | nt::kFileRenamePosixSemantics;
  constexpr ULONG kSync = nt::kFileSynchronousIoNonalert;
  constexpr ULONG kShareRw = FILE_SHARE_READ | FILE_SHARE_WRITE;

  struct ShareCase {
    const wchar_t *tag;
    ACCESS_MASK access;
    ULONG share;
    ULONG opts;
    bool simple;
    bool set_delete_pending;
    NTSTATUS expected;
  };
  const std::array<ShareCase, 12> cases = {{
      {L"rd_nod", FILE_READ_DATA | SYNCHRONIZE, kShareRw, kSync, false, false,
       STATUS_SHARING_VIOLATION},
      {L"rd_0", FILE_READ_DATA | SYNCHRONIZE, 0, kSync, false, false,
       STATUS_SHARING_VIOLATION},
      {L"rd_nod_simple", FILE_READ_DATA | SYNCHRONIZE, kShareRw, kSync, true,
       false, STATUS_SHARING_VIOLATION},
      {L"wr_nod", FILE_WRITE_DATA | SYNCHRONIZE, kShareRw, kSync, false, false,
       STATUS_SHARING_VIOLATION},
      {L"del_nod", DELETE | SYNCHRONIZE, kShareRw, kSync, false, false,
       STATUS_SHARING_VIOLATION},
      {L"exec_nod", FILE_EXECUTE | SYNCHRONIZE, kShareRw, kSync, false, false,
       STATUS_SHARING_VIOLATION},
      {L"dp_nod", DELETE | FILE_READ_DATA | SYNCHRONIZE, kShareRw, kSync, false,
       true, STATUS_SHARING_VIOLATION},
      {L"dp_simple", DELETE | SYNCHRONIZE, core::kShareAll, kSync, true, true,
       STATUS_DELETE_PENDING},
      {L"rd_d_only", FILE_READ_DATA | SYNCHRONIZE, FILE_SHARE_DELETE, kSync,
       false, false, STATUS_SUCCESS},
      {L"rattr_0", FILE_READ_ATTRIBUTES, 0, 0, false, false, STATUS_SUCCESS},
      {L"wattr_0", FILE_WRITE_ATTRIBUTES, 0, 0, false, false, STATUS_SUCCESS},
      {L"sync_0", SYNCHRONIZE, 0, 0, false, false, STATUS_SUCCESS},
  }};

  for (const auto &tc : cases) {
    SCOPED_TRACE(core::WideToUtf8(tc.tag));
    const std::wstring s_leaf = std::wstring(L"psh_s_") + tc.tag;
    const std::wstring t_leaf = std::wstring(L"psh_t_") + tc.tag;
    const std::wstring s = TestPath(s_leaf);
    const std::wstring t = TestPath(t_leaf);
    ASSERT_WIN32_OK(core::WriteFileContents(s, "src"));
    ASSERT_WIN32_OK(core::WriteFileContents(t, "tgt"));
    auto ht =
        core::NtOpenFilePath(TestNtPath(t_leaf), tc.access, tc.share, tc.opts);
    ASSERT_NT_STATUS(ht.status, STATUS_SUCCESS);
    if (tc.set_delete_pending) {
      ASSERT_NT_STATUS(core::SetDisposition(ht.value->get(), true).status,
                       STATUS_SUCCESS);
    }
    const std::wstring target_arg = tc.simple ? t_leaf : TestNtPath(t_leaf);
    auto ren = OpenAndRenameEx(s, target_arg, kPosixReplace);
    ASSERT_WIN32_OK(ren);
    if (tc.expected == STATUS_SHARING_VIOLATION) {
      EXPECT_TRUE(CheckPosixReplaceShareDeleteRejected(*ren.value, Os().build));
    } else {
      EXPECT_NT_STATUS(*ren.value, tc.expected);
    }
    ht.value->reset();
    if (tc.expected == STATUS_SUCCESS) {
      EXPECT_TRUE(helpers::CheckFileContents(t, "src"));
    }
  }

  // Open FILE_DELETE_ON_CLOSE handle: noD fails, RWD succeeds and closing the
  // displaced handle must not delete the replacement.
  const std::wstring doc_s = TestPath(L"psh_doc_s.dat");
  const std::wstring doc_t = TestPath(L"psh_doc_t.dat");
  const std::wstring doc_nt = TestNtPath(L"psh_doc_t.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(doc_s, "replacement"));
  ASSERT_WIN32_OK(core::WriteFileContents(doc_t, "original"));
  {
    auto h_nod =
        core::NtOpenFilePath(doc_nt, FILE_READ_DATA | DELETE | SYNCHRONIZE,
                             kShareRw, kSync | nt::kFileDeleteOnClose);
    ASSERT_NT_STATUS(h_nod.status, STATUS_SUCCESS);
    auto r = OpenAndRenameEx(doc_s, doc_nt, kPosixReplace);
    ASSERT_WIN32_OK(r);
    EXPECT_TRUE(CheckPosixReplaceShareDeleteRejected(*r.value, Os().build));
  }
  ASSERT_WIN32_OK(core::WriteFileContents(doc_t, "original2"));
  {
    auto h_rwd =
        core::NtOpenFilePath(doc_nt, FILE_READ_DATA | DELETE | SYNCHRONIZE,
                             core::kShareAll, kSync | nt::kFileDeleteOnClose);
    ASSERT_NT_STATUS(h_rwd.status, STATUS_SUCCESS);
    auto r = OpenAndRenameEx(doc_s, doc_nt, kPosixReplace);
    ASSERT_WIN32_OK(r);
    ASSERT_NT_STATUS(*r.value, STATUS_SUCCESS);
  }
  EXPECT_TRUE(helpers::CheckFileContents(doc_t, "replacement"));

  // Once a FILE_DELETE_ON_CLOSE handle closes while a second handle stays open,
  // the target is legacy delete-pending and blocks POSIX replace.
  const std::wstring xf_s = TestPath(L"psh_xf_s.dat");
  const std::wstring xf_t = TestPath(L"psh_xf_t.dat");
  const std::wstring xf_nt = TestNtPath(L"psh_xf_t.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(xf_s, "src"));
  ASSERT_WIN32_OK(core::WriteFileContents(xf_t, "tgt"));
  auto h1 = core::NtOpenFilePath(xf_nt, DELETE | SYNCHRONIZE, core::kShareAll,
                                 kSync | nt::kFileDeleteOnClose);
  ASSERT_NT_STATUS(h1.status, STATUS_SUCCESS);
  auto h2 = core::NtOpenFilePath(xf_nt, FILE_READ_DATA | SYNCHRONIZE,
                                 core::kShareAll, kSync);
  ASSERT_NT_STATUS(h2.status, STATUS_SUCCESS);
  h1.value->reset();
  auto r_xf = OpenAndRenameEx(xf_s, xf_nt, kPosixReplace);
  ASSERT_WIN32_OK(r_xf);
  EXPECT_NT_STATUS(*r_xf.value, STATUS_DELETE_PENDING);
}

// Spec: WDK FILE_RENAME_INFORMATION / [MS-FSCC] 2.4.43 (Win10 1809+) --
// POSIX-replacing an open READONLY target requires
// FILE_RENAME_IGNORE_READONLY_ATTRIBUTE, FILE_SHARE_DELETE (checked first),
// and FILE_WRITE_ATTRIBUTES on the target, and preserves READONLY on the
// displaced handle.
TEST_F(RenameMoveTest, PosixRenameIgnoreReadOnlyOpenTarget) {
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1809);
  REQUIRE_FS_CAPABILITY(FsCapability::kPosixUnlinkRename);
  REQUIRE_FS_CAPABILITY(FsCapability::kPersistentAcls);

  constexpr ULONG kPosixReplace =
      nt::kFileRenameReplaceIfExists | nt::kFileRenamePosixSemantics;
  constexpr ULONG kPosixReplaceIgnoreRo =
      kPosixReplace | nt::kFileRenameIgnoreReadonlyAttribute;
  constexpr wchar_t kDenyWriteAttrsSddl[] =
      L"D:P(D;;0x00000100;;;WD)(A;;0x001F00FF;;;WD)";

  const std::wstring src = TestPath(L"pro_src.dat");
  const std::wstring dst = TestPath(L"pro_dst.dat");
  const std::wstring nt_dst = TestNtPath(L"pro_dst.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(src, "new_bytes"));
  ASSERT_WIN32_OK(
      core::WriteFileContents(dst, "old_ro", FILE_ATTRIBUTE_READONLY));
  PathCleanupGuard guard(dst, /*restore_dacl=*/true);

  {
    auto h_nod = core::CreateWin32File(
        dst, FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h_nod);
    auto r = OpenAndRenameEx(src, nt_dst, kPosixReplaceIgnoreRo);
    ASSERT_WIN32_OK(r);
    EXPECT_TRUE(CheckPosixReplaceShareDeleteRejected(*r.value, Os().build));
  }

  auto h_dst = core::CreateWin32File(
      dst, FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE, core::kShareAll,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_dst);

  auto r_no_flag = OpenAndRenameEx(src, nt_dst, kPosixReplace);
  ASSERT_WIN32_OK(r_no_flag);
  EXPECT_NT_STATUS(*r_no_flag.value, STATUS_ACCESS_DENIED);

  ASSERT_WIN32_OK(
      core::SetFileSddl(dst, DACL_SECURITY_INFORMATION, kDenyWriteAttrsSddl));
  auto r_deny = OpenAndRenameEx(src, nt_dst, kPosixReplaceIgnoreRo);
  ASSERT_WIN32_OK(r_deny);
  EXPECT_NT_STATUS(*r_deny.value, STATUS_ACCESS_DENIED);

  ASSERT_WIN32_OK(
      core::SetFileSddl(dst, DACL_SECURITY_INFORMATION, L"D:P(A;;FA;;;WD)"));
  auto r_ok = OpenAndRenameEx(src, nt_dst, kPosixReplaceIgnoreRo);
  ASSERT_WIN32_OK(r_ok);
  ASSERT_NT_STATUS(*r_ok.value, STATUS_SUCCESS);
  guard.armed = false;

  auto basic = core::QueryBasicInfo(h_dst.value->get());
  ASSERT_NT_STATUS(basic.status, STATUS_SUCCESS);
  EXPECT_NE(basic.value->file_attributes & FILE_ATTRIBUTE_READONLY, 0UL);
  auto std_info = core::QueryStandardInfo(h_dst.value->get());
  ASSERT_NT_STATUS(std_info.status, STATUS_SUCCESS);
  EXPECT_EQ(std_info.value->number_of_links, 0UL);
  EXPECT_EQ(std_info.value->delete_pending, TRUE);

  auto new_attrs = core::QueryWin32Attributes(dst);
  ASSERT_WIN32_OK(new_attrs);
  EXPECT_EQ(*new_attrs.value & FILE_ATTRIBUTE_READONLY, 0UL);
  EXPECT_TRUE(helpers::CheckFileContents(dst, "new_bytes"));
}

// Spec: [MS-FSCC] 2.4.43 / NTFS POSIX rename (Win10 1809+) -- file/directory
// type mismatches fail with STATUS_FILE_IS_A_DIRECTORY or
// STATUS_NOT_A_DIRECTORY ahead of share checks, a directory can POSIX-replace
// a closed or open empty directory (not a non-empty one), and the displaced
// directory handle blocks re-rename, disposition, relative opens, and new
// directory watches without aliasing the replacement.
TEST_F(RenameMoveTest, PosixRenameDirectoryTargetsAndDisplacedDir) {
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1809);
  REQUIRE_FS_CAPABILITY(FsCapability::kPosixUnlinkRename);
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  constexpr ULONG kPosixReplace =
      nt::kFileRenameReplaceIfExists | nt::kFileRenamePosixSemantics;
  constexpr ULONG kPosixReplaceIgnoreRo =
      kPosixReplace | nt::kFileRenameIgnoreReadonlyAttribute;
  constexpr ULONG kSync = nt::kFileSynchronousIoNonalert;
  constexpr ULONG kDirOpts =
      nt::kFileDirectoryFile | nt::kFileOpenForBackupIntent | kSync;
  constexpr ULONG kShareRw = FILE_SHARE_READ | FILE_SHARE_WRITE;

  // File -> directory (closed, open noD, delete-pending, non-empty).
  const std::wstring f = TestPath(L"pd_file.dat");
  const std::wstring ed = TestPath(L"pd_ed");
  const std::wstring nt_ed = TestNtPath(L"pd_ed");
  ASSERT_WIN32_OK(core::WriteFileContents(f, "x"));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(ed.c_str(), nullptr));
  auto r_f_ed = OpenAndRenameEx(f, nt_ed, kPosixReplace);
  ASSERT_WIN32_OK(r_f_ed);
  EXPECT_NT_STATUS(*r_f_ed.value, STATUS_FILE_IS_A_DIRECTORY);
  {
    auto hd = core::NtOpenFilePath(nt_ed, FILE_READ_DATA | SYNCHRONIZE,
                                   kShareRw, kDirOpts);
    ASSERT_NT_STATUS(hd.status, STATUS_SUCCESS);
    auto r = OpenAndRenameEx(f, nt_ed, kPosixReplace);
    ASSERT_WIN32_OK(r);
    EXPECT_NT_STATUS(*r.value, STATUS_FILE_IS_A_DIRECTORY);
  }
  {
    auto hd = core::NtOpenFilePath(nt_ed, DELETE | SYNCHRONIZE, core::kShareAll,
                                   kDirOpts);
    ASSERT_NT_STATUS(hd.status, STATUS_SUCCESS);
    ASSERT_NT_STATUS(core::SetDisposition(hd.value->get(), true).status,
                     STATUS_SUCCESS);
    auto r = OpenAndRenameEx(f, nt_ed, kPosixReplace);
    ASSERT_WIN32_OK(r);
    EXPECT_NT_STATUS(*r.value, STATUS_FILE_IS_A_DIRECTORY);
  }

  // Directory -> file (closed, open noD).
  const std::wstring sd = TestPath(L"pd_sd");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(sd.c_str(), nullptr));
  auto r_d_f = OpenAndRenameEx(sd, TestNtPath(L"pd_file.dat"), kPosixReplace,
                               FILE_FLAG_BACKUP_SEMANTICS);
  ASSERT_WIN32_OK(r_d_f);
  EXPECT_NT_STATUS(*r_d_f.value, STATUS_NOT_A_DIRECTORY);
  {
    auto hf =
        core::NtOpenFilePath(TestNtPath(L"pd_file.dat"),
                             FILE_READ_DATA | SYNCHRONIZE, kShareRw, kSync);
    ASSERT_NT_STATUS(hf.status, STATUS_SUCCESS);
    auto r = OpenAndRenameEx(sd, TestNtPath(L"pd_file.dat"), kPosixReplace,
                             FILE_FLAG_BACKUP_SEMANTICS);
    ASSERT_WIN32_OK(r);
    EXPECT_NT_STATUS(*r.value, STATUS_NOT_A_DIRECTORY);
  }

  // File and directory -> non-empty directory (closed and open noD).
  const std::wstring ned = TestPath(L"pd_ned");
  const std::wstring nt_ned = TestNtPath(L"pd_ned");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(ned.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(ned + L"\\c.dat", "c"));
  auto r_f_ned = OpenAndRenameEx(f, nt_ned, kPosixReplace);
  ASSERT_WIN32_OK(r_f_ned);
  EXPECT_NT_STATUS(*r_f_ned.value, STATUS_FILE_IS_A_DIRECTORY);
  auto r_d_ned =
      OpenAndRenameEx(sd, nt_ned, kPosixReplace, FILE_FLAG_BACKUP_SEMANTICS);
  ASSERT_WIN32_OK(r_d_ned);
  EXPECT_NT_STATUS(*r_d_ned.value, STATUS_DIRECTORY_NOT_EMPTY);
  {
    auto hd = core::NtOpenFilePath(nt_ned, FILE_READ_DATA | SYNCHRONIZE,
                                   kShareRw, kDirOpts);
    ASSERT_NT_STATUS(hd.status, STATUS_SUCCESS);
    auto r =
        OpenAndRenameEx(sd, nt_ned, kPosixReplace, FILE_FLAG_BACKUP_SEMANTICS);
    ASSERT_WIN32_OK(r);
    EXPECT_TRUE(CheckPosixReplaceShareDeleteRejected(
        *r.value, Os().build, STATUS_DIRECTORY_NOT_EMPTY));
  }

  // Directory -> closed read-only empty directory (0x03 denied, 0x43 ok).
  const std::wstring ed_ro = TestPath(L"pd_ed_ro");
  const std::wstring nt_ed_ro = TestNtPath(L"pd_ed_ro");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(ed_ro.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::SetFileAttributesW(
      ed_ro.c_str(), FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY));
  PathCleanupGuard ro_guard(ed_ro, /*restore_dacl=*/false);
  auto r_ro =
      OpenAndRenameEx(sd, nt_ed_ro, kPosixReplace, FILE_FLAG_BACKUP_SEMANTICS);
  ASSERT_WIN32_OK(r_ro);
  EXPECT_NT_STATUS(*r_ro.value, STATUS_ACCESS_DENIED);
  auto r_ro_ok = OpenAndRenameEx(sd, nt_ed_ro, kPosixReplaceIgnoreRo,
                                 FILE_FLAG_BACKUP_SEMANTICS);
  ASSERT_WIN32_OK(r_ro_ok);
  ASSERT_NT_STATUS(*r_ro_ok.value, STATUS_SUCCESS);
  ro_guard.armed = false;

  // Directory -> open empty directory (noD denied, RWD + DOC succeeds).
  const std::wstring sd2 = TestPath(L"pd_sd2");
  const std::wstring ed2 = TestPath(L"pd_ed2");
  const std::wstring nt_ed2 = TestNtPath(L"pd_ed2");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(sd2.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(sd2 + L"\\inside.dat", "hi"));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(ed2.c_str(), nullptr));
  {
    auto hd_nod = core::NtOpenFilePath(nt_ed2, FILE_READ_DATA | SYNCHRONIZE,
                                       kShareRw, kDirOpts);
    ASSERT_NT_STATUS(hd_nod.status, STATUS_SUCCESS);
    auto r =
        OpenAndRenameEx(sd2, nt_ed2, kPosixReplace, FILE_FLAG_BACKUP_SEMANTICS);
    ASSERT_WIN32_OK(r);
    EXPECT_TRUE(CheckPosixReplaceShareDeleteRejected(*r.value, Os().build));
  }

  auto hd = core::NtOpenFilePath(
      nt_ed2, FILE_READ_DATA | FILE_READ_ATTRIBUTES | DELETE | SYNCHRONIZE,
      core::kShareAll, kDirOpts | nt::kFileDeleteOnClose);
  ASSERT_NT_STATUS(hd.status, STATUS_SUCCESS);
  core::UniqueHandle hd_ov(::CreateFileW(
      ed2.c_str(), FILE_LIST_DIRECTORY, core::kShareAll, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(hd_ov.valid()) << core::FormatWin32Error(::GetLastError());
  auto r_open =
      OpenAndRenameEx(sd2, nt_ed2, kPosixReplace, FILE_FLAG_BACKUP_SEMANTICS);
  ASSERT_WIN32_OK(r_open);
  ASSERT_NT_STATUS(*r_open.value, STATUS_SUCCESS);

  auto std_d = core::QueryStandardInfo(hd.value->get());
  ASSERT_NT_STATUS(std_d.status, STATUS_SUCCESS);
  EXPECT_EQ(std_d.value->number_of_links, 0UL);
  EXPECT_EQ(std_d.value->delete_pending, TRUE);
  EXPECT_NT_STATUS(
      core::SetRenameInfoEx(hd.value->get(), TestNtPath(L"pd_moved"), nullptr,
                            kPosixReplace)
          .status,
      STATUS_ACCESS_DENIED);
  EXPECT_NT_STATUS(core::SetDisposition(hd.value->get(), false).status,
                   STATUS_FILE_DELETED);
  EXPECT_NT_STATUS(core::SetDisposition(hd.value->get(), true).status,
                   STATUS_FILE_DELETED);
  EXPECT_NT_STATUS(core::OpenRelative(hd.value->get(), L"new.dat",
                                      FILE_WRITE_DATA | SYNCHRONIZE,
                                      core::kShareAll, nt::kFileCreate, kSync)
                       .status,
                   STATUS_DELETE_PENDING);
  EXPECT_NT_STATUS(core::OpenRelative(hd.value->get(), L"inside.dat",
                                      FILE_READ_DATA | SYNCHRONIZE,
                                      core::kShareAll, nt::kFileOpen, kSync)
                       .status,
                   STATUS_DELETE_PENDING);
  {
    auto hf = core::CreateWin32File(f, DELETE | SYNCHRONIZE, core::kShareAll,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(hf);
    EXPECT_NT_STATUS(core::SetRenameInfoEx(hf.value->get(), L"into_old.dat",
                                           hd.value->get(), kPosixReplace)
                         .status,
                     STATUS_DELETE_PENDING);
  }
  EXPECT_NT_STATUS(
      QueryNotifyChangeStatus(hd_ov.get(), Config().timing.async_timeout_ms),
      STATUS_DELETE_PENDING);

  hd_ov.reset();
  hd.value->reset();
  EXPECT_TRUE(helpers::CheckFileContents(ed2 + L"\\inside.dat", "hi"));
}

// Spec: [MS-FSCC] 2.4.43 / NTFS POSIX rename (Win10 1809+) -- POSIX replace of
// a single-link target with an active SEC_IMAGE mapping is rejected when
// FILE_SHARE_DELETE is missing (STATUS_SHARING_VIOLATION on 19045+; see
// CheckPosixReplaceShareDeleteRejected) and fails with STATUS_ACCESS_DENIED
// while mapped (handle open or closed), then succeeds once the image section is
// unmapped (standby).
TEST_F(RenameMoveTest, PosixRenameImageMappedTargetFailsAccessDenied) {
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1809);
  REQUIRE_FS_CAPABILITY(FsCapability::kPosixUnlinkRename);

  constexpr ULONG kPosixReplace =
      nt::kFileRenameReplaceIfExists | nt::kFileRenamePosixSemantics;
  const std::wstring src = TestPath(L"pimg_src.dat");
  const std::wstring img = TestPath(L"pimg_tgt.exe");
  const std::wstring nt_img = TestNtPath(L"pimg_tgt.exe");
  ASSERT_WIN32_OK(core::WriteFileContents(src, "plain_replacement"));
  ASSERT_WIN32_OK(CopyCurrentExecutableTo(img));

  {
    auto h_nod =
        core::CreateWin32File(img, FILE_READ_DATA | FILE_EXECUTE | SYNCHRONIZE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h_nod);
    core::UniqueHandle sec(::CreateFileMappingW(
        h_nod.value->get(), nullptr, PAGE_READONLY | SEC_IMAGE, 0, 0, nullptr));
    ASSERT_TRUE(sec.valid()) << core::FormatWin32Error(::GetLastError());
    core::UniqueViewOfFile view(
        ::MapViewOfFile(sec.get(), FILE_MAP_READ, 0, 0, 0));
    ASSERT_TRUE(view) << core::FormatWin32Error(::GetLastError());
    auto r = OpenAndRenameEx(src, nt_img, kPosixReplace);
    ASSERT_WIN32_OK(r);
    EXPECT_TRUE(CheckPosixReplaceShareDeleteRejected(*r.value, Os().build));
  }

  auto h_img = core::CreateWin32File(
      img, FILE_READ_DATA | FILE_EXECUTE | SYNCHRONIZE, core::kShareAll,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_img);
  core::UniqueHandle sec(::CreateFileMappingW(
      h_img.value->get(), nullptr, PAGE_READONLY | SEC_IMAGE, 0, 0, nullptr));
  ASSERT_TRUE(sec.valid()) << core::FormatWin32Error(::GetLastError());
  core::UniqueViewOfFile view(
      ::MapViewOfFile(sec.get(), FILE_MAP_READ, 0, 0, 0));
  ASSERT_TRUE(view) << core::FormatWin32Error(::GetLastError());

  auto r_open = OpenAndRenameEx(src, nt_img, kPosixReplace);
  ASSERT_WIN32_OK(r_open);
  EXPECT_NT_STATUS(*r_open.value, STATUS_ACCESS_DENIED);

  // Close the file handle so only the active SEC_IMAGE mapping pins the target.
  h_img.value->reset();
  auto r_closed = OpenAndRenameEx(src, nt_img, kPosixReplace);
  ASSERT_WIN32_OK(r_closed);
  EXPECT_NT_STATUS(*r_closed.value, STATUS_ACCESS_DENIED);

  // Reopen with FILE_SHARE_DELETE and drop the mapping so only a standby image
  // section can remain; MmFlushImageSection(MmFlushForDelete) allows replace.
  auto h_standby =
      core::CreateWin32File(img, FILE_READ_DATA | SYNCHRONIZE, core::kShareAll,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_standby);
  view.reset();
  sec.reset();

  auto r_standby = OpenAndRenameEx(src, nt_img, kPosixReplace);
  ASSERT_WIN32_OK(r_standby);
  ASSERT_NT_STATUS(*r_standby.value, STATUS_SUCCESS);
  h_standby.value->reset();
  EXPECT_TRUE(helpers::CheckFileContents(img, "plain_replacement"));
}

// Spec: [MS-FSA] 2.1.5.15.12 / 2.1.5.15.12.1 -- POSIX node replace checks
// FILE_SHARE_DELETE on open target alternate streams (19045+; allowing
// metadata-only and delete-pending named streams) and detaches displaced stream
// handles, while stream-to-stream rename still rejects open or non-empty target
// streams with STATUS_INVALID_PARAMETER.
TEST_F(RenameMoveTest, PosixRenameAlternateStreamsAndStreamRename) {
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1709);
  REQUIRE_FS_CAPABILITY(FsCapability::kPosixUnlinkRename);
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  constexpr ULONG kPosixOnly = nt::kFileRenamePosixSemantics;
  constexpr ULONG kPosixReplace =
      nt::kFileRenameReplaceIfExists | nt::kFileRenamePosixSemantics;
  constexpr ULONG kSync = nt::kFileSynchronousIoNonalert;

  // Target with open ADS: noD blocks, RWD replaces and preserves old ADS read
  // and zero-access FileStandardInformation (even without
  // FILE_READ_ATTRIBUTES).
  const std::wstring s = TestPath(L"pads_s.dat");
  const std::wstring t = TestPath(L"pads_t.dat");
  const std::wstring nt_t = TestNtPath(L"pads_t.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(s, "src"));
  ASSERT_WIN32_OK(core::WriteFileContents(s + L":a", "src_ads_longer"));
  ASSERT_WIN32_OK(core::WriteFileContents(t, "tgt"));
  ASSERT_WIN32_OK(core::WriteFileContents(t + L":a", "tgt_ads"));

  // Server 2019 (17763.3650) NTFS allows replacing a base file when only a
  // named stream lacks FILE_SHARE_DELETE; enforce from kBuildWin10_22H2 (see
  // CheckPosixReplaceShareDeleteRejected).
  if (Os().build >= core::kBuildWin10_22H2) {
    auto ha = core::NtOpenFilePath(TestNtPath(L"pads_t.dat:a"),
                                   FILE_READ_DATA | SYNCHRONIZE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, kSync);
    ASSERT_NT_STATUS(ha.status, STATUS_SUCCESS);
    auto r = OpenAndRenameEx(s, nt_t, kPosixReplace);
    ASSERT_WIN32_OK(r);
    EXPECT_NT_STATUS(*r.value, STATUS_SHARING_VIOLATION);
  }
  {
    auto ha = core::NtOpenFilePath(TestNtPath(L"pads_t.dat:a"),
                                   FILE_READ_DATA | DELETE | SYNCHRONIZE,
                                   core::kShareAll, kSync);
    ASSERT_NT_STATUS(ha.status, STATUS_SUCCESS);
    auto r = OpenAndRenameEx(s, nt_t, kPosixReplace);
    ASSERT_WIN32_OK(r);
    ASSERT_NT_STATUS(*r.value, STATUS_SUCCESS);

    auto std_a = core::QueryStandardInfo(ha.value->get());
    ASSERT_NT_STATUS(std_a.status, STATUS_SUCCESS);
    EXPECT_EQ(std_a.value->number_of_links, 0UL);
    EXPECT_EQ(std_a.value->delete_pending, TRUE);
    EXPECT_EQ(std_a.value->end_of_file.QuadPart, 7LL);
    auto rd = core::ReadAllBytes(ha.value->get());
    ASSERT_WIN32_OK(rd);
    EXPECT_EQ(*rd.value, "tgt_ads");
    EXPECT_NT_STATUS(core::SetDisposition(ha.value->get(), false).status,
                     STATUS_FILE_DELETED);
    EXPECT_NT_STATUS(core::SetDisposition(ha.value->get(), true).status,
                     STATUS_FILE_DELETED);
    EXPECT_TRUE(helpers::CheckFileContents(t + L":a", "src_ads_longer"));
  }

  // Metadata-only share=0 and delete-pending named streams do not block.
  for (const bool del_pend : {false, true}) {
    const std::wstring tag = del_pend ? L"dp" : L"meta";
    const std::wstring sp = TestPath(L"pads_s_" + tag);
    const std::wstring tp = TestPath(L"pads_t_" + tag);
    ASSERT_WIN32_OK(core::WriteFileContents(sp, "s"));
    ASSERT_WIN32_OK(core::WriteFileContents(tp, "t"));
    ASSERT_WIN32_OK(core::WriteFileContents(tp + L":a", "a"));
    ACCESS_MASK ads_access = FILE_READ_ATTRIBUTES;
    if (del_pend) {
      ads_access = DELETE | FILE_READ_DATA | SYNCHRONIZE;
    }
    auto ha = core::NtOpenFilePath(TestNtPath(L"pads_t_" + tag + L":a"),
                                   ads_access, del_pend ? core::kShareAll : 0,
                                   del_pend ? kSync : 0);
    ASSERT_NT_STATUS(ha.status, STATUS_SUCCESS);
    if (del_pend) {
      ASSERT_NT_STATUS(core::SetDisposition(ha.value->get(), true).status,
                       STATUS_SUCCESS);
    }
    auto r = OpenAndRenameEx(sp, TestNtPath(L"pads_t_" + tag), kPosixReplace);
    ASSERT_WIN32_OK(r);
    EXPECT_NT_STATUS(*r.value, STATUS_SUCCESS) << core::WideToUtf8(tag);
  }

  // Stream-to-stream renames with 0x02 / 0x03.
  const std::wstring f = TestPath(L"psren.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(f, "base"));
  ASSERT_WIN32_OK(core::WriteFileContents(f + L":s1", "one"));
  auto r_miss = OpenAndRenameEx(f + L":s1", L":s1m", kPosixOnly);
  ASSERT_WIN32_OK(r_miss);
  EXPECT_NT_STATUS(*r_miss.value, STATUS_SUCCESS);

  ASSERT_WIN32_OK(core::WriteFileContents(f + L":s2", "two"));
  ASSERT_WIN32_OK(core::WriteFileContents(f + L":e0", ""));
  auto r_col = OpenAndRenameEx(f + L":s2", L":e0", kPosixOnly);
  ASSERT_WIN32_OK(r_col);
  EXPECT_NT_STATUS(*r_col.value, STATUS_OBJECT_NAME_COLLISION);
  auto r_ce = OpenAndRenameEx(f + L":s2", L":e0", kPosixReplace);
  ASSERT_WIN32_OK(r_ce);
  EXPECT_NT_STATUS(*r_ce.value, STATUS_SUCCESS);

  ASSERT_WIN32_OK(core::WriteFileContents(f + L":s3", "three"));
  ASSERT_WIN32_OK(core::WriteFileContents(f + L":ne", "data"));
  auto r_ne = OpenAndRenameEx(f + L":s3", L":ne", kPosixReplace);
  ASSERT_WIN32_OK(r_ne);
  EXPECT_NT_STATUS(*r_ne.value, STATUS_INVALID_PARAMETER);

  ASSERT_WIN32_OK(core::WriteFileContents(f + L":oe", ""));
  const std::wstring nt_oe = TestNtPath(L"psren.dat:oe");
  for (const ULONG share :
       {core::kShareAll,
        static_cast<ULONG>(FILE_SHARE_READ | FILE_SHARE_WRITE)}) {
    auto hoe =
        core::NtOpenFilePath(nt_oe, FILE_READ_DATA | SYNCHRONIZE, share, kSync);
    ASSERT_NT_STATUS(hoe.status, STATUS_SUCCESS);
    auto r = OpenAndRenameEx(f + L":s3", L":oe", kPosixReplace);
    ASSERT_WIN32_OK(r);
    EXPECT_NT_STATUS(*r.value, STATUS_INVALID_PARAMETER);
  }
  {
    auto hoe = core::NtOpenFilePath(nt_oe, FILE_READ_ATTRIBUTES, 0, 0);
    ASSERT_NT_STATUS(hoe.status, STATUS_SUCCESS);
    auto r = OpenAndRenameEx(f + L":s3", L":oe", kPosixReplace);
    ASSERT_WIN32_OK(r);
    EXPECT_NT_STATUS(*r.value, STATUS_INVALID_PARAMETER);
  }
  {
    auto hoe = core::NtOpenFilePath(nt_oe, DELETE | SYNCHRONIZE,
                                    core::kShareAll, kSync);
    ASSERT_NT_STATUS(hoe.status, STATUS_SUCCESS);
    ASSERT_NT_STATUS(core::SetDisposition(hoe.value->get(), true).status,
                     STATUS_SUCCESS);
    auto r = OpenAndRenameEx(f + L":s3", L":oe", kPosixReplace);
    ASSERT_WIN32_OK(r);
    EXPECT_NT_STATUS(*r.value, STATUS_INVALID_PARAMETER);
  }

  const std::wstring f2 = TestPath(L"psren_def.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(f2, ""));
  ASSERT_WIN32_OK(core::WriteFileContents(f2 + L":s", "promoted"));
  {
    auto hd = core::NtOpenFilePath(TestNtPath(L"psren_def.dat"),
                                   FILE_READ_DATA | SYNCHRONIZE,
                                   core::kShareAll, kSync);
    ASSERT_NT_STATUS(hd.status, STATUS_SUCCESS);
    auto r = OpenAndRenameEx(f2 + L":s", L"::$DATA", kPosixReplace);
    ASSERT_WIN32_OK(r);
    EXPECT_NT_STATUS(*r.value, STATUS_INVALID_PARAMETER);
  }
  auto r_def = OpenAndRenameEx(f2 + L":s", L"::$DATA", kPosixReplace);
  ASSERT_WIN32_OK(r_def);
  EXPECT_NT_STATUS(*r_def.value, STATUS_SUCCESS);
  EXPECT_TRUE(helpers::CheckFileContents(f2, "promoted"));
}

// Spec: [MS-FSCC] 2.4.43 / [MS-FSA] 2.1.5.15.4 (Win10 1809+) -- a
// POSIX-displaced handle preserves zero-access queries without
// FILE_READ_ATTRIBUTES (both while the replacement occupies the path and after
// it is moved away), reports DeletePending=TRUE in FileAllInformation, rejects
// valid disposition updates with STATUS_FILE_DELETED (undefined flags with
// STATUS_NOT_SUPPORTED), rejects RH oplocks with STATUS_DELETE_PENDING while
// granting R, rejects relative ADS creation with STATUS_DELETE_PENDING, and
// emits no directory-change notifications on extending write or close.
TEST_F(RenameMoveTest, PosixRenameDisplacedHandleLifecycleAndZeroAccessQuery) {
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1809);
  REQUIRE_FS_CAPABILITY(FsCapability::kPosixUnlinkRename);
  REQUIRE_FS_CAPABILITY(FsCapability::kOplocks);
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  constexpr ULONG kPosixReplace =
      nt::kFileRenameReplaceIfExists | nt::kFileRenamePosixSemantics;
  constexpr ULONG kSync = nt::kFileSynchronousIoNonalert;

  const std::wstring dir = TestPath(L"pdisp_dir");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir.c_str(), nullptr));
  const std::wstring src = dir + L"\\src.dat";
  const std::wstring tgt = dir + L"\\tgt.dat";
  const std::wstring nt_tgt = TestNtPath(L"pdisp_dir\\tgt.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(src, "replacement_payload_longer"));
  ASSERT_WIN32_OK(core::WriteFileContents(tgt, "old"));

  auto h_full = core::NtOpenFilePath(
      nt_tgt,
      FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES |
          FILE_WRITE_ATTRIBUTES | DELETE | SYNCHRONIZE,
      core::kShareAll, kSync);
  ASSERT_NT_STATUS(h_full.status, STATUS_SUCCESS);
  auto h_no_rattr = core::NtOpenFilePath(nt_tgt, FILE_READ_DATA | SYNCHRONIZE,
                                         core::kShareAll, kSync);
  ASSERT_NT_STATUS(h_no_rattr.status, STATUS_SUCCESS);
  core::UniqueHandle h_ov(::CreateFileW(
      tgt.c_str(), FILE_READ_DATA | FILE_READ_ATTRIBUTES, core::kShareAll,
      nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(h_ov.valid()) << core::FormatWin32Error(::GetLastError());

  auto orig_id = core::QueryInternalInfo(h_full.value->get());
  ASSERT_NT_STATUS(orig_id.status, STATUS_SUCCESS);

  // Also exercise Win32 SetFileInformationByHandle(FileRenameInfoEx).
  {
    auto h_src =
        core::CreateWin32File(src, DELETE | SYNCHRONIZE, core::kShareAll,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h_src);
    const size_t name_bytes = tgt.size() * sizeof(wchar_t);
    const size_t buf_bytes =
        offsetof(FILE_RENAME_INFO, FileName) + name_bytes + sizeof(wchar_t);
    std::vector<uint64_t> raw((buf_bytes + 7u) / 8u, 0u);
    auto *info = reinterpret_cast<FILE_RENAME_INFO *>(raw.data());
    const ULONG flags = kPosixReplace;
    std::memcpy(info, &flags, sizeof(flags));
    info->RootDirectory = nullptr;
    info->FileNameLength = static_cast<DWORD>(name_bytes);
    std::memcpy(info->FileName, tgt.data(), name_bytes);
    ASSERT_WIN32_TRUE(::SetFileInformationByHandle(
        h_src.value->get(), static_cast<FILE_INFO_BY_HANDLE_CLASS>(22), info,
        static_cast<DWORD>(buf_bytes)));
  }

  auto check_zero_access = [&](const char *phase) {
    SCOPED_TRACE(phase);
    auto st = core::QueryStandardInfo(h_no_rattr.value->get());
    ASSERT_NT_STATUS(st.status, STATUS_SUCCESS);
    EXPECT_EQ(st.value->number_of_links, 0UL);
    EXPECT_EQ(st.value->delete_pending, TRUE);
    EXPECT_EQ(st.value->end_of_file.QuadPart, 3LL);
    auto id = core::QueryInternalInfo(h_no_rattr.value->get());
    ASSERT_NT_STATUS(id.status, STATUS_SUCCESS);
    EXPECT_EQ(id.value->index_number.QuadPart,
              orig_id.value->index_number.QuadPart);
  };
  ASSERT_NO_FATAL_FAILURE(check_zero_access("occupied_by_replacement"));

  // FileAllInformation reflects DeletePending=TRUE and NumberOfLinks=0.
  {
    std::vector<uint64_t> all_buf(256, 0u);
    nt::IoStatusBlock iosb{};
    const NTSTATUS st = core::Ntdll().NtQueryInformationFile(
        h_full.value->get(), &iosb, all_buf.data(),
        static_cast<ULONG>(all_buf.size() * sizeof(uint64_t)),
        nt::FileInfoClass::FileAllInformation);
    ASSERT_NT_STATUS(st, STATUS_SUCCESS);
    const auto *all = reinterpret_cast<const nt::FileAllInfo *>(all_buf.data());
    EXPECT_EQ(all->standard_information.delete_pending, TRUE);
    EXPECT_EQ(all->standard_information.number_of_links, 0UL);
  }

  // Disposition updates fail with STATUS_FILE_DELETED; undefined Ex bits fail
  // with STATUS_NOT_SUPPORTED.
  EXPECT_NT_STATUS(core::SetDisposition(h_full.value->get(), false).status,
                   STATUS_FILE_DELETED);
  EXPECT_NT_STATUS(core::SetDisposition(h_full.value->get(), true).status,
                   STATUS_FILE_DELETED);
  for (const ULONG disp_flags :
       {nt::kFileDispositionDoNotDelete, nt::kFileDispositionDelete,
        nt::kFileDispositionDelete | nt::kFileDispositionPosixSemantics,
        nt::kFileDispositionOnClose,
        nt::kFileDispositionDelete | nt::kFileDispositionOnClose}) {
    EXPECT_NT_STATUS(
        core::SetDispositionEx(h_full.value->get(), disp_flags).status,
        STATUS_FILE_DELETED)
        << "flags=" << disp_flags;
  }
  EXPECT_NT_STATUS(core::SetDispositionEx(h_full.value->get(), 0x100UL).status,
                   STATUS_NOT_SUPPORTED);

  // Re-renaming (including back to its own old path) fails ACCESS_DENIED.
  EXPECT_NT_STATUS(
      core::SetRenameInfoEx(h_full.value->get(), nt_tgt, nullptr, kPosixReplace)
          .status,
      STATUS_ACCESS_DENIED);
  EXPECT_NT_STATUS(
      core::SetRenameInfoEx(h_full.value->get(), L"other.dat", nullptr, 0)
          .status,
      STATUS_ACCESS_DENIED);

  if (Caps().named_streams) {
    EXPECT_NT_STATUS(core::OpenRelative(h_full.value->get(), L":new",
                                        FILE_WRITE_DATA | SYNCHRONIZE,
                                        core::kShareAll, nt::kFileCreate, kSync)
                         .status,
                     STATUS_DELETE_PENDING);
  }

  // Handle-level oplock is rejected with STATUS_DELETE_PENDING; R is granted.
  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  EXPECT_NT_STATUS(
      RequestOplockLevel(h_ov.get(),
                         OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_HANDLE,
                         timeout_ms),
      STATUS_DELETE_PENDING);
  EXPECT_NT_STATUS(
      RequestOplockLevel(h_ov.get(), OPLOCK_LEVEL_CACHE_READ, timeout_ms),
      STATUS_PENDING);
  h_ov.reset();

  // Move the replacement away so tgt.dat is vacated, then re-verify zero-access
  // queries on h_no_rattr.
  const std::wstring moved = dir + L"\\moved.dat";
  auto r_mv = OpenAndRenameEx(tgt, TestNtPath(L"pdisp_dir\\moved.dat"), 0);
  ASSERT_WIN32_OK(r_mv);
  ASSERT_NT_STATUS(*r_mv.value, STATUS_SUCCESS);
  ASSERT_NO_FATAL_FAILURE(check_zero_access("path_vacated"));
  h_no_rattr.value->reset();

  // Extending write and close on the displaced handle must emit no
  // directory-change notifications for tgt.dat (fenced by sentinel.dat).
  // Declare buffers before h_watch and watch_guard so any early ASSERT cancels
  // and drains the pending ReadDirectoryChangesW before unwinding stack memory.
  std::array<uint64_t, 512> nbuf{};
  core::UniqueHandle ev(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(ev.valid());
  OVERLAPPED ov{};
  ov.hEvent = ev.get();
  core::UniqueHandle h_watch(::CreateFileW(
      dir.c_str(), FILE_LIST_DIRECTORY, core::kShareAll, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(h_watch.valid()) << core::FormatWin32Error(::GetLastError());
  PendingOverlappedGuard watch_guard{h_watch.get(), &ov, false};
  constexpr DWORD kFilter =
      FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_ATTRIBUTES |
      FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE;
  DWORD unused = 0;
  ASSERT_WIN32_TRUE(::ReadDirectoryChangesW(
      h_watch.get(), nbuf.data(),
      static_cast<DWORD>(nbuf.size() * sizeof(uint64_t)), FALSE, kFilter,
      &unused, &ov, nullptr));
  watch_guard.pending = true;

  const std::string big(8192, 'Z');
  ASSERT_TRUE(fstest::SeekBegin(h_full.value->get(), 0));
  ASSERT_WIN32_OK(
      core::WriteAllBytes(h_full.value->get(), big.data(), big.size()));
  h_full.value->reset();
  ASSERT_WIN32_OK(core::WriteFileContents(dir + L"\\sentinel.dat", "ok"));

  bool saw_sentinel = false;
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  while (!saw_sentinel) {
    const ULONGLONG now = ::GetTickCount64();
    if (now >= deadline) {
      break;
    }
    const DWORD rem = static_cast<DWORD>(deadline - now);
    if (::WaitForSingleObject(ev.get(), rem) != WAIT_OBJECT_0) {
      break;
    }
    DWORD bytes = 0;
    ::SetLastError(ERROR_SUCCESS);
    const BOOL got = ::GetOverlappedResult(h_watch.get(), &ov, &bytes, FALSE);
    const DWORD got_err = got != FALSE ? ERROR_SUCCESS : ::GetLastError();
    if (got != FALSE || got_err != ERROR_IO_INCOMPLETE) {
      watch_guard.pending = false;
    }
    ASSERT_NE(got, FALSE) << core::FormatWin32Error(got_err);
    const auto *base = reinterpret_cast<const uint8_t *>(nbuf.data());
    if (ScanNotifyBufferForSentinel(base, bytes, L"tgt.dat", L"sentinel.dat")) {
      saw_sentinel = true;
      break;
    }
    ASSERT_WIN32_TRUE(::ResetEvent(ev.get()));
    ov = OVERLAPPED{};
    ov.hEvent = ev.get();
    ASSERT_WIN32_TRUE(::ReadDirectoryChangesW(
        h_watch.get(), nbuf.data(),
        static_cast<DWORD>(nbuf.size() * sizeof(uint64_t)), FALSE, kFilter,
        &unused, &ov, nullptr));
    watch_guard.pending = true;
  }
  EXPECT_TRUE(saw_sentinel);
  EXPECT_TRUE(helpers::CheckFileContents(moved, "replacement_payload_longer"));
}

}  // namespace fstest
