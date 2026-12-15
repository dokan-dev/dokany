// SPDX-License-Identifier: MIT

#include "assertions.h"
#include "domain_fixtures.h"
#include "domain_helpers.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/os_info.h"
#include "fstest/core/security.h"
#include "fstest/core/status.h"
#include "fstest/suite/register_suites.h"
#include "fstest/suite/test_fixture.h"

#include <cstdint>
#include <ios>
#include <sstream>
#include <string>

namespace fstest {
namespace {

::testing::AssertionResult CheckFileSize(const std::wstring &path,
                                         int64_t expected_size) {
  auto info = core::QueryInfoByPath(path, /*backup_semantics=*/true);
  if (!info) {
    return ::testing::AssertionFailure()
           << "Failed to query info for '" << core::WideToUtf8(path)
           << "': " << core::FormatWin32Error(info.error);
  }
  const int64_t actual = static_cast<int64_t>(core::FileSizeOf(*info.value));
  if (actual != expected_size) {
    return ::testing::AssertionFailure()
           << "File size mismatch for '" << core::WideToUtf8(path)
           << "': actual=" << actual << ", expected=" << expected_size;
  }
  return ::testing::AssertionSuccess();
}

::testing::AssertionResult CheckPolicyAttributes(const std::wstring &path,
                                                 DWORD expected_attrs) {
  auto attrs = core::QueryWin32Attributes(path);
  if (!attrs) {
    return ::testing::AssertionFailure()
           << "Failed to query attributes for '" << core::WideToUtf8(path)
           << "': " << core::FormatWin32Error(attrs.error);
  }
  const DWORD actual = MaskPolicyAttributes(*attrs.value);
  if (actual != expected_attrs) {
    std::ostringstream oss;
    oss << "Policy-masked attributes mismatch for '" << core::WideToUtf8(path)
        << "': actual=0x" << std::hex << std::uppercase << actual
        << ", expected=0x" << expected_attrs;
    return ::testing::AssertionFailure() << oss.str();
  }
  return ::testing::AssertionSuccess();
}

void VerifyOverwriteAndSupersedeOfMappedFileFail(const std::wstring &path,
                                                 const std::wstring &nt_path,
                                                 DWORD open_access,
                                                 DWORD fl_protect,
                                                 DWORD map_access) {
  constexpr ULONG kSyncFile =
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert;
  const std::string payload(8192, 'M');

  ASSERT_WIN32_OK(core::WriteFileContents(path, payload));

  // Declaration order: the view unmaps before the section handle closes.
  core::UniqueHandle mapping;
  core::UniqueViewOfFile view;
  {
    auto h_map = core::CreateWin32File(path, open_access, core::kShareAll,
                                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h_map);
    ::SetLastError(ERROR_SUCCESS);
    mapping.reset(::CreateFileMappingW(h_map.value->get(), nullptr, fl_protect,
                                       0, 0, nullptr));
    const DWORD map_err = ::GetLastError();
    ASSERT_TRUE(mapping.valid()) << core::FormatWin32Error(map_err);
    ::SetLastError(ERROR_SUCCESS);
    view.reset(::MapViewOfFile(mapping.get(), map_access, 0, 0, 0));
    const DWORD view_err = ::GetLastError();
    ASSERT_TRUE(view) << core::FormatWin32Error(view_err);
  }

  // The view is intentionally never dereferenced after this point: if a
  // filesystem wrongly truncates the file, touching it would fault.
  auto create_always =
      core::CreateWin32File(path, GENERIC_WRITE, core::kShareAll, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(create_always);
  EXPECT_WIN32_ERROR_CODE(create_always.error, ERROR_USER_MAPPED_FILE);
  if (create_always) {
    create_always.value->reset();
  }

  auto truncate =
      core::CreateWin32File(path, GENERIC_WRITE, core::kShareAll,
                            TRUNCATE_EXISTING, FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(truncate);
  EXPECT_WIN32_ERROR_CODE(truncate.error, ERROR_USER_MAPPED_FILE);
  if (truncate) {
    truncate.value->reset();
  }

  auto supersede = core::NtCreateFilePath(
      nt_path, DELETE | FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
      core::kShareAll, nt::kFileSupersede, kSyncFile);
  EXPECT_NT_STATUS(supersede.status, STATUS_USER_MAPPED_FILE);
  if (supersede) {
    supersede.value->reset();
  }

  view.reset();
  mapping.reset();

  EXPECT_TRUE(helpers::CheckFileContents(path, payload));

  auto after_unmap =
      core::CreateWin32FileEx(path, GENERIC_WRITE, core::kShareAll,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(after_unmap);
  EXPECT_WIN32_ERROR_CODE(after_unmap.last_error, ERROR_ALREADY_EXISTS);
  after_unmap.handle.reset();
  EXPECT_TRUE(CheckFileSize(path, 0));
}

}  // namespace

void ForceLink_CreateOpen() {}

// Spec: Win32 CreateFileW / [MS-FSA] 2.1.5.1.1-2.1.5.1.2 -- CREATE_NEW creates
// absent files (ERROR_SUCCESS) and rejects existing ones (ERROR_FILE_EXISTS).
TEST_F(CreateOpenTest, CreateNewSucceedsAndRejectsExisting) {
  const std::wstring path = TestPath(L"create_new.dat");

  auto first = core::CreateWin32FileEx(path, GENERIC_WRITE, 0, CREATE_NEW,
                                       FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(first);
  EXPECT_WIN32_ERROR_CODE(first.last_error, ERROR_SUCCESS);
  first.handle.reset();

  auto second = core::CreateWin32FileEx(path, GENERIC_WRITE, 0, CREATE_NEW,
                                        FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(second.handle.valid());
  EXPECT_WIN32_ERROR_CODE(second.last_error, ERROR_FILE_EXISTS);

  EXPECT_WIN32_TRUE(::DeleteFileW(path.c_str()));
  EXPECT_WIN32_ERROR(::DeleteFileW(path.c_str()), ERROR_FILE_NOT_FOUND);
}

// Spec: Win32 CreateFileW -- CREATE_ALWAYS returns ERROR_SUCCESS on first
// creation and ERROR_ALREADY_EXISTS when overwriting an existing file.
TEST_F(CreateOpenTest, CreateAlwaysSetsAlreadyExistsLastError) {
  const std::wstring path = TestPath(L"create_always.dat");

  auto first = core::CreateWin32FileEx(path, GENERIC_WRITE, 0, CREATE_ALWAYS,
                                       FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(first);
  EXPECT_WIN32_ERROR_CODE(first.last_error, ERROR_SUCCESS);
  first.handle.reset();

  auto second = core::CreateWin32FileEx(path, GENERIC_WRITE, 0, CREATE_ALWAYS,
                                        FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(second);
  EXPECT_WIN32_ERROR_CODE(second.last_error, ERROR_ALREADY_EXISTS);
  second.handle.reset();

  auto third = core::CreateWin32FileEx(path, GENERIC_WRITE, 0, CREATE_ALWAYS,
                                       FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(third);
  EXPECT_WIN32_ERROR_CODE(third.last_error, ERROR_ALREADY_EXISTS);
  third.handle.reset();

  EXPECT_WIN32_TRUE(::DeleteFileW(path.c_str()));
}

// Spec: Win32 CreateFileW -- OPEN_ALWAYS creates an absent file with
// ERROR_SUCCESS and opens an existing file with ERROR_ALREADY_EXISTS.
TEST_F(CreateOpenTest, OpenAlwaysCreatesAndOpensWithAlreadyExists) {
  const std::wstring path = TestPath(L"open_always.dat");

  auto first = core::CreateWin32FileEx(path, GENERIC_WRITE, 0, OPEN_ALWAYS,
                                       FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(first);
  EXPECT_WIN32_ERROR_CODE(first.last_error, ERROR_SUCCESS);
  first.handle.reset();

  auto second = core::CreateWin32FileEx(path, GENERIC_WRITE, 0, OPEN_ALWAYS,
                                        FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(second);
  EXPECT_WIN32_ERROR_CODE(second.last_error, ERROR_ALREADY_EXISTS);
  second.handle.reset();

  EXPECT_WIN32_TRUE(::DeleteFileW(path.c_str()));
}

// Spec: Win32 CreateFileW / [MS-FSA] 2.1.5.1 -- OPEN_EXISTING fails
// ERROR_FILE_NOT_FOUND when absent and succeeds (ERROR_SUCCESS) when present.
TEST_F(CreateOpenTest, OpenExistingNotFoundAndExisting) {
  const std::wstring path = TestPath(L"open_existing.dat");

  auto missing = core::CreateWin32FileEx(path, GENERIC_WRITE, 0, OPEN_EXISTING,
                                         FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(missing.handle.valid());
  EXPECT_WIN32_ERROR_CODE(missing.last_error, ERROR_FILE_NOT_FOUND);

  auto created = core::CreateWin32FileEx(path, GENERIC_WRITE, 0, CREATE_ALWAYS,
                                         FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(created);
  created.handle.reset();

  auto existing = core::CreateWin32FileEx(path, GENERIC_WRITE, 0, OPEN_EXISTING,
                                          FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(existing);
  EXPECT_WIN32_ERROR_CODE(existing.last_error, ERROR_SUCCESS);
  existing.handle.reset();

  EXPECT_WIN32_TRUE(::DeleteFileW(path.c_str()));
}

// Spec: Win32 CreateFileW -- TRUNCATE_EXISTING fails if absent, requires
// GENERIC_WRITE (else ERROR_INVALID_PARAMETER), and truncates existing data.
TEST_F(CreateOpenTest, TruncateExistingRequiresWriteAndTruncates) {
  const std::wstring path = TestPath(L"truncate_existing.dat");

  auto missing = core::CreateWin32FileEx(
      path, GENERIC_WRITE, 0, TRUNCATE_EXISTING, FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(missing.handle.valid());
  EXPECT_WIN32_ERROR_CODE(missing.last_error, ERROR_FILE_NOT_FOUND);

  const std::string payload(42, 'A');
  auto write_res = core::WriteFileContents(path, payload);
  ASSERT_WIN32_OK(write_res);
  EXPECT_TRUE(CheckFileSize(path, 42));

  // TRUNCATE_EXISTING requires GENERIC_WRITE in Win32.
  auto ro_trunc =
      core::CreateWin32FileEx(path, GENERIC_READ, 0, TRUNCATE_EXISTING, 0);
  EXPECT_FALSE(ro_trunc.handle.valid());
  EXPECT_WIN32_ERROR_CODE(ro_trunc.last_error, ERROR_INVALID_PARAMETER);
  EXPECT_TRUE(CheckFileSize(path, 42));

  auto rw_trunc =
      core::CreateWin32FileEx(path, GENERIC_WRITE, 0, TRUNCATE_EXISTING, 0);
  ASSERT_WIN32_OK(rw_trunc);
  EXPECT_WIN32_ERROR_CODE(rw_trunc.last_error, ERROR_SUCCESS);
  rw_trunc.handle.reset();

  EXPECT_TRUE(CheckFileSize(path, 0));

  EXPECT_WIN32_TRUE(::DeleteFileW(path.c_str()));
}

// Spec: Win32 CreateFileW & CreateDirectoryW / [MS-FSA] 2.1.5.1 -- creating a
// file or directory under a missing parent fails with ERROR_PATH_NOT_FOUND.
TEST_F(CreateOpenTest, CreateInMissingParentReturnsPathNotFound) {
  const std::wstring missing_child = TestPath(L"missing_parent\\child.dat");

  auto file_res = core::CreateWin32FileEx(missing_child, GENERIC_WRITE, 0,
                                          CREATE_NEW, FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(file_res.handle.valid());
  EXPECT_WIN32_ERROR_CODE(file_res.last_error, ERROR_PATH_NOT_FOUND);

  EXPECT_WIN32_ERROR(::CreateDirectoryW(missing_child.c_str(), nullptr),
                     ERROR_PATH_NOT_FOUND);
}

// Spec: [MS-FSA] 2.1.5.1.1-2.1.5.1.2 -- CREATE_ALWAYS sets ARCHIVE plus
// requested READONLY/SYSTEM/HIDDEN attributes and rejects overwriting READONLY.
TEST_F(CreateOpenTest, CreateAlwaysAttributesAndReadOnlySystemHidden) {
  const std::wstring path = TestPath(L"create_attrs.dat");

  // CREATE_ALWAYS + FILE_ATTRIBUTE_NORMAL -> ARCHIVE (0x20).
  auto h1 = core::CreateWin32File(path, GENERIC_WRITE, 0, CREATE_ALWAYS,
                                  FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h1);
  h1.value->reset();
  EXPECT_TRUE(CheckPolicyAttributes(path, DWORD{FILE_ATTRIBUTE_ARCHIVE}));

  // Overwriting a normal file with CREATE_ALWAYS + READONLY succeeds -> 0x21.
  auto h2 = core::CreateWin32File(path, GENERIC_WRITE, 0, CREATE_ALWAYS,
                                  FILE_ATTRIBUTE_READONLY);
  ASSERT_WIN32_OK(h2);
  h2.value->reset();
  EXPECT_TRUE(CheckPolicyAttributes(
      path, DWORD{FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_READONLY}));

  // Overwriting an already-READONLY file with CREATE_ALWAYS fails
  // ACCESS_DENIED.
  auto h2_fail = core::CreateWin32File(path, GENERIC_WRITE, 0, CREATE_ALWAYS,
                                       FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(h2_fail);
  EXPECT_WIN32_ERROR_CODE(h2_fail.error, ERROR_ACCESS_DENIED);

  ASSERT_WIN32_TRUE(::SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL));

  // CREATE_ALWAYS + SYSTEM -> 0x24.
  auto h3 = core::CreateWin32File(path, GENERIC_WRITE, 0, CREATE_ALWAYS,
                                  FILE_ATTRIBUTE_SYSTEM);
  ASSERT_WIN32_OK(h3);
  h3.value->reset();
  EXPECT_TRUE(CheckPolicyAttributes(
      path, DWORD{FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_SYSTEM}));

  ASSERT_WIN32_TRUE(::SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL));

  // CREATE_ALWAYS + HIDDEN -> 0x22.
  auto h4 = core::CreateWin32File(path, GENERIC_WRITE, 0, CREATE_ALWAYS,
                                  FILE_ATTRIBUTE_HIDDEN);
  ASSERT_WIN32_OK(h4);
  h4.value->reset();
  EXPECT_TRUE(CheckPolicyAttributes(
      path, DWORD{FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_HIDDEN}));

  EXPECT_WIN32_TRUE(::DeleteFileW(path.c_str()));
}

// Spec: [MS-FSA] 2.1.5.1.2 -- CREATE_ALWAYS fails ERROR_ACCESS_DENIED when an
// existing HIDDEN or SYSTEM attribute is omitted, but succeeds when matched.
TEST_F(CreateOpenTest, CreateAlwaysRejectsHiddenOrSystemMismatch) {
  struct AttrCase {
    const wchar_t *name;
    DWORD protected_attr;
  };
  constexpr AttrCase kCases[] = {
      {L"hidden_target.dat", FILE_ATTRIBUTE_HIDDEN},
      {L"system_target.dat", FILE_ATTRIBUTE_SYSTEM},
  };

  for (const auto &c : kCases) {
    SCOPED_TRACE(core::WideToUtf8(c.name));
    const std::wstring path = TestPath(c.name);
    auto created = core::CreateWin32File(path, GENERIC_WRITE, 0, CREATE_ALWAYS,
                                         c.protected_attr);
    ASSERT_WIN32_OK(created);
    created.value->reset();

    auto mismatch =
        core::CreateWin32File(path, GENERIC_WRITE, 0, CREATE_ALWAYS, 0);
    EXPECT_FALSE(mismatch);
    EXPECT_WIN32_ERROR_CODE(mismatch.error, ERROR_ACCESS_DENIED);

    auto open_ok =
        core::CreateWin32File(path, GENERIC_WRITE, 0, OPEN_EXISTING, 0);
    ASSERT_WIN32_OK(open_ok);
    open_ok.value->reset();

    auto match = core::CreateWin32FileEx(path, GENERIC_WRITE, 0, CREATE_ALWAYS,
                                         c.protected_attr);
    ASSERT_WIN32_OK(match);
    EXPECT_WIN32_ERROR_CODE(match.last_error, ERROR_ALREADY_EXISTS);
    match.handle.reset();

    EXPECT_WIN32_TRUE(::DeleteFileW(path.c_str()));
  }
}

// Spec: Win32 CreateDirectoryW / [MS-FSA] 2.1.5.1.1 -- CreateDirectoryW rejects
// existing files or directories with ERROR_ALREADY_EXISTS and sets DIRECTORY.
TEST_F(CreateOpenTest, CreateDirectoryCollisionsAndBasicAttributes) {
  const std::wstring file_path = TestPath(L"collide_file.dat");
  auto created_file = core::CreateWin32File(file_path, GENERIC_WRITE, 0,
                                            CREATE_NEW, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(created_file);
  created_file.value->reset();

  EXPECT_WIN32_ERROR(::CreateDirectoryW(file_path.c_str(), nullptr),
                     ERROR_ALREADY_EXISTS);
  ASSERT_WIN32_TRUE(::DeleteFileW(file_path.c_str()));

  const std::wstring dir_path = TestPath(L"basic_dir");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir_path.c_str(), nullptr));
  EXPECT_WIN32_ERROR(::CreateDirectoryW(dir_path.c_str(), nullptr),
                     ERROR_ALREADY_EXISTS);

  EXPECT_TRUE(CheckPolicyAttributes(dir_path, DWORD{FILE_ATTRIBUTE_DIRECTORY}));

  auto dir_h =
      core::CreateWin32File(dir_path, FILE_READ_ATTRIBUTES, core::kShareAll,
                            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  ASSERT_WIN32_OK(dir_h);
  auto bhfi = core::GetByHandleInfo(dir_h.value->get());
  ASSERT_WIN32_OK(bhfi);
  EXPECT_EQ(MaskPolicyAttributes(bhfi.value->dwFileAttributes),
            DWORD{FILE_ATTRIBUTE_DIRECTORY});
  dir_h.value->reset();

  EXPECT_WIN32_TRUE(::RemoveDirectoryW(dir_path.c_str()));
}

// Spec: Win32 CreateFileW / [MS-FSA] 2.1.5.1.2 -- OPEN_ALWAYS and OPEN_EXISTING
// preserve existing file data, whereas CREATE_ALWAYS truncates to 0 bytes.
TEST_F(CreateOpenTest, CreateAlwaysVsOpenDispositionsTruncation) {
  const std::wstring path = TestPath(L"disp_trunc.dat");
  const std::string payload(42, 'Z');
  auto write_res = core::WriteFileContents(path, payload);
  ASSERT_WIN32_OK(write_res);

  auto open_always = core::CreateWin32FileEx(
      path, GENERIC_WRITE, 0, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(open_always);
  EXPECT_WIN32_ERROR_CODE(open_always.last_error, ERROR_ALREADY_EXISTS);
  open_always.handle.reset();
  EXPECT_TRUE(CheckFileSize(path, 42));

  auto open_existing = core::CreateWin32FileEx(
      path, GENERIC_WRITE, 0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(open_existing);
  open_existing.handle.reset();
  EXPECT_TRUE(CheckFileSize(path, 42));

  EXPECT_TRUE(helpers::CheckFileContents(path, payload));

  auto create_always = core::CreateWin32FileEx(
      path, GENERIC_WRITE, 0, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(create_always);
  EXPECT_WIN32_ERROR_CODE(create_always.last_error, ERROR_ALREADY_EXISTS);
  create_always.handle.reset();
  EXPECT_TRUE(CheckFileSize(path, 0));

  EXPECT_WIN32_TRUE(::DeleteFileW(path.c_str()));
}

// Spec: [MS-FSA] 2.1.5.1.2.2 -- an open GENERIC_WRITE handle with
// FILE_SHARE_READ enforces symmetric share checks for read and delete opens.
TEST_F(CreateOpenTest, ShareModeWriteHandleConflicts) {
  const std::wstring path = TestPath(L"share_write.dat");

  auto h1 = core::CreateWin32File(path, GENERIC_WRITE, FILE_SHARE_READ,
                                  CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h1);

  auto c1 = core::CreateWin32File(path, GENERIC_READ, FILE_SHARE_READ,
                                  OPEN_EXISTING, 0);
  EXPECT_FALSE(c1);
  EXPECT_WIN32_ERROR_CODE(c1.error, ERROR_SHARING_VIOLATION);

  auto ok_read = core::CreateWin32File(path, GENERIC_READ, FILE_SHARE_WRITE,
                                       OPEN_EXISTING, 0);
  ASSERT_WIN32_OK(ok_read);
  ok_read.value->reset();

  auto c2 =
      core::CreateWin32File(path, DELETE, FILE_SHARE_DELETE, OPEN_EXISTING, 0);
  EXPECT_FALSE(c2);
  EXPECT_WIN32_ERROR_CODE(c2.error, ERROR_SHARING_VIOLATION);

  auto c3 =
      core::CreateWin32File(path, DELETE, FILE_SHARE_WRITE, OPEN_EXISTING, 0);
  EXPECT_FALSE(c3);
  EXPECT_WIN32_ERROR_CODE(c3.error, ERROR_SHARING_VIOLATION);

  h1.value->reset();
  EXPECT_WIN32_TRUE(::DeleteFileW(path.c_str()));
}

// Spec: [MS-FSA] 2.1.5.1.2.2 -- an open GENERIC_READ handle with
// FILE_SHARE_WRITE allows only FILE_SHARE_READ writers and blocks DELETE opens.
TEST_F(CreateOpenTest, ShareModeReadHandleConflicts) {
  const std::wstring path = TestPath(L"share_read.dat");
  auto init = core::WriteFileContents(path, "seed");
  ASSERT_WIN32_OK(init);

  auto h1 = core::CreateWin32File(path, GENERIC_READ, FILE_SHARE_WRITE,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h1);

  auto c1 = core::CreateWin32File(path, GENERIC_WRITE, FILE_SHARE_WRITE,
                                  OPEN_EXISTING, 0);
  EXPECT_FALSE(c1);
  EXPECT_WIN32_ERROR_CODE(c1.error, ERROR_SHARING_VIOLATION);

  auto ok_write = core::CreateWin32File(path, GENERIC_WRITE, FILE_SHARE_READ,
                                        OPEN_EXISTING, 0);
  ASSERT_WIN32_OK(ok_write);
  ok_write.value->reset();

  auto c2 =
      core::CreateWin32File(path, DELETE, FILE_SHARE_DELETE, OPEN_EXISTING, 0);
  EXPECT_FALSE(c2);
  EXPECT_WIN32_ERROR_CODE(c2.error, ERROR_SHARING_VIOLATION);

  auto c3 =
      core::CreateWin32File(path, DELETE, FILE_SHARE_WRITE, OPEN_EXISTING, 0);
  EXPECT_FALSE(c3);
  EXPECT_WIN32_ERROR_CODE(c3.error, ERROR_SHARING_VIOLATION);

  h1.value->reset();
  EXPECT_WIN32_TRUE(::DeleteFileW(path.c_str()));
}

// Spec: [MS-FSA] 2.1.5.1.2.2 -- an open DELETE handle with FILE_SHARE_DELETE
// allows concurrent DELETE/FILE_SHARE_DELETE opens and rejects conflicts.
TEST_F(CreateOpenTest, ShareModeDeleteHandleConflicts) {
  const std::wstring path = TestPath(L"share_delete.dat");
  auto init = core::WriteFileContents(path, "seed");
  ASSERT_WIN32_OK(init);

  auto h1 = core::CreateWin32File(path, DELETE, FILE_SHARE_DELETE,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h1);

  auto c1 = core::CreateWin32File(path, GENERIC_WRITE, FILE_SHARE_DELETE,
                                  OPEN_EXISTING, 0);
  EXPECT_FALSE(c1);
  EXPECT_WIN32_ERROR_CODE(c1.error, ERROR_SHARING_VIOLATION);

  auto c2 =
      core::CreateWin32File(path, DELETE, FILE_SHARE_WRITE, OPEN_EXISTING, 0);
  EXPECT_FALSE(c2);
  EXPECT_WIN32_ERROR_CODE(c2.error, ERROR_SHARING_VIOLATION);

  auto ok_del =
      core::CreateWin32File(path, DELETE, FILE_SHARE_DELETE, OPEN_EXISTING, 0);
  ASSERT_WIN32_OK(ok_del);
  ok_del.value->reset();

  h1.value->reset();
  EXPECT_WIN32_TRUE(::DeleteFileW(path.c_str()));
}

// Spec: [MS-FSA] 2.1.5.1.2.2 -- opening a directory with share_mode=0 blocks
// a second conflicting directory open with ERROR_SHARING_VIOLATION.
TEST_F(CreateOpenTest, ShareModeDirectoryExclusiveOpen) {
  const std::wstring dir = TestPath(L"share_dir");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir.c_str(), nullptr));

  auto h1 = core::CreateWin32File(dir, GENERIC_READ, 0, OPEN_EXISTING,
                                  FILE_FLAG_BACKUP_SEMANTICS);
  ASSERT_WIN32_OK(h1);

  auto h2 = core::CreateWin32File(dir, GENERIC_READ, 0, OPEN_EXISTING,
                                  FILE_FLAG_BACKUP_SEMANTICS);
  EXPECT_FALSE(h2);
  EXPECT_WIN32_ERROR_CODE(h2.error, ERROR_SHARING_VIOLATION);

  h1.value->reset();
  EXPECT_WIN32_TRUE(::RemoveDirectoryW(dir.c_str()));
}

// Spec: WDK NtCreateFile / [MS-FSA] 2.1.5.1 -- verifies all six NT create
// dispositions and exact IoStatus.Information values on absent/existing files.
TEST_F(CreateOpenTest, NtCreateFileAllSixDispositionsAndIoStatus) {
  constexpr ULONG kSyncFile =
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert;

  // FILE_CREATE: absent -> FILE_CREATED; existing -> NAME_COLLISION.
  {
    const std::wstring nt_path = TestNtPath(L"nt_disp_create.dat");
    auto r1 = core::NtCreateFilePath(nt_path, GENERIC_WRITE | SYNCHRONIZE,
                                     FILE_ATTRIBUTE_NORMAL, core::kShareAll,
                                     nt::kFileCreate, kSyncFile);
    ASSERT_NT_STATUS(r1.status, STATUS_SUCCESS);
    EXPECT_EQ(r1.information, nt::kFileCreated);
    r1.value->reset();

    auto r2 = core::NtCreateFilePath(nt_path, GENERIC_WRITE | SYNCHRONIZE,
                                     FILE_ATTRIBUTE_NORMAL, core::kShareAll,
                                     nt::kFileCreate, kSyncFile);
    EXPECT_NT_STATUS(r2.status, STATUS_OBJECT_NAME_COLLISION);
  }

  // FILE_OPEN: absent -> NAME_NOT_FOUND; existing -> FILE_OPENED.
  {
    const std::wstring path = TestPath(L"nt_disp_open.dat");
    const std::wstring nt_path = TestNtPath(L"nt_disp_open.dat");
    auto r1 = core::NtCreateFilePath(nt_path, GENERIC_READ | SYNCHRONIZE,
                                     FILE_ATTRIBUTE_NORMAL, core::kShareAll,
                                     nt::kFileOpen, kSyncFile);
    EXPECT_NT_STATUS(r1.status, STATUS_OBJECT_NAME_NOT_FOUND);

    ASSERT_WIN32_OK(core::WriteFileContents(path, "open_data"));
    auto r2 = core::NtCreateFilePath(nt_path, GENERIC_READ | SYNCHRONIZE,
                                     FILE_ATTRIBUTE_NORMAL, core::kShareAll,
                                     nt::kFileOpen, kSyncFile);
    ASSERT_NT_STATUS(r2.status, STATUS_SUCCESS);
    EXPECT_EQ(r2.information, nt::kFileOpened);
    r2.value->reset();
  }

  // FILE_OPEN_IF: absent -> FILE_CREATED; existing -> FILE_OPENED (keeps data).
  {
    const std::wstring path = TestPath(L"nt_disp_open_if.dat");
    const std::wstring nt_path = TestNtPath(L"nt_disp_open_if.dat");
    auto r1 = core::NtCreateFilePath(nt_path, GENERIC_WRITE | SYNCHRONIZE,
                                     FILE_ATTRIBUTE_NORMAL, core::kShareAll,
                                     nt::kFileOpenIf, kSyncFile);
    ASSERT_NT_STATUS(r1.status, STATUS_SUCCESS);
    EXPECT_EQ(r1.information, nt::kFileCreated);
    ASSERT_WIN32_OK(core::WriteAllBytes(r1.value->get(), "keep_me", 7));
    r1.value->reset();

    auto r2 = core::NtCreateFilePath(
        nt_path, GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE,
        FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileOpenIf, kSyncFile);
    ASSERT_NT_STATUS(r2.status, STATUS_SUCCESS);
    EXPECT_EQ(r2.information, nt::kFileOpened);
    auto content = core::ReadAllBytes(r2.value->get());
    ASSERT_WIN32_OK(content);
    EXPECT_EQ(*content.value, "keep_me");
    r2.value->reset();
    EXPECT_WIN32_TRUE(::DeleteFileW(path.c_str()));
  }

  // FILE_OVERWRITE: absent -> NAME_NOT_FOUND; existing -> FILE_OVERWRITTEN.
  {
    const std::wstring path = TestPath(L"nt_disp_overwrite.dat");
    const std::wstring nt_path = TestNtPath(L"nt_disp_overwrite.dat");
    auto r1 = core::NtCreateFilePath(nt_path, FILE_WRITE_DATA | SYNCHRONIZE,
                                     FILE_ATTRIBUTE_NORMAL, core::kShareAll,
                                     nt::kFileOverwrite, kSyncFile);
    EXPECT_NT_STATUS(r1.status, STATUS_OBJECT_NAME_NOT_FOUND);

    ASSERT_WIN32_OK(core::WriteFileContents(path, "truncate_me"));
    auto r2 = core::NtCreateFilePath(nt_path, FILE_WRITE_DATA | SYNCHRONIZE,
                                     FILE_ATTRIBUTE_NORMAL, core::kShareAll,
                                     nt::kFileOverwrite, kSyncFile);
    ASSERT_NT_STATUS(r2.status, STATUS_SUCCESS);
    EXPECT_EQ(r2.information, nt::kFileOverwritten);
    r2.value->reset();
    EXPECT_TRUE(CheckFileSize(path, 0));
  }

  // FILE_OVERWRITE_IF: absent -> FILE_CREATED; existing -> FILE_OVERWRITTEN.
  {
    const std::wstring path = TestPath(L"nt_disp_overwrite_if.dat");
    const std::wstring nt_path = TestNtPath(L"nt_disp_overwrite_if.dat");
    auto r1 = core::NtCreateFilePath(nt_path, FILE_WRITE_DATA | SYNCHRONIZE,
                                     FILE_ATTRIBUTE_NORMAL, core::kShareAll,
                                     nt::kFileOverwriteIf, kSyncFile);
    ASSERT_NT_STATUS(r1.status, STATUS_SUCCESS);
    EXPECT_EQ(r1.information, nt::kFileCreated);
    ASSERT_WIN32_OK(core::WriteAllBytes(r1.value->get(), "old_bytes", 9));
    r1.value->reset();

    auto r2 = core::NtCreateFilePath(nt_path, FILE_WRITE_DATA | SYNCHRONIZE,
                                     FILE_ATTRIBUTE_NORMAL, core::kShareAll,
                                     nt::kFileOverwriteIf, kSyncFile);
    ASSERT_NT_STATUS(r2.status, STATUS_SUCCESS);
    EXPECT_EQ(r2.information, nt::kFileOverwritten);
    r2.value->reset();
    EXPECT_TRUE(CheckFileSize(path, 0));
  }

  // FILE_SUPERSEDE: absent -> FILE_CREATED; existing -> FILE_SUPERSEDED.
  {
    const std::wstring path = TestPath(L"nt_disp_supersede.dat");
    const std::wstring nt_path = TestNtPath(L"nt_disp_supersede.dat");
    auto r1 = core::NtCreateFilePath(
        nt_path, DELETE | FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
        core::kShareAll, nt::kFileSupersede, kSyncFile);
    ASSERT_NT_STATUS(r1.status, STATUS_SUCCESS);
    EXPECT_EQ(r1.information, nt::kFileCreated);
    ASSERT_WIN32_OK(core::WriteAllBytes(r1.value->get(), "supersede_me", 12));
    r1.value->reset();

    auto r2 = core::NtCreateFilePath(
        nt_path, DELETE | FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
        core::kShareAll, nt::kFileSupersede, kSyncFile);
    ASSERT_NT_STATUS(r2.status, STATUS_SUCCESS);
    EXPECT_EQ(r2.information, nt::kFileSuperseded);
    r2.value->reset();
    EXPECT_TRUE(CheckFileSize(path, 0));
  }
}

// Spec: WDK NtCreateFile / [MS-FSA] 2.1.5.1.1-2.1.5.1.2 -- supplying an
// initial AllocationSize on FILE_CREATE, FILE_OVERWRITE_IF, and FILE_SUPERSEDE
// preallocates >= requested bytes while leaving EndOfFile at 0.
TEST_F(CreateOpenTest, NtCreateFileInitialAllocationSize) {
  constexpr ULONG kSyncFile =
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert;
  constexpr int64_t kInitialAlloc = 65536;
  LARGE_INTEGER alloc_size{};
  alloc_size.QuadPart = kInitialAlloc;

  // FILE_CREATE with initial AllocationSize on an absent file.
  const std::wstring path = TestPath(L"nt_initial_alloc.dat");
  const std::wstring nt_path = TestNtPath(L"nt_initial_alloc.dat");
  {
    auto h = core::NtCreateFilePath(
        nt_path, FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileCreate, kSyncFile,
        /*root_directory=*/nullptr, /*ea_buffer=*/nullptr, /*ea_length=*/0,
        &alloc_size);
    ASSERT_NT_STATUS(h.status, STATUS_SUCCESS);
    EXPECT_EQ(h.information, nt::kFileCreated);

    // Query while the handle is still open (NTFS trims excess preallocation on
    // cleanup).
    auto std_info = core::QueryStandardInfo(h.value->get());
    ASSERT_NT_STATUS(std_info.status, STATUS_SUCCESS);
    EXPECT_GE(std_info.value->allocation_size.QuadPart, kInitialAlloc);
    EXPECT_EQ(std_info.value->end_of_file.QuadPart, 0);
  }

  // FILE_OVERWRITE_IF with initial AllocationSize on an existing populated
  // file truncates EOF to 0 and preallocates >= 65536 bytes.
  ASSERT_WIN32_OK(core::WriteFileContents(path, "before_overwrite_if"));
  {
    auto h = core::NtCreateFilePath(
        nt_path, FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileOverwriteIf, kSyncFile,
        /*root_directory=*/nullptr, /*ea_buffer=*/nullptr, /*ea_length=*/0,
        &alloc_size);
    ASSERT_NT_STATUS(h.status, STATUS_SUCCESS);
    EXPECT_EQ(h.information, nt::kFileOverwritten);

    auto std_info = core::QueryStandardInfo(h.value->get());
    ASSERT_NT_STATUS(std_info.status, STATUS_SUCCESS);
    EXPECT_GE(std_info.value->allocation_size.QuadPart, kInitialAlloc);
    EXPECT_EQ(std_info.value->end_of_file.QuadPart, 0);
  }

  // FILE_SUPERSEDE with initial AllocationSize on an existing populated file
  // supersedes EOF to 0 and preallocates >= 65536 bytes.
  ASSERT_WIN32_OK(core::WriteFileContents(path, "before_supersede"));
  {
    auto h = core::NtCreateFilePath(
        nt_path, DELETE | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileSupersede, kSyncFile,
        /*root_directory=*/nullptr, /*ea_buffer=*/nullptr, /*ea_length=*/0,
        &alloc_size);
    ASSERT_NT_STATUS(h.status, STATUS_SUCCESS);
    EXPECT_EQ(h.information, nt::kFileSuperseded);

    auto std_info = core::QueryStandardInfo(h.value->get());
    ASSERT_NT_STATUS(std_info.status, STATUS_SUCCESS);
    EXPECT_GE(std_info.value->allocation_size.QuadPart, kInitialAlloc);
    EXPECT_EQ(std_info.value->end_of_file.QuadPart, 0);
  }
}

// Spec: [MS-FSA] 2.1.5.1.2 -- FILE_SUPERSEDE of an existing file is a
// delete-and-recreate, so it conflicts with an open that does not grant
// FILE_SHARE_DELETE (STATUS_SHARING_VIOLATION), whereas FILE_OVERWRITE_IF only
// needs FILE_SHARE_WRITE.
TEST_F(CreateOpenTest, NtSupersedeRequiresDeleteSharingUnlikeOverwriteIf) {
  constexpr ULONG kSyncFile =
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert;

  const std::wstring path = TestPath(L"sup_vs_ovr_share.dat");
  const std::wstring nt_path = TestNtPath(L"sup_vs_ovr_share.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "initial_payload"));

  auto h_reader = core::CreateWin32File(path, GENERIC_READ, FILE_SHARE_WRITE,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_reader);

  auto sup_res = core::NtCreateFilePath(
      nt_path, FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
      FILE_SHARE_READ | FILE_SHARE_WRITE, nt::kFileSupersede, kSyncFile);
  EXPECT_NT_STATUS(sup_res.status, STATUS_SHARING_VIOLATION);
  if (sup_res) {
    sup_res.value->reset();
  }
  auto rd = core::ReadAllBytes(h_reader.value->get());
  ASSERT_WIN32_OK(rd);
  EXPECT_EQ(*rd.value, "initial_payload");

  auto ovr_res = core::NtCreateFilePath(
      nt_path, FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
      FILE_SHARE_READ | FILE_SHARE_WRITE, nt::kFileOverwriteIf, kSyncFile);
  ASSERT_NT_STATUS(ovr_res.status, STATUS_SUCCESS);
  EXPECT_EQ(ovr_res.information, nt::kFileOverwritten);
  ovr_res.value->reset();
  h_reader.value->reset();
  EXPECT_TRUE(CheckFileSize(path, 0));
}

// Spec: [MS-FSA] 2.1.5.1.2 -- FILE_OVERWRITE_IF and FILE_SUPERSEDE of an
// existing file truncate it to 0 bytes, set ARCHIVE, and report distinct
// IoStatus.Information values (FILE_OVERWRITTEN vs. FILE_SUPERSEDED):
// FILE_OVERWRITE_IF OR-merges existing non-protected attributes with requested
// ones, whereas FILE_SUPERSEDE replaces them with ARCHIVE plus requested flags.
//
// Starts with FILE_ATTRIBUTE_OFFLINE (and supersedes to TEMPORARY) rather than
// clearing TEMPORARY via FILE_SUPERSEDE because NTFS clears TEMPORARY on disk
// ($STANDARD_INFORMATION / $I30) on FILE_SUPERSEDE while leaving the cached
// in-memory SCB temporary state until delayed-close FCB teardown.
TEST_F(CreateOpenTest, NtSupersedeAndOverwriteIfMergeAttributes) {
  constexpr ULONG kSyncFile =
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert;

  const std::wstring path = TestPath(L"sup_vs_ovr_attrs.dat");
  const std::wstring nt_path = TestNtPath(L"sup_vs_ovr_attrs.dat");

  auto init = core::CreateWin32File(path, GENERIC_WRITE, core::kShareAll,
                                    CREATE_NEW, FILE_ATTRIBUTE_OFFLINE);
  ASSERT_WIN32_OK(init);
  ASSERT_WIN32_OK(core::WriteAllBytes(init.value->get(), "offline_data", 12));
  init.value->reset();

  EXPECT_TRUE(CheckPolicyAttributes(
      path, DWORD{FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_OFFLINE}));

  auto ovr_keep = core::NtCreateFilePath(nt_path, FILE_WRITE_DATA | SYNCHRONIZE,
                                         FILE_ATTRIBUTE_NORMAL, core::kShareAll,
                                         nt::kFileOverwriteIf, kSyncFile);
  ASSERT_NT_STATUS(ovr_keep.status, STATUS_SUCCESS);
  EXPECT_EQ(ovr_keep.information, nt::kFileOverwritten);
  ovr_keep.value->reset();

  EXPECT_TRUE(CheckFileSize(path, 0));
  EXPECT_TRUE(CheckPolicyAttributes(
      path, DWORD{FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_OFFLINE}));

  ASSERT_WIN32_OK(
      core::WriteFileContents(path, "reseeded", FILE_ATTRIBUTE_NORMAL));

  // FILE_SUPERSEDE replaces non-protected attributes (clearing OFFLINE and
  // applying ARCHIVE | TEMPORARY).
  auto sup = core::NtCreateFilePath(
      nt_path, DELETE | FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_TEMPORARY,
      core::kShareAll, nt::kFileSupersede, kSyncFile);
  ASSERT_NT_STATUS(sup.status, STATUS_SUCCESS);
  EXPECT_EQ(sup.information, nt::kFileSuperseded);
  sup.value->reset();

  EXPECT_TRUE(CheckFileSize(path, 0));
  EXPECT_TRUE(CheckPolicyAttributes(
      path, DWORD{FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_TEMPORARY}));

  ASSERT_WIN32_OK(
      core::WriteFileContents(path, "reseeded2", FILE_ATTRIBUTE_NORMAL));

  // FILE_OVERWRITE_IF OR-merges newly requested OFFLINE with existing
  // TEMPORARY.
  auto ovr_merge = core::NtCreateFilePath(
      nt_path, FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_OFFLINE,
      core::kShareAll, nt::kFileOverwriteIf, kSyncFile);
  ASSERT_NT_STATUS(ovr_merge.status, STATUS_SUCCESS);
  EXPECT_EQ(ovr_merge.information, nt::kFileOverwritten);
  ovr_merge.value->reset();

  EXPECT_TRUE(CheckFileSize(path, 0));
  EXPECT_TRUE(CheckPolicyAttributes(
      path, DWORD{FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_TEMPORARY |
                  FILE_ATTRIBUTE_OFFLINE}));
}

// Spec: [MS-FSA] 2.1.5.1.2 -- when DELETE is denied in the DACL and the parent
// lacks FILE_DELETE_CHILD, FILE_SUPERSEDE fails STATUS_ACCESS_DENIED while
// FILE_OVERWRITE_IF succeeds with FILE_WRITE_DATA.
TEST_F(CreateOpenTest, NtSupersedeVsOverwriteDaclAccess) {
  REQUIRE_FS_CAPABILITY(FsCapability::kPersistentAcls);

  constexpr ULONG kSyncFile =
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert;

  const std::wstring sub = TestPath(L"sup_acl_sub");
  const std::wstring target = TestPath(L"sup_acl_sub\\target.dat");
  const std::wstring nt_target = TestNtPath(L"sup_acl_sub\\target.dat");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(sub.c_str(), nullptr));
  auto sub_dacl_guard =
      core::ScopedDaclRestore::Arm(TestNtPath(L"sup_acl_sub"));
  ASSERT_TRUE(sub_dacl_guard.armed());
  ASSERT_WIN32_OK(core::WriteFileContents(target, "acl_payload"));
  auto target_dacl_guard = core::ScopedDaclRestore::Arm(nt_target);
  ASSERT_TRUE(target_dacl_guard.armed());

  // 0x001601BF grants all standard file/dir read+write+traverse+attr+WRITE_DAC
  // rights EXCEPT DELETE (0x10000) and FILE_DELETE_CHILD (0x40).
  ASSERT_WIN32_OK(core::SetFileSddl(sub, DACL_SECURITY_INFORMATION,
                                    L"D:P(A;;0x001601BF;;;WD)"));
  ASSERT_WIN32_OK(core::SetFileSddl(target, DACL_SECURITY_INFORMATION,
                                    L"D:P(D;;SD;;;WD)(A;;0x001601BF;;;WD)"));

  auto sup_denied = core::NtCreateFilePath(
      nt_target, FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
      core::kShareAll, nt::kFileSupersede, kSyncFile);
  EXPECT_NT_STATUS(sup_denied.status, STATUS_ACCESS_DENIED);
  if (sup_denied) {
    sup_denied.value->reset();
  }
  EXPECT_TRUE(helpers::CheckFileContents(target, "acl_payload"));

  auto ovr_allowed = core::NtCreateFilePath(
      nt_target, FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
      core::kShareAll, nt::kFileOverwriteIf, kSyncFile);
  ASSERT_NT_STATUS(ovr_allowed.status, STATUS_SUCCESS);
  EXPECT_EQ(ovr_allowed.information, nt::kFileOverwritten);
  ovr_allowed.value->reset();
  EXPECT_TRUE(CheckFileSize(target, 0));

  auto reset_target =
      core::SetFileSddl(target, DACL_SECURITY_INFORMATION, L"D:P(A;;FA;;;WD)");
  EXPECT_WIN32_OK(reset_target);
  if (reset_target) {
    target_dacl_guard.DisarmAndClose();
  }
  auto reset_sub =
      core::SetFileSddl(sub, DACL_SECURITY_INFORMATION, L"D:P(A;;FA;;;WD)");
  EXPECT_WIN32_OK(reset_sub);
  if (reset_sub) {
    sub_dacl_guard.DisarmAndClose();
  }
}

// Spec: [MS-FSA] 2.1.5.1.2 -- FILE_OVERWRITE_IF and FILE_SUPERSEDE return
// STATUS_ACCESS_DENIED on HIDDEN/SYSTEM mismatch and succeed when matched.
TEST_F(CreateOpenTest, NtSupersedeAndOverwriteRejectHiddenOrSystemMismatch) {
  constexpr ULONG kSyncFile =
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert;

  for (const DWORD protected_attr :
       {DWORD{FILE_ATTRIBUTE_HIDDEN}, DWORD{FILE_ATTRIBUTE_SYSTEM}}) {
    const std::wstring rel = (protected_attr == FILE_ATTRIBUTE_HIDDEN)
                                 ? L"sup_hidden.dat"
                                 : L"sup_system.dat";
    const std::wstring path = TestPath(rel);
    const std::wstring nt_path = TestNtPath(rel);

    ASSERT_WIN32_OK(core::WriteFileContents(path, "protected", protected_attr));

    auto ovr_bad = core::NtCreateFilePath(
        nt_path, FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
        core::kShareAll, nt::kFileOverwriteIf, kSyncFile);
    EXPECT_NT_STATUS(ovr_bad.status, STATUS_ACCESS_DENIED);
    if (ovr_bad) {
      ovr_bad.value->reset();
    }

    auto sup_bad = core::NtCreateFilePath(
        nt_path, DELETE | FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
        core::kShareAll, nt::kFileSupersede, kSyncFile);
    EXPECT_NT_STATUS(sup_bad.status, STATUS_ACCESS_DENIED);
    if (sup_bad) {
      sup_bad.value->reset();
    }

    EXPECT_TRUE(helpers::CheckFileContents(path, "protected"));

    auto ovr_ok = core::NtCreateFilePath(nt_path, FILE_WRITE_DATA | SYNCHRONIZE,
                                         protected_attr, core::kShareAll,
                                         nt::kFileOverwriteIf, kSyncFile);
    ASSERT_NT_STATUS(ovr_ok.status, STATUS_SUCCESS);
    EXPECT_EQ(ovr_ok.information, nt::kFileOverwritten);
    EXPECT_TRUE(CheckFileSize(path, 0));
    ASSERT_WIN32_OK(core::WriteAllBytes(ovr_ok.value->get(), "reseed", 6));
    ovr_ok.value->reset();

    auto sup_ok = core::NtCreateFilePath(
        nt_path, DELETE | FILE_WRITE_DATA | SYNCHRONIZE, protected_attr,
        core::kShareAll, nt::kFileSupersede, kSyncFile);
    ASSERT_NT_STATUS(sup_ok.status, STATUS_SUCCESS);
    EXPECT_EQ(sup_ok.information, nt::kFileSuperseded);
    sup_ok.value->reset();

    EXPECT_TRUE(CheckFileSize(path, 0));
    EXPECT_TRUE(CheckPolicyAttributes(
        path, DWORD{FILE_ATTRIBUTE_ARCHIVE | protected_attr}));
  }
}

// Spec: [MS-FSA] 2.1.5.1.2 & 2.1.5.1.2.1 -- FILE_SUPERSEDE synthesizes DELETE
// rather than FILE_WRITE_DATA, so it supersedes an existing
// FILE_ATTRIBUTE_READONLY file when DesiredAccess requests no data-write rights
// (replacing attributes with ARCHIVE plus requested flags), whereas requesting
// data-write access (FILE_WRITE_DATA / GENERIC_WRITE), FILE_OVERWRITE*, or
// omitting existing HIDDEN/SYSTEM attributes fails STATUS_ACCESS_DENIED.
TEST_F(CreateOpenTest, NtSupersedeOnReadOnlyFileSemantics) {
  constexpr ULONG kSyncFile =
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert;

  const std::wstring path = TestPath(L"sup_ro.dat");
  const std::wstring nt_path = TestNtPath(L"sup_ro.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "readonly_payload"));
  ASSERT_WIN32_TRUE(
      ::SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_READONLY));

  struct DeniedCase {
    const char *label;
    ACCESS_MASK access;
    ULONG req_attrs;
    ULONG disposition;
  };
  constexpr DeniedCase kDeniedCases[] = {
      {"FILE_OVERWRITE + FILE_WRITE_DATA", FILE_WRITE_DATA | SYNCHRONIZE,
       FILE_ATTRIBUTE_NORMAL, nt::kFileOverwrite},
      {"FILE_OVERWRITE + DELETE only", DELETE | SYNCHRONIZE,
       FILE_ATTRIBUTE_NORMAL, nt::kFileOverwrite},
      {"FILE_OVERWRITE_IF + FILE_WRITE_DATA", FILE_WRITE_DATA | SYNCHRONIZE,
       FILE_ATTRIBUTE_NORMAL, nt::kFileOverwriteIf},
      {"FILE_OVERWRITE_IF + DELETE only", DELETE | SYNCHRONIZE,
       FILE_ATTRIBUTE_NORMAL, nt::kFileOverwriteIf},
      {"FILE_SUPERSEDE + DELETE|FILE_WRITE_DATA (NORMAL)",
       DELETE | FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
       nt::kFileSupersede},
      {"FILE_SUPERSEDE + DELETE|FILE_APPEND_DATA (NORMAL)",
       DELETE | FILE_APPEND_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
       nt::kFileSupersede},
      {"FILE_SUPERSEDE + DELETE|GENERIC_WRITE (NORMAL)",
       DELETE | GENERIC_WRITE | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
       nt::kFileSupersede},
      {"FILE_SUPERSEDE + DELETE|FILE_WRITE_DATA (READONLY)",
       DELETE | FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_READONLY,
       nt::kFileSupersede},
  };

  for (const auto &c : kDeniedCases) {
    SCOPED_TRACE(c.label);
    auto res =
        core::NtCreateFilePath(nt_path, c.access, c.req_attrs, core::kShareAll,
                               c.disposition, kSyncFile);
    EXPECT_NT_STATUS(res.status, STATUS_ACCESS_DENIED);
    if (res) {
      res.value->reset();
    }
  }
  EXPECT_TRUE(helpers::CheckFileContents(path, "readonly_payload"));
  EXPECT_TRUE(CheckPolicyAttributes(path, DWORD{FILE_ATTRIBUTE_READONLY}));

  // FILE_SUPERSEDE with DELETE | SYNCHRONIZE requesting READONLY succeeds,
  // truncates the file, and leaves ARCHIVE | READONLY.
  auto sup_keep_ro = core::NtCreateFilePath(
      nt_path, DELETE | SYNCHRONIZE, FILE_ATTRIBUTE_READONLY, core::kShareAll,
      nt::kFileSupersede, kSyncFile);
  ASSERT_NT_STATUS(sup_keep_ro.status, STATUS_SUCCESS);
  EXPECT_EQ(sup_keep_ro.information, nt::kFileSuperseded);
  sup_keep_ro.value->reset();
  EXPECT_TRUE(CheckFileSize(path, 0));
  EXPECT_TRUE(CheckPolicyAttributes(
      path, DWORD{FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_READONLY}));

  // Re-populate and re-apply READONLY, then supersede with NORMAL to clear
  // READONLY and leave only ARCHIVE.
  ASSERT_WIN32_TRUE(::SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL));
  ASSERT_WIN32_OK(core::WriteFileContents(path, "reseeded_ro"));
  ASSERT_WIN32_TRUE(
      ::SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_READONLY));

  auto sup_clear_ro = core::NtCreateFilePath(
      nt_path, DELETE | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL, core::kShareAll,
      nt::kFileSupersede, kSyncFile);
  ASSERT_NT_STATUS(sup_clear_ro.status, STATUS_SUCCESS);
  EXPECT_EQ(sup_clear_ro.information, nt::kFileSuperseded);
  sup_clear_ro.value->reset();
  EXPECT_TRUE(CheckFileSize(path, 0));
  EXPECT_TRUE(CheckPolicyAttributes(path, DWORD{FILE_ATTRIBUTE_ARCHIVE}));

  auto reopen_write =
      core::CreateWin32File(path, GENERIC_WRITE, core::kShareAll, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(reopen_write);
  reopen_write.value->reset();

  // READONLY combined with HIDDEN or SYSTEM still requires re-specifying the
  // protected HIDDEN/SYSTEM bit on FILE_SUPERSEDE while clearing READONLY.
  for (const DWORD protected_attr :
       {DWORD{FILE_ATTRIBUTE_HIDDEN}, DWORD{FILE_ATTRIBUTE_SYSTEM}}) {
    const std::wstring rel = (protected_attr == FILE_ATTRIBUTE_HIDDEN)
                                 ? L"sup_ro_hidden.dat"
                                 : L"sup_ro_system.dat";
    SCOPED_TRACE(core::WideToUtf8(rel));
    const std::wstring prot_path = TestPath(rel);
    const std::wstring nt_prot_path = TestNtPath(rel);
    ASSERT_WIN32_OK(core::WriteFileContents(prot_path, "ro_protected"));
    ASSERT_WIN32_TRUE(::SetFileAttributesW(
        prot_path.c_str(), FILE_ATTRIBUTE_READONLY | protected_attr));

    auto bad = core::NtCreateFilePath(nt_prot_path, DELETE | SYNCHRONIZE,
                                      FILE_ATTRIBUTE_NORMAL, core::kShareAll,
                                      nt::kFileSupersede, kSyncFile);
    EXPECT_NT_STATUS(bad.status, STATUS_ACCESS_DENIED);
    if (bad) {
      bad.value->reset();
    }
    EXPECT_TRUE(helpers::CheckFileContents(prot_path, "ro_protected"));

    auto ok = core::NtCreateFilePath(nt_prot_path, DELETE | SYNCHRONIZE,
                                     protected_attr, core::kShareAll,
                                     nt::kFileSupersede, kSyncFile);
    ASSERT_NT_STATUS(ok.status, STATUS_SUCCESS);
    EXPECT_EQ(ok.information, nt::kFileSuperseded);
    ok.value->reset();
    EXPECT_TRUE(CheckFileSize(prot_path, 0));
    EXPECT_TRUE(CheckPolicyAttributes(
        prot_path, DWORD{FILE_ATTRIBUTE_ARCHIVE | protected_attr}));
  }
}

// Spec: [MS-FSA] 2.1.5.1.1, 2.1.5.1.2 & 2.1.5.1.2.1 -- FILE_SUPERSEDE and
// FILE_OVERWRITE* combined with FILE_DELETE_ON_CLOSE against an existing
// FILE_ATTRIBUTE_READONLY file evaluate data-write access and protected
// HIDDEN/SYSTEM attributes (STATUS_ACCESS_DENIED) ahead of
// STATUS_CANNOT_DELETE while leaving the file intact; on an existing writable
// file they succeed even when requesting FILE_ATTRIBUTE_READONLY and delete on
// close, whereas creating an absent file with FILE_DELETE_ON_CLOSE and
// FILE_ATTRIBUTE_READONLY fails STATUS_CANNOT_DELETE without leaving an orphan.
TEST_F(CreateOpenTest, NtSupersedeDeleteOnCloseOnReadOnlyFileFails) {
  constexpr ULONG kSyncDoc = nt::kFileNonDirectoryFile |
                             nt::kFileSynchronousIoNonalert |
                             nt::kFileDeleteOnClose;

  const std::wstring path = TestPath(L"sup_ro_doc.dat");
  const std::wstring nt_path = TestNtPath(L"sup_ro_doc.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "keep_readonly_doc"));
  ASSERT_WIN32_TRUE(
      ::SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_READONLY));

  struct DocCase {
    const char *label;
    ACCESS_MASK access;
    ULONG req_attrs;
    ULONG disposition;
    NTSTATUS expected_status;
  };
  constexpr DocCase kCases[] = {
      {"SUPERSEDE DELETE|SYNCHRONIZE, NORMAL", DELETE | SYNCHRONIZE,
       FILE_ATTRIBUTE_NORMAL, nt::kFileSupersede, STATUS_CANNOT_DELETE},
      {"SUPERSEDE DELETE|SYNCHRONIZE, READONLY", DELETE | SYNCHRONIZE,
       FILE_ATTRIBUTE_READONLY, nt::kFileSupersede, STATUS_CANNOT_DELETE},
      {"SUPERSEDE DELETE|FILE_WRITE_DATA|SYNCHRONIZE, NORMAL",
       DELETE | FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
       nt::kFileSupersede, STATUS_ACCESS_DENIED},
      {"SUPERSEDE DELETE|FILE_WRITE_DATA|SYNCHRONIZE, READONLY",
       DELETE | FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_READONLY,
       nt::kFileSupersede, STATUS_ACCESS_DENIED},
      {"OVERWRITE DELETE|SYNCHRONIZE, READONLY", DELETE | SYNCHRONIZE,
       FILE_ATTRIBUTE_READONLY, nt::kFileOverwrite, STATUS_ACCESS_DENIED},
      {"OVERWRITE_IF DELETE|SYNCHRONIZE, READONLY", DELETE | SYNCHRONIZE,
       FILE_ATTRIBUTE_READONLY, nt::kFileOverwriteIf, STATUS_ACCESS_DENIED},
  };

  for (const auto &c : kCases) {
    SCOPED_TRACE(c.label);
    auto res = core::NtCreateFilePath(nt_path, c.access, c.req_attrs,
                                      core::kShareAll, c.disposition, kSyncDoc);
    EXPECT_NT_STATUS(res.status, c.expected_status);
    if (res) {
      res.value->reset();
    }
    EXPECT_TRUE(helpers::CheckFileContents(path, "keep_readonly_doc"));
    EXPECT_TRUE(CheckPolicyAttributes(path, DWORD{FILE_ATTRIBUTE_READONLY}));
  }

  // Protected HIDDEN mismatch takes precedence over STATUS_CANNOT_DELETE on a
  // READONLY | HIDDEN file.
  ASSERT_WIN32_TRUE(::SetFileAttributesW(
      path.c_str(), FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN));
  auto hidden_mismatch = core::NtCreateFilePath(
      nt_path, DELETE | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL, core::kShareAll,
      nt::kFileSupersede, kSyncDoc);
  EXPECT_NT_STATUS(hidden_mismatch.status, STATUS_ACCESS_DENIED);
  if (hidden_mismatch) {
    hidden_mismatch.value->reset();
  }
  EXPECT_TRUE(helpers::CheckFileContents(path, "keep_readonly_doc"));
  EXPECT_TRUE(CheckPolicyAttributes(
      path, DWORD{FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN}));

  // Positive control: once READONLY is cleared, FILE_SUPERSEDE, FILE_OVERWRITE,
  // and FILE_OVERWRITE_IF with FILE_DELETE_ON_CLOSE succeed even when
  // requesting FILE_ATTRIBUTE_READONLY, truncating the file, applying
  // ARCHIVE | READONLY, and deleting it on close.
  ASSERT_WIN32_TRUE(::SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL));
  struct WritableDocCase {
    const char *label;
    ACCESS_MASK access;
    ULONG disposition;
    ULONG_PTR expected_info;
  };
  constexpr WritableDocCase kWritableCases[] = {
      {"FILE_SUPERSEDE", DELETE | SYNCHRONIZE, nt::kFileSupersede,
       nt::kFileSuperseded},
      {"FILE_OVERWRITE", DELETE | FILE_WRITE_DATA | SYNCHRONIZE,
       nt::kFileOverwrite, nt::kFileOverwritten},
      {"FILE_OVERWRITE_IF", DELETE | FILE_WRITE_DATA | SYNCHRONIZE,
       nt::kFileOverwriteIf, nt::kFileOverwritten},
  };
  for (const auto &c : kWritableCases) {
    SCOPED_TRACE(c.label);
    ASSERT_WIN32_OK(core::WriteFileContents(path, "writable_doc_payload"));
    ASSERT_WIN32_TRUE(
        ::SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL));
    auto res =
        core::NtCreateFilePath(nt_path, c.access, FILE_ATTRIBUTE_READONLY,
                               core::kShareAll, c.disposition, kSyncDoc);
    ASSERT_NT_STATUS(res.status, STATUS_SUCCESS);
    EXPECT_EQ(res.information, c.expected_info);
    EXPECT_TRUE(CheckFileSize(path, 0));
    EXPECT_TRUE(CheckPolicyAttributes(
        path, DWORD{FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_READONLY}));
    res.value->reset();
    EXPECT_TRUE(helpers::CheckFileNotFound(path));
  }

  // Existing writable target with FILE_OPEN_IF | FILE_DELETE_ON_CLOSE and
  // FILE_ATTRIBUTE_READONLY opens untouched and deletes on close.
  ASSERT_WIN32_OK(core::WriteFileContents(path, "writable_open_if"));
  ASSERT_WIN32_TRUE(::SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL));
  {
    auto open_if_doc = core::NtCreateFilePath(
        nt_path, DELETE | SYNCHRONIZE, FILE_ATTRIBUTE_READONLY, core::kShareAll,
        nt::kFileOpenIf, kSyncDoc);
    ASSERT_NT_STATUS(open_if_doc.status, STATUS_SUCCESS);
    EXPECT_EQ(open_if_doc.information, nt::kFileOpened);
    EXPECT_TRUE(helpers::CheckFileContents(path, "writable_open_if"));
    EXPECT_TRUE(CheckPolicyAttributes(path, DWORD{FILE_ATTRIBUTE_NORMAL}));
    open_if_doc.value->reset();
    EXPECT_TRUE(helpers::CheckFileNotFound(path));
  }

  // Absent-target control: creating a new file with FILE_DELETE_ON_CLOSE and
  // FILE_ATTRIBUTE_READONLY fails STATUS_CANNOT_DELETE without leaving an
  // orphan (and FILE_OVERWRITE fails STATUS_OBJECT_NAME_NOT_FOUND).
  struct AbsentDocCase {
    const char *label;
    ULONG disposition;
    NTSTATUS expected_status;
  };
  constexpr AbsentDocCase kAbsentCases[] = {
      {"absent FILE_CREATE", nt::kFileCreate, STATUS_CANNOT_DELETE},
      {"absent FILE_OPEN_IF", nt::kFileOpenIf, STATUS_CANNOT_DELETE},
      {"absent FILE_OVERWRITE_IF", nt::kFileOverwriteIf, STATUS_CANNOT_DELETE},
      {"absent FILE_SUPERSEDE", nt::kFileSupersede, STATUS_CANNOT_DELETE},
      {"absent FILE_OVERWRITE", nt::kFileOverwrite,
       STATUS_OBJECT_NAME_NOT_FOUND},
  };
  for (const auto &c : kAbsentCases) {
    SCOPED_TRACE(c.label);
    auto res = core::NtCreateFilePath(
        nt_path, DELETE | FILE_WRITE_DATA | SYNCHRONIZE,
        FILE_ATTRIBUTE_READONLY, core::kShareAll, c.disposition, kSyncDoc);
    EXPECT_NT_STATUS(res.status, c.expected_status);
    if (res) {
      res.value->reset();
    }
    EXPECT_TRUE(helpers::CheckFileNotFound(path));
  }
}

// Spec: Win32 CreateFileW / [MS-FSA] 2.1.5.1 -- file-creating dispositions
// aimed at an existing directory never replace it: with FILE_NON_DIRECTORY_FILE
// (including Win32 CreateFileW without FILE_FLAG_BACKUP_SEMANTICS), CREATE_NEW,
// CREATE_ALWAYS, FILE_CREATE, and FILE_OVERWRITE_IF all fail because the target
// is a directory (ERROR_ACCESS_DENIED / STATUS_FILE_IS_A_DIRECTORY); without
// FILE_NON_DIRECTORY_FILE, FILE_CREATE collides (STATUS_OBJECT_NAME_COLLISION).
TEST_F(CreateOpenTest, CreateNewAndCreateAlwaysOnExistingDirectoryFail) {
  constexpr ULONG kSyncFile =
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert;

  const std::wstring dir = TestPath(L"dir_collision");
  const std::wstring nt_dir = TestNtPath(L"dir_collision");
  const std::wstring child = TestPath(L"dir_collision\\keep.dat");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(child, "keep"));

  auto create_new = core::CreateWin32FileEx(dir, GENERIC_WRITE, core::kShareAll,
                                            CREATE_NEW, FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(create_new.handle.valid());
  EXPECT_WIN32_ERROR_CODE(create_new.last_error, ERROR_ACCESS_DENIED);
  create_new.handle.reset();

  auto create_always =
      core::CreateWin32FileEx(dir, GENERIC_WRITE, core::kShareAll,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(create_always.handle.valid());
  EXPECT_WIN32_ERROR_CODE(create_always.last_error, ERROR_ACCESS_DENIED);
  create_always.handle.reset();

  auto nt_create_nondir = core::NtCreateFilePath(
      nt_dir, FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
      core::kShareAll, nt::kFileCreate, kSyncFile);
  EXPECT_NT_STATUS(nt_create_nondir.status, STATUS_FILE_IS_A_DIRECTORY);
  if (nt_create_nondir) {
    nt_create_nondir.value->reset();
  }

  auto nt_create_any = core::NtCreateFilePath(
      nt_dir, FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
      core::kShareAll, nt::kFileCreate, nt::kFileSynchronousIoNonalert);
  EXPECT_NT_STATUS(nt_create_any.status, STATUS_OBJECT_NAME_COLLISION);
  if (nt_create_any) {
    nt_create_any.value->reset();
  }

  auto nt_overwrite_if = core::NtCreateFilePath(
      nt_dir, FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
      core::kShareAll, nt::kFileOverwriteIf, kSyncFile);
  EXPECT_NT_STATUS(nt_overwrite_if.status, STATUS_FILE_IS_A_DIRECTORY);
  if (nt_overwrite_if) {
    nt_overwrite_if.value->reset();
  }

  // The directory and its child are untouched.
  EXPECT_TRUE(CheckPolicyAttributes(dir, DWORD{FILE_ATTRIBUTE_DIRECTORY}));
  EXPECT_TRUE(helpers::CheckDirEntries(dir, {L".", L"..", L"keep.dat"}));
  EXPECT_TRUE(helpers::CheckFileContents(child, "keep"));
}

// Spec: [MS-FSA] 2.1.5.1.2 -- FILE_CREATE with FILE_NON_DIRECTORY_FILE (and
// Win32 CreateFileW CREATE_NEW without FILE_FLAG_BACKUP_SEMANTICS) on an
// existing directory fails with STATUS_FILE_IS_A_DIRECTORY /
// ERROR_ACCESS_DENIED even while another handle to the directory stays open;
// without FILE_NON_DIRECTORY_FILE it fails with STATUS_OBJECT_NAME_COLLISION.
TEST_F(CreateOpenTest, CreateNewOnOpenDirectoryReturnsIsADirectory) {
  constexpr ULONG kSyncFile =
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert;

  const std::wstring dir = TestPath(L"dir_open_collision");
  const std::wstring nt_dir = TestNtPath(L"dir_open_collision");
  const std::wstring child = TestPath(L"dir_open_collision\\keep.dat");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(child, "keep"));

  {
    auto h_dir = core::CreateWin32File(dir, FILE_LIST_DIRECTORY | SYNCHRONIZE,
                                       core::kShareAll, OPEN_EXISTING,
                                       FILE_FLAG_BACKUP_SEMANTICS);
    ASSERT_WIN32_OK(h_dir);

    auto create_new = core::CreateWin32FileEx(
        dir, GENERIC_WRITE, core::kShareAll, CREATE_NEW, FILE_ATTRIBUTE_NORMAL);
    EXPECT_FALSE(create_new.handle.valid());
    EXPECT_WIN32_ERROR_CODE(create_new.last_error, ERROR_ACCESS_DENIED);
    create_new.handle.reset();

    auto nt_create_nondir = core::NtCreateFilePath(
        nt_dir, FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
        core::kShareAll, nt::kFileCreate, kSyncFile);
    EXPECT_FALSE(nt_create_nondir);
    EXPECT_NT_STATUS(nt_create_nondir.status, STATUS_FILE_IS_A_DIRECTORY);

    auto nt_create_any = core::NtCreateFilePath(
        nt_dir, FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
        core::kShareAll, nt::kFileCreate, nt::kFileSynchronousIoNonalert);
    EXPECT_FALSE(nt_create_any);
    EXPECT_NT_STATUS(nt_create_any.status, STATUS_OBJECT_NAME_COLLISION);
  }

  EXPECT_TRUE(CheckPolicyAttributes(dir, DWORD{FILE_ATTRIBUTE_DIRECTORY}));
  EXPECT_TRUE(helpers::CheckDirEntries(dir, {L".", L"..", L"keep.dat"}));
  EXPECT_TRUE(helpers::CheckFileContents(child, "keep"));
}

// Spec: [MS-FSA] 2.1.5.1.2 -- FILE_CREATE targeting an existing open file that
// is already marked delete-pending reports STATUS_DELETE_PENDING rather than
// STATUS_OBJECT_NAME_COLLISION.
TEST_F(CreateOpenTest, CreateNewOnDeletePendingFileReturnsDeletePending) {
  const std::wstring path = TestPath(L"create_new_del_pending.dat");
  const std::wstring nt_path = TestNtPath(L"create_new_del_pending.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "keep"));

  {
    auto h_del =
        core::CreateWin32File(path, DELETE | SYNCHRONIZE, core::kShareAll,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h_del);
    auto disp = core::SetDisposition(h_del.value->get(), /*delete_file=*/true);
    ASSERT_NT_STATUS(disp.status, STATUS_SUCCESS);

    auto create_res = core::NtCreateFilePath(
        nt_path, FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
        core::kShareAll, nt::kFileCreate,
        nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert);
    EXPECT_FALSE(create_res);
    EXPECT_NT_STATUS(create_res.status, STATUS_DELETE_PENDING);
  }

  EXPECT_TRUE(helpers::CheckFileNotFound(path));
}

// Spec: [MS-FSA] 2.1.5.1 -- a path with a trailing backslash can only name a
// directory: opening an existing file (with or without FILE_NON_DIRECTORY_FILE,
// including double trailing backslashes), or creating a new non-directory file,
// through such a name fails and creates nothing (opening an existing directory
// with a trailing backslash is tested separately in
// TrailingBackslashOnDirectorySucceeds).
//
// For a single trailing backslash, Windows Server 2022 (build 20348) and
// earlier return STATUS_OBJECT_NAME_INVALID (Win32 ERROR_INVALID_NAME), while
// Windows 11 24H2 / Server 2025 (build 26100+) returns STATUS_NOT_A_DIRECTORY
// (Win32 ERROR_DIRECTORY); see ExpectedTrailingSlash*. A double trailing
// backslash (`file\\`) keeps STATUS_OBJECT_NAME_INVALID across both
// (verified on Win10 19045 and Win11 26200).
TEST_F(CreateOpenTest, TrailingBackslashOnFileFailsNotADirectory) {
  constexpr ULONG kSyncFile =
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert;
  const DWORD expected_win_err =
      helpers::ExpectedTrailingSlashWin32Error(Os().build);
  const NTSTATUS expected_nt_status =
      helpers::ExpectedTrailingSlashNtStatus(Os().build);

  const std::wstring file = TestPath(L"trailing_slash.dat");
  const std::wstring file_slash = file + L"\\";
  const std::wstring nt_file_slash = TestNtPath(L"trailing_slash.dat") + L"\\";
  ASSERT_WIN32_OK(core::WriteFileContents(file, "slash_payload"));

  // Existing file.
  auto win_open =
      core::CreateWin32File(file_slash, GENERIC_READ, core::kShareAll,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(win_open);
  EXPECT_WIN32_ERROR_CODE(win_open.error, expected_win_err)
      << "CreateFileW(OPEN_EXISTING)";
  if (win_open) {
    win_open.value->reset();
  }

  auto nt_open = core::NtCreateFilePath(
      nt_file_slash, FILE_READ_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
      core::kShareAll, nt::kFileOpen, kSyncFile);
  EXPECT_NT_STATUS(nt_open.status, expected_nt_status)
      << "NtCreateFile(FILE_OPEN)";
  if (nt_open) {
    nt_open.value->reset();
  }
  EXPECT_TRUE(helpers::CheckFileContents(file, "slash_payload"));

  auto nt_open_any = core::NtCreateFilePath(
      nt_file_slash, FILE_READ_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
      core::kShareAll, nt::kFileOpen, nt::kFileSynchronousIoNonalert);
  EXPECT_NT_STATUS(nt_open_any.status, expected_nt_status)
      << "NtCreateFile(FILE_OPEN, without FILE_NON_DIRECTORY_FILE)";
  if (nt_open_any) {
    nt_open_any.value->reset();
  }

  auto nt_open_double = core::NtCreateFilePath(
      nt_file_slash + L"\\", FILE_READ_DATA | SYNCHRONIZE,
      FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileOpen, kSyncFile);
  // Double trailing backslash keeps STATUS_OBJECT_NAME_INVALID (verified on
  // Win10 19045 and Win11 26200; does not flip to STATUS_NOT_A_DIRECTORY).
  EXPECT_NT_STATUS(nt_open_double.status, STATUS_OBJECT_NAME_INVALID)
      << "NtCreateFile(FILE_OPEN, double trailing backslash)";
  if (nt_open_double) {
    nt_open_double.value->reset();
  }

  // New file: nothing may be created under either spelling.
  const std::wstring absent = TestPath(L"trailing_slash_new.dat");
  const std::wstring nt_absent_slash =
      TestNtPath(L"trailing_slash_new.dat") + L"\\";
  auto nt_create = core::NtCreateFilePath(
      nt_absent_slash, FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
      core::kShareAll, nt::kFileCreate, kSyncFile);
  EXPECT_NT_STATUS(nt_create.status, expected_nt_status)
      << "NtCreateFile(FILE_CREATE)";
  if (nt_create) {
    nt_create.value->reset();
  }
  EXPECT_TRUE(helpers::CheckFileNotFound(absent));
}

// Spec: [MS-FSA] 2.1.5.1.2 -- an existing non-root directory opens cleanly with
// a trailing backslash via NtCreateFile (with or without FILE_DIRECTORY_FILE)
// and CreateFileW(FILE_FLAG_BACKUP_SEMANTICS).
TEST_F(CreateOpenTest, TrailingBackslashOnDirectorySucceeds) {
  const std::wstring dir = TestPath(L"trailing_slash_dir");
  const std::wstring nt_dir_slash = TestNtPath(L"trailing_slash_dir") + L"\\";
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir.c_str(), nullptr));

  auto nt_dir = core::NtCreateFilePath(
      nt_dir_slash, FILE_LIST_DIRECTORY | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
      core::kShareAll, nt::kFileOpen,
      nt::kFileDirectoryFile | nt::kFileSynchronousIoNonalert);
  EXPECT_NT_STATUS(nt_dir.status, STATUS_SUCCESS);
  EXPECT_EQ(nt_dir.information, nt::kFileOpened);
  if (nt_dir) {
    nt_dir.value->reset();
  }

  auto nt_any = core::NtCreateFilePath(
      nt_dir_slash, FILE_LIST_DIRECTORY | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
      core::kShareAll, nt::kFileOpen, nt::kFileSynchronousIoNonalert);
  EXPECT_NT_STATUS(nt_any.status, STATUS_SUCCESS);
  EXPECT_EQ(nt_any.information, nt::kFileOpened);
  if (nt_any) {
    nt_any.value->reset();
  }

  auto win_dir =
      core::CreateWin32File(dir + L"\\", FILE_LIST_DIRECTORY, core::kShareAll,
                            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  EXPECT_WIN32_OK(win_dir);
}

// Spec: [MS-FSA] 2.1.5.1.2 -- truncating create dispositions (CREATE_ALWAYS,
// TRUNCATE_EXISTING, FILE_SUPERSEDE) fail STATUS_USER_MAPPED_FILE
// (ERROR_USER_MAPPED_FILE) while the file backs an active user-mapped section,
// leave its contents intact, and succeed once the view is unmapped.
TEST_F(CreateOpenTest, OverwriteAndSupersedeOfUserMappedFileFail) {
  VerifyOverwriteAndSupersedeOfMappedFileFail(
      TestPath(L"mapped_overwrite.dat"), TestNtPath(L"mapped_overwrite.dat"),
      GENERIC_READ | GENERIC_WRITE, PAGE_READWRITE,
      FILE_MAP_READ | FILE_MAP_WRITE);
}

// Spec: [MS-FSA] 2.1.5.1.2 / WDK MmCanFileBeTruncated -- a read-only
// user-mapped data view (PAGE_READONLY / FILE_MAP_READ) also blocks
// CREATE_ALWAYS, TRUNCATE_EXISTING, and FILE_SUPERSEDE with
// STATUS_USER_MAPPED_FILE until unmapped.
TEST_F(CreateOpenTest, OverwriteAndSupersedeOfReadOnlyUserMappedFileFail) {
  VerifyOverwriteAndSupersedeOfMappedFileFail(
      TestPath(L"mapped_overwrite_ro.dat"),
      TestNtPath(L"mapped_overwrite_ro.dat"), GENERIC_READ, PAGE_READONLY,
      FILE_MAP_READ);
}

// Spec: [MS-FSA] 2.1.5.1.2 / NtCreateFile & Win32 CreateFileW --
// FILE_OVERWRITE, FILE_OVERWRITE_IF, and CREATE_ALWAYS implicitly require
// FILE_WRITE_DATA sharing compatibility against existing opens even when
// DesiredAccess only requests read access.
TEST_F(CreateOpenTest, OverwriteWithReadOnlyAccessChecksWriteShare) {
  constexpr ULONG kSyncFile =
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert;

  const std::wstring path = TestPath(L"overwrite_ro_share.dat");
  const std::wstring nt_path = TestNtPath(L"overwrite_ro_share.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path, "intact_payload"));

  // Hold H1 with read-only access and FILE_SHARE_READ only (no write sharing).
  auto h1 = core::CreateWin32File(path, FILE_READ_DATA, FILE_SHARE_READ,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h1);

  auto ovr = core::NtCreateFilePath(nt_path, FILE_READ_DATA | SYNCHRONIZE,
                                    FILE_ATTRIBUTE_NORMAL, core::kShareAll,
                                    nt::kFileOverwrite, kSyncFile);
  EXPECT_NT_STATUS(ovr.status, STATUS_SHARING_VIOLATION);
  if (ovr) {
    ovr.value->reset();
  }

  auto ovr_if = core::NtCreateFilePath(nt_path, FILE_READ_DATA | SYNCHRONIZE,
                                       FILE_ATTRIBUTE_NORMAL, core::kShareAll,
                                       nt::kFileOverwriteIf, kSyncFile);
  EXPECT_NT_STATUS(ovr_if.status, STATUS_SHARING_VIOLATION);
  if (ovr_if) {
    ovr_if.value->reset();
  }

  auto win_ca = core::CreateWin32File(path, GENERIC_READ,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE,
                                      CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(win_ca);
  EXPECT_WIN32_ERROR_CODE(win_ca.error, ERROR_SHARING_VIOLATION);
  if (win_ca) {
    win_ca.value->reset();
  }

  h1.value->reset();
  EXPECT_TRUE(helpers::CheckFileContents(path, "intact_payload"));
}

}  // namespace fstest
