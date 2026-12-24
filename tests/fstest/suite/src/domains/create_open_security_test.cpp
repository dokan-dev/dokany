// SPDX-License-Identifier: MIT

#include "assertions.h"
#include "domain_fixtures.h"
#include "domain_helpers.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/ntdll.h"
#include "fstest/core/security.h"
#include "fstest/core/status.h"
#include "fstest/suite/register_suites.h"
#include "fstest/suite/test_fixture.h"

#include <algorithm>
#include <string>

namespace fstest {

void ForceLink_CreateOpenSecurity() {}

// Spec: Win32 CreateFileW / [MS-FSA] 2.1.5.1.2 -- opening a directory requires
// FILE_FLAG_BACKUP_SEMANTICS; NT enforces FILE_DIRECTORY_FILE vs NON_DIRECTORY.
TEST_F(CreateOpenTest, OpenDirectoryRequiresBackupSemantics) {
  const std::wstring dir = TestPath(L"backup_sem_dir");
  const std::wstring file = TestPath(L"backup_sem_file.dat");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(file, "regular"));

  auto no_backup = core::CreateWin32File(dir, GENERIC_READ, core::kShareAll,
                                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(no_backup);
  EXPECT_WIN32_ERROR_CODE(no_backup.error, ERROR_ACCESS_DENIED);

  auto with_backup =
      core::CreateWin32File(dir, GENERIC_READ, core::kShareAll, OPEN_EXISTING,
                            FILE_FLAG_BACKUP_SEMANTICS);
  ASSERT_WIN32_OK(with_backup);
  with_backup.value->reset();

  auto file_as_dir = core::NtCreateFilePath(
      TestNtPath(L"backup_sem_file.dat"), FILE_READ_ATTRIBUTES | SYNCHRONIZE, 0,
      core::kShareAll, nt::kFileOpen, nt::kFileDirectoryFile);
  EXPECT_NT_STATUS(file_as_dir.status, STATUS_NOT_A_DIRECTORY);

  auto dir_as_file = core::NtCreateFilePath(
      TestNtPath(L"backup_sem_dir"), FILE_READ_ATTRIBUTES | SYNCHRONIZE, 0,
      core::kShareAll, nt::kFileOpen, nt::kFileNonDirectoryFile);
  EXPECT_NT_STATUS(dir_as_file.status, STATUS_FILE_IS_A_DIRECTORY);
}

// Spec: [MS-FSA] 2.1.5.3-2.1.5.4 -- handles opened read-only, write-only, or
// FILE_READ_ATTRIBUTES-only enforce granted access masks on ReadFile/WriteFile.
TEST_F(CreateOpenTest, AccessMaskEnforcementReadOnlyAndWriteOnly) {
  const std::wstring path = TestPath(L"access_mask.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "hello world"));

  // Read-only handle: ReadFile OK, WriteFile -> ERROR_ACCESS_DENIED.
  {
    auto h = core::CreateWin32File(path, GENERIC_READ, core::kShareAll,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h);
    auto data = core::ReadAllBytes(h.value->get());
    ASSERT_WIN32_OK(data);
    EXPECT_EQ(*data.value, "hello world");

    DWORD written = 0;
    const char buf[] = "nope";
    EXPECT_WIN32_ERROR(::WriteFile(h.value->get(), buf, 4, &written, nullptr),
                       ERROR_ACCESS_DENIED);
    EXPECT_TRUE(helpers::CheckFileContents(path, "hello world"));
  }

  // Write-only handle: WriteFile OK, ReadFile -> ERROR_ACCESS_DENIED.
  {
    auto h = core::CreateWin32File(path, GENERIC_WRITE, core::kShareAll,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h);

    char buf[16]{};
    DWORD bytes_read = 0;
    EXPECT_WIN32_ERROR(
        ::ReadFile(h.value->get(), buf, sizeof(buf), &bytes_read, nullptr),
        ERROR_ACCESS_DENIED);

    DWORD written = 0;
    const char update[] = "HELLO";
    EXPECT_WIN32_TRUE(
        ::WriteFile(h.value->get(), update, 5, &written, nullptr));
    EXPECT_EQ(written, 5UL);
  }
  EXPECT_TRUE(helpers::CheckFileContents(path, "HELLO world"));

  // Metadata-only handle (FILE_READ_ATTRIBUTES): GetByHandleInfo OK,
  // ReadFile and WriteFile both fail ERROR_ACCESS_DENIED.
  {
    auto h = core::CreateWin32File(path, FILE_READ_ATTRIBUTES, core::kShareAll,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h);

    auto info = core::GetByHandleInfo(h.value->get());
    ASSERT_WIN32_OK(info);
    EXPECT_EQ(core::FileSizeOf(*info.value), 11ULL);

    char buf[16]{};
    DWORD transferred = 0;
    EXPECT_WIN32_ERROR(
        ::ReadFile(h.value->get(), buf, sizeof(buf), &transferred, nullptr),
        ERROR_ACCESS_DENIED);
    EXPECT_WIN32_ERROR(
        ::WriteFile(h.value->get(), "x", 1, &transferred, nullptr),
        ERROR_ACCESS_DENIED);
  }
  EXPECT_TRUE(helpers::CheckFileContents(path, "HELLO world"));
}

// Spec: [MS-FSA] 2.1.5.1.2.2 -- FILE_READ_ATTRIBUTES and zero-access metadata
// opens bypass active data share-mode restrictions held with share=0.
TEST_F(CreateOpenTest, ShareModeAttributeOnlyHandleBypassesDataShare) {
  const std::wstring path = TestPath(L"attr_bypass.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "abcd"));

  auto h1 = core::CreateWin32File(path, GENERIC_READ | GENERIC_WRITE, 0,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h1);

  auto data_blocked =
      core::CreateWin32File(path, GENERIC_READ, core::kShareAll, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(data_blocked);
  EXPECT_WIN32_ERROR_CODE(data_blocked.error, ERROR_SHARING_VIOLATION);

  auto h_attr = core::CreateWin32File(path, FILE_READ_ATTRIBUTES, 0,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_attr);
  auto info1 = core::GetByHandleInfo(h_attr.value->get());
  ASSERT_WIN32_OK(info1);
  EXPECT_EQ(core::FileSizeOf(*info1.value), 4ULL);
  h_attr.value->reset();

  auto h_zero =
      core::CreateWin32File(path, 0, 0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_zero);
  auto info2 = core::GetByHandleInfo(h_zero.value->get());
  ASSERT_WIN32_OK(info2);
  EXPECT_EQ(core::FileSizeOf(*info2.value), 4ULL);
  char buf[8]{};
  DWORD bytes_read = 0;
  EXPECT_WIN32_ERROR(
      ::ReadFile(h_zero.value->get(), buf, sizeof(buf), &bytes_read, nullptr),
      ERROR_ACCESS_DENIED);
  h_zero.value->reset();

  h1.value->reset();
}

// Spec: [MS-FSA] 2.1.5.1.2.2 / Win32 CreateFileW & NtCreateFile -- metadata,
// security, and synchronize-only opens bypass an active share_mode=0 data
// handle, whereas adding any data or delete access fails SHARING_VIOLATION.
TEST_F(CreateOpenTest, MetadataOnlyAccessBypassesZeroShareMode) {
  const std::wstring path = TestPath(L"meta_share_matrix.dat");
  const std::wstring nt_path = TestNtPath(L"meta_share_matrix.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "share_matrix_payload"));

  auto h_excl = core::CreateWin32File(path, GENERIC_READ | GENERIC_WRITE, 0,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_excl);

  struct AccessCase {
    const char *label;
    DWORD access;
  };
  constexpr AccessCase kAllowedMeta[] = {
      {"FILE_READ_ATTRIBUTES", FILE_READ_ATTRIBUTES},
      {"FILE_WRITE_ATTRIBUTES", FILE_WRITE_ATTRIBUTES},
      {"READ_CONTROL", READ_CONTROL},
      {"WRITE_DAC", WRITE_DAC},
      {"SYNCHRONIZE", SYNCHRONIZE},
  };

  for (const auto &c : kAllowedMeta) {
    SCOPED_TRACE(c.label);
    auto win_open = core::CreateWin32File(path, c.access, 0, OPEN_EXISTING,
                                          FILE_ATTRIBUTE_NORMAL);
    EXPECT_WIN32_OK(win_open);

    auto nt_open = core::NtCreateFilePath(
        nt_path, c.access, FILE_ATTRIBUTE_NORMAL, /*share_access=*/0,
        nt::kFileOpen, nt::kFileNonDirectoryFile);
    EXPECT_NT_STATUS(nt_open.status, STATUS_SUCCESS);
  }

  constexpr AccessCase kConflictingData[] = {
      {"FILE_READ_DATA", FILE_READ_DATA},
      {"FILE_WRITE_DATA", FILE_WRITE_DATA},
      {"FILE_APPEND_DATA", FILE_APPEND_DATA},
      {"FILE_EXECUTE", FILE_EXECUTE},
      {"DELETE", DELETE},
      {"FILE_WRITE_ATTRIBUTES|FILE_READ_DATA",
       FILE_WRITE_ATTRIBUTES | FILE_READ_DATA},
      {"READ_CONTROL|FILE_WRITE_DATA", READ_CONTROL | FILE_WRITE_DATA},
  };

  for (const auto &c : kConflictingData) {
    SCOPED_TRACE(c.label);
    auto win_blocked = core::CreateWin32File(
        path, c.access, core::kShareAll, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    EXPECT_FALSE(win_blocked);
    EXPECT_WIN32_ERROR_CODE(win_blocked.error, ERROR_SHARING_VIOLATION);

    auto nt_blocked = core::NtCreateFilePath(
        nt_path, c.access | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL, core::kShareAll,
        nt::kFileOpen, nt::kFileNonDirectoryFile);
    EXPECT_NT_STATUS(nt_blocked.status, STATUS_SHARING_VIOLATION);
  }
}

// Spec: [MS-FSA] 2.1.5.1.2.2 & WDK IoCheckShareAccess -- MAXIMUM_ALLOWED is
// resolved against effective access before share-mode checking, so it both
// conflicts with an existing share_access=0 handle and blocks subsequent data
// opens when acquired with share_access=0.
TEST_F(CreateOpenTest, MaximumAllowedEnforcesShareMode) {
  constexpr ULONG kSyncFile =
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert;

  const std::wstring path = TestPath(L"max_allowed_share.dat");
  const std::wstring nt_path = TestNtPath(L"max_allowed_share.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "share_payload"));

  // Existing exclusive handle blocks MAXIMUM_ALLOWED open.
  {
    auto h_excl = core::CreateWin32File(path, GENERIC_READ | GENERIC_WRITE, 0,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h_excl);

    auto nt_max = core::NtCreateFilePath(nt_path, MAXIMUM_ALLOWED | SYNCHRONIZE,
                                         FILE_ATTRIBUTE_NORMAL, core::kShareAll,
                                         nt::kFileOpen, kSyncFile);
    EXPECT_FALSE(nt_max);
    EXPECT_NT_STATUS(nt_max.status, STATUS_SHARING_VIOLATION);
  }

  // Existing MAXIMUM_ALLOWED handle with share_access=0 blocks data opens.
  {
    auto h_max = core::NtCreateFilePath(
        nt_path, MAXIMUM_ALLOWED | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
        /*share_access=*/0, nt::kFileOpen, kSyncFile);
    ASSERT_NT_STATUS(h_max.status, STATUS_SUCCESS);
    ASSERT_TRUE(h_max.value.has_value());

    auto win_rd = core::CreateWin32File(path, GENERIC_READ, core::kShareAll,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    EXPECT_FALSE(win_rd);
    EXPECT_WIN32_ERROR_CODE(win_rd.error, ERROR_SHARING_VIOLATION);

    auto nt_rd = core::NtCreateFilePath(nt_path, FILE_READ_DATA | SYNCHRONIZE,
                                        FILE_ATTRIBUTE_NORMAL, core::kShareAll,
                                        nt::kFileOpen, kSyncFile);
    EXPECT_FALSE(nt_rd);
    EXPECT_NT_STATUS(nt_rd.status, STATUS_SHARING_VIOLATION);
  }

  // Creating a new file with MAXIMUM_ALLOWED and share_access=0 also blocks
  // conflicting peer data opens.
  const std::wstring new_nt = TestNtPath(L"max_allowed_share_new.dat");
  {
    auto h_create = core::NtCreateFilePath(
        new_nt, MAXIMUM_ALLOWED | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
        /*share_access=*/0, nt::kFileCreate, kSyncFile);
    ASSERT_NT_STATUS(h_create.status, STATUS_SUCCESS);
    ASSERT_TRUE(h_create.value.has_value());

    auto nt_rd = core::NtCreateFilePath(new_nt, FILE_READ_DATA | SYNCHRONIZE,
                                        FILE_ATTRIBUTE_NORMAL, core::kShareAll,
                                        nt::kFileOpen, kSyncFile);
    EXPECT_FALSE(nt_rd);
    EXPECT_NT_STATUS(nt_rd.status, STATUS_SHARING_VIOLATION);
  }
}

// Spec: [MS-FSA] 2.1.5.1.2.1 -- FILE_ATTRIBUTE_READONLY blocks GENERIC_WRITE
// and FILE_APPEND_DATA while permitting GENERIC_READ and FILE_WRITE_ATTRIBUTES.
TEST_F(CreateOpenTest, ReadOnlyFileBlocksWriteOpenAllowsReadAndWriteAttr) {
  const std::wstring path = TestPath(L"ro_access.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "readonly_data"));
  ASSERT_WIN32_TRUE(
      ::SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_READONLY));

  auto w_open = core::CreateWin32File(path, GENERIC_WRITE, core::kShareAll,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(w_open);
  EXPECT_WIN32_ERROR_CODE(w_open.error, ERROR_ACCESS_DENIED);

  auto app_open = core::CreateWin32File(path, FILE_APPEND_DATA, core::kShareAll,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(app_open);
  EXPECT_WIN32_ERROR_CODE(app_open.error, ERROR_ACCESS_DENIED);

  auto r_open = core::CreateWin32File(path, GENERIC_READ, core::kShareAll,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(r_open);
  auto bytes = core::ReadAllBytes(r_open.value->get());
  ASSERT_WIN32_OK(bytes);
  EXPECT_EQ(*bytes.value, "readonly_data");
  r_open.value->reset();

  auto wa_open =
      core::CreateWin32File(path, FILE_WRITE_ATTRIBUTES, core::kShareAll,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(wa_open);
  wa_open.value->reset();

  EXPECT_WIN32_TRUE(::SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL));
}

// Spec: [MS-FSA] 2.1.5.1 & 2.1.5.5 -- FILE_DELETE_ON_CLOSE removes on close,
// rejects READONLY files, and in raw NtCreateFile requires DELETE access.
TEST_F(CreateOpenTest, CreateFileDeleteOnCloseLifecycle) {
  // Win32 CREATE_ALWAYS | FILE_FLAG_DELETE_ON_CLOSE (Win32 auto-adds DELETE).
  {
    const std::wstring path = TestPath(L"doc_life.dat");
    auto h = core::CreateWin32File(path, GENERIC_WRITE, core::kShareAll,
                                   CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE);
    ASSERT_WIN32_OK(h);

    auto listing = core::ListDirectoryWin32(TempDir().Path());
    ASSERT_WIN32_OK(listing);
    EXPECT_NE(std::find(listing.value->begin(), listing.value->end(),
                        std::wstring(L"doc_life.dat")),
              listing.value->end());

    h.value->reset();
    EXPECT_WIN32_ERROR(::DeleteFileW(path.c_str()), ERROR_FILE_NOT_FOUND);
  }

  // OPEN_EXISTING | FILE_FLAG_DELETE_ON_CLOSE on READONLY file fails.
  {
    const std::wstring path = TestPath(L"doc_ro.dat");
    auto h = core::CreateWin32File(path, GENERIC_WRITE, 0, CREATE_ALWAYS,
                                   FILE_ATTRIBUTE_READONLY);
    ASSERT_WIN32_OK(h);
    h.value->reset();

    // DELETE-only access: a GENERIC_WRITE open of a READONLY file is denied
    // regardless of FILE_FLAG_DELETE_ON_CLOSE, so only a non-write open proves
    // that delete-on-close itself is rejected (STATUS_CANNOT_DELETE).
    auto fail_del = core::CreateWin32File(path, DELETE | FILE_READ_ATTRIBUTES,
                                          core::kShareAll, OPEN_EXISTING,
                                          FILE_FLAG_DELETE_ON_CLOSE);
    EXPECT_FALSE(fail_del);
    EXPECT_WIN32_ERROR_CODE(fail_del.error, ERROR_ACCESS_DENIED);

    // Also assert native STATUS_CANNOT_DELETE directly, since Win32 maps both
    // STATUS_ACCESS_DENIED and STATUS_CANNOT_DELETE to ERROR_ACCESS_DENIED.
    auto nt_fail_del = core::NtCreateFilePath(
        TestNtPath(L"doc_ro.dat"), DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileOpen,
        nt::kFileNonDirectoryFile | nt::kFileDeleteOnClose);
    EXPECT_FALSE(nt_fail_del);
    EXPECT_NT_STATUS(nt_fail_del.status, STATUS_CANNOT_DELETE);
    if (nt_fail_del) {
      nt_fail_del.value->reset();
    }

    // The same open without FILE_FLAG_DELETE_ON_CLOSE succeeds, so the denial
    // above is attributable to delete-on-close alone.
    auto plain_del = core::CreateWin32File(path, DELETE | FILE_READ_ATTRIBUTES,
                                           core::kShareAll, OPEN_EXISTING,
                                           FILE_ATTRIBUTE_NORMAL);
    EXPECT_WIN32_OK(plain_del);
    if (plain_del) {
      plain_del.value->reset();
    }

    ASSERT_WIN32_TRUE(
        ::SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL));
    EXPECT_WIN32_TRUE(::DeleteFileW(path.c_str()));
  }

  // Raw NtCreateFile(FILE_DELETE_ON_CLOSE) requires DELETE in DesiredAccess.
  {
    const std::wstring path = TestPath(L"nt_doc.dat");
    const std::wstring nt_path = TestNtPath(L"nt_doc.dat");

    auto no_delete = core::NtCreateFilePath(
        nt_path, FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
        core::kShareAll, nt::kFileCreate,
        nt::kFileDeleteOnClose | nt::kFileNonDirectoryFile);
    EXPECT_NT_STATUS(no_delete.status, STATUS_INVALID_PARAMETER);

    auto with_delete = core::NtCreateFilePath(
        nt_path, DELETE | FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
        core::kShareAll, nt::kFileCreate,
        nt::kFileDeleteOnClose | nt::kFileNonDirectoryFile);
    ASSERT_NT_STATUS(with_delete.status, STATUS_SUCCESS);
    EXPECT_NE(::GetFileAttributesW(path.c_str()), INVALID_FILE_ATTRIBUTES);

    with_delete.value->reset();
    EXPECT_TRUE(helpers::CheckFileNotFound(path));
  }
}

// Spec: [MS-FSA] 2.1.5.1 -- traversing a regular file as a parent directory
// fails ERROR_PATH_NOT_FOUND (NT: STATUS_OBJECT_PATH_NOT_FOUND).
TEST_F(CreateOpenTest, ParentIsRegularFileReturnsPathNotFound) {
  const std::wstring file_parent = TestPath(L"parent_file.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(file_parent, "not_a_dir"));

  const std::wstring child = TestPath(L"parent_file.dat\\child.dat");
  auto open_res = core::CreateWin32File(child, GENERIC_WRITE, 0, CREATE_NEW,
                                        FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(open_res);
  EXPECT_WIN32_ERROR_CODE(open_res.error, ERROR_PATH_NOT_FOUND);

  EXPECT_WIN32_ERROR(::CreateDirectoryW(child.c_str(), nullptr),
                     ERROR_PATH_NOT_FOUND);

  auto nt_res = core::NtCreateFilePath(
      TestNtPath(L"parent_file.dat\\child.dat"), GENERIC_WRITE | SYNCHRONIZE,
      FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileCreate,
      nt::kFileNonDirectoryFile);
  EXPECT_NT_STATUS(nt_res.status, STATUS_OBJECT_PATH_NOT_FOUND);
}

// Spec: WDK NtCreateFile / [MS-FSA] 2.1.5.1 -- OBJECT_ATTRIBUTES.RootDirectory
// creates and opens direct and nested children relative to a directory handle.
TEST_F(CreateOpenTest, NtCreateFileRelativeToDirectoryHandle) {
  const std::wstring dir = TestPath(L"rel_parent");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir.c_str(), nullptr));

  auto dir_h = core::NtCreateFilePath(
      TestNtPath(L"rel_parent"),
      FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_ADD_FILE |
          FILE_ADD_SUBDIRECTORY | SYNCHRONIZE,
      0, core::kShareAll, nt::kFileOpen,
      nt::kFileDirectoryFile | nt::kFileSynchronousIoNonalert);
  ASSERT_NT_STATUS(dir_h.status, STATUS_SUCCESS);

  constexpr ULONG kSyncFile =
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert;
  auto child_create =
      core::OpenRelative(dir_h.value->get(), L"child.dat",
                         GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE,
                         core::kShareAll, nt::kFileCreate, kSyncFile);
  ASSERT_NT_STATUS(child_create.status, STATUS_SUCCESS);
  EXPECT_EQ(child_create.information, nt::kFileCreated);
  ASSERT_WIN32_OK(
      core::WriteAllBytes(child_create.value->get(), "relative_io", 11));
  child_create.value->reset();

  auto child_open = core::OpenRelative(
      dir_h.value->get(), L"child.dat", GENERIC_READ | SYNCHRONIZE,
      core::kShareAll, nt::kFileOpen, kSyncFile);
  ASSERT_NT_STATUS(child_open.status, STATUS_SUCCESS);
  EXPECT_EQ(child_open.information, nt::kFileOpened);
  auto content = core::ReadAllBytes(child_open.value->get());
  ASSERT_WIN32_OK(content);
  EXPECT_EQ(*content.value, "relative_io");
  child_open.value->reset();

  // Nested relative subdirectory creation and child file creation.
  auto nested_dir = core::OpenRelative(
      dir_h.value->get(), L"nested", FILE_LIST_DIRECTORY | SYNCHRONIZE,
      core::kShareAll, nt::kFileCreate,
      nt::kFileDirectoryFile | nt::kFileSynchronousIoNonalert,
      FILE_ATTRIBUTE_DIRECTORY);
  ASSERT_NT_STATUS(nested_dir.status, STATUS_SUCCESS);
  EXPECT_EQ(nested_dir.information, nt::kFileCreated);
  nested_dir.value->reset();

  auto deep_file = core::OpenRelative(
      dir_h.value->get(), L"nested\\deep.dat", GENERIC_WRITE | SYNCHRONIZE,
      core::kShareAll, nt::kFileCreate, kSyncFile);
  ASSERT_NT_STATUS(deep_file.status, STATUS_SUCCESS);
  EXPECT_EQ(deep_file.information, nt::kFileCreated);
  ASSERT_WIN32_OK(core::WriteAllBytes(deep_file.value->get(), "deep", 4));
  deep_file.value->reset();
  dir_h.value->reset();

  auto verify =
      core::ReadFileContents(TestPath(L"rel_parent\\nested\\deep.dat"));
  ASSERT_WIN32_OK(verify);
  EXPECT_EQ(*verify.value, "deep");
}

// Spec: WDK NtCreateFile / [MS-FSA] 2.1.5.1 -- relative creates whose composed
// volume-relative path exceeds 65534 bytes (max even UNICODE_STRING.Length)
// fail with STATUS_OBJECT_NAME_INVALID, including the 65536/65538 boundary.
TEST_F(CreateOpenTest, NtCreateFileRelativePathOverMaxUnicodeStringRejected) {
  const std::wstring dir = TestPath(L"rel_overlong_parent");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir.c_str(), nullptr));

  auto dir_h = core::NtCreateFilePath(
      TestNtPath(L"rel_overlong_parent"),
      FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_ADD_FILE |
          FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      0, core::kShareAll, nt::kFileOpen,
      nt::kFileDirectoryFile | nt::kFileSynchronousIoNonalert);
  ASSERT_NT_STATUS(dir_h.status, STATUS_SUCCESS);

  // Keep every component at most 201 WCHARs (<= 255) with no trailing or
  // consecutive backslashes so rejection reflects total composed length.
  const auto make_leaf = [](size_t total_chars) {
    std::wstring leaf(total_chars, L'a');
    for (size_t i = 200u; i + 1u < total_chars; i += 201u) {
      leaf[i] = L'\\';
    }
    return leaf;
  };
  constexpr ULONG kSyncFile =
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert;

  // On every root (including UNC, where FileNameInformation prepends
  // \server\share), \rel_overlong_parent plus a 32766-WCHAR leaf exceeds
  // 65534 bytes.
  {
    const std::wstring leaf = make_leaf(nt::kMaxUnicodeStringChars);
    const auto res = core::OpenRelative(
        dir_h.value->get(), leaf, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        core::kShareAll, nt::kFileCreate, kSyncFile);
    EXPECT_NT_STATUS(res.status, STATUS_OBJECT_NAME_INVALID);
  }

  if (IsLocalVolume()) {
    const auto base_name =
        core::QueryFileNameInfo(dir_h.value->get(), /*normalized=*/false);
    ASSERT_NT_STATUS(base_name.status, STATUS_SUCCESS);
    const size_t base_chars = base_name.value->size();
    ASSERT_GE(base_chars, 2u);
    ASSERT_NE(base_name.value->back(), L'\\');
    ASSERT_LT(base_chars, nt::kMaxUnicodeStringChars);

    for (const size_t target_bytes : {size_t{65536u}, size_t{65538u}}) {
      SCOPED_TRACE(target_bytes);
      const size_t leaf_chars =
          (target_bytes / sizeof(wchar_t)) - base_chars - 1u;
      ASSERT_LE(leaf_chars, nt::kMaxUnicodeStringChars);
      const std::wstring leaf = make_leaf(leaf_chars);
      const auto res = core::OpenRelative(
          dir_h.value->get(), leaf, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
          core::kShareAll, nt::kFileCreate, kSyncFile);
      EXPECT_NT_STATUS(res.status, STATUS_OBJECT_NAME_INVALID);
    }
  }
}

// Spec: Win32 CreateFileW / [MS-FSA] 2.1.5.1.2.1 -- TRUNCATE_EXISTING fails
// with ERROR_ACCESS_DENIED on a READONLY file without modifying its contents.
TEST_F(CreateOpenTest, TruncateExistingOnReadOnlyFileFails) {
  const std::wstring path = TestPath(L"ro_trunc.dat");
  const std::string payload = "cannot_truncate_me";
  ASSERT_WIN32_OK(core::WriteFileContents(path, payload));
  ASSERT_WIN32_TRUE(
      ::SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_READONLY));

  auto trunc_res = core::CreateWin32File(
      path, GENERIC_WRITE, 0, TRUNCATE_EXISTING, FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(trunc_res);
  EXPECT_WIN32_ERROR_CODE(trunc_res.error, ERROR_ACCESS_DENIED);

  auto read_back = core::ReadFileContents(path);
  ASSERT_WIN32_OK(read_back);
  EXPECT_EQ(*read_back.value, payload);

  EXPECT_WIN32_TRUE(::SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL));
}

// Spec: [MS-FSA] 2.1.5.1.1 -- CREATE_NEW with FILE_ATTRIBUTE_READONLY allows
// writes on the initial creation handle while blocking subsequent write opens.
TEST_F(CreateOpenTest, CreateNewReadOnlyAllowsWriteOnCreationHandle) {
  const std::wstring path = TestPath(L"create_new_ro.dat");
  const std::string payload = "written_during_create";

  auto h =
      core::CreateWin32File(path, GENERIC_READ | GENERIC_WRITE, core::kShareAll,
                            CREATE_NEW, FILE_ATTRIBUTE_READONLY);
  ASSERT_WIN32_OK(h);
  ASSERT_WIN32_OK(
      core::WriteAllBytes(h.value->get(), payload.data(), payload.size()));
  h.value->reset();

  auto attrs = core::QueryWin32Attributes(path);
  ASSERT_WIN32_OK(attrs);
  EXPECT_NE(*attrs.value & FILE_ATTRIBUTE_READONLY, 0UL);

  auto read_back = core::ReadFileContents(path);
  ASSERT_WIN32_OK(read_back);
  EXPECT_EQ(*read_back.value, payload);

  auto reopen_write =
      core::CreateWin32File(path, GENERIC_WRITE, core::kShareAll, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(reopen_write);
  EXPECT_WIN32_ERROR_CODE(reopen_write.error, ERROR_ACCESS_DENIED);

  EXPECT_WIN32_TRUE(::SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL));
}

// Spec: [MS-FSA] 2.1.5.1 -- FILE_ATTRIBUTE_READONLY on a directory does not
// prevent creating, modifying, or deleting child files inside it (child rename
// is tested separately in ReadOnlyDirectoryAllowsChildRename).
TEST_F(CreateOpenTest, ReadOnlyDirectoryAllowsChildCreateModifyDelete) {
  const std::wstring dir = TestPath(L"ro_dir");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::SetFileAttributesW(dir.c_str(), FILE_ATTRIBUTE_READONLY));

  auto dir_attrs = core::QueryWin32Attributes(dir);
  ASSERT_WIN32_OK(dir_attrs);
  EXPECT_EQ(
      *dir_attrs.value & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY),
      DWORD{FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY});

  const std::wstring child = TestPath(L"ro_dir\\child.dat");

  auto h_create = core::CreateWin32File(child, GENERIC_WRITE, core::kShareAll,
                                        CREATE_NEW, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_create);
  ASSERT_WIN32_OK(core::WriteAllBytes(h_create.value->get(), "v1", 2));
  h_create.value->reset();

  auto h_mod = core::CreateWin32File(child, GENERIC_WRITE, core::kShareAll,
                                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_mod);
  ASSERT_WIN32_OK(core::WriteAllBytes(h_mod.value->get(), "v2_mod", 6));
  h_mod.value->reset();

  auto read_back = core::ReadFileContents(child);
  ASSERT_WIN32_OK(read_back);
  EXPECT_EQ(*read_back.value, "v2_mod");

  ASSERT_WIN32_TRUE(::DeleteFileW(child.c_str()));
  EXPECT_TRUE(helpers::CheckFileNotFound(child));
  ASSERT_WIN32_TRUE(::SetFileAttributesW(dir.c_str(), FILE_ATTRIBUTE_NORMAL));
  EXPECT_WIN32_TRUE(::RemoveDirectoryW(dir.c_str()));
}

// Spec: [MS-FSA] 2.1.5.1 -- FILE_ATTRIBUTE_READONLY on a directory does not
// prevent renaming child files inside it.
TEST_F(CreateOpenTest, ReadOnlyDirectoryAllowsChildRename) {
  const std::wstring dir = TestPath(L"ro_dir_ren");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::SetFileAttributesW(dir.c_str(), FILE_ATTRIBUTE_READONLY));

  const std::wstring child = TestPath(L"ro_dir_ren\\child.dat");
  const std::wstring renamed = TestPath(L"ro_dir_ren\\renamed.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(child, "v2_mod"));

  ASSERT_WIN32_TRUE(::MoveFileExW(child.c_str(), renamed.c_str(), 0));
  EXPECT_TRUE(helpers::CheckFileNotFound(child));
  EXPECT_TRUE(helpers::CheckFileContents(renamed, "v2_mod"));

  ASSERT_WIN32_TRUE(::DeleteFileW(renamed.c_str()));
  ASSERT_WIN32_TRUE(::SetFileAttributesW(dir.c_str(), FILE_ATTRIBUTE_NORMAL));
  EXPECT_WIN32_TRUE(::RemoveDirectoryW(dir.c_str()));
}

// Spec: Win32 CreateFileW / [MS-FSA] 2.1.5.1.2 -- desired_access=0 opens a
// metadata handle past share=0 locks and data-deny DACLs while blocking reads.
TEST_F(CreateOpenTest,
       ZeroDesiredAccessOpensMetadataThroughExclusiveAndDenyDacl) {
  REQUIRE_FS_CAPABILITY(FsCapability::kPersistentAcls);

  const std::wstring path = TestPath(L"zero_access.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "meta_payload"));

  // Part 1: Succeeds while H1 holds exclusive share=0.
  {
    auto h1 = core::CreateWin32File(path, GENERIC_READ | GENERIC_WRITE, 0,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h1);

    auto h_zero =
        core::CreateWin32File(path, 0, 0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h_zero);

    auto info = core::GetByHandleInfo(h_zero.value->get());
    ASSERT_WIN32_OK(info);
    EXPECT_EQ(core::FileSizeOf(*info.value), 12ULL);

    char buf[8]{};
    DWORD bytes_read = 0;
    EXPECT_WIN32_ERROR(
        ::ReadFile(h_zero.value->get(), buf, sizeof(buf), &bytes_read, nullptr),
        ERROR_ACCESS_DENIED);

    h_zero.value->reset();
    h1.value->reset();
  }

  // Part 2: Succeeds on a file whose DACL denies data read/write
  // (blocking GENERIC_READ) while permitting metadata/synchronize access.
  auto dacl_guard =
      core::ScopedDaclRestore::Arm(TestNtPath(L"zero_access.dat"));
  ASSERT_TRUE(dacl_guard.armed());

  // Deny FILE_READ_DATA|FILE_WRITE_DATA (0x3) so GENERIC_READ fails
  // ERROR_ACCESS_DENIED, while allowing FILE_READ_ATTRIBUTES|READ_CONTROL|
  // WRITE_DAC|SYNCHRONIZE (0x00160080) so CreateFileW(..., 0, ...) succeeds.
  ASSERT_WIN32_OK(
      core::SetFileSddl(path, DACL_SECURITY_INFORMATION,
                        L"D:P(D;;0x00000003;;;WD)(A;;0x00160080;;;WD)"));

  auto gr_fail = core::CreateWin32File(path, GENERIC_READ, core::kShareAll,
                                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(gr_fail);
  EXPECT_WIN32_ERROR_CODE(gr_fail.error, ERROR_ACCESS_DENIED);

  auto h_zero = core::CreateWin32File(path, 0, core::kShareAll, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_zero);

  auto info = core::GetByHandleInfo(h_zero.value->get());
  ASSERT_WIN32_OK(info);
  EXPECT_EQ(core::FileSizeOf(*info.value), 12ULL);
  h_zero.value->reset();

  auto reset_res =
      core::ResetDaclToFullControl(TestExtendedPath(L"zero_access.dat"), false);
  EXPECT_WIN32_OK(reset_res);
  if (reset_res) {
    dacl_guard.DisarmAndClose();
  }
}

// Spec: [MS-FSA] 2.1.5.1 / Win32 CreateFileW / native NtOpenFile -- native
// NtOpenFile with DesiredAccess == 0 is rejected with STATUS_ACCESS_DENIED on
// both the default DACL and a full-deny DACL (D:P(D;;FA;;;WD)), whereas Win32
// CreateFileW(..., 0, ...) (which ORs FILE_READ_ATTRIBUTES | SYNCHRONIZE, see
// ZeroDesiredAccessOpensMetadataThroughExclusiveAndDenyDacl) is denied with
// ERROR_ACCESS_DENIED under the full-deny DACL.
TEST_F(CreateOpenTest, NtZeroDesiredAccessRejectedOnDefaultAndDenyDacl) {
  REQUIRE_FS_CAPABILITY(FsCapability::kPersistentAcls);

  const std::wstring path = TestPath(L"nt_zero_access.dat");
  const std::wstring nt_path = TestNtPath(L"nt_zero_access.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "meta_payload"));

  auto h_nt_default =
      core::NtOpenFilePath(nt_path, /*desired_access=*/0, core::kShareAll,
                           nt::kFileNonDirectoryFile);
  EXPECT_FALSE(h_nt_default);
  EXPECT_NT_STATUS(h_nt_default.status, STATUS_ACCESS_DENIED);

  auto dacl_guard = core::ScopedDaclRestore::Arm(nt_path);
  ASSERT_TRUE(dacl_guard.armed());
  ASSERT_WIN32_OK(
      core::SetFileSddl(path, DACL_SECURITY_INFORMATION, L"D:P(D;;FA;;;WD)"));

  auto win32_zero = core::CreateWin32File(path, 0, core::kShareAll,
                                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(win32_zero);
  EXPECT_WIN32_ERROR_CODE(win32_zero.error, ERROR_ACCESS_DENIED);

  auto h_nt_deny =
      core::NtOpenFilePath(nt_path, /*desired_access=*/0, core::kShareAll,
                           nt::kFileNonDirectoryFile);
  EXPECT_FALSE(h_nt_deny);
  EXPECT_NT_STATUS(h_nt_deny.status, STATUS_ACCESS_DENIED);
  dacl_guard.RestoreNow();
}

// Spec: [MS-FSA] 2.1.5.1.2.1 & 2.1.5.12.1 / [MS-FSCC] 2.4.1 -- MAXIMUM_ALLOWED
// on a writable file resolves generic/MAXIMUM_ALLOWED bits, grants read, write,
// append, and attribute rights in FileAccessInformation, and permits writes.
TEST_F(CreateOpenTest, MaximumAllowedWritableFileGrantsReadWrite) {
  const std::wstring path = TestPath(L"max_allowed_rw.dat");
  const std::wstring nt_path = TestNtPath(L"max_allowed_rw.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "max_data"));

  constexpr ULONG kSyncFile =
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert;
  // FILE_SYNCHRONOUS_IO_NONALERT requires explicit SYNCHRONIZE.
  auto h_norm = core::NtCreateFilePath(nt_path, MAXIMUM_ALLOWED | SYNCHRONIZE,
                                       FILE_ATTRIBUTE_NORMAL, core::kShareAll,
                                       nt::kFileOpen, kSyncFile);
  ASSERT_NT_STATUS(h_norm.status, STATUS_SUCCESS);
  EXPECT_EQ(h_norm.information, nt::kFileOpened);

  auto access = helpers::QueryFileAccessMask(h_norm.value->get());
  ASSERT_NT_STATUS(access.status, STATUS_SUCCESS);
  constexpr ACCESS_MASK kUnresolvedMask = MAXIMUM_ALLOWED | GENERIC_READ |
                                          GENERIC_WRITE | GENERIC_EXECUTE |
                                          GENERIC_ALL;
  EXPECT_EQ(*access.value & kUnresolvedMask, 0UL);
  EXPECT_NE(*access.value & FILE_READ_DATA, 0UL);
  EXPECT_NE(*access.value & FILE_WRITE_DATA, 0UL);
  EXPECT_NE(*access.value & FILE_APPEND_DATA, 0UL);
  EXPECT_NE(*access.value & FILE_READ_ATTRIBUTES, 0UL);
  EXPECT_NE(*access.value & FILE_WRITE_ATTRIBUTES, 0UL);

  ASSERT_WIN32_OK(core::WriteAllBytes(h_norm.value->get(), "updated!", 8));
  h_norm.value->reset();
  EXPECT_TRUE(helpers::CheckFileContents(path, "updated!"));
}

// Spec: [MS-FSA] 2.1.5.1.2.1 & 2.1.5.12.1 / [MS-FSCC] 2.4.1 -- MAXIMUM_ALLOWED
// on a READONLY file grants read and attribute rights while stripping
// FILE_WRITE_DATA and FILE_APPEND_DATA in FileAccessInformation.
TEST_F(CreateOpenTest,
       MaximumAllowedGrantsEffectiveAccessAndQueriesFileAccessInfo) {
  const std::wstring path = TestPath(L"max_allowed.dat");
  const std::wstring nt_path = TestNtPath(L"max_allowed.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "updated!"));
  ASSERT_WIN32_TRUE(
      ::SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_READONLY));

  constexpr ULONG kSyncFile =
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert;
  {
    auto h_ro = core::NtCreateFilePath(nt_path, MAXIMUM_ALLOWED | SYNCHRONIZE,
                                       FILE_ATTRIBUTE_NORMAL, core::kShareAll,
                                       nt::kFileOpen, kSyncFile);
    ASSERT_NT_STATUS(h_ro.status, STATUS_SUCCESS);

    auto access = helpers::QueryFileAccessMask(h_ro.value->get());
    ASSERT_NT_STATUS(access.status, STATUS_SUCCESS);
    EXPECT_NE(*access.value & FILE_READ_DATA, 0UL);
    EXPECT_NE(*access.value & FILE_READ_ATTRIBUTES, 0UL);
    EXPECT_NE(*access.value & FILE_WRITE_ATTRIBUTES, 0UL);
    EXPECT_EQ(*access.value & FILE_WRITE_DATA, 0UL);
    EXPECT_EQ(*access.value & FILE_APPEND_DATA, 0UL);

    auto read_res = core::ReadAllBytes(h_ro.value->get());
    ASSERT_WIN32_OK(read_res);
    EXPECT_EQ(*read_res.value, "updated!");

    DWORD written = 0;
    EXPECT_WIN32_ERROR(
        ::WriteFile(h_ro.value->get(), "x", 1, &written, nullptr),
        ERROR_ACCESS_DENIED);
    h_ro.value->reset();
  }

  EXPECT_TRUE(helpers::CheckFileContents(path, "updated!"));
  EXPECT_WIN32_TRUE(::SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL));
}

// Spec: [MS-FSA] 2.1.5.1.2.1 / Win32 CreateFileMappingW -- MAXIMUM_ALLOWED on a
// FILE_ATTRIBUTE_READONLY file strips write data access so PAGE_READWRITE
// mapping fails with ERROR_ACCESS_DENIED while a peer FILE_READ_DATA open
// omitting FILE_SHARE_WRITE succeeds (#1424).
TEST_F(CreateOpenTest,
       MaximumAllowedReadOnlyRejectsWritableMappingAndNarrowsShare) {
  const std::wstring path = TestPath(L"max_allowed_ro_map.dat");
  const std::wstring nt_path = TestNtPath(L"max_allowed_ro_map.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "readonly-payload"));
  ASSERT_WIN32_TRUE(
      ::SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_READONLY));

  constexpr ULONG kSyncFile =
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert;
  {
    auto h_ro = core::NtCreateFilePath(nt_path, MAXIMUM_ALLOWED | SYNCHRONIZE,
                                       FILE_ATTRIBUTE_NORMAL, core::kShareAll,
                                       nt::kFileOpen, kSyncFile);
    ASSERT_NT_STATUS(h_ro.status, STATUS_SUCCESS);

    core::UniqueHandle rw_map(::CreateFileMappingW(
        h_ro.value->get(), nullptr, PAGE_READWRITE, 0, 0, nullptr));
    EXPECT_FALSE(rw_map.valid());
    if (!rw_map.valid()) {
      EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_ACCESS_DENIED));
    }

    core::UniqueHandle ro_map(::CreateFileMappingW(
        h_ro.value->get(), nullptr, PAGE_READONLY, 0, 0, nullptr));
    EXPECT_TRUE(ro_map.valid());

    auto peer = core::CreateWin32File(path, FILE_READ_DATA,
                                      FILE_SHARE_READ | FILE_SHARE_DELETE,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    EXPECT_WIN32_OK(peer);
  }

  EXPECT_WIN32_TRUE(::SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL));
}

// Spec: Win32 CreateFileW / [MS-FSA] 2.1.5.1.2.1 -- SeBackupPrivilege combined
// with FILE_FLAG_BACKUP_SEMANTICS bypasses a read-deny DACL on an open.
TEST_F(CreateOpenTest, BackupPrivilegeBypassesDenyDacl) {
  REQUIRE_FS_CAPABILITY(FsCapability::kPersistentAcls);
  REQUIRE_ADMIN();
  REQUIRE_PRIVILEGE(SE_BACKUP_NAME);

  const std::wstring path = TestPath(L"backup_deny.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "backup_secret_payload"));
  auto dacl_guard =
      core::ScopedDaclRestore::Arm(TestNtPath(L"backup_deny.dat"));
  ASSERT_TRUE(dacl_guard.armed());
  ASSERT_WIN32_OK(
      core::SetFileSddl(path, DACL_SECURITY_INFORMATION, L"D:P(D;;GR;;;WD)"));

  // Without SeBackupPrivilege enabled, GENERIC_READ must be denied both without
  // and with FILE_FLAG_BACKUP_SEMANTICS.
  {
    core::ScopedPrivilege no_backup_priv(SE_BACKUP_NAME, /*enable=*/false);
    ASSERT_TRUE(no_backup_priv.active())
        << core::FormatWin32Error(no_backup_priv.error());

    auto denied = core::CreateWin32File(path, GENERIC_READ, core::kShareAll,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    EXPECT_FALSE(denied);
    EXPECT_WIN32_ERROR_CODE(denied.error, ERROR_ACCESS_DENIED);

    auto denied_flag_only =
        core::CreateWin32File(path, GENERIC_READ, core::kShareAll,
                              OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    EXPECT_FALSE(denied_flag_only);
    EXPECT_WIN32_ERROR_CODE(denied_flag_only.error, ERROR_ACCESS_DENIED);
  }

  // With SeBackupPrivilege enabled, omitting FILE_FLAG_BACKUP_SEMANTICS still
  // fails, while passing FILE_FLAG_BACKUP_SEMANTICS bypasses the deny DACL.
  core::ScopedPrivilege backup_priv(SE_BACKUP_NAME, /*enable=*/true);
  ASSERT_TRUE(backup_priv.active())
      << core::FormatWin32Error(backup_priv.error());

  auto denied_priv_only =
      core::CreateWin32File(path, GENERIC_READ, core::kShareAll, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(denied_priv_only);
  EXPECT_WIN32_ERROR_CODE(denied_priv_only.error, ERROR_ACCESS_DENIED);

  auto h_backup =
      core::CreateWin32File(path, GENERIC_READ, core::kShareAll, OPEN_EXISTING,
                            FILE_FLAG_BACKUP_SEMANTICS);
  ASSERT_WIN32_OK(h_backup);

  auto data = core::ReadAllBytes(h_backup.value->get());
  ASSERT_WIN32_OK(data);
  EXPECT_EQ(*data.value, "backup_secret_payload");
  h_backup.value->reset();
  backup_priv.Restore();

  auto reset_res =
      core::ResetDaclToFullControl(TestExtendedPath(L"backup_deny.dat"), false);
  EXPECT_WIN32_OK(reset_res);
  if (reset_res) {
    dacl_guard.DisarmAndClose();
  }
}

// Spec: Win32 CreateFileW / [MS-FSA] 2.1.5.1.2.1 -- SeRestorePrivilege with
// FILE_FLAG_BACKUP_SEMANTICS bypasses a write-deny DACL for data/attr writes.
TEST_F(CreateOpenTest, RestorePrivilegeBypassesWriteDenyDacl) {
  REQUIRE_FS_CAPABILITY(FsCapability::kPersistentAcls);
  REQUIRE_PRIVILEGE(SE_RESTORE_NAME);

  const std::wstring path = TestPath(L"restore_deny.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "before_restore"));
  auto dacl_guard =
      core::ScopedDaclRestore::Arm(TestNtPath(L"restore_deny.dat"));
  ASSERT_TRUE(dacl_guard.armed());

  // Deny FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA |
  // FILE_WRITE_ATTRIBUTES (0x00000116) to Everyone while allowing
  // FILE_GENERIC_READ | WRITE_DAC (0x00160089) so CreateFileW's implicit
  // FILE_READ_ATTRIBUTES | SYNCHRONIZE and read-back verification succeed.
  ASSERT_WIN32_OK(
      core::SetFileSddl(path, DACL_SECURITY_INFORMATION,
                        L"D:P(D;;0x00000116;;;WD)(A;;0x00160089;;;WD)"));

  constexpr DWORD kRestoreWriteAccess =
      FILE_WRITE_DATA | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE;

  // Without SeRestorePrivilege enabled, write opens must be denied both without
  // and with FILE_FLAG_BACKUP_SEMANTICS.
  {
    core::ScopedPrivilege no_restore_priv(SE_RESTORE_NAME, /*enable=*/false);
    ASSERT_TRUE(no_restore_priv.active())
        << core::FormatWin32Error(no_restore_priv.error());

    auto denied = core::CreateWin32File(path, GENERIC_WRITE, core::kShareAll,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    EXPECT_FALSE(denied);
    EXPECT_WIN32_ERROR_CODE(denied.error, ERROR_ACCESS_DENIED);

    auto denied_flag_only =
        core::CreateWin32File(path, kRestoreWriteAccess, core::kShareAll,
                              OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    EXPECT_FALSE(denied_flag_only);
    EXPECT_WIN32_ERROR_CODE(denied_flag_only.error, ERROR_ACCESS_DENIED);
  }

  // With SeRestorePrivilege enabled, omitting FILE_FLAG_BACKUP_SEMANTICS still
  // fails, while passing FILE_FLAG_BACKUP_SEMANTICS bypasses the deny DACL.
  core::ScopedPrivilege restore_priv(SE_RESTORE_NAME, /*enable=*/true);
  ASSERT_TRUE(restore_priv.active())
      << core::FormatWin32Error(restore_priv.error());

  auto denied_priv_only =
      core::CreateWin32File(path, kRestoreWriteAccess, core::kShareAll,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(denied_priv_only);
  EXPECT_WIN32_ERROR_CODE(denied_priv_only.error, ERROR_ACCESS_DENIED);

  auto h_restore =
      core::CreateWin32File(path, kRestoreWriteAccess, core::kShareAll,
                            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  ASSERT_WIN32_OK(h_restore);

  constexpr const char kUpdatedPayload[] = "after_restore_write!";
  auto write_res = core::WriteAllBytes(h_restore.value->get(), kUpdatedPayload,
                                       sizeof(kUpdatedPayload) - 1);
  ASSERT_WIN32_OK(write_res);

  // Also verify attribute writes succeed through the SeRestorePrivilege handle.
  nt::FileBasicInfo set_hidden{};
  set_hidden.file_attributes = FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_HIDDEN;
  ASSERT_NT_STATUS(
      core::SetBasicInfo(h_restore.value->get(), set_hidden).status,
      STATUS_SUCCESS);
  auto attrs_hidden = core::QueryWin32Attributes(path);
  ASSERT_WIN32_OK(attrs_hidden);
  EXPECT_NE(*attrs_hidden.value & FILE_ATTRIBUTE_HIDDEN, 0UL);
  nt::FileBasicInfo clear_hidden{};
  clear_hidden.file_attributes = FILE_ATTRIBUTE_ARCHIVE;
  ASSERT_NT_STATUS(
      core::SetBasicInfo(h_restore.value->get(), clear_hidden).status,
      STATUS_SUCCESS);

  h_restore.value->reset();
  restore_priv.Restore();

  auto read_back = core::ReadFileContents(path);
  ASSERT_WIN32_OK(read_back);
  EXPECT_EQ(*read_back.value, kUpdatedPayload);

  auto reset_res = core::ResetDaclToFullControl(
      TestExtendedPath(L"restore_deny.dat"), false);
  EXPECT_WIN32_OK(reset_res);
  if (reset_res) {
    dacl_guard.DisarmAndClose();
  }
}

// Spec: Win32 DuplicateHandle / [MS-FSA] 2.1.5.1.2.2 -- a duplicated handle
// references the same open, so the share_mode=0 reservation survives closing
// the original handle and is released only when the last duplicate closes.
TEST_F(CreateOpenTest, DuplicateHandlePreservesShareLock) {
  const std::wstring path = TestPath(L"dup_share.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "dup_payload"));

  auto h1 = core::CreateWin32File(path, GENERIC_READ | GENERIC_WRITE, 0,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h1);

  core::UniqueHandle h_dup;
  ASSERT_WIN32_TRUE(::DuplicateHandle(::GetCurrentProcess(), h1.value->get(),
                                      ::GetCurrentProcess(), h_dup.put(), 0,
                                      FALSE, DUPLICATE_SAME_ACCESS));
  ASSERT_TRUE(h_dup.valid());

  // Close original handle; duplicate must still hold the exclusive share
  // lock.
  h1.value->reset();

  auto blocked = core::CreateWin32File(path, GENERIC_READ, core::kShareAll,
                                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(blocked);
  EXPECT_WIN32_ERROR_CODE(blocked.error, ERROR_SHARING_VIOLATION);

  auto data = core::ReadAllBytes(h_dup.get());
  ASSERT_WIN32_OK(data);
  EXPECT_EQ(*data.value, "dup_payload");

  h_dup.reset();

  auto unblocked = core::CreateWin32File(path, GENERIC_READ, core::kShareAll,
                                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(unblocked);
}

// Spec: Win32 ReOpenFile / [MS-FSA] 2.1.5.1 -- ReOpenFile opens the file
// behind an existing read-only handle with upgraded read/write access.
TEST_F(CreateOpenTest, ReOpenFileUpgradesAccess) {
  const std::wstring path = TestPath(L"reopen_plain.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "before_reopen"));

  auto h_orig = core::CreateWin32File(path, GENERIC_READ, core::kShareAll,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_orig);

  ::SetLastError(ERROR_SUCCESS);
  core::UniqueHandle h_reopened(::ReOpenFile(
      h_orig.value->get(), GENERIC_READ | GENERIC_WRITE, core::kShareAll, 0));
  const DWORD reopen_err = ::GetLastError();
  ASSERT_TRUE(h_reopened.valid()) << core::FormatWin32Error(reopen_err);

  ASSERT_WIN32_OK(core::WriteAllBytes(h_reopened.get(), "after_reopen!", 13));
  h_reopened.reset();
  h_orig.value->reset();

  EXPECT_TRUE(helpers::CheckFileContents(path, "after_reopen!"));
}

// Spec: Win32 ReOpenFile / [MS-FSA] 2.1.5.1 -- ReOpenFile opens the file
// behind an existing handle (not its original name), so it yields a handle
// with upgraded access even after the file was renamed.
TEST_F(CreateOpenTest, ReOpenFileUpgradesAccessAfterRename) {
  const std::wstring orig = TestPath(L"reopen_orig.dat");
  const std::wstring moved = TestPath(L"reopen_moved.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(orig, "before_reopen"));

  auto h_orig = core::CreateWin32File(orig, GENERIC_READ, core::kShareAll,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_orig);

  ASSERT_WIN32_TRUE(::MoveFileExW(orig.c_str(), moved.c_str(), 0));

  ::SetLastError(ERROR_SUCCESS);
  core::UniqueHandle h_reopened(::ReOpenFile(
      h_orig.value->get(), GENERIC_READ | GENERIC_WRITE, core::kShareAll, 0));
  const DWORD reopen_err = ::GetLastError();
  ASSERT_TRUE(h_reopened.valid()) << core::FormatWin32Error(reopen_err);

  ASSERT_WIN32_OK(core::WriteAllBytes(h_reopened.get(), "after_reopen!", 13));
  h_reopened.reset();
  h_orig.value->reset();

  EXPECT_TRUE(helpers::CheckFileNotFound(orig));
  EXPECT_TRUE(helpers::CheckFileContents(moved, "after_reopen!"));
}

// Spec: WDK NtCreateFile / [MS-FSA] 2.1.5.1 -- FILE_DIRECTORY_FILE combined
// with FILE_NON_DIRECTORY_FILE is rejected with STATUS_INVALID_PARAMETER
// before any file is created.
TEST_F(CreateOpenTest, DirectoryAndNonDirectoryOptionsAreMutuallyExclusive) {
  auto bad_opts = core::NtCreateFilePath(
      TestNtPath(L"mut_excl.dat"), GENERIC_READ | SYNCHRONIZE,
      FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileOpenIf,
      nt::kFileDirectoryFile | nt::kFileNonDirectoryFile);
  EXPECT_NT_STATUS(bad_opts.status, STATUS_INVALID_PARAMETER);
  EXPECT_TRUE(helpers::CheckFileNotFound(TestPath(L"mut_excl.dat")));
}

}  // namespace fstest
