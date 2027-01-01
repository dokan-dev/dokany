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
#include "harness/dokan_loader.h"
#include "harness/gate.h"
#include "harness/scoped_mount.h"
#include "harness/test_config.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/ntdll.h"
#include "fstest/core/status.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <ios>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace dokan_driver_test {
namespace {

TEST(ControllableFsSuite,
     PostCreateFiresOnAllSuccessfulCreatesIncludingCollisionOpens) {
  auto fs = ControllableFs::Create(L"PostCreateVol");
  fs->SeedFile(L"\\existing.txt", std::vector<uint8_t>{'x'});

  DOKAN_OPERATIONS ops = fs->BuildOperations();
  ASSERT_NE(ops.ZwCreateFile, nullptr);
  ASSERT_NE(ops.Cleanup, nullptr);
  ASSERT_NE(ops.CloseFile, nullptr);

  DOKAN_OPTIONS opts{};
  opts.StructSize = sizeof(opts);
  opts.GlobalContext = static_cast<ULONG64>(reinterpret_cast<uintptr_t>(&fs));

  int post_calls = 0;
  NTSTATUS seen_status = STATUS_UNSUCCESSFUL;
  uint64_t seen_context = 0;
  std::wstring seen_path;
  fs->SetHook(FsOp::kPostCreate, [&](const OpContext &ctx, NTSTATUS *st) {
    ++post_calls;
    seen_path = ctx.normalized_path;
    if (ctx.file_info != nullptr) {
      seen_context = ctx.file_info->Context;
    }
    if (st != nullptr) {
      seen_status = *st;
      *st = STATUS_ACCESS_DENIED;
    }
    return true;
  });
  ScopedClearHooks clear_hooks(fs);

  struct CreateCase {
    const char *label;
    const wchar_t *path;
    const wchar_t *expected_normalized_path;
    ULONG disposition;
    ULONG create_options;
    NTSTATUS expected_status;
    bool expect_post_create;
  };
  const CreateCase cases[] = {
      {"open_if_existing", L"\\existing.txt", L"\\EXISTING.TXT", FILE_OPEN_IF,
       0u, STATUS_OBJECT_NAME_COLLISION, true},
      {"overwrite_if_existing", L"\\existing.txt", L"\\EXISTING.TXT",
       FILE_OVERWRITE_IF, 0u, STATUS_OBJECT_NAME_COLLISION, true},
      {"supersede_existing", L"\\existing.txt", L"\\EXISTING.TXT",
       FILE_SUPERSEDE, 0u, STATUS_OBJECT_NAME_COLLISION, true},
      {"open_existing", L"\\existing.txt", L"\\EXISTING.TXT", FILE_OPEN, 0u,
       STATUS_SUCCESS, true},
      {"create_new", L"\\created.txt", L"\\CREATED.TXT", FILE_CREATE, 0u,
       STATUS_SUCCESS, true},
      {"create_existing_collision", L"\\existing.txt", L"\\EXISTING.TXT",
       FILE_CREATE, 0u, STATUS_OBJECT_NAME_COLLISION, false},
      {"open_missing", L"\\missing.txt", L"\\MISSING.TXT", FILE_OPEN, 0u,
       STATUS_OBJECT_NAME_NOT_FOUND, false},
      {"open_if_existing_want_dir", L"\\existing.txt", L"\\EXISTING.TXT",
       FILE_OPEN_IF, FILE_DIRECTORY_FILE, STATUS_NOT_A_DIRECTORY, false},
      {"open_if_missing_parent", L"\\no_parent\\child.txt",
       L"\\NO_PARENT\\CHILD.TXT", FILE_OPEN_IF, 0u,
       STATUS_OBJECT_PATH_NOT_FOUND, false},
      {"open_missing_parent", L"\\no_parent\\child.txt",
       L"\\NO_PARENT\\CHILD.TXT", FILE_OPEN, 0u, STATUS_OBJECT_PATH_NOT_FOUND,
       false},
  };

  for (const CreateCase &tc : cases) {
    SCOPED_TRACE(tc.label);
    post_calls = 0;
    seen_status = STATUS_UNSUCCESSFUL;
    seen_context = 0;
    seen_path.clear();

    DOKAN_FILE_INFO info{};
    info.StructSize = sizeof(info);
    info.DokanOptions = &opts;
    const NTSTATUS status =
        ops.ZwCreateFile(tc.path, /*SecurityContext=*/nullptr,
                         GENERIC_READ | GENERIC_WRITE, FILE_ATTRIBUTE_NORMAL,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         tc.disposition, tc.create_options, &info);
    const uint64_t created_context = info.Context;
    if (created_context != 0) {
      ops.Cleanup(tc.path, &info);
      ops.CloseFile(tc.path, &info);
    }

    EXPECT_EQ(status, tc.expected_status);
    if (tc.expect_post_create) {
      EXPECT_NE(created_context, 0u);
      EXPECT_EQ(post_calls, 1);
      EXPECT_EQ(seen_status, tc.expected_status);
      EXPECT_EQ(seen_context, created_context);
      EXPECT_EQ(seen_path, tc.expected_normalized_path);
    } else {
      EXPECT_EQ(created_context, 0u);
      EXPECT_EQ(post_calls, 0);
    }
  }
}

using fstest::core::FormatWin32Error;
using fstest::core::kShareAll;
using fstest::core::UniqueHandle;

enum AuditCb : uint32_t {
  kCbMounted = 1u << 0,
  kCbUnmounted = 1u << 1,
  kCbCreate = 1u << 2,
  kCbCleanup = 1u << 3,
  kCbClose = 1u << 4,
  kCbRead = 1u << 5,
  kCbWrite = 1u << 6,
  kCbFlush = 1u << 7,
  kCbGetFileInfo = 1u << 8,
  kCbFindFiles = 1u << 9,
  kCbSetBasicInfo = 1u << 10,
  kCbSetDisposition = 1u << 11,
  kCbMoveFile = 1u << 12,
  kCbSetEndOfFile = 1u << 13,
  kCbSetAllocationSize = 1u << 14,
  kCbGetDiskFreeSpace = 1u << 15,
  kCbGetVolumeInfo = 1u << 16,
  kCbAll = (1u << 17) - 1u,
};

struct FileInfoAuditState {
  DOKAN_OPERATIONS orig{};
  DWORD self_pid = ::GetCurrentProcessId();
  std::atomic<uint32_t> seen_mask{0};
  std::atomic<int> mounted_calls{0};
  std::atomic<int> unmounted_calls{0};
  std::atomic<bool> tested_fill_reject{false};
  std::atomic<NTSTATUS> fill_null_rc{STATUS_SUCCESS};
  std::atomic<NTSTATUS> fill_zero_ctx_rc{STATUS_SUCCESS};
  std::atomic<bool> saw_handleless_vol_info{false};
  std::atomic<bool> record_same_creates{false};
  std::atomic<bool> record_doc_cleanups{false};
  std::atomic<bool> record_close_checks{false};
  std::atomic<bool> record_close_events{false};
  std::atomic<bool> block_non_nested_vol_info{false};
  std::atomic<int> nested_vol_calls{0};
  std::atomic<int> nested_gfi_calls{0};
  std::atomic<int> moved_set_disp_calls{0};
  std::atomic<ULONG64> close_check_fcb_id{0};
  std::atomic<ULONG64> subdir_fcb_id{0};
  std::atomic<ULONG64> other_fcb_id{0};
  std::atomic<bool> close_check_closed{false};
  std::atomic<bool> subdir_closed{false};
  UniqueHandle close_check_ev;
  UniqueHandle subdir_close_ev;
  BoundedErrorLog errors{24u};

  std::mutex mu;
  DOKAN_FILE_INFO mounted_info{};
  DOKAN_FILE_INFO unmounted_info{};
  DOKAN_FILE_INFO nested_vol_info{};
  DOKAN_FILE_INFO nested_gfi_info{};
  ULONG nested_gfi_buf_struct_size = 0u;
  bool nested_gfi_buf_body_zero = false;
  bool saw_same_basic_info = false;
  DOKAN_BASIC_INFORMATION same_basic_info{};
  DOKAN_FILE_INFO moved_set_disp_info{};
  DOKAN_FILE_INFO close_check_close_info{};
  DOKAN_FILE_INFO subdir_close_info{};
  std::vector<ULONG64> same_create_fcb_ids;
  std::vector<DOKAN_FILE_INFO> doc_cleanups;

  void CheckCommon(const char *name, uint32_t bit,
                   const DOKAN_FILE_INFO *info) {
    seen_mask.fetch_or(bit, std::memory_order_acq_rel);
    if (info == nullptr) {
      errors.Add(std::string(name) + ": null DOKAN_FILE_INFO");
      return;
    }
    if (info->StructSize != sizeof(DOKAN_FILE_INFO) || info->LockKey != 0u ||
        info->Reserved0 != 0u || info->ReservedPtr != nullptr ||
        info->DokanOptions == nullptr) {
      errors.Add(std::string(name) + ": bad header/reserved (StructSize=" +
                 std::to_string(info->StructSize) +
                 ", LockKey=" + std::to_string(info->LockKey) +
                 ", Reserved0=" + std::to_string(info->Reserved0) + ")");
    }
  }
};

std::shared_ptr<FileInfoAuditState> AuditFromInfo(const DOKAN_FILE_INFO *info) {
  return std::static_pointer_cast<FileInfoAuditState>(
      ControllableFs::UserDataFromInfo(info));
}

NTSTATUS DOKAN_CALLBACK AuditMounted(LPCWSTR mp, const DOKAN_FILE_INFO *info) {
  auto st = AuditFromInfo(info);
  st->CheckCommon("Mounted", kCbMounted, info);
  {
    std::lock_guard<std::mutex> lock(st->mu);
    st->mounted_info = *info;
  }
  st->mounted_calls.fetch_add(1, std::memory_order_release);
  return st->orig.Mounted(mp, info);
}

NTSTATUS DOKAN_CALLBACK AuditUnmounted(const DOKAN_FILE_INFO *info) {
  auto st = AuditFromInfo(info);
  st->CheckCommon("Unmounted", kCbUnmounted, info);
  {
    std::lock_guard<std::mutex> lock(st->mu);
    st->unmounted_info = *info;
  }
  st->unmounted_calls.fetch_add(1, std::memory_order_release);
  return st->orig.Unmounted(info);
}

void RecordAuditCreate(FileInfoAuditState *st, const std::wstring &key,
                       ACCESS_MASK access, const DOKAN_FILE_INFO *info) {
  if (key == L"\\SAME.BIN" && (access & FILE_READ_DATA) != 0u &&
      st->record_same_creates.load(std::memory_order_acquire)) {
    std::lock_guard<std::mutex> lock(st->mu);
    st->same_create_fcb_ids.push_back(info->FcbId);
  } else if (key == L"\\OTHER.BIN" && (access & FILE_READ_DATA) != 0u) {
    st->other_fcb_id.store(info->FcbId, std::memory_order_release);
  } else if (key == L"\\CLOSE_CHECK.BIN" &&
             st->record_close_checks.load(std::memory_order_acquire)) {
    st->close_check_fcb_id.store(info->FcbId, std::memory_order_release);
  } else if (key == L"\\SUBDIR" && (access & FILE_LIST_DIRECTORY) != 0u &&
             st->record_close_checks.load(std::memory_order_acquire)) {
    st->subdir_fcb_id.store(info->FcbId, std::memory_order_release);
  }
}

NTSTATUS DOKAN_CALLBACK AuditCreate(LPCWSTR path,
                                    PDOKAN_IO_SECURITY_CONTEXT sec,
                                    ACCESS_MASK access, ULONG attrs,
                                    ULONG share, ULONG disp, ULONG opts,
                                    PDOKAN_FILE_INFO info) {
  auto st = AuditFromInfo(info);
  st->CheckCommon("ZwCreateFile", kCbCreate, info);
  const std::wstring key = ControllableFs::NormalizeKey(path);
  if (info->ProcessId != st->self_pid &&
      (key == L"\\DOC.BIN" || key == L"\\CLOSE_CHECK.BIN" ||
       key == L"\\SUBDIR")) {
    return STATUS_SHARING_VIOLATION;
  }
  const NTSTATUS rc =
      st->orig.ZwCreateFile(path, sec, access, attrs, share, disp, opts, info);
  if (rc == STATUS_SUCCESS && info->ProcessId == st->self_pid &&
      (info->Flags & DOKAN_FILE_INFO_FLAG_CHILD_PROBE) == 0u) {
    RecordAuditCreate(st.get(), key, access, info);
  }
  return rc;
}

void DOKAN_CALLBACK AuditCleanup(LPCWSTR path, const DOKAN_FILE_INFO *info) {
  auto st = AuditFromInfo(info);
  st->CheckCommon("Cleanup", kCbCleanup, info);
  if (st->record_doc_cleanups.load(std::memory_order_acquire) &&
      info->ProcessId == st->self_pid &&
      ControllableFs::NormalizeKey(path) == L"\\DOC.BIN") {
    std::lock_guard<std::mutex> lock(st->mu);
    st->doc_cleanups.push_back(*info);
  }
  st->orig.Cleanup(path, info);
}

void DOKAN_CALLBACK AuditClose(LPCWSTR path, const DOKAN_FILE_INFO *info) {
  auto st = AuditFromInfo(info);
  st->CheckCommon("CloseFile", kCbClose, info);
  if (info->DokanContext != 0u || info->CaseSensitive != 0u) {
    st->errors.Add("CloseFile: non-zero DokanContext or CaseSensitive");
  }
  if (st->record_close_events.load(std::memory_order_acquire)) {
    const std::wstring key = ControllableFs::NormalizeKey(path);
    if (key == L"\\CLOSE_CHECK.BIN" &&
        !st->close_check_closed.exchange(true, std::memory_order_acq_rel)) {
      std::lock_guard<std::mutex> lock(st->mu);
      st->close_check_close_info = *info;
      ::SetEvent(st->close_check_ev.get());
    } else if (key == L"\\SUBDIR" &&
               !st->subdir_closed.exchange(true, std::memory_order_acq_rel)) {
      std::lock_guard<std::mutex> lock(st->mu);
      st->subdir_close_info = *info;
      ::SetEvent(st->subdir_close_ev.get());
    }
  }
  st->orig.CloseFile(path, info);
}

NTSTATUS DOKAN_CALLBACK AuditRead(LPCWSTR path, LPVOID buf, DWORD len,
                                  LPDWORD read_len, LONGLONG off,
                                  const DOKAN_FILE_INFO *info) {
  auto st = AuditFromInfo(info);
  st->CheckCommon("ReadFile", kCbRead, info);
  return st->orig.ReadFile(path, buf, len, read_len, off, info);
}

NTSTATUS DOKAN_CALLBACK AuditWrite(LPCWSTR path, LPCVOID buf, DWORD len,
                                   LPDWORD written, LONGLONG off,
                                   const DOKAN_FILE_INFO *info) {
  auto st = AuditFromInfo(info);
  st->CheckCommon("WriteFile", kCbWrite, info);
  return st->orig.WriteFile(path, buf, len, written, off, info);
}

NTSTATUS DOKAN_CALLBACK AuditFlush(LPCWSTR path, const DOKAN_FILE_INFO *info) {
  auto st = AuditFromInfo(info);
  st->CheckCommon("FlushFileBuffers", kCbFlush, info);
  return st->orig.FlushFileBuffers(path, info);
}

bool IsFileInformationBodyZero(const DOKAN_FILE_INFORMATION &info) noexcept {
  const auto *raw = reinterpret_cast<const uint8_t *>(&info);
  for (size_t i = sizeof(info.StructSize); i < sizeof(info); ++i) {
    if (raw[i] != 0u) {
      return false;
    }
  }
  return true;
}

NTSTATUS DOKAN_CALLBACK AuditGetFileInfo(LPCWSTR path,
                                         PDOKAN_FILE_INFORMATION buf,
                                         const DOKAN_FILE_INFO *info) {
  auto st = AuditFromInfo(info);
  st->CheckCommon("GetFileInformation", kCbGetFileInfo, info);
  if (buf == nullptr) {
    st->errors.Add("GetFileInformation: null DOKAN_FILE_INFORMATION");
    return STATUS_INVALID_PARAMETER;
  }
  const bool body_zero = IsFileInformationBodyZero(*buf);
  if (buf->StructSize != DOKAN_FILE_INFORMATION_V3_0_SIZE || !body_zero) {
    st->errors.Add(
        "GetFileInformation: invalid initial DOKAN_FILE_INFORMATION");
  }
  if ((info->Flags & DOKAN_FILE_INFO_FLAG_NESTED) != 0u &&
      ControllableFs::NormalizeKey(path) == L"\\MOVED.BIN") {
    std::lock_guard<std::mutex> lock(st->mu);
    st->nested_gfi_info = *info;
    st->nested_gfi_buf_struct_size = buf->StructSize;
    st->nested_gfi_buf_body_zero = body_zero;
    st->nested_gfi_calls.fetch_add(1, std::memory_order_release);
  }
  return st->orig.GetFileInformation(path, buf, info);
}

NTSTATUS DOKAN_CALLBACK AuditFindFiles(LPCWSTR path, PFillFindData fill,
                                       ULONG flags,
                                       const DOKAN_FILE_INFO *info) {
  auto st = AuditFromInfo(info);
  st->CheckCommon("FindFiles", kCbFindFiles, info);
  if (info->DokanContext == 0u || info->FcbId == 0u) {
    st->errors.Add("FindFiles: zero DokanContext or FcbId");
  }
  if (!st->tested_fill_reject.exchange(true, std::memory_order_acq_rel)) {
    DOKAN_FIND_DATA dummy{};
    dummy.StructSize = sizeof(dummy);
    dummy.FileAttributes = FILE_ATTRIBUTE_NORMAL;
    dummy.FileName = L"should_not_appear.txt";
    DOKAN_FILE_INFO zero_ctx = *info;
    zero_ctx.DokanContext = 0u;
    st->fill_null_rc.store(fill(&dummy, nullptr), std::memory_order_release);
    st->fill_zero_ctx_rc.store(fill(&dummy, &zero_ctx),
                               std::memory_order_release);
  }
  return st->orig.FindFiles(path, fill, flags, info);
}

NTSTATUS DOKAN_CALLBACK AuditSetBasicInfo(LPCWSTR path,
                                          const DOKAN_BASIC_INFORMATION *basic,
                                          const DOKAN_FILE_INFO *info) {
  auto st = AuditFromInfo(info);
  st->CheckCommon("SetFileBasicInformation", kCbSetBasicInfo, info);
  if (basic == nullptr) {
    st->errors.Add("SetFileBasicInformation: null DOKAN_BASIC_INFORMATION");
    return STATUS_INVALID_PARAMETER;
  }
  if (basic->StructSize != DOKAN_BASIC_INFORMATION_V3_0_SIZE) {
    st->errors.Add("SetFileBasicInformation: bad DOKAN_BASIC_INFORMATION");
  } else if (info->ProcessId == st->self_pid &&
             ControllableFs::NormalizeKey(path) == L"\\SAME.BIN" &&
             basic->CreationTime.QuadPart != 0) {
    std::lock_guard<std::mutex> lock(st->mu);
    st->same_basic_info = *basic;
    st->saw_same_basic_info = true;
  }
  return st->orig.SetFileBasicInformation(path, basic, info);
}

NTSTATUS DOKAN_CALLBACK AuditSetDisposition(LPCWSTR path, ULONG flags,
                                            const DOKAN_FILE_INFO *info) {
  auto st = AuditFromInfo(info);
  st->CheckCommon("SetFileDisposition", kCbSetDisposition, info);
  if (ControllableFs::NormalizeKey(path) == L"\\MOVED.BIN") {
    std::lock_guard<std::mutex> lock(st->mu);
    st->moved_set_disp_info = *info;
    st->moved_set_disp_calls.fetch_add(1, std::memory_order_release);
  }
  return st->orig.SetFileDisposition(path, flags, info);
}

NTSTATUS DOKAN_CALLBACK AuditMoveFile(LPCWSTR path, LPCWSTR new_path,
                                      ULONG flags,
                                      const DOKAN_FILE_INFO *info) {
  auto st = AuditFromInfo(info);
  st->CheckCommon("MoveFile", kCbMoveFile, info);
  return st->orig.MoveFile(path, new_path, flags, info);
}

NTSTATUS DOKAN_CALLBACK AuditSetEndOfFile(LPCWSTR path, LONGLONG off,
                                          const DOKAN_FILE_INFO *info) {
  auto st = AuditFromInfo(info);
  st->CheckCommon("SetEndOfFile", kCbSetEndOfFile, info);
  return st->orig.SetEndOfFile(path, off, info);
}

NTSTATUS DOKAN_CALLBACK AuditSetAllocationSize(LPCWSTR path, LONGLONG size,
                                               const DOKAN_FILE_INFO *info) {
  auto st = AuditFromInfo(info);
  st->CheckCommon("SetAllocationSize", kCbSetAllocationSize, info);
  return st->orig.SetAllocationSize(path, size, info);
}

NTSTATUS DOKAN_CALLBACK AuditGetDiskFreeSpace(PULONGLONG avail,
                                              PULONGLONG total, PULONGLONG free,
                                              const DOKAN_FILE_INFO *info) {
  auto st = AuditFromInfo(info);
  st->CheckCommon("GetDiskFreeSpace", kCbGetDiskFreeSpace, info);
  if (info->Context == 0u && info->FcbId != 0u) {
    st->errors.Add("GetDiskFreeSpace: Context==0 with non-zero FcbId");
  }
  return st->orig.GetDiskFreeSpace(avail, total, free, info);
}

NTSTATUS DOKAN_CALLBACK AuditGetVolumeInfo(LPWSTR vol_name, DWORD vol_size,
                                           LPDWORD serial, LPDWORD max_comp,
                                           LPDWORD fs_flags, LPWSTR fs_name,
                                           DWORD fs_size,
                                           const DOKAN_FILE_INFO *info) {
  auto st = AuditFromInfo(info);
  st->CheckCommon("GetVolumeInformation", kCbGetVolumeInfo, info);
  if ((info->Flags & DOKAN_FILE_INFO_FLAG_NESTED) != 0u) {
    std::lock_guard<std::mutex> lock(st->mu);
    st->nested_vol_info = *info;
    st->nested_vol_calls.fetch_add(1, std::memory_order_release);
  } else if (st->block_non_nested_vol_info.load(std::memory_order_acquire)) {
    return STATUS_UNSUCCESSFUL;
  } else if (info->Context == 0u) {
    if (info->FcbId != 0u) {
      st->errors.Add("GetVolumeInformation: Context==0 with non-zero FcbId");
    }
    st->saw_handleless_vol_info.store(true, std::memory_order_release);
  }
  return st->orig.GetVolumeInformation(vol_name, vol_size, serial, max_comp,
                                       fs_flags, fs_name, fs_size, info);
}

void InstallAuditOps(const std::shared_ptr<FileInfoAuditState> &st,
                     DOKAN_OPERATIONS *ops) {
  st->orig = *ops;
  ops->Mounted = AuditMounted;
  ops->Unmounted = AuditUnmounted;
  ops->ZwCreateFile = AuditCreate;
  ops->Cleanup = AuditCleanup;
  ops->CloseFile = AuditClose;
  ops->ReadFile = AuditRead;
  ops->WriteFile = AuditWrite;
  ops->FlushFileBuffers = AuditFlush;
  ops->GetFileInformation = AuditGetFileInfo;
  ops->FindFiles = AuditFindFiles;
  ops->SetFileBasicInformation = AuditSetBasicInfo;
  ops->SetFileDisposition = AuditSetDisposition;
  ops->MoveFile = AuditMoveFile;
  ops->SetEndOfFile = AuditSetEndOfFile;
  ops->SetAllocationSize = AuditSetAllocationSize;
  ops->GetDiskFreeSpace = AuditGetDiskFreeSpace;
  ops->GetVolumeInformation = AuditGetVolumeInfo;
}

void ExpectZeroLifecycleFileInfo(const DOKAN_FILE_INFO &info) {
  EXPECT_EQ(info.StructSize, sizeof(DOKAN_FILE_INFO));
  EXPECT_EQ(info.Flags, 0u);
  EXPECT_EQ(info.Context, 0u);
  EXPECT_EQ(info.DokanContext, 0u);
  EXPECT_EQ(info.FcbId, 0u);
  EXPECT_EQ(info.LockKey, 0u);
  EXPECT_EQ(info.CaseSensitive, 0u);
  EXPECT_EQ(info.Reserved0, 0u);
  EXPECT_EQ(info.ReservedPtr, nullptr);
  EXPECT_NE(info.DokanOptions, nullptr);
}

void ExerciseAuditFileAndVolumeOps(const ScopedMount &mount,
                                   FileInfoAuditState *st) {
  st->record_same_creates.store(true, std::memory_order_release);
  UniqueHandle h1(::CreateFileW(
      mount.Path(L"same.bin").c_str(),
      FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES |
          FILE_WRITE_ATTRIBUTES | SYNCHRONIZE,
      kShareAll, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h1.valid()) << FormatWin32Error(::GetLastError());
  UniqueHandle h2(::CreateFileW(
      mount.Path(L"same.bin").c_str(),
      FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  st->record_same_creates.store(false, std::memory_order_release);
  ASSERT_TRUE(h2.valid()) << FormatWin32Error(::GetLastError());

  // Read before writing so the read misses the cache manager and hits ReadFile.
  char read_buf[4]{};
  DWORD read_len = 0;
  ASSERT_NE(::ReadFile(h2.get(), read_buf, 4u, &read_len, nullptr), FALSE)
      << FormatWin32Error(::GetLastError());
  const char kPayload[] = "fidata";
  DWORD written = 0;
  ASSERT_NE(::WriteFile(h1.get(), kPayload, 6u, &written, nullptr), FALSE)
      << FormatWin32Error(::GetLastError());
  EXPECT_NE(::FlushFileBuffers(h1.get()), FALSE)
      << FormatWin32Error(::GetLastError());
  BY_HANDLE_FILE_INFORMATION bhfi{};
  EXPECT_NE(::GetFileInformationByHandle(h1.get(), &bhfi), FALSE)
      << FormatWin32Error(::GetLastError());
  FILE_BASIC_INFO basic{};
  basic.CreationTime.QuadPart = 0x01D9010102020303LL;
  basic.LastAccessTime.QuadPart = 0x01D9040405050606LL;
  basic.LastWriteTime.QuadPart = 0x01D9070708080909LL;
  basic.ChangeTime.QuadPart = 0x01D90A0A0B0B0C0CLL;
  basic.FileAttributes = FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_HIDDEN;
  EXPECT_NE(::SetFileInformationByHandle(h1.get(), FileBasicInfo, &basic,
                                         sizeof(basic)),
            FALSE)
      << FormatWin32Error(::GetLastError());
  FILE_ALLOCATION_INFO alloc{};
  alloc.AllocationSize.QuadPart = 4096;
  EXPECT_NE(::SetFileInformationByHandle(h1.get(), FileAllocationInfo, &alloc,
                                         sizeof(alloc)),
            FALSE)
      << FormatWin32Error(::GetLastError());
  FILE_END_OF_FILE_INFO eof{};
  eof.EndOfFile.QuadPart = 12;
  EXPECT_NE(::SetFileInformationByHandle(h1.get(), FileEndOfFileInfo, &eof,
                                         sizeof(eof)),
            FALSE)
      << FormatWin32Error(::GetLastError());

  UniqueHandle h_other(::CreateFileW(
      mount.Path(L"other.bin").c_str(),
      FILE_READ_DATA | DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h_other.valid()) << FormatWin32Error(::GetLastError());
  h_other.reset();

  WIN32_FIND_DATAW fd{};
  HANDLE find = ::FindFirstFileW(mount.Path(L"*").c_str(), &fd);
  ASSERT_NE(find, INVALID_HANDLE_VALUE) << FormatWin32Error(::GetLastError());
  bool saw_same = false;
  bool saw_dummy = false;
  do {
    if (_wcsicmp(fd.cFileName, L"same.bin") == 0) {
      saw_same = true;
    } else if (_wcsicmp(fd.cFileName, L"should_not_appear.txt") == 0) {
      saw_dummy = true;
    }
  } while (::FindNextFileW(find, &fd) != FALSE);
  ::FindClose(find);
  EXPECT_TRUE(saw_same);
  EXPECT_FALSE(saw_dummy);

  ASSERT_NE(::MoveFileExW(mount.Path(L"other.bin").c_str(),
                          mount.Path(L"moved.bin").c_str(),
                          MOVEFILE_REPLACE_EXISTING),
            FALSE)
      << FormatWin32Error(::GetLastError());
  UniqueHandle h_moved(
      ::CreateFileW(mount.Path(L"moved.bin").c_str(),
                    DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h_moved.valid()) << FormatWin32Error(::GetLastError());
  FILE_DISPOSITION_INFO disp{};
  disp.DeleteFile = TRUE;
  EXPECT_NE(::SetFileInformationByHandle(h_moved.get(), FileDispositionInfo,
                                         &disp, sizeof(disp)),
            FALSE)
      << FormatWin32Error(::GetLastError());
  h_moved.reset();

  ULARGE_INTEGER avail{};
  ULARGE_INTEGER total{};
  ULARGE_INTEGER free_bytes{};
  EXPECT_NE(::GetDiskFreeSpaceExW(mount.mount_point().c_str(), &avail, &total,
                                  &free_bytes),
            FALSE)
      << FormatWin32Error(::GetLastError());
  // Include FILE_READ_DATA so the I/O Manager traverses the VPB to
  // Vcb->DeviceObject (leaving FsContext2 == NULL) instead of opening
  // Dcb->DeviceObject directly via FO_DIRECT_DEVICE_OPEN.
  UniqueHandle vol(::CreateFileW(
      mount.VolumeDevicePath().c_str(),
      FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  ASSERT_TRUE(vol.valid()) << FormatWin32Error(::GetLastError());
  WCHAR vol_name[MAX_PATH]{};
  DWORD serial = 0;
  EXPECT_NE(
      ::GetVolumeInformationByHandleW(vol.get(), vol_name, MAX_PATH, &serial,
                                      nullptr, nullptr, nullptr, 0),
      FALSE)
      << FormatWin32Error(::GetLastError());
}

TEST(ControllableFsSuite, FileInfoStructSizeAndFcbIdAcrossCallbacks) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"FileInfoAuditVol");
  fs->SeedFile(L"\\same.bin", std::vector<uint8_t>{'a', 'b', 'c', 'd'});
  fs->SeedFile(L"\\other.bin", std::vector<uint8_t>{'o'});
  fs->SeedFile(L"\\doc.bin", std::vector<uint8_t>{'d'});
  fs->SeedFile(L"\\close_check.bin", std::vector<uint8_t>{'c'});
  fs->SeedDirectory(L"\\subdir");

  auto st = std::make_shared<FileInfoAuditState>();
  st->close_check_ev.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  st->subdir_close_ev.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(st->close_check_ev.valid() && st->subdir_close_ev.valid());
  fs->SetUserData(st);

  MountConfig cfg;
  cfg.customize_ops = [st](DOKAN_OPERATIONS *ops) { InstallAuditOps(st, ops); };
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  ASSERT_NO_FATAL_FAILURE(ExerciseAuditFileAndVolumeOps(mount, st.get()));

  // Verify non-final FILE_DELETE_ON_CLOSE cleanup carries
  // HANDLE_DELETE_ON_CLOSE with DeletePending == FALSE, and the final sibling
  // cleanup carries DeletePending == TRUE with Flags == 0.
  {
    UniqueHandle doc1(::CreateFileW(mount.Path(L"doc.bin").c_str(),
                                    DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                    kShareAll, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_DELETE_ON_CLOSE, nullptr));
    ASSERT_TRUE(doc1.valid()) << FormatWin32Error(::GetLastError());
    UniqueHandle doc2(::CreateFileW(
        mount.Path(L"doc.bin").c_str(), FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        kShareAll, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(doc2.valid()) << FormatWin32Error(::GetLastError());
    st->record_doc_cleanups.store(true, std::memory_order_release);
    doc1.reset();
    doc2.reset();
    st->record_doc_cleanups.store(false, std::memory_order_release);
  }

  // Verify CloseFile preserves FcbId and IsDirectory with DokanContext == 0,
  // Flags == 0, and CaseSensitive == FALSE (even when opened without
  // OBJ_CASE_INSENSITIVE; note default Windows obcaseinsensitive=1 may fold it
  // before IRP_MJ_CREATE, so CaseSensitive clearing is also unit-tested in
  // DokanEventResultSuite and OpenTargetDirectoryChildProbeIsIsolated).
  {
    st->record_close_checks.store(true, std::memory_order_release);
    const std::wstring nt_cc = L"\\??\\" +
                               std::wstring(1, mount.mount_point()[0]) +
                               L":\\close_check.bin";
    auto cc = fstest::core::NtCreateFilePath(
        nt_cc, FILE_READ_ATTRIBUTES | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
        kShareAll, fstest::nt::kFileOpen,
        fstest::nt::kFileNonDirectoryFile |
            fstest::nt::kFileSynchronousIoNonalert,
        /*root_directory=*/nullptr, /*ea_buffer=*/nullptr, /*ea_length=*/0u,
        /*allocation_size=*/nullptr, /*object_attributes=*/0u, nullptr);
    ASSERT_TRUE(cc.ok()) << fstest::core::FormatNtStatus(cc.status);

    UniqueHandle dir(::CreateFileW(
        mount.Path(L"subdir").c_str(),
        FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    ASSERT_TRUE(dir.valid()) << FormatWin32Error(::GetLastError());
    st->record_close_checks.store(false, std::memory_order_release);
    st->record_close_events.store(true, std::memory_order_release);
    cc.value.reset();
    dir.reset();

    const HANDLE close_evs[2] = {st->close_check_ev.get(),
                                 st->subdir_close_ev.get()};
    EXPECT_EQ(::WaitForMultipleObjects(2, close_evs, TRUE, timeout_ms),
              WAIT_OBJECT_0);
    st->record_close_events.store(false, std::memory_order_release);
  }

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;

  for (const std::string &msg : st->errors.Snapshot()) {
    ADD_FAILURE() << msg;
  }
  EXPECT_EQ(st->seen_mask.load(std::memory_order_acquire), kCbAll)
      << "missing_mask=0x" << std::hex
      << (kCbAll & ~st->seen_mask.load(std::memory_order_acquire));
  EXPECT_EQ(st->mounted_calls.load(std::memory_order_acquire), 1);
  EXPECT_EQ(st->unmounted_calls.load(std::memory_order_acquire), 1);
  EXPECT_EQ(st->fill_null_rc.load(std::memory_order_acquire),
            STATUS_INVALID_PARAMETER);
  EXPECT_EQ(st->fill_zero_ctx_rc.load(std::memory_order_acquire),
            STATUS_INVALID_PARAMETER);
  EXPECT_TRUE(st->saw_handleless_vol_info.load(std::memory_order_acquire));

  const ULONG64 other_fcb = st->other_fcb_id.load(std::memory_order_acquire);
  const ULONG64 cc_fcb = st->close_check_fcb_id.load(std::memory_order_acquire);
  const ULONG64 dir_fcb = st->subdir_fcb_id.load(std::memory_order_acquire);
  EXPECT_NE(other_fcb, 0u);
  EXPECT_NE(cc_fcb, 0u);
  EXPECT_NE(dir_fcb, 0u);

  std::lock_guard<std::mutex> lock(st->mu);
  ExpectZeroLifecycleFileInfo(st->mounted_info);
  ExpectZeroLifecycleFileInfo(st->unmounted_info);

  ASSERT_GE(st->same_create_fcb_ids.size(), 2u);
  const ULONG64 same_fcb = st->same_create_fcb_ids[0];
  EXPECT_NE(same_fcb, 0u);
  for (ULONG64 id : st->same_create_fcb_ids) {
    EXPECT_EQ(id, same_fcb);
  }
  EXPECT_NE(same_fcb, other_fcb);
  EXPECT_NE(same_fcb, dir_fcb);

  EXPECT_EQ(st->close_check_close_info.StructSize, sizeof(DOKAN_FILE_INFO));
  EXPECT_EQ(st->close_check_close_info.FcbId, cc_fcb);
  EXPECT_EQ(st->close_check_close_info.IsDirectory, 0u);
  EXPECT_EQ(st->close_check_close_info.Flags, 0u);
  EXPECT_EQ(st->close_check_close_info.DokanContext, 0u);
  EXPECT_EQ(st->close_check_close_info.CaseSensitive, 0u);

  EXPECT_EQ(st->subdir_close_info.StructSize, sizeof(DOKAN_FILE_INFO));
  EXPECT_EQ(st->subdir_close_info.FcbId, dir_fcb);
  EXPECT_EQ(st->subdir_close_info.IsDirectory, 1u);
  EXPECT_EQ(st->subdir_close_info.Flags, 0u);
  EXPECT_EQ(st->subdir_close_info.DokanContext, 0u);
  EXPECT_EQ(st->subdir_close_info.CaseSensitive, 0u);

  EXPECT_GE(st->nested_gfi_calls.load(std::memory_order_acquire), 1);
  EXPECT_EQ(st->nested_gfi_buf_struct_size, 80u);
  EXPECT_TRUE(st->nested_gfi_buf_body_zero);
  EXPECT_TRUE(st->saw_same_basic_info);
  EXPECT_EQ(st->same_basic_info.StructSize, 40u);
  EXPECT_EQ(st->same_basic_info.FileAttributes,
            static_cast<ULONG>(FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_HIDDEN));
  EXPECT_EQ(st->same_basic_info.CreationTime.QuadPart, 0x01D9010102020303LL);
  EXPECT_EQ(st->same_basic_info.LastAccessTime.QuadPart, 0x01D9040405050606LL);
  EXPECT_EQ(st->same_basic_info.LastWriteTime.QuadPart, 0x01D9070708080909LL);
  EXPECT_EQ(st->same_basic_info.ChangeTime.QuadPart, 0x01D90A0A0B0B0C0CLL);
  EXPECT_EQ(st->nested_gfi_info.Flags, DOKAN_FILE_INFO_FLAG_NESTED);
  EXPECT_NE(st->nested_gfi_info.Context, 0u);
  EXPECT_NE(st->nested_gfi_info.FcbId, 0u);
  EXPECT_GE(st->moved_set_disp_calls.load(std::memory_order_acquire), 1);
  EXPECT_EQ(st->moved_set_disp_info.Flags, 0u);
  EXPECT_EQ(st->moved_set_disp_info.Context, st->nested_gfi_info.Context);
  EXPECT_EQ(st->moved_set_disp_info.FcbId, st->nested_gfi_info.FcbId);

  ASSERT_EQ(st->doc_cleanups.size(), 2u);
  EXPECT_EQ(st->doc_cleanups[0].Flags,
            DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE);
  EXPECT_EQ(st->doc_cleanups[0].DeletePending, FALSE);
  EXPECT_EQ(st->doc_cleanups[1].Flags, 0u);
  EXPECT_EQ(st->doc_cleanups[1].DeletePending, TRUE);
}

TEST(ControllableFsSuite, LazyVolumeSerialQueryUsesNestedFileInfo) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"LazyVolSerial");
  fs->SeedFile(L"\\id.bin", std::vector<uint8_t>{'i'});

  auto st = std::make_shared<FileInfoAuditState>();
  // Keep VolumeSerialCached cold against background mount-time volume queries
  // until FileIdInformation triggers the lazy nested GetVolumeInformation call.
  st->block_non_nested_vol_info.store(true, std::memory_order_release);
  fs->SetUserData(st);

  MountConfig cfg;
  cfg.customize_ops = [st](DOKAN_OPERATIONS *ops) {
    st->orig = *ops;
    ops->GetVolumeInformation = AuditGetVolumeInfo;
  };
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  UniqueHandle h(::CreateFileW(
      mount.Path(L"id.bin").c_str(), FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      kShareAll, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h.valid()) << FormatWin32Error(::GetLastError());
  FILE_ID_INFO id_info{};
  ASSERT_NE(::GetFileInformationByHandleEx(h.get(), FileIdInfo, &id_info,
                                           sizeof(id_info)),
            FALSE)
      << FormatWin32Error(::GetLastError());
  EXPECT_NE(id_info.VolumeSerialNumber, 0u);
  h.reset();

  st->block_non_nested_vol_info.store(false, std::memory_order_release);
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;

  for (const std::string &msg : st->errors.Snapshot()) {
    ADD_FAILURE() << msg;
  }
  ASSERT_GE(st->nested_vol_calls.load(std::memory_order_acquire), 1);
  std::lock_guard<std::mutex> lock(st->mu);
  EXPECT_EQ(st->nested_vol_info.StructSize, sizeof(DOKAN_FILE_INFO));
  EXPECT_EQ(st->nested_vol_info.Flags, DOKAN_FILE_INFO_FLAG_NESTED);
  EXPECT_EQ(st->nested_vol_info.Context, 0u);
  EXPECT_EQ(st->nested_vol_info.FcbId, 0u);
  EXPECT_EQ(st->nested_vol_info.IsDirectory, 0u);
  EXPECT_EQ(st->nested_vol_info.LockKey, 0u);
  EXPECT_EQ(st->nested_vol_info.Reserved0, 0u);
  EXPECT_EQ(st->nested_vol_info.ReservedPtr, nullptr);
  EXPECT_NE(st->nested_vol_info.DokanContext, 0u);
  EXPECT_NE(st->nested_vol_info.DokanOptions, nullptr);
}

struct ChildProbeRecord {
  std::wstring key;
  NTSTATUS create_status = STATUS_UNSUCCESSFUL;
  ULONG64 sentinel_ctx = 0u;
  ULONG64 real_ctx = 0u;
  bool token_ok = false;
  DWORD token_err = ERROR_SUCCESS;
  DOKAN_FILE_INFO create_info{};
  int cleanup_count = 0;
  bool cleanup_token_rejected = false;
  bool cleanup_reset_rejected = false;
  DOKAN_FILE_INFO cleanup_info{};
  int close_count = 0;
  bool close_token_rejected = false;
  bool close_reset_rejected = false;
  DOKAN_FILE_INFO close_info{};
  bool parent_seen = false;
  DOKAN_FILE_INFO parent_info{};
};

struct ChildProbeAuditState {
  DOKAN_OPERATIONS orig{};
  DWORD self_pid = ::GetCurrentProcessId();
  std::atomic<ULONG64> parent_fcb_id{0};
  std::atomic<ULONG64> next_sentinel{0xD0CA5E0000000001ULL};
  std::mutex mu;
  std::vector<ChildProbeRecord> records;
  std::unordered_map<ULONG64, size_t> by_sentinel;
  std::unordered_map<ULONG64, size_t> pending_parent_by_dokan_ctx;
};

std::shared_ptr<ChildProbeAuditState> ProbeAuditFromInfo(
    const DOKAN_FILE_INFO *info) {
  return std::static_pointer_cast<ChildProbeAuditState>(
      ControllableFs::UserDataFromInfo(info));
}

void CheckRejectedRequestHelpers(const DOKAN_FILE_INFO *info,
                                 bool *token_rejected, bool *reset_rejected) {
  ::SetLastError(ERROR_SUCCESS);
  HANDLE tok = GetDokanApi().OpenRequestorToken(info);
  const DWORD tok_err = ::GetLastError();
  *token_rejected =
      (tok == INVALID_HANDLE_VALUE && tok_err == ERROR_INVALID_PARAMETER);
  if (tok != INVALID_HANDLE_VALUE && tok != nullptr) {
    ::CloseHandle(tok);
  }
  ::SetLastError(ERROR_SUCCESS);
  const BOOL reset_ok = GetDokanApi().ResetTimeout(1000u, info);
  const DWORD reset_err = ::GetLastError();
  *reset_rejected = (reset_ok == FALSE && reset_err == ERROR_INVALID_PARAMETER);
}

void PoisonScratchProbeInfo(PDOKAN_FILE_INFO info) {
  // Mutate library-owned scratch fields to prove neither probe teardown nor the
  // subsequent parent-directory ZwCreateFile inherits them.
  info->DeletePending = TRUE;
  info->CaseSensitive = TRUE;
  info->FcbId = 0xBADF00DULL;
  info->Flags |= DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED;
  info->LockKey = 42u;
  info->ProcessId = 0xEEEEu;
  info->Reserved0 = 0x77u;
  info->ReservedPtr = reinterpret_cast<PVOID>(static_cast<uintptr_t>(0x1234u));
}

NTSTATUS DOKAN_CALLBACK ProbeAuditCreate(LPCWSTR path,
                                         PDOKAN_IO_SECURITY_CONTEXT sec,
                                         ACCESS_MASK access, ULONG attrs,
                                         ULONG share, ULONG disp, ULONG opts,
                                         PDOKAN_FILE_INFO info) {
  auto st = ProbeAuditFromInfo(info);
  const std::wstring key = ControllableFs::NormalizeKey(path);
  if ((info->Flags & DOKAN_FILE_INFO_FLAG_CHILD_PROBE) != 0u &&
      info->ProcessId == st->self_pid) {
    ChildProbeRecord rec;
    rec.key = key;
    rec.create_info = *info;
    ::SetLastError(ERROR_SUCCESS);
    HANDLE tok = GetDokanApi().OpenRequestorToken(info);
    rec.token_err = ::GetLastError();
    rec.token_ok = (tok != INVALID_HANDLE_VALUE && tok != nullptr);
    if (rec.token_ok) {
      ::CloseHandle(tok);
    }
    const NTSTATUS rc = st->orig.ZwCreateFile(path, sec, access, attrs, share,
                                              disp, opts, info);
    rec.create_status = rc;
    rec.sentinel_ctx =
        st->next_sentinel.fetch_add(1u, std::memory_order_relaxed);
    if (rc == STATUS_SUCCESS) {
      rec.real_ctx = info->Context;
    } else {
      info->IsDirectory = FALSE;
    }
    info->Context = rec.sentinel_ctx;
    const ULONG64 dokan_ctx = rec.create_info.DokanContext;
    PoisonScratchProbeInfo(info);
    std::lock_guard<std::mutex> lock(st->mu);
    const size_t idx = st->records.size();
    st->records.push_back(std::move(rec));
    if (st->records[idx].sentinel_ctx != 0u) {
      st->by_sentinel[st->records[idx].sentinel_ctx] = idx;
    }
    st->pending_parent_by_dokan_ctx[dokan_ctx] = idx;
    return rc;
  }

  if (key == L"\\PARENT" && info->ProcessId == st->self_pid) {
    std::lock_guard<std::mutex> lock(st->mu);
    auto it = st->pending_parent_by_dokan_ctx.find(info->DokanContext);
    if (it != st->pending_parent_by_dokan_ctx.end()) {
      ChildProbeRecord &rec = st->records[it->second];
      rec.parent_seen = true;
      rec.parent_info = *info;
      st->pending_parent_by_dokan_ctx.erase(it);
    }
  }
  const NTSTATUS rc =
      st->orig.ZwCreateFile(path, sec, access, attrs, share, disp, opts, info);
  if (rc == STATUS_SUCCESS && key == L"\\PARENT" &&
      info->ProcessId == st->self_pid && (access & FILE_LIST_DIRECTORY) != 0u) {
    st->parent_fcb_id.store(info->FcbId, std::memory_order_release);
  }
  return rc;
}

void HandleProbeTeardown(LPCWSTR path, const DOKAN_FILE_INFO *info,
                         bool is_cleanup) {
  auto st = ProbeAuditFromInfo(info);
  ULONG64 real_ctx = 0u;
  bool matched = false;
  {
    std::lock_guard<std::mutex> lock(st->mu);
    auto it = st->by_sentinel.find(info->Context);
    if (it != st->by_sentinel.end()) {
      matched = true;
      ChildProbeRecord &rec = st->records[it->second];
      real_ctx = rec.real_ctx;
      if (is_cleanup) {
        ++rec.cleanup_count;
        rec.cleanup_info = *info;
      } else {
        ++rec.close_count;
        rec.close_info = *info;
      }
    }
  }
  if (!matched) {
    if (is_cleanup) {
      st->orig.Cleanup(path, info);
    } else {
      st->orig.CloseFile(path, info);
    }
    return;
  }
  bool tok_rej = false;
  bool reset_rej = false;
  CheckRejectedRequestHelpers(info, &tok_rej, &reset_rej);
  {
    std::lock_guard<std::mutex> lock(st->mu);
    ChildProbeRecord &rec = st->records[st->by_sentinel.at(info->Context)];
    if (is_cleanup) {
      rec.cleanup_token_rejected = tok_rej;
      rec.cleanup_reset_rejected = reset_rej;
    } else {
      rec.close_token_rejected = tok_rej;
      rec.close_reset_rejected = reset_rej;
    }
  }
  if (real_ctx == 0u) {
    return;
  }
  DOKAN_FILE_INFO fwd = *info;
  fwd.Context = real_ctx;
  if (is_cleanup) {
    st->orig.Cleanup(path, &fwd);
  } else {
    st->orig.CloseFile(path, &fwd);
  }
}

void DOKAN_CALLBACK ProbeAuditCleanup(LPCWSTR path,
                                      const DOKAN_FILE_INFO *info) {
  HandleProbeTeardown(path, info, /*is_cleanup=*/true);
}

void DOKAN_CALLBACK ProbeAuditClose(LPCWSTR path, const DOKAN_FILE_INFO *info) {
  HandleProbeTeardown(path, info, /*is_cleanup=*/false);
}

void ExpectIsolatedProbeTeardown(const DOKAN_FILE_INFO &info,
                                 ULONG64 expected_ctx, UCHAR expected_is_dir,
                                 DWORD self_pid,
                                 const DOKAN_OPTIONS *expected_opts) {
  EXPECT_EQ(info.StructSize, sizeof(DOKAN_FILE_INFO));
  EXPECT_EQ(info.Flags, DOKAN_FILE_INFO_FLAG_CHILD_PROBE);
  EXPECT_EQ(info.Context, expected_ctx);
  EXPECT_EQ(info.DokanContext, 0u);
  EXPECT_EQ(info.FcbId, 0u);
  EXPECT_EQ(info.ProcessId, self_pid);
  EXPECT_EQ(info.LockKey, 0u);
  EXPECT_EQ(info.IsDirectory, expected_is_dir);
  EXPECT_EQ(info.DeletePending, FALSE);
  EXPECT_EQ(info.CaseSensitive, FALSE);
  EXPECT_EQ(info.Reserved0, 0u);
  EXPECT_EQ(info.ReservedPtr, nullptr);
  EXPECT_EQ(info.DokanOptions, expected_opts);
}

void ExpectChildProbeRecord(const std::vector<ChildProbeRecord> &records,
                            std::wstring_view key, bool expect_exists,
                            UCHAR expected_is_dir, ULONG64 parent_fcb_id,
                            DWORD self_pid) {
  const ChildProbeRecord *found = nullptr;
  for (const auto &rec : records) {
    if (rec.key == key) {
      found = &rec;
      break;
    }
  }
  ASSERT_NE(found, nullptr) << "Missing CHILD_PROBE for target";
  EXPECT_EQ(found->create_info.StructSize, sizeof(DOKAN_FILE_INFO));
  EXPECT_EQ(found->create_info.Flags, DOKAN_FILE_INFO_FLAG_CHILD_PROBE);
  EXPECT_EQ(found->create_info.Context, 0u);
  EXPECT_NE(found->create_info.DokanContext, 0u);
  EXPECT_EQ(found->create_info.FcbId, 0u);
  EXPECT_EQ(found->create_info.IsDirectory, FALSE);
  EXPECT_EQ(found->create_info.LockKey, 0u);
  EXPECT_EQ(found->create_info.Reserved0, 0u);
  EXPECT_EQ(found->create_info.ReservedPtr, nullptr);
  EXPECT_NE(found->create_info.DokanOptions, nullptr);
  EXPECT_TRUE(found->token_ok) << FormatWin32Error(found->token_err);

  if (expect_exists) {
    EXPECT_EQ(found->create_status, STATUS_SUCCESS);
    EXPECT_EQ(found->cleanup_count, 1);
    EXPECT_EQ(found->close_count, 1);
    EXPECT_TRUE(found->cleanup_token_rejected);
    EXPECT_TRUE(found->cleanup_reset_rejected);
    EXPECT_TRUE(found->close_token_rejected);
    EXPECT_TRUE(found->close_reset_rejected);
    ExpectIsolatedProbeTeardown(found->cleanup_info, found->sentinel_ctx,
                                expected_is_dir, self_pid,
                                found->create_info.DokanOptions);
    ExpectIsolatedProbeTeardown(found->close_info, found->sentinel_ctx,
                                expected_is_dir, self_pid,
                                found->create_info.DokanOptions);
  } else {
    EXPECT_EQ(found->create_status, STATUS_OBJECT_NAME_NOT_FOUND);
    EXPECT_EQ(found->cleanup_count, 0);
    EXPECT_EQ(found->close_count, 0);
  }

  ASSERT_TRUE(found->parent_seen);
  EXPECT_EQ(found->parent_info.StructSize, sizeof(DOKAN_FILE_INFO));
  EXPECT_EQ(found->parent_info.Flags, 0u);
  EXPECT_EQ(found->parent_info.Context, 0u);
  EXPECT_EQ(found->parent_info.FcbId, parent_fcb_id);
  EXPECT_EQ(found->parent_info.ProcessId, self_pid);
  EXPECT_EQ(found->parent_info.LockKey, 0u);
  EXPECT_EQ(found->parent_info.IsDirectory, TRUE);
  EXPECT_EQ(found->parent_info.DeletePending, FALSE);
  EXPECT_EQ(found->parent_info.CaseSensitive, FALSE);
  EXPECT_EQ(found->parent_info.Reserved0, 0u);
  EXPECT_EQ(found->parent_info.ReservedPtr, nullptr);
  EXPECT_EQ(found->parent_info.DokanOptions, found->create_info.DokanOptions);
}

TEST(ControllableFsSuite, OpenTargetDirectoryChildProbeIsIsolated) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"ChildProbeVol");
  fs->SeedDirectory(L"\\src_dir");
  fs->SeedDirectory(L"\\parent");
  fs->SeedFile(L"\\src_dir\\s1.bin", std::vector<uint8_t>{'1'});
  fs->SeedFile(L"\\src_dir\\s2.bin", std::vector<uint8_t>{'2'});
  fs->SeedFile(L"\\src_dir\\s3.bin", std::vector<uint8_t>{'3'});
  fs->SeedFile(L"\\parent\\existing_file.bin", std::vector<uint8_t>{'e'});
  fs->SeedDirectory(L"\\parent\\existing_dir");

  auto st = std::make_shared<ChildProbeAuditState>();
  fs->SetUserData(st);
  MountConfig cfg;
  cfg.customize_ops = [st](DOKAN_OPERATIONS *ops) {
    st->orig = *ops;
    ops->ZwCreateFile = ProbeAuditCreate;
    ops->Cleanup = ProbeAuditCleanup;
    ops->CloseFile = ProbeAuditClose;
  };
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  UniqueHandle pin_parent(::CreateFileW(
      mount.Path(L"parent").c_str(),
      FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
      nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  ASSERT_TRUE(pin_parent.valid()) << FormatWin32Error(::GetLastError());
  const ULONG64 parent_fcb_id =
      st->parent_fcb_id.load(std::memory_order_acquire);
  ASSERT_NE(parent_fcb_id, 0u);

  EXPECT_NE(::MoveFileExW(mount.Path(L"src_dir\\s1.bin").c_str(),
                          mount.Path(L"parent\\existing_file.bin").c_str(),
                          MOVEFILE_REPLACE_EXISTING),
            FALSE)
      << FormatWin32Error(::GetLastError());
  // Cross-directory rename of a file onto an existing directory fails after the
  // I/O manager completes the SL_OPEN_TARGET_DIRECTORY probe and parent open.
  static_cast<void>(::MoveFileExW(mount.Path(L"src_dir\\s2.bin").c_str(),
                                  mount.Path(L"parent\\existing_dir").c_str(),
                                  MOVEFILE_REPLACE_EXISTING));
  EXPECT_NE(::MoveFileExW(mount.Path(L"src_dir\\s3.bin").c_str(),
                          mount.Path(L"parent\\missing.bin").c_str(), 0u),
            FALSE)
      << FormatWin32Error(::GetLastError());

  pin_parent.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;

  std::lock_guard<std::mutex> lock(st->mu);
  {
    SCOPED_TRACE("existing_file");
    ExpectChildProbeRecord(st->records, L"\\PARENT\\EXISTING_FILE.BIN",
                           /*expect_exists=*/true, /*expected_is_dir=*/0u,
                           parent_fcb_id, st->self_pid);
  }
  {
    SCOPED_TRACE("existing_dir");
    ExpectChildProbeRecord(st->records, L"\\PARENT\\EXISTING_DIR",
                           /*expect_exists=*/true, /*expected_is_dir=*/1u,
                           parent_fcb_id, st->self_pid);
  }
  {
    SCOPED_TRACE("missing_file");
    ExpectChildProbeRecord(st->records, L"\\PARENT\\MISSING.BIN",
                           /*expect_exists=*/false, /*expected_is_dir=*/0u,
                           parent_fcb_id, st->self_pid);
  }
}

}  // namespace
}  // namespace dokan_driver_test
