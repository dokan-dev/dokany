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
    ULONG expected_info;
    bool expect_post_create;
  };
  const CreateCase cases[] = {
      {"open_if_existing", L"\\existing.txt", L"\\EXISTING.TXT", FILE_OPEN_IF,
       0u, STATUS_SUCCESS, FILE_OPENED, true},
      {"overwrite_existing", L"\\existing.txt", L"\\EXISTING.TXT",
       FILE_OVERWRITE, 0u, STATUS_SUCCESS, FILE_OVERWRITTEN, true},
      {"overwrite_if_existing", L"\\existing.txt", L"\\EXISTING.TXT",
       FILE_OVERWRITE_IF, 0u, STATUS_SUCCESS, FILE_OVERWRITTEN, true},
      {"supersede_existing", L"\\existing.txt", L"\\EXISTING.TXT",
       FILE_SUPERSEDE, 0u, STATUS_SUCCESS, FILE_SUPERSEDED, true},
      {"open_existing", L"\\existing.txt", L"\\EXISTING.TXT", FILE_OPEN, 0u,
       STATUS_SUCCESS, FILE_OPENED, true},
      {"create_new", L"\\created.txt", L"\\CREATED.TXT", FILE_CREATE, 0u,
       STATUS_SUCCESS, FILE_CREATED, true},
      {"open_if_new", L"\\open_if_new.txt", L"\\OPEN_IF_NEW.TXT", FILE_OPEN_IF,
       0u, STATUS_SUCCESS, FILE_CREATED, true},
      {"create_existing_collision", L"\\existing.txt", L"\\EXISTING.TXT",
       FILE_CREATE, 0u, STATUS_OBJECT_NAME_COLLISION, 0u, false},
      {"open_missing", L"\\missing.txt", L"\\MISSING.TXT", FILE_OPEN, 0u,
       STATUS_OBJECT_NAME_NOT_FOUND, 0u, false},
      {"open_if_existing_want_dir", L"\\existing.txt", L"\\EXISTING.TXT",
       FILE_OPEN_IF, FILE_DIRECTORY_FILE, STATUS_NOT_A_DIRECTORY, 0u, false},
      {"open_if_missing_parent", L"\\no_parent\\child.txt",
       L"\\NO_PARENT\\CHILD.TXT", FILE_OPEN_IF, 0u,
       STATUS_OBJECT_PATH_NOT_FOUND, 0u, false},
      {"open_missing_parent", L"\\no_parent\\child.txt",
       L"\\NO_PARENT\\CHILD.TXT", FILE_OPEN, 0u, STATUS_OBJECT_PATH_NOT_FOUND,
       0u, false},
  };

  for (const CreateCase &tc : cases) {
    SCOPED_TRACE(tc.label);
    post_calls = 0;
    seen_status = STATUS_UNSUCCESSFUL;
    seen_context = 0;
    seen_path.clear();

    DOKAN_CREATE_PARAMS params{};
    params.StructSize = sizeof(params);
    params.DesiredAccess = GENERIC_READ | GENERIC_WRITE;
    params.FileAttributes = FILE_ATTRIBUTE_NORMAL;
    params.ShareAccess = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    params.CreateDisposition = tc.disposition;
    params.CreateOptions = tc.create_options;
    params.SdAssignStatus = STATUS_SUCCESS;
    DOKAN_CREATE_RESULT result{};
    result.StructSize = sizeof(result);
    DOKAN_FILE_INFO info{};
    info.StructSize = sizeof(info);
    info.DokanOptions = &opts;
    const NTSTATUS status = ops.ZwCreateFile(tc.path, &params, &result, &info);
    const uint64_t created_context = info.Context;
    if (created_context != 0) {
      DOKAN_MUTATION_RESULT cleanup_result{};
      cleanup_result.StructSize = sizeof(cleanup_result);
      ops.Cleanup(tc.path, &cleanup_result, &info);
      ops.CloseFile(tc.path, &info);
    }

    EXPECT_EQ(status, tc.expected_status);
    if (tc.expect_post_create) {
      EXPECT_NE(created_context, 0u);
      EXPECT_NE(result.Flags & DOKAN_CREATE_RESULT_HAS_INFORMATION, 0u);
      EXPECT_EQ(result.Information, tc.expected_info);
      EXPECT_EQ(result.Flags & DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS, 0u);
      EXPECT_EQ(result.GrantedAccess, 0u);
      EXPECT_EQ(post_calls, 1);
      EXPECT_EQ(seen_status, tc.expected_status);
      EXPECT_EQ(seen_context, created_context);
      EXPECT_EQ(seen_path, tc.expected_normalized_path);
    } else {
      EXPECT_EQ(created_context, 0u);
      EXPECT_EQ(result.Flags, 0u);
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

bool IsZeroCreateResultBody(const DOKAN_CREATE_RESULT *result) noexcept {
  return result != nullptr &&
         result->StructSize == sizeof(DOKAN_CREATE_RESULT) &&
         result->Flags == 0u && result->Information == 0u &&
         result->GrantedAccess == 0u && result->EndOfFile.QuadPart == 0 &&
         result->AllocationSize.QuadPart == 0;
}

NTSTATUS DOKAN_CALLBACK AuditCreate(LPCWSTR path,
                                    const DOKAN_CREATE_PARAMS *params,
                                    DOKAN_CREATE_RESULT *result,
                                    DOKAN_FILE_INFO *info) {
  auto st = AuditFromInfo(info);
  st->CheckCommon("ZwCreateFile", kCbCreate, info);
  if (params == nullptr || params->StructSize != sizeof(DOKAN_CREATE_PARAMS) ||
      params->ReservedPtr != nullptr || params->SecurityContext == nullptr) {
    st->errors.Add("ZwCreateFile: bad DOKAN_CREATE_PARAMS header/reserved");
  }
  if (!IsZeroCreateResultBody(result)) {
    st->errors.Add("ZwCreateFile: DOKAN_CREATE_RESULT not zero-initialized");
  }
  const std::wstring key = ControllableFs::NormalizeKey(path);
  if (info->ProcessId != st->self_pid &&
      (key == L"\\DOC.BIN" || key == L"\\CLOSE_CHECK.BIN" ||
       key == L"\\SUBDIR")) {
    return STATUS_SHARING_VIOLATION;
  }
  const NTSTATUS rc = st->orig.ZwCreateFile(path, params, result, info);
  if (rc == STATUS_SUCCESS && info->ProcessId == st->self_pid &&
      (info->Flags & DOKAN_FILE_INFO_FLAG_CHILD_PROBE) == 0u) {
    RecordAuditCreate(st.get(), key, params->DesiredAccess, info);
  }
  return rc;
}

bool IsFreshMutationResult(const DOKAN_MUTATION_RESULT *result) noexcept {
  if (result == nullptr || result->StructSize != sizeof(*result)) {
    return false;
  }
  DOKAN_MUTATION_RESULT expected{};
  expected.StructSize = sizeof(expected);
  return std::memcmp(result, &expected, sizeof(expected)) == 0;
}

bool IsFreshWriteResult(const DOKAN_WRITE_RESULT *result) noexcept {
  if (result == nullptr || result->StructSize != sizeof(*result)) {
    return false;
  }
  DOKAN_WRITE_RESULT expected{};
  expected.StructSize = sizeof(expected);
  return std::memcmp(result, &expected, sizeof(expected)) == 0;
}

VOID DOKAN_CALLBACK AuditCleanup(LPCWSTR path, DOKAN_MUTATION_RESULT *result,
                                 const DOKAN_FILE_INFO *info) {
  auto st = AuditFromInfo(info);
  st->CheckCommon("Cleanup", kCbCleanup, info);
  if (!IsFreshMutationResult(result)) {
    st->errors.Add("Cleanup: DOKAN_MUTATION_RESULT not freshly initialized");
  }
  if (st->record_doc_cleanups.load(std::memory_order_acquire) &&
      info->ProcessId == st->self_pid &&
      ControllableFs::NormalizeKey(path) == L"\\DOC.BIN") {
    std::lock_guard<std::mutex> lock(st->mu);
    st->doc_cleanups.push_back(*info);
  }
  st->orig.Cleanup(path, result, info);
}

VOID DOKAN_CALLBACK AuditClose(LPCWSTR path, const DOKAN_FILE_INFO *info) {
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
                                   LONGLONG off, DOKAN_WRITE_RESULT *result,
                                   const DOKAN_FILE_INFO *info) {
  auto st = AuditFromInfo(info);
  st->CheckCommon("WriteFile", kCbWrite, info);
  if (!IsFreshWriteResult(result)) {
    st->errors.Add("WriteFile: DOKAN_WRITE_RESULT not freshly initialized");
  }
  return st->orig.WriteFile(path, buf, len, off, result, info);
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
                                               DOKAN_MUTATION_RESULT *result,
                                               const DOKAN_FILE_INFO *info) {
  auto st = AuditFromInfo(info);
  st->CheckCommon("SetAllocationSize", kCbSetAllocationSize, info);
  if (!IsFreshMutationResult(result)) {
    st->errors.Add(
        "SetAllocationSize: DOKAN_MUTATION_RESULT not freshly initialized");
  }
  return st->orig.SetAllocationSize(path, size, result, info);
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

NTSTATUS DOKAN_CALLBACK AuditGetVolumeInfo(DOKAN_VOLUME_INFORMATION *vol_info,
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
  return st->orig.GetVolumeInformation(vol_info, info);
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
  DOKAN_CREATE_PARAMS probe_params{};
  bool probe_has_sec = false;
  DOKAN_IO_SECURITY_CONTEXT probe_sec{};
  bool probe_result_zero = false;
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
  DOKAN_CREATE_PARAMS parent_params{};
  bool parent_result_zero = false;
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
                                         const DOKAN_CREATE_PARAMS *params,
                                         DOKAN_CREATE_RESULT *result,
                                         DOKAN_FILE_INFO *info) {
  auto st = ProbeAuditFromInfo(info);
  const std::wstring key = ControllableFs::NormalizeKey(path);
  if ((info->Flags & DOKAN_FILE_INFO_FLAG_CHILD_PROBE) != 0u &&
      info->ProcessId == st->self_pid) {
    ChildProbeRecord rec;
    rec.key = key;
    rec.create_info = *info;
    rec.probe_params = *params;
    if (params->SecurityContext != nullptr) {
      rec.probe_has_sec = true;
      rec.probe_sec = *params->SecurityContext;
    }
    rec.probe_result_zero = IsZeroCreateResultBody(result);
    ::SetLastError(ERROR_SUCCESS);
    HANDLE tok = GetDokanApi().OpenRequestorToken(info);
    rec.token_err = ::GetLastError();
    rec.token_ok = (tok != INVALID_HANDLE_VALUE && tok != nullptr);
    if (rec.token_ok) {
      ::CloseHandle(tok);
    }
    const NTSTATUS rc = st->orig.ZwCreateFile(path, params, result, info);
    rec.create_status = rc;
    rec.sentinel_ctx =
        st->next_sentinel.fetch_add(1u, std::memory_order_relaxed);
    if (rc == STATUS_SUCCESS) {
      rec.real_ctx = info->Context;
      // Populate valid scratch sizes to verify they never leak into the parent
      // directory's DOKAN_CREATE_RESULT.
      result->Flags |= DOKAN_CREATE_RESULT_HAS_SIZES;
      result->EndOfFile.QuadPart = 777;
      result->AllocationSize.QuadPart = 4096;
    } else {
      info->IsDirectory = FALSE;
      result->Flags = 0xFFu;
      result->Information = 0x99u;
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
      rec.parent_params = *params;
      rec.parent_result_zero = IsZeroCreateResultBody(result);
      st->pending_parent_by_dokan_ctx.erase(it);
    }
  }
  const NTSTATUS rc = st->orig.ZwCreateFile(path, params, result, info);
  if (rc == STATUS_SUCCESS && key == L"\\PARENT" &&
      info->ProcessId == st->self_pid &&
      (params->DesiredAccess & FILE_LIST_DIRECTORY) != 0u) {
    st->parent_fcb_id.store(info->FcbId, std::memory_order_release);
  }
  return rc;
}

void HandleProbeTeardown(LPCWSTR path, DOKAN_MUTATION_RESULT *result,
                         const DOKAN_FILE_INFO *info, bool is_cleanup) {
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
      st->orig.Cleanup(path, result, info);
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
    st->orig.Cleanup(path, result, &fwd);
  } else {
    st->orig.CloseFile(path, &fwd);
  }
}

VOID DOKAN_CALLBACK ProbeAuditCleanup(LPCWSTR path,
                                      DOKAN_MUTATION_RESULT *result,
                                      const DOKAN_FILE_INFO *info) {
  EXPECT_TRUE(IsFreshMutationResult(result));
  HandleProbeTeardown(path, result, info, /*is_cleanup=*/true);
}

VOID DOKAN_CALLBACK ProbeAuditClose(LPCWSTR path, const DOKAN_FILE_INFO *info) {
  HandleProbeTeardown(path, nullptr, info, /*is_cleanup=*/false);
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
  EXPECT_EQ(found->probe_params.StructSize, sizeof(DOKAN_CREATE_PARAMS));
  EXPECT_EQ(found->probe_params.Flags, 0u);
  EXPECT_EQ(found->probe_params.SdAssignStatus, STATUS_SUCCESS);
  EXPECT_EQ(found->probe_params.DesiredAccess,
            static_cast<ACCESS_MASK>(FILE_READ_ATTRIBUTES));
  EXPECT_EQ(found->probe_params.CreateDisposition,
            static_cast<ULONG>(FILE_OPEN));
  EXPECT_EQ(found->probe_params.FileAttributes, 0u);
  EXPECT_EQ(found->probe_params.AllocationSize.QuadPart, 0);
  EXPECT_EQ(found->probe_params.ReservedPtr, nullptr);
  ASSERT_TRUE(found->probe_has_sec);
  EXPECT_EQ(found->probe_sec.DesiredAccess,
            static_cast<ACCESS_MASK>(FILE_READ_ATTRIBUTES));
  EXPECT_EQ(found->probe_sec.AccessState.RemainingDesiredAccess,
            static_cast<ACCESS_MASK>(FILE_READ_ATTRIBUTES));
  EXPECT_EQ(found->probe_sec.AccessState.PreviouslyGrantedAccess, 0u);
  EXPECT_EQ(found->probe_sec.AccessState.SecurityDescriptor, nullptr);
  EXPECT_TRUE(found->probe_result_zero);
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
  EXPECT_EQ(found->parent_params.StructSize, sizeof(DOKAN_CREATE_PARAMS));
  EXPECT_EQ(found->parent_params.Flags, 0u);
  EXPECT_EQ(found->parent_params.SdAssignStatus, STATUS_SUCCESS);
  EXPECT_EQ(found->parent_params.CreateDisposition,
            static_cast<ULONG>(FILE_OPEN));
  EXPECT_EQ(found->parent_params.FileAttributes, 0u);
  EXPECT_EQ(found->parent_params.AllocationSize.QuadPart, 0);
  EXPECT_TRUE(found->parent_result_zero);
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

struct InjectCreateRule {
  bool armed = false;
  bool delegate_to_orig = false;
  bool use_sentinel_ctx = true;
  std::wstring target_key;
  ULONG match_disposition = 0u;
  ACCESS_MASK match_access = 0u;
  NTSTATUS return_status = STATUS_SUCCESS;
  ULONG result_flags = 0u;
  ULONG result_info = 0u;
  ACCESS_MASK result_granted = 0u;
  LONGLONG result_eof = 0;
  LONGLONG result_alloc = 0;
};

struct InjectAttempt {
  ULONG64 sentinel = 0u;
  ULONG64 fcb_id = 0u;
  int cleanups = 0;
  int closes = 0;
  bool cleanup_before_close = false;
  DOKAN_FILE_INFO cleanup_info{};
  DOKAN_FILE_INFO close_info{};
};

struct InjectCreateState {
  DOKAN_OPERATIONS orig{};
  DWORD self_pid = ::GetCurrentProcessId();
  std::mutex mu;
  InjectCreateRule rule;
  ULONG64 next_sentinel = 0xE700000000000001ULL;
  std::vector<InjectAttempt> attempts;
  std::unordered_map<ULONG64, size_t> by_sentinel;
  int zero_ctx_cleanups = 0;
  int zero_ctx_closes = 0;
  size_t delegated_injections = 0u;
  DOKAN_FILE_INFO zero_ctx_cleanup_info{};
  DOKAN_FILE_INFO zero_ctx_close_info{};
};

std::shared_ptr<InjectCreateState> InjectFromInfo(const DOKAN_FILE_INFO *info) {
  return std::static_pointer_cast<InjectCreateState>(
      ControllableFs::UserDataFromInfo(info));
}

bool TryMatchInjectRule(InjectCreateState *st, const std::wstring &key,
                        const DOKAN_CREATE_PARAMS *params,
                        const DOKAN_FILE_INFO *info, InjectCreateRule *rule_out,
                        ULONG64 *sentinel_out) {
  if (info->ProcessId != st->self_pid ||
      (info->Flags & DOKAN_FILE_INFO_FLAG_CHILD_PROBE) != 0u) {
    return false;
  }
  std::lock_guard<std::mutex> lock(st->mu);
  if (!st->rule.armed || key != st->rule.target_key ||
      params->CreateDisposition != st->rule.match_disposition ||
      params->DesiredAccess != st->rule.match_access) {
    return false;
  }
  *rule_out = st->rule;
  if (rule_out->delegate_to_orig) {
    return true;
  }
  InjectAttempt att;
  att.fcb_id = info->FcbId;
  if (rule_out->use_sentinel_ctx) {
    *sentinel_out = st->next_sentinel++;
    att.sentinel = *sentinel_out;
  }
  const size_t idx = st->attempts.size();
  st->attempts.push_back(att);
  if (*sentinel_out != 0u) {
    st->by_sentinel[*sentinel_out] = idx;
  }
  return true;
}

NTSTATUS DOKAN_CALLBACK InjectCreate(LPCWSTR path,
                                     const DOKAN_CREATE_PARAMS *params,
                                     DOKAN_CREATE_RESULT *result,
                                     DOKAN_FILE_INFO *info) {
  auto st = InjectFromInfo(info);
  const std::wstring key = ControllableFs::NormalizeKey(path);
  InjectCreateRule rule;
  ULONG64 sentinel = 0u;
  if (!TryMatchInjectRule(st.get(), key, params, info, &rule, &sentinel)) {
    return st->orig.ZwCreateFile(path, params, result, info);
  }
  if (rule.delegate_to_orig) {
    const NTSTATUS rc = st->orig.ZwCreateFile(path, params, result, info);
    if (rc != STATUS_SUCCESS) {
      return rc;
    }
    std::lock_guard<std::mutex> lock(st->mu);
    ++st->delegated_injections;
  } else {
    info->Context = sentinel;
  }
  result->Flags = rule.result_flags;
  result->Information = rule.result_info;
  result->GrantedAccess = rule.result_granted;
  result->EndOfFile.QuadPart = rule.result_eof;
  result->AllocationSize.QuadPart = rule.result_alloc;
  return rule.return_status;
}

bool RecordInjectTeardown(InjectCreateState *st, LPCWSTR path,
                          const DOKAN_FILE_INFO *info, bool is_cleanup) {
  std::lock_guard<std::mutex> lock(st->mu);
  if (info->Context != 0u) {
    auto it = st->by_sentinel.find(info->Context);
    if (it == st->by_sentinel.end()) {
      return false;
    }
    InjectAttempt &att = st->attempts[it->second];
    if (is_cleanup) {
      ++att.cleanups;
      att.cleanup_info = *info;
    } else {
      ++att.closes;
      att.cleanup_before_close = (att.cleanups == 1);
      att.close_info = *info;
    }
    return true;
  }
  if (st->rule.armed && !st->rule.delegate_to_orig &&
      !st->rule.use_sentinel_ctx && info->ProcessId == st->self_pid &&
      ControllableFs::NormalizeKey(path) == st->rule.target_key) {
    if (is_cleanup) {
      ++st->zero_ctx_cleanups;
      st->zero_ctx_cleanup_info = *info;
    } else {
      ++st->zero_ctx_closes;
      st->zero_ctx_close_info = *info;
    }
    return true;
  }
  return false;
}

VOID DOKAN_CALLBACK InjectCleanup(LPCWSTR path, DOKAN_MUTATION_RESULT *result,
                                  const DOKAN_FILE_INFO *info) {
  EXPECT_TRUE(IsFreshMutationResult(result));
  auto st = InjectFromInfo(info);
  if (!RecordInjectTeardown(st.get(), path, info, /*is_cleanup=*/true)) {
    st->orig.Cleanup(path, result, info);
  }
}

VOID DOKAN_CALLBACK InjectClose(LPCWSTR path, const DOKAN_FILE_INFO *info) {
  auto st = InjectFromInfo(info);
  if (!RecordInjectTeardown(st.get(), path, info, /*is_cleanup=*/false)) {
    st->orig.CloseFile(path, info);
  }
}

void ExpectRetiredDescriptor(const DOKAN_FILE_INFO &info, ULONG64 expected_ctx,
                             ULONG64 expected_fcb_id, DWORD self_pid) {
  EXPECT_EQ(info.StructSize, sizeof(DOKAN_FILE_INFO));
  EXPECT_EQ(info.Flags, DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);
  EXPECT_EQ(info.Context, expected_ctx);
  EXPECT_EQ(info.DokanContext, 0u);
  EXPECT_EQ(info.FcbId, expected_fcb_id);
  EXPECT_EQ(info.ProcessId, self_pid);
  EXPECT_EQ(info.DeletePending, FALSE);
  EXPECT_EQ(info.CaseSensitive, FALSE);
  EXPECT_EQ(info.LockKey, 0u);
  EXPECT_EQ(info.Reserved0, 0u);
  EXPECT_EQ(info.ReservedPtr, nullptr);
}

TEST(ControllableFsSuite, CreateResultValidationAndLocalRetirement) {
  namespace nt = fstest::nt;
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"CreateResultVal");
  fs->SeedFile(L"\\ok_open.bin", {'a'});
  fs->SeedFile(L"\\ok_overwrite.bin", {'b'});
  fs->SeedFile(L"\\ok_open_if.bin", {'c'});
  fs->SeedFile(L"\\ok_overwrite_if.bin", {'d'});
  fs->SeedFile(L"\\ok_supersede.bin", {'e'});
  fs->SeedFile(L"\\ok_sizes.bin", std::vector<uint8_t>(16u, 's'));

  auto st = std::make_shared<InjectCreateState>();
  fs->SetUserData(st);
  MountConfig cfg;
  cfg.customize_ops = [st](DOKAN_OPERATIONS *ops) {
    st->orig = *ops;
    ops->ZwCreateFile = InjectCreate;
    ops->Cleanup = InjectCleanup;
    ops->CloseFile = InjectClose;
  };
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring prefix =
      L"\\??\\" + std::wstring(1, mount.mount_point()[0]) + L":";
  constexpr ULONG kHasInfo = DOKAN_CREATE_RESULT_HAS_INFORMATION;
  constexpr ULONG kHasGranted = DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS;
  constexpr ULONG kHasSizes = DOKAN_CREATE_RESULT_HAS_SIZES;
  constexpr ACCESS_MASK kRwd = FILE_READ_DATA | FILE_WRITE_DATA | DELETE;

  struct RejectCase {
    const char *label;
    const wchar_t *suffix;
    ULONG disp;
    ACCESS_MASK access;
    NTSTATUS cb_status;
    bool use_sentinel;
    ULONG flags;
    ULONG info;
    ACCESS_MASK granted;
    LONGLONG eof;
    LONGLONG alloc;
    NTSTATUS expected_status;
    bool expect_retire;
  };
  const RejectCase kRejectCases[] = {
      {"open_if_no_info", L"\\r_oif_none.bin", FILE_OPEN_IF, kRwd,
       STATUS_SUCCESS, true, 0u, 0u, 0u, 0, 0, STATUS_INVALID_PARAMETER, true},
      {"overwrite_if_no_info", L"\\r_owif_none.bin", FILE_OVERWRITE_IF, kRwd,
       STATUS_SUCCESS, true, 0u, 0u, 0u, 0, 0, STATUS_INVALID_PARAMETER, true},
      {"supersede_no_info", L"\\r_sup_none.bin", FILE_SUPERSEDE, kRwd,
       STATUS_SUCCESS, true, 0u, 0u, 0u, 0, 0, STATUS_INVALID_PARAMETER, true},
      {"open_if_no_info_zero_ctx", L"\\r_oif_zctx.bin", FILE_OPEN_IF, kRwd,
       STATUS_SUCCESS, false, 0u, 0u, 0u, 0, 0, STATUS_INVALID_PARAMETER, true},
      {"open_if_bad_info", L"\\r_oif_bad.bin", FILE_OPEN_IF, kRwd,
       STATUS_SUCCESS, true, kHasInfo, FILE_OVERWRITTEN, 0u, 0, 0,
       STATUS_INVALID_PARAMETER, true},
      {"overwrite_if_bad_info", L"\\r_owif_bad.bin", FILE_OVERWRITE_IF, kRwd,
       STATUS_SUCCESS, true, kHasInfo, FILE_OPENED, 0u, 0, 0,
       STATUS_INVALID_PARAMETER, true},
      {"supersede_bad_info", L"\\r_sup_bad.bin", FILE_SUPERSEDE, kRwd,
       STATUS_SUCCESS, true, kHasInfo, FILE_OPENED, 0u, 0, 0,
       STATUS_INVALID_PARAMETER, true},
      {"open_bad_info", L"\\r_open_bad.bin", FILE_OPEN, FILE_READ_DATA,
       STATUS_SUCCESS, true, kHasInfo, FILE_CREATED, 0u, 0, 0,
       STATUS_INVALID_PARAMETER, true},
      {"open_unflagged_info", L"\\r_open_unflag.bin", FILE_OPEN, FILE_READ_DATA,
       STATUS_SUCCESS, true, 0u, FILE_OPENED, 0u, 0, 0,
       STATUS_INVALID_PARAMETER, true},
      {"unknown_flag", L"\\r_unk_flag.bin", FILE_OPEN, FILE_READ_DATA,
       STATUS_SUCCESS, true, 1u << 3, 0u, 0u, 0, 0, STATUS_INVALID_PARAMETER,
       true},
      {"neg_eof", L"\\r_neg_eof.bin", FILE_OPEN, FILE_READ_DATA, STATUS_SUCCESS,
       true, kHasSizes, 0u, 0u, -1, 0, STATUS_INVALID_PARAMETER, true},
      {"alloc_zero_sentinel", L"\\r_neg_alloc.bin", FILE_OPEN, FILE_READ_DATA,
       STATUS_SUCCESS, true, kHasSizes, 0u, 0u, 0, DOKAN_ALLOCATION_SIZE_ZERO,
       STATUS_INVALID_PARAMETER, true},
      {"unflagged_eof", L"\\r_unflag_eof.bin", FILE_OPEN, FILE_READ_DATA,
       STATUS_SUCCESS, true, 0u, 0u, 0u, 1, 0, STATUS_INVALID_PARAMETER, true},
      {"unflagged_alloc", L"\\r_unflag_alloc.bin", FILE_OPEN, FILE_READ_DATA,
       STATUS_SUCCESS, true, 0u, 0u, 0u, 0, 4096, STATUS_INVALID_PARAMETER,
       true},
      {"open_if_collision_fails", L"\\r_oif_col.bin", FILE_OPEN_IF, kRwd,
       STATUS_OBJECT_NAME_COLLISION, true, 0u, 0u, 0u, 0, 0,
       STATUS_OBJECT_NAME_COLLISION, false},
      {"overwrite_if_collision_fails", L"\\r_owif_col.bin", FILE_OVERWRITE_IF,
       kRwd, STATUS_OBJECT_NAME_COLLISION, true, 0u, 0u, 0u, 0, 0,
       STATUS_OBJECT_NAME_COLLISION, false},
      {"supersede_collision_fails", L"\\r_sup_col.bin", FILE_SUPERSEDE, kRwd,
       STATUS_OBJECT_NAME_COLLISION, true, 0u, 0u, 0u, 0, 0,
       STATUS_OBJECT_NAME_COLLISION, false},
      {"pending_zero_ctx", L"\\r_pend_z.bin", FILE_OPEN, FILE_READ_DATA,
       STATUS_PENDING, false, 0u, 0u, 0u, 0, 0, STATUS_INVALID_PARAMETER,
       false},
      {"pending_with_ctx", L"\\r_pend_c.bin", FILE_OPEN, FILE_READ_DATA,
       STATUS_PENDING, true, 0u, 0u, 0u, 0, 0, STATUS_INVALID_PARAMETER, true},
      {"max_missing_granted", L"\\r_max_none.bin", FILE_OPEN, MAXIMUM_ALLOWED,
       STATUS_SUCCESS, true, 0u, 0u, 0u, 0, 0, STATUS_INVALID_PARAMETER, true},
      {"max_echo_max", L"\\r_max_echo.bin", FILE_OPEN, MAXIMUM_ALLOWED,
       STATUS_SUCCESS, true, kHasGranted, 0u, MAXIMUM_ALLOWED, 0, 0,
       STATUS_INVALID_PARAMETER, true},
      {"max_generic", L"\\r_max_gen.bin", FILE_OPEN, MAXIMUM_ALLOWED,
       STATUS_SUCCESS, true, kHasGranted, 0u, GENERIC_READ, 0, 0,
       STATUS_INVALID_PARAMETER, true},
      {"max_out_of_mask", L"\\r_max_oom.bin", FILE_OPEN, MAXIMUM_ALLOWED,
       STATUS_SUCCESS, true, kHasGranted, 0u, FILE_READ_DATA | 0x0200u, 0, 0,
       STATUS_INVALID_PARAMETER, true},
      {"max_zero_granted", L"\\r_max_zero.bin", FILE_OPEN, MAXIMUM_ALLOWED,
       STATUS_SUCCESS, true, kHasGranted, 0u, 0u, 0, 0, STATUS_ACCESS_DENIED,
       true},
      {"explicit_with_granted", L"\\r_exp_ga.bin", FILE_OPEN, FILE_READ_DATA,
       STATUS_SUCCESS, true, kHasGranted, 0u, FILE_ALL_ACCESS, 0, 0,
       STATUS_INVALID_PARAMETER, true},
      {"explicit_unflagged_granted", L"\\r_exp_unflag.bin", FILE_OPEN,
       FILE_READ_DATA, STATUS_SUCCESS, true, 0u, 0u, FILE_READ_DATA, 0, 0,
       STATUS_INVALID_PARAMETER, true},
      {"mixed_max_missing_write", L"\\r_max_mix.bin", FILE_OPEN,
       MAXIMUM_ALLOWED | FILE_WRITE_DATA, STATUS_SUCCESS, true, kHasGranted, 0u,
       FILE_GENERIC_READ, 0, 0, STATUS_ACCESS_DENIED, true},
  };

  for (const RejectCase &tc : kRejectCases) {
    SCOPED_TRACE(tc.label);
    {
      std::lock_guard<std::mutex> lock(st->mu);
      st->attempts.clear();
      st->by_sentinel.clear();
      st->zero_ctx_cleanups = 0;
      st->zero_ctx_closes = 0;
      st->rule = InjectCreateRule{
          /*armed=*/true,
          /*delegate_to_orig=*/false,
          tc.use_sentinel,
          ControllableFs::NormalizeKey(tc.suffix),
          tc.disp,
          tc.access,
          tc.cb_status,
          tc.flags,
          tc.info,
          tc.granted,
          tc.eof,
          tc.alloc,
      };
    }
    auto res = fstest::core::NtCreateFilePath(
        prefix + tc.suffix, tc.access, FILE_ATTRIBUTE_NORMAL, kShareAll,
        tc.disp, nt::kFileNonDirectoryFile);
    EXPECT_EQ(res.status, tc.expected_status)
        << fstest::core::FormatNtStatus(res.status);
    EXPECT_FALSE(res.ok());

    std::lock_guard<std::mutex> lock(st->mu);
    st->rule.armed = false;
    ASSERT_GE(st->attempts.size(), 1u);
    if (!tc.use_sentinel) {
      const int want =
          tc.expect_retire ? static_cast<int>(st->attempts.size()) : 0;
      EXPECT_EQ(st->zero_ctx_cleanups, want);
      EXPECT_EQ(st->zero_ctx_closes, want);
      if (tc.expect_retire && want > 0) {
        EXPECT_EQ(st->zero_ctx_cleanup_info.Flags,
                  DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);
        EXPECT_EQ(st->zero_ctx_close_info.Flags,
                  DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);
        EXPECT_EQ(st->zero_ctx_cleanup_info.DeletePending, FALSE);
        EXPECT_EQ(st->zero_ctx_close_info.DokanContext, 0u);
      }
      continue;
    }
    const int want = tc.expect_retire ? 1 : 0;
    for (const InjectAttempt &att : st->attempts) {
      EXPECT_EQ(att.cleanups, want);
      EXPECT_EQ(att.closes, want);
      if (tc.expect_retire && att.cleanups == 1 && att.closes == 1) {
        EXPECT_TRUE(att.cleanup_before_close);
        ExpectRetiredDescriptor(att.cleanup_info, att.sentinel, att.fcb_id,
                                st->self_pid);
        ExpectRetiredDescriptor(att.close_info, att.sentinel, att.fcb_id,
                                st->self_pid);
      }
    }
  }

  // Omitted HAS_INFORMATION defaults on FILE_OPEN/FILE_CREATE/FILE_OVERWRITE,
  // explicit HAS_INFORMATION works on conditional dispositions, and valid
  // HAS_SIZES (including literal 0/0) succeeds.
  struct AcceptCase {
    const char *label;
    const wchar_t *suffix;
    ULONG disp;
    ULONG flags;
    ULONG info;
    LONGLONG eof;
    LONGLONG alloc;
    ULONG_PTR expected_info;
  };
  const AcceptCase kAcceptCases[] = {
      {"open_default_info", L"\\ok_open.bin", FILE_OPEN, 0u, 0u, 0, 0,
       FILE_OPENED},
      {"create_default_info_zero_sizes", L"\\ok_create.bin", FILE_CREATE,
       kHasSizes, 0u, 0, 0, FILE_CREATED},
      {"overwrite_default_info", L"\\ok_overwrite.bin", FILE_OVERWRITE, 0u, 0u,
       0, 0, FILE_OVERWRITTEN},
      {"open_if_opened", L"\\ok_open_if.bin", FILE_OPEN_IF, kHasInfo,
       FILE_OPENED, 0, 0, FILE_OPENED},
      {"open_if_created", L"\\ok_open_if_new.bin", FILE_OPEN_IF, kHasInfo,
       FILE_CREATED, 0, 0, FILE_CREATED},
      {"overwrite_if_overwritten", L"\\ok_overwrite_if.bin", FILE_OVERWRITE_IF,
       kHasInfo, FILE_OVERWRITTEN, 0, 0, FILE_OVERWRITTEN},
      {"supersede_superseded", L"\\ok_supersede.bin", FILE_SUPERSEDE, kHasInfo,
       FILE_SUPERSEDED, 0, 0, FILE_SUPERSEDED},
      {"open_valid_sizes", L"\\ok_sizes.bin", FILE_OPEN, kHasInfo | kHasSizes,
       FILE_OPENED, 16, 4096, FILE_OPENED},
  };
  for (const AcceptCase &tc : kAcceptCases) {
    SCOPED_TRACE(tc.label);
    {
      std::lock_guard<std::mutex> lock(st->mu);
      st->delegated_injections = 0u;
      st->rule = InjectCreateRule{
          /*armed=*/true,
          /*delegate_to_orig=*/true,
          /*use_sentinel_ctx=*/false,
          ControllableFs::NormalizeKey(tc.suffix),
          tc.disp,
          kRwd,
          STATUS_SUCCESS,
          tc.flags,
          tc.info,
          0u,
          tc.eof,
          tc.alloc,
      };
    }
    auto res = fstest::core::NtCreateFilePath(
        prefix + tc.suffix, kRwd, FILE_ATTRIBUTE_NORMAL, kShareAll, tc.disp,
        nt::kFileNonDirectoryFile);
    size_t injected = 0u;
    {
      std::lock_guard<std::mutex> lock(st->mu);
      st->rule.armed = false;
      injected = st->delegated_injections;
    }
    EXPECT_GE(injected, 1u);
    EXPECT_EQ(res.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(res.status);
    EXPECT_EQ(res.information, tc.expected_info);
  }

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(ControllableFsSuite,
     CreateForwardsAllocationSizeAndNarrowsReadOnlyMaxAllowed) {
  namespace nt = fstest::nt;
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"AllocAndMaxVol");
  fs->SeedFile(L"\\ro.bin", std::vector<uint8_t>(4096u, 'R'));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  // Install after WaitForDispatchReady, which temporarily overwrites and clears
  // the single FsOp::kCreate hook slot.
  auto seen_alloc = std::make_shared<std::atomic<LONGLONG>>(-99);
  const DWORD self_pid = ::GetCurrentProcessId();
  fs->SetHook(FsOp::kCreate, [seen_alloc, self_pid](const OpContext &ctx,
                                                    NTSTATUS *) {
    if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
        ctx.create_params != nullptr && ctx.normalized_path == L"\\ALLOC.BIN" &&
        ctx.create_disposition != FILE_OPEN) {
      seen_alloc->store(ctx.create_params->AllocationSize.QuadPart,
                        std::memory_order_release);
    }
    return false;
  });
  ScopedClearHooks clear_hooks(fs);

  const std::wstring prefix =
      L"\\??\\" + std::wstring(1, mount.mount_point()[0]) + L":";
  constexpr ULONG kSyncFile =
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert;

  // AllocationSize forwarding across FILE_CREATE, FILE_OVERWRITE_IF, and
  // FILE_SUPERSEDE.
  const struct {
    ULONG disp;
    LONGLONG alloc;
  } kAllocCases[] = {
      {FILE_CREATE, 65536},
      {FILE_OVERWRITE_IF, 131072},
      {FILE_SUPERSEDE, 32768},
  };
  for (const auto &tc : kAllocCases) {
    seen_alloc->store(-99, std::memory_order_release);
    LARGE_INTEGER alloc{};
    alloc.QuadPart = tc.alloc;
    auto h = fstest::core::NtCreateFilePath(
        prefix + L"\\alloc.bin",
        FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | DELETE |
            SYNCHRONIZE,
        FILE_ATTRIBUTE_NORMAL, kShareAll, tc.disp, kSyncFile, nullptr, nullptr,
        0u, &alloc);
    ASSERT_EQ(h.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(h.status);
    EXPECT_EQ(seen_alloc->load(std::memory_order_acquire), tc.alloc);
    auto std_info = fstest::core::QueryStandardInfo(h.value->get());
    ASSERT_EQ(std_info.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(std_info.status);
    EXPECT_EQ(std_info.value->allocation_size.QuadPart, tc.alloc);
    EXPECT_EQ(std_info.value->end_of_file.QuadPart, 0);
  }
  {
    LARGE_INTEGER neg{};
    neg.QuadPart = -1;
    auto bad = fstest::core::NtCreateFilePath(
        prefix + L"\\alloc_neg.bin",
        FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
        kShareAll, FILE_CREATE, kSyncFile, nullptr, nullptr, 0u, &neg);
    EXPECT_EQ(bad.status, STATUS_INVALID_PARAMETER)
        << fstest::core::FormatNtStatus(bad.status);
  }

  // MAXIMUM_ALLOWED on a FILE_ATTRIBUTE_READONLY file narrows granted access,
  // blocks writable NtCreateSection, allows read-only NtCreateSection, and
  // allows a peer reader without FILE_SHARE_WRITE.
  ASSERT_NE(::SetFileAttributesW(mount.Path(L"ro.bin").c_str(),
                                 FILE_ATTRIBUTE_READONLY),
            FALSE)
      << FormatWin32Error(::GetLastError());
  {
    auto ro = fstest::core::NtCreateFilePath(
        prefix + L"\\ro.bin", MAXIMUM_ALLOWED | SYNCHRONIZE,
        FILE_ATTRIBUTE_NORMAL, kShareAll, FILE_OPEN, kSyncFile);
    ASSERT_EQ(ro.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(ro.status);

    const auto &ntdll = fstest::core::Ntdll();
    ASSERT_NE(ntdll.NtQueryInformationFile, nullptr);
    ASSERT_NE(ntdll.NtCreateSection, nullptr);
    nt::IoStatusBlock iosb{};
    nt::FileAccessInfo acc{};
    ASSERT_EQ(ntdll.NtQueryInformationFile(
                  ro.value->get(), &iosb, &acc, static_cast<ULONG>(sizeof(acc)),
                  nt::FileInfoClass::FileAccessInformation),
              STATUS_SUCCESS);
    constexpr ACCESS_MASK kExpectedRo =
        FILE_ALL_ACCESS &
        ~static_cast<ACCESS_MASK>(FILE_WRITE_DATA | FILE_APPEND_DATA |
                                  FILE_DELETE_CHILD);
    EXPECT_EQ(acc.access_flags, kExpectedRo);

    HANDLE raw_rw = nullptr;
    const NTSTATUS rw_st =
        ntdll.NtCreateSection(&raw_rw, SECTION_MAP_WRITE, nullptr, nullptr,
                              PAGE_READWRITE, SEC_COMMIT, ro.value->get());
    if (raw_rw != nullptr) {
      ::CloseHandle(raw_rw);
    }
    EXPECT_EQ(rw_st, STATUS_ACCESS_DENIED)
        << fstest::core::FormatNtStatus(rw_st);

    HANDLE raw_ro = nullptr;
    const NTSTATUS ro_st =
        ntdll.NtCreateSection(&raw_ro, SECTION_MAP_READ, nullptr, nullptr,
                              PAGE_READONLY, SEC_COMMIT, ro.value->get());
    if (raw_ro != nullptr) {
      ::CloseHandle(raw_ro);
    }
    EXPECT_EQ(ro_st, STATUS_SUCCESS) << fstest::core::FormatNtStatus(ro_st);

    auto peer = fstest::core::NtCreateFilePath(
        prefix + L"\\ro.bin", FILE_READ_DATA | SYNCHRONIZE,
        FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_DELETE, FILE_OPEN,
        kSyncFile);
    EXPECT_EQ(peer.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(peer.status);
  }
  {
    auto mixed = fstest::core::NtCreateFilePath(
        prefix + L"\\ro.bin", MAXIMUM_ALLOWED | FILE_WRITE_DATA | SYNCHRONIZE,
        FILE_ATTRIBUTE_NORMAL, kShareAll, FILE_OPEN, kSyncFile);
    EXPECT_EQ(mixed.status, STATUS_ACCESS_DENIED)
        << fstest::core::FormatNtStatus(mixed.status);
  }

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

LARGE_INTEGER LargeIntFromU64(ULONGLONG value) noexcept {
  LARGE_INTEGER out{};
  std::memcpy(&out.QuadPart, &value, sizeof(value));
  return out;
}

struct ObservedLockCall {
  bool is_lock = false;
  ULONGLONG offset = 0ULL;
  ULONGLONG length = 0ULL;
  ULONG key = 0u;
  ULONG flags = 0u;
  ULONG info_lock_key = 0u;
};

struct LockProbeState {
  std::mutex mu;
  std::vector<ObservedLockCall> calls;
  std::atomic<NTSTATUS> next_lock_status{STATUS_SUCCESS};
  std::atomic<NTSTATUS> next_unlock_status{STATUS_SUCCESS};
  std::atomic<int> get_info_calls{0};
  std::atomic<ULONG> nonzero_non_lock_key{0u};
};

TEST(ControllableFsSuite, UserModeLockFileForwardsU64RangeKeyAndFlags) {
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtLockFile, nullptr);
  ASSERT_NE(ntdll.NtUnlockFile, nullptr);

  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"UserModeLock");
  fs->SeedFile(L"\\lock.bin", std::vector<uint8_t>(16u, 'k'));

  MountConfig cfg;
  cfg.extra_options = DOKAN_OPTION_FILELOCK_USER_MODE;
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  auto probe = std::make_shared<LockProbeState>();
  ScopedClearHooks clear_hooks(fs);
  const auto record_lock = [probe](bool is_lock, const OpContext &ctx,
                                   NTSTATUS *status_out) {
    if (ctx.normalized_path != L"\\LOCK.BIN") {
      return false;
    }
    ObservedLockCall rec;
    rec.is_lock = is_lock;
    rec.offset = ctx.lock_offset;
    rec.length = ctx.lock_length;
    rec.key = ctx.lock_key;
    rec.flags = ctx.lock_flags;
    rec.info_lock_key =
        (ctx.file_info != nullptr) ? ctx.file_info->LockKey : 0xFFFFFFFFu;
    {
      std::lock_guard<std::mutex> lock(probe->mu);
      probe->calls.push_back(rec);
    }
    *status_out =
        is_lock ? probe->next_lock_status.load(std::memory_order_acquire)
                : probe->next_unlock_status.load(std::memory_order_acquire);
    return true;
  };
  fs->SetHook(FsOp::kLockFile,
              [record_lock](const OpContext &ctx, NTSTATUS *st) {
                return record_lock(true, ctx, st);
              });
  fs->SetHook(FsOp::kUnlockFile,
              [record_lock](const OpContext &ctx, NTSTATUS *st) {
                return record_lock(false, ctx, st);
              });
  fs->SetHook(FsOp::kGetFileInfo, [probe](const OpContext &ctx, NTSTATUS *) {
    if (ctx.normalized_path == L"\\LOCK.BIN" && ctx.file_info != nullptr) {
      probe->get_info_calls.fetch_add(1, std::memory_order_acq_rel);
      if (ctx.file_info->LockKey != 0u) {
        probe->nonzero_non_lock_key.store(ctx.file_info->LockKey,
                                          std::memory_order_release);
      }
    }
    return false;
  });
  // Opportunistic check: IRP_MJ_CLOSE may be deferred until after
  // ScopedMount::Unmount disarms hooks, so get_info_calls above is the
  // guaranteed non-lock assertion.
  fs->SetHook(FsOp::kClose, [probe](const OpContext &ctx, NTSTATUS *) {
    if (ctx.normalized_path == L"\\LOCK.BIN" && ctx.file_info != nullptr &&
        ctx.file_info->LockKey != 0u) {
      probe->nonzero_non_lock_key.store(ctx.file_info->LockKey,
                                        std::memory_order_release);
    }
    return false;
  });

  UniqueHandle h(::CreateFileW(mount.Path(L"lock.bin").c_str(),
                               GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(h.valid()) << FormatWin32Error(::GetLastError());

  struct RangeCase {
    const char *name;
    ULONGLONG offset;
    ULONGLONG length;
    ULONG key;
    BOOLEAN fail_immediately;
    BOOLEAN exclusive;
    ULONG expected_flags;
  };
  const RangeCase kCases[] = {
      {"high_offset_shared_blocking", 0x8000000000000000ULL, 0x1000ULL,
       0xCAFEBABEu, FALSE, FALSE, 0u},
      {"high_offset_shared_nowait", 0x8000000000000000ULL, 0x2000ULL,
       0x12345678u, TRUE, FALSE, DOKAN_LOCK_FAIL_IMMEDIATELY},
      {"high_length_excl_blocking", 0ULL, 0x8000000000000000ULL, 0x80000001u,
       FALSE, TRUE, DOKAN_LOCK_EXCLUSIVE},
      {"near_max_excl_nowait_zero_key", 0xFFFFFFFFFFFF0000ULL, 0x1000ULL, 0u,
       TRUE, TRUE, DOKAN_LOCK_EXCLUSIVE | DOKAN_LOCK_FAIL_IMMEDIATELY},
      {"high_offset_zero_len", 0x8000000000000000ULL, 0ULL, 0x00ABCDEFu, TRUE,
       TRUE, DOKAN_LOCK_EXCLUSIVE | DOKAN_LOCK_FAIL_IMMEDIATELY},
  };

  for (const auto &tc : kCases) {
    SCOPED_TRACE(tc.name);
    {
      std::lock_guard<std::mutex> lock(probe->mu);
      probe->calls.clear();
    }
    LARGE_INTEGER off = LargeIntFromU64(tc.offset);
    LARGE_INTEGER len = LargeIntFromU64(tc.length);
    fstest::nt::IoStatusBlock iosb{};
    const NTSTATUS lock_st =
        ntdll.NtLockFile(h.get(), nullptr, nullptr, nullptr, &iosb, &off, &len,
                         tc.key, tc.fail_immediately, tc.exclusive);
    ASSERT_EQ(lock_st, STATUS_SUCCESS) << fstest::core::FormatNtStatus(lock_st);

    iosb = {};
    const NTSTATUS unlock_st =
        ntdll.NtUnlockFile(h.get(), &iosb, &off, &len, tc.key);
    ASSERT_EQ(unlock_st, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(unlock_st);

    std::lock_guard<std::mutex> lock(probe->mu);
    ASSERT_EQ(probe->calls.size(), 2u);
    EXPECT_TRUE(probe->calls[0].is_lock);
    EXPECT_EQ(probe->calls[0].offset, tc.offset);
    EXPECT_EQ(probe->calls[0].length, tc.length);
    EXPECT_EQ(probe->calls[0].key, tc.key);
    EXPECT_EQ(probe->calls[0].flags, tc.expected_flags);
    EXPECT_EQ(probe->calls[0].info_lock_key, tc.key);

    EXPECT_FALSE(probe->calls[1].is_lock);
    EXPECT_EQ(probe->calls[1].offset, tc.offset);
    EXPECT_EQ(probe->calls[1].length, tc.length);
    EXPECT_EQ(probe->calls[1].key, tc.key);
    EXPECT_EQ(probe->calls[1].info_lock_key, tc.key);
  }

  // Error propagation and STATUS_PENDING rejection.
  LARGE_INTEGER off = LargeIntFromU64(0x8000000000000000ULL);
  LARGE_INTEGER len = LargeIntFromU64(8ULL);
  fstest::nt::IoStatusBlock iosb{};
  probe->next_lock_status.store(STATUS_LOCK_NOT_GRANTED,
                                std::memory_order_release);
  EXPECT_EQ(ntdll.NtLockFile(h.get(), nullptr, nullptr, nullptr, &iosb, &off,
                             &len, 0x42u, TRUE, TRUE),
            STATUS_LOCK_NOT_GRANTED);

  probe->next_unlock_status.store(STATUS_RANGE_NOT_LOCKED,
                                  std::memory_order_release);
  iosb = {};
  EXPECT_EQ(ntdll.NtUnlockFile(h.get(), &iosb, &off, &len, 0x42u),
            STATUS_RANGE_NOT_LOCKED);

  probe->next_lock_status.store(STATUS_PENDING, std::memory_order_release);
  iosb = {};
  EXPECT_EQ(ntdll.NtLockFile(h.get(), nullptr, nullptr, nullptr, &iosb, &off,
                             &len, 0x42u, FALSE, TRUE),
            STATUS_INVALID_PARAMETER);

  probe->next_unlock_status.store(STATUS_PENDING, std::memory_order_release);
  iosb = {};
  EXPECT_EQ(ntdll.NtUnlockFile(h.get(), &iosb, &off, &len, 0x42u),
            STATUS_INVALID_PARAMETER);

  // Subsequent non-lock callbacks must observe LockKey == 0.
  probe->get_info_calls.store(0, std::memory_order_release);
  BY_HANDLE_FILE_INFORMATION bhfi{};
  ASSERT_NE(::GetFileInformationByHandle(h.get(), &bhfi), FALSE)
      << FormatWin32Error(::GetLastError());
  EXPECT_GE(probe->get_info_calls.load(std::memory_order_acquire), 1);

  h.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  EXPECT_EQ(probe->nonzero_non_lock_key.load(std::memory_order_acquire), 0u);
}

}  // namespace
}  // namespace dokan_driver_test
