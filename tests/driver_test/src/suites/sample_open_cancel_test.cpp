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

#include "harness/dokan_headers.h"
#include "harness/controllable_fs.h"
#include "harness/dokan_loader.h"
#include "harness/gate.h"
#include "harness/mount_allocator.h"
#include "harness/test_config.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/os_info.h"
#include "fstest/core/path.h"
#include "fstest/core/status.h"
#include "fstest/core/temp_dir.h"

#include "samples/dokan_memfs/memfs.h"

extern "C" {
#include "samples/dokan_mirror/mirror.h"
#include "samples/dokan_mirror/mirror_operations.h"
// Declared in samples/dokan_mirror/mirror_path.h; forward-declared here to
// avoid pulling mirror_nt.h (<winternl.h>, raw Nt* prototypes, and
// C_ASSERT(FIELD_OFFSET(...))) into this C++20 TU.
BOOL MirrorCanonicalizeRootDirectory(_In_ LPCWSTR RawRoot);
}

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace {

using CreateFsHook = std::function<int(
    const DOKAN_OPTIONS *, const DOKAN_OPERATIONS *, DOKAN_HANDLE *)>;

struct SampleShimState {
  std::atomic<bool> use_process_token{false};
  std::mutex mu;
  CreateFsHook create_fs_hook;
};

SampleShimState g_shim;

HANDLE DuplicateCurrentProcessImpersonationToken() noexcept {
  HANDLE proc_token = nullptr;
  if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY,
                         &proc_token) == FALSE) {
    return INVALID_HANDLE_VALUE;
  }
  HANDLE dup = nullptr;
  const BOOL ok = ::DuplicateTokenEx(
      proc_token,
      TOKEN_QUERY | TOKEN_QUERY_SOURCE | TOKEN_IMPERSONATE | TOKEN_DUPLICATE |
          READ_CONTROL,
      nullptr, SecurityImpersonation, TokenImpersonation, &dup);
  const DWORD err = ::GetLastError();
  ::CloseHandle(proc_token);
  if (ok == FALSE || dup == nullptr) {
    ::SetLastError(err);
    return INVALID_HANDLE_VALUE;
  }
  return dup;
}

}  // namespace

// Definitions of mirror.c globals/logging helpers and dynamic Dokan* forwarders
// for dokan_memfs_obj and dokan_mirror_obj (compiled with DOKAN_EXPORTING so
// dokan_driver_test retains zero static imports from dokan3.dll).
extern "C" {

BOOL g_UseStdErr = FALSE;
BOOL g_DebugMode = FALSE;
BOOL g_CaseSensitive = FALSE;
BOOL g_HasSeSecurityPrivilege = FALSE;
BOOL g_ImpersonateCallerUser = FALSE;
WCHAR g_VolumeName[MIRROR_VOLUME_NAME_CAPACITY] = {};

void MirrorDbgPrint(_In_ LPCWSTR, ...) {}
void MirrorPrintUserName(_In_ const DOKAN_FILE_INFO *) {}

NTSTATUS DOKANAPI DokanNtStatusFromWin32(DWORD error) {
  const auto &api = dokan_driver_test::GetDokanApi();
  return (api.NtStatusFromWin32 != nullptr) ? api.NtStatusFromWin32(error)
                                            : STATUS_UNSUCCESSFUL;
}

HANDLE DOKANAPI DokanOpenRequestorToken(const DOKAN_FILE_INFO *info) {
  if (g_shim.use_process_token.load(std::memory_order_acquire)) {
    return DuplicateCurrentProcessImpersonationToken();
  }
  const auto &api = dokan_driver_test::GetDokanApi();
  if (api.OpenRequestorToken == nullptr) {
    ::SetLastError(ERROR_NOT_READY);
    return INVALID_HANDLE_VALUE;
  }
  return api.OpenRequestorToken(info);
}

int DOKANAPI DokanCreateFileSystem(const DOKAN_OPTIONS *options,
                                   const DOKAN_OPERATIONS *operations,
                                   DOKAN_HANDLE *instance) {
  CreateFsHook hook;
  {
    std::lock_guard<std::mutex> lock(g_shim.mu);
    hook = g_shim.create_fs_hook;
  }
  if (hook) {
    return hook(options, operations, instance);
  }
  const auto &api = dokan_driver_test::GetDokanApi();
  return (api.CreateFileSystem != nullptr)
             ? api.CreateFileSystem(options, operations, instance)
             : DOKAN_NOT_INITIALIZED_ERROR;
}

DWORD DOKANAPI DokanWaitForFileSystemClosed(DOKAN_HANDLE instance,
                                            DWORD milliseconds) {
  const auto &api = dokan_driver_test::GetDokanApi();
  return (api.WaitForFileSystemClosed != nullptr)
             ? api.WaitForFileSystemClosed(instance, milliseconds)
             : WAIT_FAILED;
}

VOID DOKANAPI DokanCloseHandle(DOKAN_HANDLE instance) {
  const auto &api = dokan_driver_test::GetDokanApi();
  if (api.CloseHandle != nullptr) {
    api.CloseHandle(instance);
  }
}

BOOL DOKANAPI DokanRemoveMountPoint(LPCWSTR mount_point) {
  const auto &api = dokan_driver_test::GetDokanApi();
  return (api.RemoveMountPoint != nullptr) ? api.RemoveMountPoint(mount_point)
                                           : FALSE;
}

}  // extern "C"

namespace dokan_driver_test {
namespace {

using fstest::core::FormatNtStatus;
using fstest::core::FormatWin32Error;
using fstest::core::kShareAll;
using fstest::core::ScopedTempDir;
using fstest::core::UniqueHandle;

struct ScopedShimReset {
  ~ScopedShimReset() {
    g_shim.use_process_token.store(false, std::memory_order_release);
    std::lock_guard<std::mutex> lock(g_shim.mu);
    g_shim.create_fs_hook = nullptr;
  }
};

struct ScopedMirrorBackend {
  bool initialized = false;
  ~ScopedMirrorBackend() {
    if (initialized) {
      MirrorShutdownBackend();
    }
  }
};

bool CreateHostTempDir(std::wstring_view prefix, ScopedTempDir *out) {
  WCHAR temp_buf[MAX_PATH + 1]{};
  const DWORD len = ::GetTempPathW(MAX_PATH + 1, temp_buf);
  if (len == 0u || len > MAX_PATH) {
    return false;
  }
  auto res = ScopedTempDir::Create(std::wstring_view(temp_buf, len), prefix);
  if (!res.ok()) {
    return false;
  }
  *out = std::move(*res.value);
  return true;
}

bool InitMirrorForRoot(const std::wstring &root, DOKAN_OPERATIONS *ops,
                       ScopedMirrorBackend *guard) {
  g_UseStdErr = FALSE;
  g_DebugMode = FALSE;
  g_CaseSensitive = FALSE;
  g_HasSeSecurityPrivilege = FALSE;
  g_ImpersonateCallerUser = FALSE;
  g_VolumeName[0] = L'\0';
  if (MirrorCanonicalizeRootDirectory(root.c_str()) == FALSE) {
    return false;
  }
  if (MirrorInitBackend() != STATUS_SUCCESS) {
    return false;
  }
  guard->initialized = true;
  MirrorInitOperations(ops);
  return true;
}

struct DirectHandle {
  const DOKAN_OPERATIONS *ops = nullptr;
  const DOKAN_OPTIONS *opts = nullptr;
  std::wstring path;
  ULONG64 ctx = 0u;
  UCHAR is_dir = 0u;
  bool open = false;
  bool opened_delete_on_close = false;

  DirectHandle() = default;
  DirectHandle(const DirectHandle &) = delete;
  DirectHandle &operator=(const DirectHandle &) = delete;
  DirectHandle(DirectHandle &&) = delete;
  DirectHandle &operator=(DirectHandle &&) = delete;

  ~DirectHandle() { Reset(); }

  DOKAN_FILE_INFO MakeInfo(ULONG flags, UCHAR delete_pending) const {
    DOKAN_FILE_INFO info{};
    info.StructSize = sizeof(info);
    info.Flags = flags;
    info.Context = ctx;
    info.FcbId = 1u;
    info.ProcessId = ::GetCurrentProcessId();
    info.IsDirectory = is_dir;
    info.DeletePending = delete_pending;
    info.DokanOptions = opts;
    return info;
  }

  void CleanupAndClose(ULONG cleanup_flags, UCHAR delete_pending,
                       ULONG close_flags, ULONG *outcome_out = nullptr) {
    if (!open) {
      return;
    }
    open = false;
    const DOKAN_FILE_INFO c_info = MakeInfo(cleanup_flags, delete_pending);
    DOKAN_MUTATION_RESULT c_res{};
    c_res.StructSize = sizeof(c_res);
    ops->Cleanup(path.c_str(), &c_res, &c_info);
    EXPECT_EQ(c_res.StructSize, sizeof(c_res));
    EXPECT_EQ(c_res.Flags, 0u);
    EXPECT_EQ(c_res.NotifyFilter, 0u);
    EXPECT_EQ(c_res.EndOfFile.QuadPart, 0);
    EXPECT_EQ(c_res.AllocationSize.QuadPart, 0);
    if (outcome_out != nullptr) {
      *outcome_out = c_res.Outcome;
    }
    const DOKAN_FILE_INFO x_info = MakeInfo(close_flags, FALSE);
    ops->CloseFile(path.c_str(), &x_info);
  }

  void CloseOnly(ULONG close_flags) {
    if (!open) {
      return;
    }
    open = false;
    const DOKAN_FILE_INFO x_info = MakeInfo(close_flags, FALSE);
    ops->CloseFile(path.c_str(), &x_info);
  }

  void Reset() {
    const ULONG cancel_flags =
        opened_delete_on_close ? DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED : 0u;
    CleanupAndClose(cancel_flags, FALSE, cancel_flags);
  }
};

NTSTATUS DirectOpen(const DOKAN_OPERATIONS &ops, const DOKAN_OPTIONS *opts,
                    LPCWSTR path, ACCESS_MASK access, ULONG disposition,
                    ULONG create_options, DirectHandle *out,
                    LONGLONG allocation_size = 0,
                    DOKAN_CREATE_RESULT *result_out = nullptr) {
  out->Reset();
  out->path = path;
  DOKAN_IO_SECURITY_CONTEXT sec{};
  sec.DesiredAccess = access;
  sec.AccessState.OriginalDesiredAccess = access;
  sec.AccessState.RemainingDesiredAccess = access;
  DOKAN_FILE_INFO info{};
  info.StructSize = sizeof(info);
  info.FcbId = 1u;
  info.ProcessId = ::GetCurrentProcessId();
  info.IsDirectory =
      static_cast<UCHAR>((create_options & FILE_DIRECTORY_FILE) != 0u);
  info.DokanOptions = opts;
  DOKAN_CREATE_PARAMS params{};
  params.StructSize = sizeof(params);
  params.DesiredAccess = access;
  params.FileAttributes = (create_options & FILE_DIRECTORY_FILE) != 0u
                              ? FILE_ATTRIBUTE_DIRECTORY
                              : FILE_ATTRIBUTE_NORMAL;
  params.ShareAccess = kShareAll;
  params.CreateDisposition = disposition;
  params.CreateOptions = create_options;
  params.SdAssignStatus = STATUS_SUCCESS;
  params.AllocationSize.QuadPart = allocation_size;
  params.SecurityContext = &sec;
  DOKAN_CREATE_RESULT result{};
  result.StructSize = sizeof(result);
  const NTSTATUS st = ops.ZwCreateFile(path, &params, &result, &info);
  if (result_out != nullptr) {
    *result_out = result;
  }
  if (st == STATUS_SUCCESS) {
    out->ops = &ops;
    out->opts = opts;
    out->ctx = info.Context;
    out->is_dir = info.IsDirectory;
    out->opened_delete_on_close = (create_options & FILE_DELETE_ON_CLOSE) != 0u;
    out->open = true;
  }
  return st;
}

NTSTATUS DirectProbeStatus(const DOKAN_OPERATIONS &ops,
                           const DOKAN_OPTIONS *opts, LPCWSTR path,
                           bool is_dir) {
  DirectHandle h;
  const ULONG create_opts = is_dir ? FILE_DIRECTORY_FILE : 0u;
  const NTSTATUS st = DirectOpen(ops, opts, path, FILE_READ_ATTRIBUTES,
                                 FILE_OPEN, create_opts, &h);
  if (st == STATUS_SUCCESS) {
    h.CleanupAndClose(0u, FALSE, 0u);
  }
  return st;
}

void DirectSeed(const DOKAN_OPERATIONS &ops, const DOKAN_OPTIONS *opts,
                LPCWSTR path, bool is_dir) {
  DirectHandle h;
  const ACCESS_MASK access =
      is_dir ? (FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE)
             : (FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  const ULONG create_opts =
      is_dir ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE;
  const NTSTATUS st =
      DirectOpen(ops, opts, path, access, FILE_CREATE, create_opts, &h);
  ASSERT_EQ(st, STATUS_SUCCESS) << FormatNtStatus(st);
  h.CleanupAndClose(0u, FALSE, 0u);
}

bool IsGoneStatus(NTSTATUS st) noexcept {
  return st == STATUS_OBJECT_NAME_NOT_FOUND || st == STATUS_DELETE_PENDING;
}

void RunDirectCleanupOutcomeCases(const DOKAN_OPERATIONS &ops,
                                  const DOKAN_OPTIONS *opts,
                                  bool expect_cancel_survives,
                                  bool expect_race_file_promoted) {
  constexpr ACCESS_MASK kDelAccess =
      DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  constexpr ACCESS_MASK kBareDelAccess = DELETE | SYNCHRONIZE;
  constexpr ACCESS_MASK kRoAccess = FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  constexpr ULONG kFileDoc = FILE_NON_DIRECTORY_FILE | FILE_DELETE_ON_CLOSE;
  constexpr ULONG kDirDoc = FILE_DIRECTORY_FILE | FILE_DELETE_ON_CLOSE;

  // (9) Non-empty directory FILE_DELETE_ON_CLOSE reports DECLINED on both
  // non-final (sibling open) and final (sole handle) cleanups, including on a
  // bare DELETE | SYNCHRONIZE handle without FILE_READ_ATTRIBUTES.
  ASSERT_NO_FATAL_FAILURE(DirectSeed(ops, opts, L"\\nonempty_dir", true));
  ASSERT_NO_FATAL_FAILURE(
      DirectSeed(ops, opts, L"\\nonempty_dir\\child.bin", false));
  for (const ACCESS_MASK access : {kDelAccess, kBareDelAccess}) {
    SCOPED_TRACE(access == kBareDelAccess ? "bare_delete" : "delete_read_attr");
    DirectHandle h1;
    DirectHandle h2;
    ASSERT_EQ(DirectOpen(ops, opts, L"\\nonempty_dir", kRoAccess, FILE_OPEN,
                         FILE_DIRECTORY_FILE, &h1),
              STATUS_SUCCESS);
    ASSERT_EQ(DirectOpen(ops, opts, L"\\nonempty_dir", access, FILE_OPEN,
                         kDirDoc, &h2),
              STATUS_SUCCESS);
    ULONG outcome = DOKAN_CLEANUP_OUTCOME_UNKNOWN;
    h2.CleanupAndClose(DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE, FALSE, 0u,
                       &outcome);
    EXPECT_EQ(outcome, DOKAN_CLEANUP_OUTCOME_DECLINED);
    EXPECT_EQ(DirectProbeStatus(ops, opts, L"\\nonempty_dir", true),
              STATUS_SUCCESS);
    h1.CleanupAndClose(0u, FALSE, 0u);

    DirectHandle h_solo;
    ASSERT_EQ(DirectOpen(ops, opts, L"\\nonempty_dir", access, FILE_OPEN,
                         kDirDoc, &h_solo),
              STATUS_SUCCESS);
    outcome = DOKAN_CLEANUP_OUTCOME_UNKNOWN;
    h_solo.CleanupAndClose(DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE, TRUE,
                           0u, &outcome);
    EXPECT_EQ(outcome, DOKAN_CLEANUP_OUTCOME_DECLINED);
    EXPECT_EQ(DirectProbeStatus(ops, opts, L"\\nonempty_dir", true),
              STATUS_SUCCESS);
  }

  // (10) Racing FILE_DISPOSITION_ON_CLOSE clear that runs in user mode before
  // Cleanup(HANDLE_DELETE_ON_CLOSE, FALSE) (later rejected by dokan3.sys with
  // STATUS_FILE_CLOSED): non-empty directory must still report DECLINED.
  if (expect_cancel_survives) {
    DirectHandle h1;
    DirectHandle h2;
    ASSERT_EQ(DirectOpen(ops, opts, L"\\nonempty_dir", kRoAccess, FILE_OPEN,
                         FILE_DIRECTORY_FILE, &h1),
              STATUS_SUCCESS);
    ASSERT_EQ(DirectOpen(ops, opts, L"\\nonempty_dir", kDelAccess, FILE_OPEN,
                         kDirDoc, &h2),
              STATUS_SUCCESS);
    const DOKAN_FILE_INFO clear_info = h2.MakeInfo(0u, FALSE);
    ASSERT_EQ(ops.SetFileDisposition(L"\\nonempty_dir",
                                     FILE_DISPOSITION_ON_CLOSE, &clear_info),
              STATUS_SUCCESS);
    ULONG outcome = DOKAN_CLEANUP_OUTCOME_UNKNOWN;
    h2.CleanupAndClose(DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE, FALSE, 0u,
                       &outcome);
    EXPECT_EQ(outcome, DOKAN_CLEANUP_OUTCOME_DECLINED);
    EXPECT_EQ(DirectProbeStatus(ops, opts, L"\\nonempty_dir", true),
              STATUS_SUCCESS);
    h1.CleanupAndClose(0u, FALSE, 0u);
  }

  // On memfs, the same losing FILE_DISPOSITION_ON_CLOSE clear on a regular file
  // still honors authoritative HANDLE_DELETE_ON_CLOSE promotion.
  if (expect_race_file_promoted) {
    ASSERT_NO_FATAL_FAILURE(DirectSeed(ops, opts, L"\\race_doc.bin", false));
    DirectHandle h1;
    DirectHandle h2;
    ASSERT_EQ(DirectOpen(ops, opts, L"\\race_doc.bin", kRoAccess, FILE_OPEN,
                         FILE_NON_DIRECTORY_FILE, &h1),
              STATUS_SUCCESS);
    ASSERT_EQ(DirectOpen(ops, opts, L"\\race_doc.bin", kDelAccess, FILE_OPEN,
                         kFileDoc, &h2),
              STATUS_SUCCESS);
    const DOKAN_FILE_INFO clear_info = h2.MakeInfo(0u, FALSE);
    ASSERT_EQ(ops.SetFileDisposition(L"\\race_doc.bin",
                                     FILE_DISPOSITION_ON_CLOSE, &clear_info),
              STATUS_SUCCESS);
    ULONG outcome = DOKAN_CLEANUP_OUTCOME_UNKNOWN;
    h2.CleanupAndClose(DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE, FALSE, 0u,
                       &outcome);
    EXPECT_EQ(outcome, DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING);
    EXPECT_EQ(DirectProbeStatus(ops, opts, L"\\race_doc.bin", false),
              STATUS_DELETE_PENDING);
    ULONG h1_outcome = DOKAN_CLEANUP_OUTCOME_UNKNOWN;
    h1.CleanupAndClose(0u, TRUE, 0u, &h1_outcome);
    EXPECT_EQ(h1_outcome, DOKAN_CLEANUP_OUTCOME_REMOVED);
  }

  // (11) Bare FILE_APPEND_DATA open (no SYNCHRONIZE, no FILE_READ_ATTRIBUTES)
  // reports exact resolved append EndOffset and growth flags.
  ASSERT_NO_FATAL_FAILURE(DirectSeed(ops, opts, L"\\bare_append.bin", false));
  {
    DirectHandle h;
    ASSERT_EQ(DirectOpen(ops, opts, L"\\bare_append.bin", FILE_APPEND_DATA,
                         FILE_OPEN, FILE_NON_DIRECTORY_FILE, &h),
              STATUS_SUCCESS);
    constexpr ULONG kExpectedAppendFlags = DOKAN_WRITE_RESULT_HAS_END_OFFSET |
                                           DOKAN_WRITE_RESULT_GROWTH_KNOWN |
                                           DOKAN_WRITE_RESULT_EOF_EXTENDED;
    DOKAN_FILE_INFO w_info = h.MakeInfo(0u, FALSE);
    w_info.WriteToEndOfFile = TRUE;
    DOKAN_WRITE_RESULT wr1{};
    wr1.StructSize = sizeof(wr1);
    ASSERT_EQ(ops.WriteFile(L"\\bare_append.bin", "ABC", 3u, -1, &wr1, &w_info),
              STATUS_SUCCESS);
    EXPECT_EQ(wr1.BytesWritten, 3u);
    EXPECT_EQ(wr1.Flags & kExpectedAppendFlags, kExpectedAppendFlags);
    EXPECT_EQ(wr1.EndOffset.QuadPart, 3);

    DOKAN_WRITE_RESULT wr2{};
    wr2.StructSize = sizeof(wr2);
    ASSERT_EQ(ops.WriteFile(L"\\bare_append.bin", "DE", 2u, -1, &wr2, &w_info),
              STATUS_SUCCESS);
    EXPECT_EQ(wr2.BytesWritten, 2u);
    EXPECT_EQ(wr2.Flags & kExpectedAppendFlags, kExpectedAppendFlags);
    EXPECT_EQ(wr2.EndOffset.QuadPart, 5);
    h.CleanupAndClose(0u, FALSE, 0u);
  }
}

void RunDirectOpenCancelMatrix(const DOKAN_OPERATIONS &ops,
                               const DOKAN_OPTIONS *opts,
                               bool expect_cancel_survives,
                               bool include_named_stream) {
  constexpr ACCESS_MASK kDelAccess =
      DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  constexpr ACCESS_MASK kRoAccess = FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  constexpr ULONG kFileDoc = FILE_NON_DIRECTORY_FILE | FILE_DELETE_ON_CLOSE;
  constexpr ULONG kDirDoc = FILE_DIRECTORY_FILE | FILE_DELETE_ON_CLOSE;

  // (1) Regular file: OPEN_CANCELLED + DeletePending=FALSE leaves file intact.
  ASSERT_NO_FATAL_FAILURE(DirectSeed(ops, opts, L"\\file.bin", false));
  {
    DirectHandle h;
    ASSERT_EQ(DirectOpen(ops, opts, L"\\file.bin", kDelAccess, FILE_OPEN,
                         kFileDoc, &h),
              STATUS_SUCCESS);
    h.CleanupAndClose(DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED, FALSE,
                      DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);
    if (expect_cancel_survives) {
      EXPECT_EQ(DirectProbeStatus(ops, opts, L"\\file.bin", false),
                STATUS_SUCCESS);
    }
  }

  // (2) CloseFile-only fallback (no prior Cleanup) with OPEN_CANCELLED.
  ASSERT_NO_FATAL_FAILURE(DirectSeed(ops, opts, L"\\close_only.bin", false));
  {
    DirectHandle h;
    ASSERT_EQ(DirectOpen(ops, opts, L"\\close_only.bin", kDelAccess, FILE_OPEN,
                         kFileDoc, &h),
              STATUS_SUCCESS);
    h.CloseOnly(DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);
    if (expect_cancel_survives) {
      EXPECT_EQ(DirectProbeStatus(ops, opts, L"\\close_only.bin", false),
                STATUS_SUCCESS);
    }
  }

  // (3) Empty directory: OPEN_CANCELLED + DeletePending=FALSE keeps directory.
  ASSERT_NO_FATAL_FAILURE(DirectSeed(ops, opts, L"\\dir", true));
  {
    DirectHandle h;
    ASSERT_EQ(
        DirectOpen(ops, opts, L"\\dir", kDelAccess, FILE_OPEN, kDirDoc, &h),
        STATUS_SUCCESS);
    h.CleanupAndClose(DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED, FALSE,
                      DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);
    if (expect_cancel_survives) {
      EXPECT_EQ(DirectProbeStatus(ops, opts, L"\\dir", true), STATUS_SUCCESS);
    }
  }

  // (4) Named stream (memfs).
  if (include_named_stream) {
    ASSERT_NO_FATAL_FAILURE(DirectSeed(ops, opts, L"\\file.bin:ads", false));
    DirectHandle h;
    ASSERT_EQ(DirectOpen(ops, opts, L"\\file.bin:ads", kDelAccess, FILE_OPEN,
                         kFileDoc, &h),
              STATUS_SUCCESS);
    h.CleanupAndClose(DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED, FALSE,
                      DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);
    EXPECT_EQ(DirectProbeStatus(ops, opts, L"\\file.bin:ads", false),
              STATUS_SUCCESS);
  }

  // (5) Promoted non-final IRP_MJ_CLEANUP (OPEN_CANCELLED |
  // HANDLE_DELETE_ON_CLOSE): keeps delete-on-close armed to match report-only
  // dokan3.sys FCB promotion.
  ASSERT_NO_FATAL_FAILURE(DirectSeed(ops, opts, L"\\promoted.bin", false));
  {
    DirectHandle h1;
    DirectHandle h2;
    ASSERT_EQ(DirectOpen(ops, opts, L"\\promoted.bin", kRoAccess, FILE_OPEN,
                         FILE_NON_DIRECTORY_FILE, &h1),
              STATUS_SUCCESS);
    ASSERT_EQ(DirectOpen(ops, opts, L"\\promoted.bin", kDelAccess, FILE_OPEN,
                         kFileDoc, &h2),
              STATUS_SUCCESS);
    ULONG outcome = DOKAN_CLEANUP_OUTCOME_UNKNOWN;
    h2.CleanupAndClose(DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED |
                           DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE,
                       FALSE, 0u, &outcome);
    EXPECT_EQ(outcome, DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING);
    EXPECT_EQ(DirectProbeStatus(ops, opts, L"\\promoted.bin", false),
              STATUS_DELETE_PENDING);
    // Pass DeletePending=FALSE on h1 so deletion proves h2 stayed armed.
    h1.CleanupAndClose(0u, FALSE, 0u);
    EXPECT_TRUE(
        IsGoneStatus(DirectProbeStatus(ops, opts, L"\\promoted.bin", false)));
  }

  // (6) OPEN_CANCELLED with DeletePending=TRUE still deletes.
  ASSERT_NO_FATAL_FAILURE(DirectSeed(ops, opts, L"\\final_del.bin", false));
  {
    DirectHandle h;
    ASSERT_EQ(DirectOpen(ops, opts, L"\\final_del.bin", kDelAccess, FILE_OPEN,
                         kFileDoc, &h),
              STATUS_SUCCESS);
    ULONG outcome = DOKAN_CLEANUP_OUTCOME_UNKNOWN;
    h.CleanupAndClose(DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED, TRUE, 0u, &outcome);
    EXPECT_EQ(outcome, DOKAN_CLEANUP_OUTCOME_REMOVED);
    EXPECT_TRUE(
        IsGoneStatus(DirectProbeStatus(ops, opts, L"\\final_del.bin", false)));
  }

  // (7) Prior handle SetFileDisposition(DELETE) preserved (both while H1 stays
  // open and when H1 already cleaned up with DeletePending=TRUE).
  for (const bool close_h1_first : {false, true}) {
    const wchar_t *path =
        close_h1_first ? L"\\prior_disp_closed.bin" : L"\\prior_disp_open.bin";
    SCOPED_TRACE(close_h1_first ? "close_h1_first" : "h1_stays_open");
    ASSERT_NO_FATAL_FAILURE(DirectSeed(ops, opts, path, false));
    DirectHandle h1;
    DirectHandle h2;
    ASSERT_EQ(DirectOpen(ops, opts, path, kDelAccess, FILE_OPEN,
                         FILE_NON_DIRECTORY_FILE, &h1),
              STATUS_SUCCESS);
    ASSERT_EQ(DirectOpen(ops, opts, path, kDelAccess, FILE_OPEN, kFileDoc, &h2),
              STATUS_SUCCESS);
    const DOKAN_FILE_INFO disp_info = h1.MakeInfo(0u, TRUE);
    ASSERT_EQ(ops.SetFileDisposition(path, FILE_DISPOSITION_DELETE, &disp_info),
              STATUS_SUCCESS);
    if (close_h1_first) {
      // Sibling h2 is still open: final-delete cleanup must report UNKNOWN (not
      // ACCEPTED_PENDING) so dokan3.sys still latches FinalDeleteCompleted.
      ULONG h1_outcome = 0xFFFFFFFFu;
      h1.CleanupAndClose(0u, TRUE, 0u, &h1_outcome);
      EXPECT_EQ(h1_outcome, DOKAN_CLEANUP_OUTCOME_UNKNOWN);
      h2.CleanupAndClose(DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED, FALSE,
                         DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);
    } else {
      h2.CleanupAndClose(DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED, FALSE,
                         DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);
      EXPECT_EQ(DirectProbeStatus(ops, opts, path, false),
                STATUS_DELETE_PENDING);
      ULONG h1_outcome = DOKAN_CLEANUP_OUTCOME_UNKNOWN;
      h1.CleanupAndClose(0u, TRUE, 0u, &h1_outcome);
      EXPECT_EQ(h1_outcome, DOKAN_CLEANUP_OUTCOME_REMOVED);
    }
    EXPECT_TRUE(IsGoneStatus(DirectProbeStatus(ops, opts, path, false)));
  }

  // (8) Prior handle FILE_DELETE_ON_CLOSE preserved when H2 is cancelled.
  ASSERT_NO_FATAL_FAILURE(DirectSeed(ops, opts, L"\\prior_doc.bin", false));
  {
    DirectHandle h1;
    DirectHandle h2;
    ASSERT_EQ(DirectOpen(ops, opts, L"\\prior_doc.bin", kDelAccess, FILE_OPEN,
                         kFileDoc, &h1),
              STATUS_SUCCESS);
    ASSERT_EQ(DirectOpen(ops, opts, L"\\prior_doc.bin", kDelAccess, FILE_OPEN,
                         kFileDoc, &h2),
              STATUS_SUCCESS);
    h2.CleanupAndClose(DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED, FALSE,
                       DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);
    if (expect_cancel_survives) {
      EXPECT_EQ(DirectProbeStatus(ops, opts, L"\\prior_doc.bin", false),
                STATUS_SUCCESS);
    }
    h1.CleanupAndClose(0u, FALSE, 0u);
    EXPECT_TRUE(
        IsGoneStatus(DirectProbeStatus(ops, opts, L"\\prior_doc.bin", false)));
  }

  ASSERT_NO_FATAL_FAILURE(RunDirectCleanupOutcomeCases(
      ops, opts, expect_cancel_survives,
      /*expect_race_file_promoted=*/include_named_stream));
}

std::atomic<bool> g_live_hook_abandoned{false};

// Guard all four cases (including direct tests under --gtest_shuffle or
// --gtest_repeat) before touching process-global g_shim or mirror backend state
// that an abandoned live mount's worker threads may still read.
class SampleOpenCancelSuite : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_FALSE(g_live_hook_abandoned.load(std::memory_order_acquire));
  }
};

bool StartCapturedMemfs(memfs::memfs *fs, DOKAN_OPTIONS *opts_out,
                        DOKAN_OPERATIONS *ops_out) {
  bool captured = false;
  {
    std::lock_guard<std::mutex> lock(g_shim.mu);
    g_shim.create_fs_hook = [&](const DOKAN_OPTIONS *opts,
                                const DOKAN_OPERATIONS *ops,
                                DOKAN_HANDLE *instance) {
      *opts_out = *opts;
      opts_out->MountPoint = L"M:\\";
      opts_out->UNCName = nullptr;
      *ops_out = *ops;
      captured = true;
      *instance = nullptr;
      return DOKAN_SUCCESS;
    };
  }
  try {
    fs->start();
  } catch (...) {
    std::lock_guard<std::mutex> lock(g_shim.mu);
    g_shim.create_fs_hook = nullptr;
    throw;
  }
  std::lock_guard<std::mutex> lock(g_shim.mu);
  g_shim.create_fs_hook = nullptr;
  return captured;
}

TEST_F(SampleOpenCancelSuite,
       MemfsDirectOpenCancelledClearsOnlyUnpromotedHandleDeleteOnClose) {
  ScopedShimReset shim_reset;
  g_shim.use_process_token.store(true, std::memory_order_release);

  DOKAN_OPTIONS captured_opts{};
  DOKAN_OPERATIONS captured_ops{};
  memfs::memfs fs;
  bool captured = false;
  ASSERT_NO_THROW(captured =
                      StartCapturedMemfs(&fs, &captured_opts, &captured_ops));
  ASSERT_TRUE(captured);
  ASSERT_NO_FATAL_FAILURE(RunDirectOpenCancelMatrix(
      captured_ops, &captured_opts, /*expect_cancel_survives=*/true,
      /*include_named_stream=*/true));
}

TEST_F(SampleOpenCancelSuite,
       MemfsDirectMaxAllowedRejectsUnsupportedExplicitBitWithoutOrphan) {
  ScopedShimReset shim_reset;
  g_shim.use_process_token.store(true, std::memory_order_release);

  DOKAN_OPTIONS captured_opts{};
  DOKAN_OPERATIONS captured_ops{};
  memfs::memfs fs;
  bool captured = false;
  ASSERT_NO_THROW(captured =
                      StartCapturedMemfs(&fs, &captured_opts, &captured_ops));
  ASSERT_TRUE(captured);

  constexpr ACCESS_MASK kUnsupportedBit = 0x00000200u;
  static_assert((FILE_ALL_ACCESS & kUnsupportedBit) == 0u);
  for (bool is_dir : {false, true}) {
    const wchar_t *path = is_dir ? L"\\bad_max_dir" : L"\\bad_max_file.bin";
    const ULONG create_opts =
        is_dir ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE;
    SCOPED_TRACE(is_dir ? "dir" : "file");
    DirectHandle h;
    EXPECT_EQ(DirectOpen(captured_ops, &captured_opts, path,
                         MAXIMUM_ALLOWED | kUnsupportedBit, FILE_CREATE,
                         create_opts, &h),
              STATUS_ACCESS_DENIED);
    EXPECT_FALSE(h.open);
    EXPECT_EQ(DirectProbeStatus(captured_ops, &captured_opts, path, is_dir),
              STATUS_OBJECT_NAME_NOT_FOUND);
  }
}

TEST_F(SampleOpenCancelSuite,
       MemfsDirectCleanupTrimsExcessAllocationOnLastStreamHandle) {
  ScopedShimReset shim_reset;
  g_shim.use_process_token.store(true, std::memory_order_release);

  DOKAN_OPTIONS captured_opts{};
  DOKAN_OPERATIONS captured_ops{};
  memfs::memfs fs;
  bool captured = false;
  ASSERT_NO_THROW(captured =
                      StartCapturedMemfs(&fs, &captured_opts, &captured_ops));
  ASSERT_TRUE(captured);
  ASSERT_NE(captured_ops.WriteFile, nullptr);
  ASSERT_NE(captured_ops.GetFileInformation, nullptr);
  ASSERT_NE(captured_ops.SetAllocationSize, nullptr);
  // Match dokan3.dll's resolved default geometry (512-byte allocation unit).
  captured_opts.SectorSize = 512u;
  captured_opts.AllocationUnitSize = 512u;

  constexpr ACCESS_MASK kRwAccess =
      FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES;
  const auto query_info = [&](const DirectHandle &h,
                              DOKAN_FILE_INFORMATION *fi_out) {
    *fi_out = DOKAN_FILE_INFORMATION{};
    fi_out->StructSize = sizeof(*fi_out);
    const DOKAN_FILE_INFO info = h.MakeInfo(0u, FALSE);
    return captured_ops.GetFileInformation(h.path.c_str(), fi_out, &info);
  };
  const uint8_t payload[5120]{};

  // (1) Create with 65536 preallocation, write 5120 bytes: closing the first
  // handle while a second handle stays open preserves 65536; closing the last
  // handle trims AllocationSize to 5120 without altering timestamps.
  LONGLONG last_write_before = 0;
  LONGLONG change_before = 0;
  {
    DirectHandle h1;
    DOKAN_CREATE_RESULT create_res{};
    ASSERT_EQ(DirectOpen(captured_ops, &captured_opts, L"\\trim.bin", kRwAccess,
                         FILE_CREATE, FILE_NON_DIRECTORY_FILE, &h1, 65536,
                         &create_res),
              STATUS_SUCCESS);
    EXPECT_NE(create_res.Flags & DOKAN_CREATE_RESULT_HAS_SIZES, 0u);
    EXPECT_EQ(create_res.EndOfFile.QuadPart, 0);
    EXPECT_EQ(create_res.AllocationSize.QuadPart, 65536);

    DOKAN_WRITE_RESULT w_res{};
    w_res.StructSize = sizeof(w_res);
    const DOKAN_FILE_INFO w_info = h1.MakeInfo(0u, FALSE);
    ASSERT_EQ(captured_ops.WriteFile(L"\\trim.bin", payload,
                                     static_cast<DWORD>(sizeof(payload)), 0,
                                     &w_res, &w_info),
              STATUS_SUCCESS);
    ASSERT_EQ(w_res.BytesWritten, 5120u);
    EXPECT_EQ(w_res.Flags, DOKAN_WRITE_RESULT_HAS_END_OFFSET |
                               DOKAN_WRITE_RESULT_HAS_SIZES |
                               DOKAN_WRITE_RESULT_GROWTH_KNOWN |
                               DOKAN_WRITE_RESULT_EOF_EXTENDED);
    EXPECT_EQ(w_res.EndOffset.QuadPart, 5120);
    EXPECT_EQ(w_res.EndOfFile.QuadPart, 5120);
    EXPECT_EQ(w_res.AllocationSize.QuadPart, 65536);

    DirectHandle h2;
    ASSERT_EQ(DirectOpen(captured_ops, &captured_opts, L"\\trim.bin",
                         FILE_READ_ATTRIBUTES, FILE_OPEN,
                         FILE_NON_DIRECTORY_FILE, &h2),
              STATUS_SUCCESS);
    h1.CleanupAndClose(0u, FALSE, 0u);

    DOKAN_FILE_INFORMATION fi{};
    ASSERT_EQ(query_info(h2, &fi), STATUS_SUCCESS);
    EXPECT_EQ(fi.EndOfFile.QuadPart, 5120);
    EXPECT_EQ(fi.AllocationSize.QuadPart, 65536);
    last_write_before = fi.LastWriteTime.QuadPart;
    change_before = fi.ChangeTime.QuadPart;
    h2.CleanupAndClose(0u, FALSE, 0u);
  }
  {
    DirectHandle h3;
    DOKAN_CREATE_RESULT reopen_res{};
    ASSERT_EQ(
        DirectOpen(captured_ops, &captured_opts, L"\\trim.bin", kRwAccess,
                   FILE_OPEN, FILE_NON_DIRECTORY_FILE, &h3, 0, &reopen_res),
        STATUS_SUCCESS);
    EXPECT_EQ(reopen_res.EndOfFile.QuadPart, 5120);
    EXPECT_EQ(reopen_res.AllocationSize.QuadPart, 5120);
    DOKAN_FILE_INFORMATION fi{};
    ASSERT_EQ(query_info(h3, &fi), STATUS_SUCCESS);
    EXPECT_EQ(fi.EndOfFile.QuadPart, 5120);
    EXPECT_EQ(fi.AllocationSize.QuadPart, 5120);
    EXPECT_EQ(fi.LastWriteTime.QuadPart, last_write_before);
    EXPECT_EQ(fi.ChangeTime.QuadPart, change_before);

    // (2) Named ADS trims independently while the base stream stays open with
    // SetAllocationSize preallocation; closing the base stream then trims it.
    const DOKAN_FILE_INFO s_info = h3.MakeInfo(0u, FALSE);
    DOKAN_MUTATION_RESULT s_res{};
    s_res.StructSize = sizeof(s_res);
    ASSERT_EQ(
        captured_ops.SetAllocationSize(L"\\trim.bin", 65536, &s_res, &s_info),
        STATUS_SUCCESS);
    EXPECT_EQ(s_res.Flags, DOKAN_MUTATION_RESULT_HAS_SIZES);
    EXPECT_EQ(s_res.EndOfFile.QuadPart, 5120);
    EXPECT_EQ(s_res.AllocationSize.QuadPart, 65536);
    DirectHandle ads;
    DOKAN_CREATE_RESULT ads_create_res{};
    ASSERT_EQ(DirectOpen(captured_ops, &captured_opts, L"\\trim.bin:ads",
                         kRwAccess, FILE_CREATE, FILE_NON_DIRECTORY_FILE, &ads,
                         65536, &ads_create_res),
              STATUS_SUCCESS);
    EXPECT_NE(ads_create_res.Flags & DOKAN_CREATE_RESULT_HAS_SIZES, 0u);
    EXPECT_EQ(ads_create_res.AllocationSize.QuadPart, 65536);
    ads.CleanupAndClose(0u, FALSE, 0u);

    DOKAN_CREATE_RESULT ads_res{};
    ASSERT_EQ(DirectOpen(captured_ops, &captured_opts, L"\\trim.bin:ads",
                         FILE_READ_ATTRIBUTES, FILE_OPEN,
                         FILE_NON_DIRECTORY_FILE, &ads, 0, &ads_res),
              STATUS_SUCCESS);
    EXPECT_NE(ads_res.Flags & DOKAN_CREATE_RESULT_HAS_SIZES, 0u);
    EXPECT_EQ(ads_res.EndOfFile.QuadPart, 0);
    EXPECT_EQ(ads_res.AllocationSize.QuadPart, 0);
    ads.CleanupAndClose(0u, FALSE, 0u);

    ASSERT_EQ(query_info(h3, &fi), STATUS_SUCCESS);
    EXPECT_EQ(fi.AllocationSize.QuadPart, 65536);
    h3.CleanupAndClose(0u, FALSE, 0u);
  }
  {
    DirectHandle h4;
    DOKAN_CREATE_RESULT reopen_res{};
    ASSERT_EQ(DirectOpen(captured_ops, &captured_opts, L"\\trim.bin",
                         FILE_READ_ATTRIBUTES, FILE_OPEN,
                         FILE_NON_DIRECTORY_FILE, &h4, 0, &reopen_res),
              STATUS_SUCCESS);
    EXPECT_EQ(reopen_res.AllocationSize.QuadPart, 5120);
    h4.CleanupAndClose(0u, FALSE, 0u);
  }

  // (3) Unaligned write rounds trimmed AllocationSize up to AllocationUnitSize.
  {
    DirectHandle h;
    ASSERT_EQ(
        DirectOpen(captured_ops, &captured_opts, L"\\trim_unaligned.bin",
                   kRwAccess, FILE_CREATE, FILE_NON_DIRECTORY_FILE, &h, 65536),
        STATUS_SUCCESS);
    DOKAN_WRITE_RESULT w_res{};
    w_res.StructSize = sizeof(w_res);
    const DOKAN_FILE_INFO w_info = h.MakeInfo(0u, FALSE);
    ASSERT_EQ(captured_ops.WriteFile(L"\\trim_unaligned.bin", payload, 100u, 0,
                                     &w_res, &w_info),
              STATUS_SUCCESS);
    ASSERT_EQ(w_res.BytesWritten, 100u);
    EXPECT_EQ(w_res.EndOffset.QuadPart, 100);
    EXPECT_EQ(w_res.EndOfFile.QuadPart, 100);
    EXPECT_EQ(w_res.AllocationSize.QuadPart, 65536);
    h.CleanupAndClose(0u, FALSE, 0u);

    DOKAN_CREATE_RESULT reopen_res{};
    ASSERT_EQ(DirectOpen(captured_ops, &captured_opts, L"\\trim_unaligned.bin",
                         FILE_READ_ATTRIBUTES, FILE_OPEN,
                         FILE_NON_DIRECTORY_FILE, &h, 0, &reopen_res),
              STATUS_SUCCESS);
    EXPECT_EQ(reopen_res.EndOfFile.QuadPart, 100);
    EXPECT_EQ(reopen_res.AllocationSize.QuadPart, 512);
    h.CleanupAndClose(0u, FALSE, 0u);
  }

  // (4) CloseFile-only fallback (no prior Cleanup) also trims preallocation.
  {
    DirectHandle h;
    DOKAN_CREATE_RESULT create_res{};
    ASSERT_EQ(DirectOpen(captured_ops, &captured_opts, L"\\trim_close_only.bin",
                         kRwAccess, FILE_CREATE, FILE_NON_DIRECTORY_FILE, &h,
                         65536, &create_res),
              STATUS_SUCCESS);
    EXPECT_NE(create_res.Flags & DOKAN_CREATE_RESULT_HAS_SIZES, 0u);
    EXPECT_EQ(create_res.AllocationSize.QuadPart, 65536);
    h.CloseOnly(DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);

    DOKAN_CREATE_RESULT reopen_res{};
    ASSERT_EQ(DirectOpen(captured_ops, &captured_opts, L"\\trim_close_only.bin",
                         FILE_READ_ATTRIBUTES, FILE_OPEN,
                         FILE_NON_DIRECTORY_FILE, &h, 0, &reopen_res),
              STATUS_SUCCESS);
    EXPECT_NE(reopen_res.Flags & DOKAN_CREATE_RESULT_HAS_SIZES, 0u);
    EXPECT_EQ(reopen_res.EndOfFile.QuadPart, 0);
    EXPECT_EQ(reopen_res.AllocationSize.QuadPart, 0);
    h.CleanupAndClose(0u, FALSE, 0u);
  }
}

TEST_F(SampleOpenCancelSuite,
       MirrorDirectOpenCancelledClearsOnlyUnpromotedHandleDeleteOnClose) {
  ScopedTempDir temp_dir;
  ASSERT_TRUE(CreateHostTempDir(L"dokan_mirror_cancel_dir", &temp_dir));

  DOKAN_OPERATIONS ops{};
  ScopedMirrorBackend backend;
  ASSERT_TRUE(InitMirrorForRoot(temp_dir.Path(), &ops, &backend));

  DOKAN_OPTIONS opts{};
  opts.StructSize = sizeof(opts);
  opts.Version = DOKAN_VERSION;
  opts.Options = DOKAN_OPTION_ALT_STREAM;
  opts.AllocationUnitSize = 4096u;
  opts.SectorSize = 512u;

  const uint32_t build = fstest::core::GetOsInfo().build;
  const bool supports_on_close = build >= fstest::core::kBuildWin10_1809;
  if (!supports_on_close) {
    RecordProperty("backing_ntfs_limitation",
                   "FILE_DISPOSITION_ON_CLOSE requires Win10 1809 / Server "
                   "2019+; skipping survival assertions on older build");
  }
  ASSERT_NO_FATAL_FAILURE(RunDirectOpenCancelMatrix(
      ops, &opts, supports_on_close, /*include_named_stream=*/false));
  std::string cleanup_err;
  EXPECT_TRUE(temp_dir.Cleanup(&cleanup_err)) << cleanup_err;
}

struct ContendedLockCase {
  ULONGLONG offset;
  ULONGLONG length;
  ULONG waiter_key;
  ULONG waiter_flags;
  DWORD wait_ms;
};

// Runs a contended MirrorLockFile call on a worker thread so a regression back
// to a blocking NtLockFile fails with a bounded timeout instead of hanging the
// test runner. On timeout, closes the distinct holder handle (releasing its
// backing NTFS lock independently of UnlockFile) and falls back to
// CancelSynchronousIo (for a synchronous waiter, including same-handle probes
// where holder is nullptr) before joining.
void VerifyContendedMirrorLock(const DOKAN_OPERATIONS &ops,
                               DirectHandle *holder,
                               const DOKAN_FILE_INFO &waiter_info,
                               const ContendedLockCase &tc) {
  UniqueHandle started_ev(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  UniqueHandle done_ev(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(started_ev.valid());
  ASSERT_TRUE(done_ev.valid());

  std::atomic<NTSTATUS> waiter_status{STATUS_UNSUCCESSFUL};
  std::thread waiter([&]() {
    ::SetEvent(started_ev.get());
    const NTSTATUS st =
        ops.LockFile(L"\\lock.bin", tc.offset, tc.length, tc.waiter_key,
                     tc.waiter_flags, &waiter_info);
    waiter_status.store(st, std::memory_order_release);
    ::SetEvent(done_ev.get());
  });

  struct ReleaseAndJoin {
    DirectHandle *holder;
    HANDLE done_ev;
    DWORD wait_ms;
    std::thread *waiter;
    ~ReleaseAndJoin() {
      if (!waiter->joinable()) {
        return;
      }
      if (::WaitForSingleObject(done_ev, 0u) == WAIT_OBJECT_0) {
        waiter->join();
        return;
      }
      if (holder != nullptr) {
        holder->CleanupAndClose(0u, FALSE, 0u);
      }
      if (holder == nullptr ||
          ::WaitForSingleObject(done_ev, wait_ms) != WAIT_OBJECT_0) {
        (void)::CancelSynchronousIo(waiter->native_handle());
      }
      waiter->join();
    }
  } guard{holder, done_ev.get(), tc.wait_ms, &waiter};

  ASSERT_EQ(::WaitForSingleObject(started_ev.get(), tc.wait_ms), WAIT_OBJECT_0);
  ASSERT_EQ(::WaitForSingleObject(done_ev.get(), tc.wait_ms), WAIT_OBJECT_0)
      << "MirrorLockFile blocked on a contended range";
  waiter.join();

  EXPECT_EQ(waiter_status.load(std::memory_order_acquire),
            STATUS_LOCK_NOT_GRANTED);
}

TEST_F(SampleOpenCancelSuite, MirrorDirectLockUnlockAndVolumeInfoContract) {
  ScopedTempDir temp_dir;
  ASSERT_TRUE(CreateHostTempDir(L"dokan_mirror_lock_dir", &temp_dir));

  DOKAN_OPERATIONS ops{};
  ScopedMirrorBackend backend;
  ASSERT_TRUE(InitMirrorForRoot(temp_dir.Path(), &ops, &backend));
  ASSERT_NE(ops.GetVolumeInformation, nullptr);
  ASSERT_NE(ops.LockFile, nullptr);
  ASSERT_NE(ops.UnlockFile, nullptr);
  wcscpy_s(g_VolumeName, L"MirrorVolInfo");
  struct ResetVolName {
    ~ResetVolName() { g_VolumeName[0] = L'\0'; }
  } reset_vol_name;

  DOKAN_OPTIONS opts{};
  opts.StructSize = sizeof(opts);
  opts.Version = DOKAN_VERSION;
  opts.Options = DOKAN_OPTION_FILELOCK_USER_MODE;
  opts.AllocationUnitSize = 4096u;
  opts.SectorSize = 512u;

  DOKAN_FILE_INFO vol_fi{};
  vol_fi.StructSize = sizeof(vol_fi);
  vol_fi.DokanOptions = &opts;
  EXPECT_EQ(ops.GetVolumeInformation(nullptr, &vol_fi),
            STATUS_INVALID_PARAMETER);

  {
    WCHAR vol_name[MAX_PATH]{};
    WCHAR fs_name[MAX_PATH]{};
    DOKAN_VOLUME_INFORMATION vi{};
    vi.StructSize = sizeof(vi);
    vi.VolumeNameBuffer = vol_name;
    vi.VolumeNameSize = MAX_PATH;
    vi.FileSystemNameBuffer = fs_name;
    vi.FileSystemNameSize = MAX_PATH;
    ASSERT_EQ(ops.GetVolumeInformation(&vi, &vol_fi), STATUS_SUCCESS);
    EXPECT_EQ(vi.StructSize, sizeof(vi));
    EXPECT_EQ(vi.Flags, 0u);
    EXPECT_EQ(vi.VolumeSerialNumber, 0x19831116ULL);
    EXPECT_EQ(vi.VolumeCreationTime.QuadPart, 0);
    EXPECT_EQ(vi.SupportsObjects, FALSE);
    EXPECT_EQ(vi.VolumeNameBuffer, vol_name);
    EXPECT_EQ(vi.VolumeNameSize, static_cast<ULONG>(MAX_PATH));
    EXPECT_EQ(vi.FileSystemNameBuffer, fs_name);
    EXPECT_EQ(vi.FileSystemNameSize, static_cast<ULONG>(MAX_PATH));
    EXPECT_STREQ(vol_name, L"MirrorVolInfo");
    EXPECT_NE(fs_name[0], L'\0');
    const UCHAR kZero[sizeof(vi.Reserved0)]{};
    EXPECT_EQ(std::memcmp(vi.Reserved0, kZero, sizeof(kZero)), 0);
  }
  {
    DOKAN_VOLUME_INFORMATION vi{};
    vi.StructSize = sizeof(vi);
    ASSERT_EQ(ops.GetVolumeInformation(&vi, &vol_fi), STATUS_SUCCESS);
    EXPECT_EQ(vi.VolumeNameBuffer, nullptr);
    EXPECT_EQ(vi.VolumeNameSize, 0u);
    EXPECT_EQ(vi.FileSystemNameBuffer, nullptr);
    EXPECT_EQ(vi.FileSystemNameSize, 0u);
    EXPECT_EQ(vi.VolumeSerialNumber, 0x19831116ULL);
  }

  constexpr ACCESS_MASK kRwSync =
      FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE;
  constexpr ULONG kSyncFile =
      FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT;
  DirectHandle h1;
  DirectHandle h2;
  DirectHandle h_async;
  ASSERT_EQ(DirectOpen(ops, &opts, L"\\lock.bin", kRwSync, FILE_CREATE,
                       kSyncFile, &h1),
            STATUS_SUCCESS);
  ASSERT_EQ(
      DirectOpen(ops, &opts, L"\\lock.bin", kRwSync, FILE_OPEN, kSyncFile, &h2),
      STATUS_SUCCESS);
  ASSERT_EQ(DirectOpen(ops, &opts, L"\\lock.bin", FILE_READ_DATA, FILE_OPEN,
                       FILE_NON_DIRECTORY_FILE, &h_async),
            STATUS_SUCCESS);

  const DOKAN_FILE_INFO i1 = h1.MakeInfo(0u, FALSE);
  const DOKAN_FILE_INFO i2 = h2.MakeInfo(0u, FALSE);
  const DOKAN_FILE_INFO i_async = h_async.MakeInfo(0u, FALSE);

  // Unknown LockFlags fail closed.
  EXPECT_EQ(ops.LockFile(L"\\lock.bin", 0ULL, 1ULL, 0u, (1u << 2), &i1),
            STATUS_INVALID_PARAMETER);

  // Unsigned 64-bit offset >= 2^63 and non-zero NT lock Key are preserved.
  constexpr ULONGLONG kHighOffset = 0x8000000000000000ULL;
  constexpr ULONG kKey = 0xCAFEBABEu;
  constexpr ULONG kExclNow = DOKAN_LOCK_EXCLUSIVE | DOKAN_LOCK_FAIL_IMMEDIATELY;
  ASSERT_EQ(
      ops.LockFile(L"\\lock.bin", kHighOffset, 0x1000ULL, kKey, kExclNow, &i1),
      STATUS_SUCCESS);
  EXPECT_EQ(
      ops.LockFile(L"\\lock.bin", kHighOffset, 0x1000ULL, kKey, kExclNow, &i2),
      STATUS_LOCK_NOT_GRANTED);
  EXPECT_EQ(ops.LockFile(L"\\lock.bin", kHighOffset, 0x1000ULL, 0u,
                         DOKAN_LOCK_FAIL_IMMEDIATELY, &i2),
            STATUS_LOCK_NOT_GRANTED);
  EXPECT_EQ(ops.UnlockFile(L"\\lock.bin", kHighOffset, 0x1000ULL, 0u, &i1),
            STATUS_RANGE_NOT_LOCKED);
  EXPECT_EQ(
      ops.UnlockFile(L"\\lock.bin", kHighOffset, 0x1000ULL, 0x12345678u, &i1),
      STATUS_RANGE_NOT_LOCKED);
  ASSERT_EQ(ops.UnlockFile(L"\\lock.bin", kHighOffset, 0x1000ULL, kKey, &i1),
            STATUS_SUCCESS);

  // Shared locks coexist (including on an async handle) and block exclusive.
  ASSERT_EQ(ops.LockFile(L"\\lock.bin", 0ULL, 64ULL, 7u,
                         DOKAN_LOCK_FAIL_IMMEDIATELY, &i1),
            STATUS_SUCCESS);
  ASSERT_EQ(ops.LockFile(L"\\lock.bin", 0ULL, 64ULL, 8u,
                         DOKAN_LOCK_FAIL_IMMEDIATELY, &i_async),
            STATUS_SUCCESS);
  EXPECT_EQ(ops.LockFile(L"\\lock.bin", 0ULL, 64ULL, 9u, kExclNow, &i2),
            STATUS_LOCK_NOT_GRANTED);
  ASSERT_EQ(ops.UnlockFile(L"\\lock.bin", 0ULL, 64ULL, 7u, &i1),
            STATUS_SUCCESS);
  ASSERT_EQ(ops.UnlockFile(L"\\lock.bin", 0ULL, 64ULL, 8u, &i_async),
            STATUS_SUCCESS);

  // Until cancellable async dispatch exists (#1386), MirrorLockFile always
  // passes FailImmediately = TRUE (even with DOKAN_LOCK_FAIL_IMMEDIATELY clear)
  // across multi-threaded, SingleThread, async, and same-handle callers.
  ASSERT_EQ(ops.LockFile(L"\\lock.bin", 128ULL, 16ULL, 1u, kExclNow, &i1),
            STATUS_SUCCESS);
  DOKAN_OPTIONS opts_st = opts;
  opts_st.SingleThread = TRUE;
  DOKAN_FILE_INFO i2_st = i2;
  i2_st.DokanOptions = &opts_st;
  const DWORD wait_ms = GetTestConfig().timeout_ms;
  ASSERT_NO_FATAL_FAILURE(VerifyContendedMirrorLock(
      ops, &h1, i2, {128ULL, 16ULL, 2u, DOKAN_LOCK_EXCLUSIVE, wait_ms}));
  ASSERT_NO_FATAL_FAILURE(VerifyContendedMirrorLock(
      ops, &h1, i2_st, {128ULL, 16ULL, 2u, DOKAN_LOCK_EXCLUSIVE, wait_ms}));
  ASSERT_NO_FATAL_FAILURE(VerifyContendedMirrorLock(
      ops, &h1, i_async, {128ULL, 16ULL, 4u, 0u, wait_ms}));
  ASSERT_NO_FATAL_FAILURE(VerifyContendedMirrorLock(
      ops, nullptr, i1, {128ULL, 16ULL, 2u, DOKAN_LOCK_EXCLUSIVE, wait_ms}));
  ASSERT_EQ(ops.UnlockFile(L"\\lock.bin", 128ULL, 16ULL, 1u, &i1),
            STATUS_SUCCESS);

  // Uncontended calls with DOKAN_LOCK_FAIL_IMMEDIATELY clear still succeed on
  // both synchronous and asynchronous backing handles (and confirm no phantom
  // lock remained from the rejected contended calls above).
  ASSERT_EQ(
      ops.LockFile(L"\\lock.bin", 128ULL, 16ULL, 2u, DOKAN_LOCK_EXCLUSIVE, &i2),
      STATUS_SUCCESS);
  ASSERT_EQ(ops.UnlockFile(L"\\lock.bin", 128ULL, 16ULL, 2u, &i2),
            STATUS_SUCCESS);
  ASSERT_EQ(ops.LockFile(L"\\lock.bin", 128ULL, 16ULL, 4u, 0u, &i_async),
            STATUS_SUCCESS);
  ASSERT_EQ(ops.UnlockFile(L"\\lock.bin", 128ULL, 16ULL, 4u, &i_async),
            STATUS_SUCCESS);

  h_async.CleanupAndClose(0u, FALSE, 0u);
  h2.CleanupAndClose(0u, FALSE, 0u);
  h1.CleanupAndClose(0u, FALSE, 0u);
  std::string cleanup_err;
  EXPECT_TRUE(temp_dir.Cleanup(&cleanup_err)) << cleanup_err;
}

TEST_F(SampleOpenCancelSuite, MemfsDirectVolumeInfoAndLockStubs) {
  ScopedShimReset shim_reset;
  DOKAN_OPTIONS captured_opts{};
  DOKAN_OPERATIONS captured_ops{};
  memfs::memfs fs;
  bool captured = false;
  ASSERT_NO_THROW(captured =
                      StartCapturedMemfs(&fs, &captured_opts, &captured_ops));
  ASSERT_TRUE(captured);
  ASSERT_NE(captured_ops.GetVolumeInformation, nullptr);
  ASSERT_NE(captured_ops.LockFile, nullptr);
  ASSERT_NE(captured_ops.UnlockFile, nullptr);

  DOKAN_FILE_INFO fi{};
  fi.StructSize = sizeof(fi);
  fi.DokanOptions = &captured_opts;
  EXPECT_EQ(captured_ops.GetVolumeInformation(nullptr, &fi),
            STATUS_INVALID_PARAMETER);

  {
    WCHAR vol_name[MAX_PATH]{};
    WCHAR fs_name[MAX_PATH]{};
    DOKAN_VOLUME_INFORMATION vi{};
    vi.StructSize = sizeof(vi);
    vi.VolumeNameBuffer = vol_name;
    vi.VolumeNameSize = MAX_PATH;
    vi.FileSystemNameBuffer = fs_name;
    vi.FileSystemNameSize = MAX_PATH;
    ASSERT_EQ(captured_ops.GetVolumeInformation(&vi, &fi), STATUS_SUCCESS);
    EXPECT_EQ(vi.StructSize, sizeof(vi));
    EXPECT_EQ(vi.Flags, 0u);
    EXPECT_EQ(vi.SupportsObjects, FALSE);
    EXPECT_STREQ(vol_name, L"Dokan MemFS");
    EXPECT_STREQ(fs_name, L"NTFS");
  }
  {
    // Small buffers truncate cleanly without triggering CRT invalid-parameter.
    WCHAR vol_name[4]{};
    WCHAR fs_name[4]{};
    DOKAN_VOLUME_INFORMATION vi{};
    vi.StructSize = sizeof(vi);
    vi.VolumeNameBuffer = vol_name;
    vi.VolumeNameSize = 4u;
    vi.FileSystemNameBuffer = fs_name;
    vi.FileSystemNameSize = 4u;
    ASSERT_EQ(captured_ops.GetVolumeInformation(&vi, &fi), STATUS_SUCCESS);
    EXPECT_STREQ(vol_name, L"Dok");
    EXPECT_STREQ(fs_name, L"NTF");
  }
  {
    DOKAN_VOLUME_INFORMATION vi{};
    vi.StructSize = sizeof(vi);
    ASSERT_EQ(captured_ops.GetVolumeInformation(&vi, &fi), STATUS_SUCCESS);
    EXPECT_EQ(vi.VolumeNameBuffer, nullptr);
    EXPECT_EQ(vi.FileSystemNameBuffer, nullptr);
  }

  EXPECT_EQ(captured_ops.LockFile(L"\\x", 0x8000000000000000ULL, 1ULL, 7u,
                                  DOKAN_LOCK_EXCLUSIVE, &fi),
            STATUS_NOT_IMPLEMENTED);
  EXPECT_EQ(
      captured_ops.UnlockFile(L"\\x", 0x8000000000000000ULL, 1ULL, 7u, &fi),
      STATUS_NOT_IMPLEMENTED);
}

struct LiveCancelHook {
  DOKAN_OPERATIONS orig{};
  DWORD self_pid = ::GetCurrentProcessId();
  std::atomic<bool> saw_any_create{false};
  std::atomic<bool> armed{false};
  std::atomic<bool> parked_once{false};
  std::atomic<ULONG64> tracked_ctx{0u};
  std::atomic<ULONG64> create_fcb_id{0u};
  std::atomic<int> cleanup_count{0};
  std::atomic<int> close_count{0};
  std::atomic<int> set_disp_count{0};
  std::shared_ptr<CallbackGate> gate;
  UniqueHandle cleanup_ev;
  UniqueHandle close_ev;
  std::mutex mu;
  std::wstring target_key;
  DOKAN_FILE_INFO cleanup_info{};
  DOKAN_FILE_INFO close_info{};

  bool Init(DWORD wait_ms) {
    gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(wait_ms));
    cleanup_ev.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    close_ev.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    return gate->valid() && cleanup_ev.valid() && close_ev.valid();
  }

  void Arm(std::wstring_view rel_path) {
    tracked_ctx.store(0u, std::memory_order_release);
    {
      std::lock_guard<std::mutex> lock(mu);
      target_key = ControllableFs::NormalizeKey(std::wstring(L"\\") +
                                                std::wstring(rel_path));
      cleanup_info = {};
      close_info = {};
    }
    parked_once.store(false, std::memory_order_release);
    create_fcb_id.store(0u, std::memory_order_release);
    cleanup_count.store(0, std::memory_order_release);
    close_count.store(0, std::memory_order_release);
    set_disp_count.store(0, std::memory_order_release);
    ::ResetEvent(cleanup_ev.get());
    ::ResetEvent(close_ev.get());
    static_cast<void>(gate->Reset());
    armed.store(true, std::memory_order_release);
  }

  void Disarm() noexcept {
    armed.store(false, std::memory_order_release);
    if (gate != nullptr) {
      gate->ReleaseAll();
    }
  }
};

std::atomic<LiveCancelHook *> g_active_live_hook{nullptr};

bool IsMatchingTargetCreate(LiveCancelHook *hook, LPCWSTR path,
                            ACCESS_MASK access, ULONG opts,
                            const DOKAN_FILE_INFO *info) {
  if (!hook->armed.load(std::memory_order_acquire) || info == nullptr ||
      info->ProcessId != hook->self_pid || (access & DELETE) == 0u ||
      (opts & FILE_DELETE_ON_CLOSE) == 0u) {
    return false;
  }
  const std::wstring key = ControllableFs::NormalizeKey(path);
  std::lock_guard<std::mutex> lock(hook->mu);
  return key == hook->target_key;
}

NTSTATUS DOKAN_CALLBACK LiveWrapCreate(LPCWSTR path,
                                       const DOKAN_CREATE_PARAMS *params,
                                       DOKAN_CREATE_RESULT *result,
                                       DOKAN_FILE_INFO *info) {
  LiveCancelHook *hook = g_active_live_hook.load(std::memory_order_acquire);
  hook->saw_any_create.store(true, std::memory_order_release);
  if (!IsMatchingTargetCreate(hook, path, params->DesiredAccess,
                              params->CreateOptions, info)) {
    return hook->orig.ZwCreateFile(path, params, result, info);
  }
  if (hook->parked_once.exchange(true, std::memory_order_acq_rel)) {
    // Fail minifilter reissues of a cancelled FILE_DELETE_ON_CLOSE open.
    return STATUS_CANCELLED;
  }
  const NTSTATUS rc = hook->orig.ZwCreateFile(path, params, result, info);
  if (rc == STATUS_SUCCESS) {
    hook->create_fcb_id.store(info->FcbId, std::memory_order_release);
    hook->tracked_ctx.store(info->Context, std::memory_order_release);
    hook->gate->Enter();
  }
  return rc;
}

VOID DOKAN_CALLBACK LiveWrapCleanup(LPCWSTR path, DOKAN_MUTATION_RESULT *result,
                                    const DOKAN_FILE_INFO *info) {
  LiveCancelHook *hook = g_active_live_hook.load(std::memory_order_acquire);
  const ULONG64 want = hook->tracked_ctx.load(std::memory_order_acquire);
  const bool matched = (want != 0u && info != nullptr && info->Context == want);
  DOKAN_FILE_INFO snap{};
  if (matched) {
    snap = *info;
  }
  hook->orig.Cleanup(path, result, info);
  if (matched) {
    {
      std::lock_guard<std::mutex> lock(hook->mu);
      hook->cleanup_info = snap;
    }
    hook->cleanup_count.fetch_add(1, std::memory_order_release);
    ::SetEvent(hook->cleanup_ev.get());
  }
}

VOID DOKAN_CALLBACK LiveWrapClose(LPCWSTR path, const DOKAN_FILE_INFO *info) {
  LiveCancelHook *hook = g_active_live_hook.load(std::memory_order_acquire);
  ULONG64 want = hook->tracked_ctx.load(std::memory_order_acquire);
  // Claim and clear tracked_ctx before orig.CloseFile frees the sample's
  // per-open heap struct so a concurrent unrelated open that recycles the same
  // address cannot match this hook's callbacks.
  const bool matched =
      (want != 0u && info != nullptr && info->Context == want &&
       hook->tracked_ctx.compare_exchange_strong(want, 0u,
                                                 std::memory_order_acq_rel));
  DOKAN_FILE_INFO snap{};
  if (matched) {
    snap = *info;
  }
  hook->orig.CloseFile(path, info);
  if (matched) {
    {
      std::lock_guard<std::mutex> lock(hook->mu);
      hook->close_info = snap;
    }
    hook->close_count.fetch_add(1, std::memory_order_release);
    ::SetEvent(hook->close_ev.get());
  }
}

NTSTATUS DOKAN_CALLBACK LiveWrapSetDisposition(LPCWSTR path, ULONG flags,
                                               const DOKAN_FILE_INFO *info) {
  LiveCancelHook *hook = g_active_live_hook.load(std::memory_order_acquire);
  const ULONG64 want = hook->tracked_ctx.load(std::memory_order_acquire);
  if (want != 0u && info != nullptr && info->Context == want) {
    hook->set_disp_count.fetch_add(1, std::memory_order_acq_rel);
  }
  return hook->orig.SetFileDisposition(path, flags, info);
}

DOKAN_OPERATIONS WrapLiveOps(LiveCancelHook *hook,
                             const DOKAN_OPERATIONS &base) {
  hook->orig = base;
  DOKAN_OPERATIONS wrapped = base;
  wrapped.ZwCreateFile = LiveWrapCreate;
  wrapped.Cleanup = LiveWrapCleanup;
  wrapped.CloseFile = LiveWrapClose;
  wrapped.SetFileDisposition = LiveWrapSetDisposition;
  return wrapped;
}

bool WaitForSampleDispatchReady(const std::wstring &mount_point,
                                const LiveCancelHook &hook, DWORD timeout_ms) {
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  while (::GetTickCount64() < deadline) {
    UniqueHandle h(::CreateFileW(
        mount_point.c_str(), FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (h.valid() && hook.saw_any_create.load(std::memory_order_acquire)) {
      return true;
    }
    WaitBoundedMs(25u);
  }
  return false;
}

::testing::AssertionResult CancelSyncUntilDone(HANDLE thread, HANDLE done_event,
                                               DWORD timeout_ms) {
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  bool issued = false;
  while (::GetTickCount64() < deadline) {
    ::SetLastError(ERROR_SUCCESS);
    if (::CancelSynchronousIo(thread) != FALSE) {
      issued = true;
    } else if (const DWORD err = ::GetLastError(); err != ERROR_NOT_FOUND) {
      return ::testing::AssertionFailure()
             << "CancelSynchronousIo failed: " << FormatWin32Error(err);
    }
    const DWORD rc = ::WaitForSingleObject(done_event, 10u);
    if (rc == WAIT_OBJECT_0) {
      return issued ? ::testing::AssertionSuccess()
                    : (::testing::AssertionFailure()
                       << "Opener finished before CancelSynchronousIo");
    }
    if (rc != WAIT_TIMEOUT) {
      return ::testing::AssertionFailure()
             << "WaitForSingleObject failed: "
             << FormatWin32Error(::GetLastError());
    }
  }
  return ::testing::AssertionFailure() << "Timed out cancelling opener thread";
}

void ExpectLiveOrphanInfo(const DOKAN_FILE_INFO &info, ULONG64 expected_fcb_id,
                          UCHAR expected_is_dir, DWORD self_pid) {
  EXPECT_EQ(info.StructSize, sizeof(DOKAN_FILE_INFO));
  EXPECT_EQ(info.Flags, DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);
  EXPECT_EQ(info.DokanContext, 0u);
  EXPECT_EQ(info.FcbId, expected_fcb_id);
  EXPECT_EQ(info.ProcessId, self_pid);
  EXPECT_EQ(info.LockKey, 0u);
  EXPECT_EQ(info.IsDirectory, expected_is_dir);
  EXPECT_EQ(info.DeletePending, FALSE);
  EXPECT_EQ(info.CaseSensitive, FALSE);
  EXPECT_EQ(info.Reserved0, 0u);
  EXPECT_EQ(info.ReservedPtr, nullptr);
  EXPECT_NE(info.DokanOptions, nullptr);
}

void RunLiveCancelledDeleteOnClose(const std::wstring &mount_point,
                                   std::wstring_view rel_path, bool is_dir,
                                   LiveCancelHook *hook, DWORD wait_ms,
                                   const std::function<void()> &while_parked) {
  const std::wstring full_path = fstest::core::JoinPath(mount_point, rel_path);
  hook->Arm(rel_path);

  struct OpenerState {
    std::wstring path;
    DWORD flags = 0u;
    UniqueHandle done;
    std::atomic<DWORD> err{ERROR_SUCCESS};
  };
  auto opener_st = std::make_shared<OpenerState>();
  opener_st->path = full_path;
  opener_st->flags =
      FILE_FLAG_DELETE_ON_CLOSE | (is_dir ? FILE_FLAG_BACKUP_SEMANTICS : 0u);
  opener_st->done.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(opener_st->done.valid());

  ScopedWorker opener(wait_ms);
  GateReleaseGuard gate_guard(hook->gate);
  ASSERT_TRUE(opener.Start([opener_st] {
    ::SetLastError(ERROR_SUCCESS);
    UniqueHandle h(::CreateFileW(
        opener_st->path.c_str(), DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        kShareAll, nullptr, OPEN_EXISTING, opener_st->flags, nullptr));
    opener_st->err.store(h.valid() ? ERROR_SUCCESS : ::GetLastError(),
                         std::memory_order_release);
    ::SetEvent(opener_st->done.get());
  }));

  const bool entered = hook->gate->WaitForEntries(1, wait_ms);
  ::testing::AssertionResult cancel_res = ::testing::AssertionSuccess();
  if (entered) {
    if (while_parked) {
      while_parked();
    }
    cancel_res = CancelSyncUntilDone(opener.native_handle(),
                                     opener_st->done.get(), wait_ms);
  }
  hook->gate->ReleaseAll();
  EXPECT_TRUE(hook->gate->WaitForDrain(wait_ms));
  EXPECT_EQ(hook->gate->SafetyTimeoutCount(), 0);
  ASSERT_TRUE(opener.Join(wait_ms));
  hook->Disarm();

  ASSERT_TRUE(entered) << "Sample ZwCreateFile never entered cancel gate";
  ASSERT_TRUE(cancel_res);
  EXPECT_EQ(opener_st->err.load(std::memory_order_acquire),
            static_cast<DWORD>(ERROR_OPERATION_ABORTED));

  const HANDLE evs[2] = {hook->cleanup_ev.get(), hook->close_ev.get()};
  ASSERT_EQ(::WaitForMultipleObjects(2, evs, TRUE, wait_ms), WAIT_OBJECT_0);
  EXPECT_EQ(hook->cleanup_count.load(std::memory_order_acquire), 1);
  EXPECT_EQ(hook->close_count.load(std::memory_order_acquire), 1);
  EXPECT_EQ(hook->set_disp_count.load(std::memory_order_acquire), 0);
  const ULONG64 fcb_id = hook->create_fcb_id.load(std::memory_order_acquire);
  EXPECT_NE(fcb_id, 0u);
  const UCHAR want_dir = is_dir ? 1u : 0u;
  std::lock_guard<std::mutex> lock(hook->mu);
  ExpectLiveOrphanInfo(hook->cleanup_info, fcb_id, want_dir, hook->self_pid);
  ExpectLiveOrphanInfo(hook->close_info, fcb_id, want_dir, hook->self_pid);
}

void WriteSeedFile(const std::wstring &path, std::string_view data) {
  UniqueHandle h(::CreateFileW(path.c_str(), GENERIC_WRITE, kShareAll, nullptr,
                               CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h.valid()) << FormatWin32Error(::GetLastError());
  DWORD written = 0;
  ASSERT_NE(::WriteFile(h.get(), data.data(), static_cast<DWORD>(data.size()),
                        &written, nullptr),
            FALSE)
      << FormatWin32Error(::GetLastError());
  EXPECT_EQ(written, static_cast<DWORD>(data.size()));
}

void ExpectFileBytes(const std::wstring &path, std::string_view expected) {
  UniqueHandle h(::CreateFileW(path.c_str(), GENERIC_READ, kShareAll, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h.valid()) << FormatWin32Error(::GetLastError());
  std::string buf(expected.size() + 1u, '\0');
  DWORD read_len = 0;
  ASSERT_NE(::ReadFile(h.get(), buf.data(), static_cast<DWORD>(buf.size()),
                       &read_len, nullptr),
            FALSE)
      << FormatWin32Error(::GetLastError());
  buf.resize(read_len);
  EXPECT_EQ(buf, expected);
}

void ExpectPathAbsentBounded(const std::wstring &path, DWORD timeout_ms) {
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  DWORD last_err = ERROR_SUCCESS;
  while (::GetTickCount64() < deadline) {
    ::SetLastError(ERROR_SUCCESS);
    const DWORD attrs = ::GetFileAttributesW(path.c_str());
    last_err = ::GetLastError();
    if (attrs == INVALID_FILE_ATTRIBUTES && last_err == ERROR_FILE_NOT_FOUND) {
      return;
    }
    WaitBoundedMs(25u);
  }
  ADD_FAILURE() << "Expected path to be deleted, last_err="
                << FormatWin32Error(last_err);
}

void ExerciseLiveSampleCancel(const std::wstring &mount_point,
                              LiveCancelHook *hook, DWORD wait_ms,
                              bool expect_survives, bool include_named_stream) {
  const std::wstring keep_file =
      fstest::core::JoinPath(mount_point, L"keep.bin");
  const std::wstring keep_dir =
      fstest::core::JoinPath(mount_point, L"keep_dir");
  const std::wstring prior_file =
      fstest::core::JoinPath(mount_point, L"prior.bin");

  ASSERT_NO_FATAL_FAILURE(WriteSeedFile(keep_file, "keep"));
  ASSERT_NE(::CreateDirectoryW(keep_dir.c_str(), nullptr), FALSE)
      << FormatWin32Error(::GetLastError());
  if (include_named_stream) {
    ASSERT_NO_FATAL_FAILURE(WriteSeedFile(keep_file + L":ads", "ads"));
  }
  ASSERT_NO_FATAL_FAILURE(WriteSeedFile(prior_file, "prior"));

  {
    SCOPED_TRACE("keep_file");
    ASSERT_NO_FATAL_FAILURE(RunLiveCancelledDeleteOnClose(
        mount_point, L"keep.bin", /*is_dir=*/false, hook, wait_ms, nullptr));
    if (expect_survives) {
      ExpectFileBytes(keep_file, "keep");
    }
  }
  {
    SCOPED_TRACE("keep_dir");
    ASSERT_NO_FATAL_FAILURE(RunLiveCancelledDeleteOnClose(
        mount_point, L"keep_dir", /*is_dir=*/true, hook, wait_ms, nullptr));
    if (expect_survives) {
      const DWORD attrs = ::GetFileAttributesW(keep_dir.c_str());
      EXPECT_NE(attrs, INVALID_FILE_ATTRIBUTES)
          << FormatWin32Error(::GetLastError());
    }
  }
  if (include_named_stream) {
    SCOPED_TRACE("keep_ads");
    ASSERT_NO_FATAL_FAILURE(RunLiveCancelledDeleteOnClose(
        mount_point, L"keep.bin:ads", /*is_dir=*/false, hook, wait_ms,
        nullptr));
    ExpectFileBytes(keep_file + L":ads", "ads");
  }
  {
    SCOPED_TRACE("prior_handle_delete_pending");
    UniqueHandle h1(::CreateFileW(
        prior_file.c_str(), DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        kShareAll, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(h1.valid()) << FormatWin32Error(::GetLastError());
    ASSERT_NO_FATAL_FAILURE(RunLiveCancelledDeleteOnClose(
        mount_point, L"prior.bin", /*is_dir=*/false, hook, wait_ms, [&h1] {
          FILE_DISPOSITION_INFO disp{};
          disp.DeleteFile = TRUE;
          EXPECT_NE(::SetFileInformationByHandle(h1.get(), FileDispositionInfo,
                                                 &disp, sizeof(disp)),
                    FALSE)
              << FormatWin32Error(::GetLastError());
        }));
    const auto std_info = fstest::core::QueryStandardInfo(h1.get());
    ASSERT_EQ(std_info.status, STATUS_SUCCESS)
        << FormatNtStatus(std_info.status);
    EXPECT_NE(std_info.value->delete_pending, FALSE);
    h1.reset();
    ExpectPathAbsentBounded(prior_file, wait_ms);
  }
}

bool BoundedUnmount(DOKAN_HANDLE instance, const std::wstring &mount_point,
                    LiveCancelHook *hook, DWORD timeout_ms) {
  if (hook != nullptr) {
    hook->Disarm();
    if (hook->gate != nullptr) {
      hook->gate->DisarmAndReleaseAll();
    }
  }
  const auto &api = GetDokanApi();
  if (api.IsFileSystemRunning(instance) != FALSE) {
    static_cast<void>(api.RemoveMountPoint(mount_point.c_str()));
  }
  return api.WaitForFileSystemClosed(instance, timeout_ms) == WAIT_OBJECT_0;
}

TEST_F(SampleOpenCancelSuite,
       MemfsLiveCancelledDeleteOnCloseLeavesExistingFileIntact) {
  const DWORD wait_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{15000});

  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;

  auto hook = std::make_unique<LiveCancelHook>();
  ASSERT_TRUE(hook->Init(wait_ms));
  g_active_live_hook.store(hook.get(), std::memory_order_release);

  ScopedShimReset shim_reset;
  DOKAN_HANDLE mounted_handle = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_shim.mu);
    g_shim.create_fs_hook = [&](const DOKAN_OPTIONS *opts,
                                const DOKAN_OPERATIONS *ops,
                                DOKAN_HANDLE *instance) {
      DOKAN_OPTIONS opts_copy = *opts;
      opts_copy.Options &= ~DOKAN_OPTION_MOUNT_MANAGER;
      const DOKAN_OPERATIONS wrapped = WrapLiveOps(hook.get(), *ops);
      const int rc =
          GetDokanApi().CreateFileSystem(&opts_copy, &wrapped, instance);
      if (rc == DOKAN_SUCCESS) {
        mounted_handle = *instance;
      }
      return rc;
    };
  }

  memfs::memfs_config cfg;
  cfg.mount_point = slot.mount_point();
  cfg.timeout = static_cast<ULONG>(
      (std::min)((std::max)(static_cast<uint64_t>(wait_ms) * 2u,
                            uint64_t{30000}),
                 static_cast<uint64_t>(DOKAN_IRP_TIMEOUT_MAX_MS)));
  auto fs = std::make_unique<memfs::memfs>(cfg);
  try {
    fs->start();
  } catch (const std::exception &ex) {
    g_active_live_hook.store(nullptr, std::memory_order_release);
    FAIL() << "memfs::start failed: " << ex.what();
  }

  struct Teardown {
    DOKAN_HANDLE handle;
    MountSlot *slot;
    std::unique_ptr<memfs::memfs> *fs;
    std::unique_ptr<LiveCancelHook> *hook;
    DWORD wait_ms;
    ~Teardown() {
      if (BoundedUnmount(handle, slot->mount_point(), hook->get(), wait_ms)) {
        fs->reset();
        g_active_live_hook.store(nullptr, std::memory_order_release);
        slot->Release();
      } else {
        static_cast<void>(fs->release());
        static_cast<void>(hook->release());
        g_live_hook_abandoned.store(true, std::memory_order_release);
        slot->Abandon();
        MarkMountAbandoned();
        RecordFatalTeardownFailure();
        ADD_FAILURE() << "Timed out unmounting live memfs sample";
      }
    }
  } teardown{mounted_handle, &slot, &fs, &hook, wait_ms};

  ASSERT_TRUE(WaitForSampleDispatchReady(slot.mount_point(), *hook, wait_ms));
  ExerciseLiveSampleCancel(slot.mount_point(), hook.get(), wait_ms,
                           /*expect_survives=*/true,
                           /*include_named_stream=*/true);
}

TEST_F(SampleOpenCancelSuite,
       MirrorLiveCancelledDeleteOnCloseLeavesExistingFileIntact) {
  const DWORD wait_ms = (std::max)(GetTestConfig().timeout_ms, DWORD{15000});

  auto temp_dir = std::make_unique<ScopedTempDir>();
  ASSERT_TRUE(CreateHostTempDir(L"dokan_mirror_cancel_live", temp_dir.get()));

  DOKAN_OPERATIONS base_ops{};
  ScopedMirrorBackend backend;
  ASSERT_TRUE(InitMirrorForRoot(temp_dir->Path(), &base_ops, &backend));

  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;

  auto hook = std::make_unique<LiveCancelHook>();
  ASSERT_TRUE(hook->Init(wait_ms));
  g_active_live_hook.store(hook.get(), std::memory_order_release);

  DOKAN_OPTIONS opts{};
  opts.StructSize = sizeof(opts);
  opts.Version = DOKAN_VERSION;
  opts.Options = DOKAN_OPTION_ALT_STREAM;
  opts.MountPoint = slot.mount_point().c_str();
  opts.AllocationUnitSize = 4096u;
  opts.SectorSize = 512u;
  opts.Timeout = static_cast<ULONG>(
      (std::min)((std::max)(static_cast<uint64_t>(wait_ms) * 2u,
                            uint64_t{30000}),
                 static_cast<uint64_t>(DOKAN_IRP_TIMEOUT_MAX_MS)));
  const DOKAN_OPERATIONS wrapped = WrapLiveOps(hook.get(), base_ops);

  DOKAN_HANDLE handle = nullptr;
  const int rc = GetDokanApi().CreateFileSystem(&opts, &wrapped, &handle);
  if (rc != DOKAN_SUCCESS) {
    g_active_live_hook.store(nullptr, std::memory_order_release);
    FAIL() << "DokanCreateFileSystem(mirror) failed: " << rc;
  }

  struct Teardown {
    DOKAN_HANDLE handle;
    MountSlot *slot;
    std::unique_ptr<LiveCancelHook> *hook;
    ScopedMirrorBackend *backend;
    std::unique_ptr<ScopedTempDir> *temp_dir;
    DWORD wait_ms;
    ~Teardown() {
      if (BoundedUnmount(handle, slot->mount_point(), hook->get(), wait_ms)) {
        GetDokanApi().CloseHandle(handle);
        g_active_live_hook.store(nullptr, std::memory_order_release);
        slot->Release();
      } else {
        static_cast<void>(hook->release());
        static_cast<void>(temp_dir->release());
        backend->initialized = false;
        g_live_hook_abandoned.store(true, std::memory_order_release);
        slot->Abandon();
        MarkMountAbandoned();
        RecordFatalTeardownFailure();
        ADD_FAILURE() << "Timed out unmounting live mirror sample";
      }
    }
  } teardown{handle, &slot, &hook, &backend, &temp_dir, wait_ms};

  const bool supports_on_close =
      fstest::core::GetOsInfo().build >= fstest::core::kBuildWin10_1809;
  if (!supports_on_close) {
    RecordProperty("backing_ntfs_limitation",
                   "FILE_DISPOSITION_ON_CLOSE requires Win10 1809 / Server "
                   "2019+; skipping survival assertions on older build");
  }

  ASSERT_TRUE(WaitForSampleDispatchReady(slot.mount_point(), *hook, wait_ms));
  ExerciseLiveSampleCancel(slot.mount_point(), hook.get(), wait_ms,
                           supports_on_close, /*include_named_stream=*/false);
  if (!HasFatalFailure()) {
    ExpectPathAbsentBounded(temp_dir->ChildPath(L"prior.bin"), wait_ms);
  }
}

}  // namespace
}  // namespace dokan_driver_test
