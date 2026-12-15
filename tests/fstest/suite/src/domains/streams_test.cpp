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
#include "fstest/core/status.h"
#include "fstest/suite/register_suites.h"
#include "fstest/suite/test_fixture.h"
#include "streams_helpers.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ios>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fstest {

namespace {

::testing::AssertionResult CreateNewEmpty(std::wstring_view path,
                                          DWORD attrs = FILE_ATTRIBUTE_NORMAL) {
  auto h = core::CreateWin32File(path, GENERIC_WRITE, 0, CREATE_NEW, attrs);
  if (!h) {
    return ::testing::AssertionFailure()
           << "CreateWin32File('" << core::WideToUtf8(path)
           << "') failed: " << core::FormatWin32Error(h.error);
  }
  return ::testing::AssertionSuccess();
}

::testing::AssertionResult CheckCreateNewExists(std::wstring_view path) {
  auto dup = core::CreateWin32File(path, GENERIC_WRITE, 0, CREATE_NEW,
                                   FILE_ATTRIBUTE_NORMAL);
  if (dup) {
    return ::testing::AssertionFailure()
           << "Expected CREATE_NEW on '" << core::WideToUtf8(path)
           << "' to fail ERROR_FILE_EXISTS, but it succeeded";
  }
  if (dup.error != static_cast<DWORD>(ERROR_FILE_EXISTS)) {
    return ::testing::AssertionFailure()
           << "Expected ERROR_FILE_EXISTS for '" << core::WideToUtf8(path)
           << "', got " << core::FormatWin32Error(dup.error);
  }
  return ::testing::AssertionSuccess();
}

::testing::AssertionResult CheckSameFileIndex(std::wstring_view path_a,
                                              std::wstring_view path_b,
                                              bool a_is_dir = false,
                                              bool b_is_dir = false) {
  auto info_a = core::QueryInfoByPath(path_a, /*backup_semantics=*/a_is_dir);
  if (!info_a) {
    return ::testing::AssertionFailure()
           << "QueryInfoByPath('" << core::WideToUtf8(path_a)
           << "') failed: " << core::FormatWin32Error(info_a.error);
  }
  auto info_b = core::QueryInfoByPath(path_b, /*backup_semantics=*/b_is_dir);
  if (!info_b) {
    return ::testing::AssertionFailure()
           << "QueryInfoByPath('" << core::WideToUtf8(path_b)
           << "') failed: " << core::FormatWin32Error(info_b.error);
  }
  const uint64_t idx_a = core::FileIndexOf(*info_a.value);
  const uint64_t idx_b = core::FileIndexOf(*info_b.value);
  if (idx_a == 0) {
    return ::testing::AssertionFailure()
           << "FileIndex is 0 for '" << core::WideToUtf8(path_a) << "'";
  }
  if (idx_a != idx_b) {
    return ::testing::AssertionFailure()
           << "FileIndex mismatch between '" << core::WideToUtf8(path_a)
           << "' (" << idx_a << ") and '" << core::WideToUtf8(path_b) << "' ("
           << idx_b << ")";
  }
  return ::testing::AssertionSuccess();
}

// Verifies the per-file (MFT record) identity that every stream of one file
// shares: attributes, FileIndex, volume serial number, and link count.
// Timestamps are deliberately excluded: tests that cover timestamp sharing
// first pin them to a known value so the comparison is deterministic, and
// LastAccessTime is never compared because antivirus or indexer activity may
// bump it between the two queries.
::testing::AssertionResult CheckSharedFileIdentity(
    std::wstring_view base, std::wstring_view stream,
    BY_HANDLE_FILE_INFORMATION *base_out = nullptr) {
  auto base_info = core::QueryInfoByPath(base);
  if (!base_info) {
    return ::testing::AssertionFailure()
           << "QueryInfoByPath(base) failed: "
           << core::FormatWin32Error(base_info.error);
  }
  auto stream_info = core::QueryInfoByPath(stream);
  if (!stream_info) {
    return ::testing::AssertionFailure()
           << "QueryInfoByPath(stream) failed: "
           << core::FormatWin32Error(stream_info.error);
  }
  const BY_HANDLE_FILE_INFORMATION &a = *base_info.value;
  const BY_HANDLE_FILE_INFORMATION &b = *stream_info.value;
  if (base_out != nullptr) {
    *base_out = a;
  }
  std::ostringstream mismatches;
  if (a.dwFileAttributes != b.dwFileAttributes) {
    mismatches << "\n  attributes: base=0x" << std::hex << a.dwFileAttributes
               << " stream=0x" << b.dwFileAttributes << std::dec;
  }
  if (core::FileIndexOf(a) == 0 ||
      core::FileIndexOf(a) != core::FileIndexOf(b)) {
    mismatches << "\n  FileIndex: base=" << core::FileIndexOf(a)
               << " stream=" << core::FileIndexOf(b);
  }
  if (a.dwVolumeSerialNumber != b.dwVolumeSerialNumber) {
    mismatches << "\n  volume serial: base=" << a.dwVolumeSerialNumber
               << " stream=" << b.dwVolumeSerialNumber;
  }
  if (a.nNumberOfLinks != b.nNumberOfLinks) {
    mismatches << "\n  link count: base=" << a.nNumberOfLinks
               << " stream=" << b.nNumberOfLinks;
  }
  const std::string text = mismatches.str();
  if (!text.empty()) {
    return ::testing::AssertionFailure()
           << "Base file and stream disagree on shared file metadata:" << text;
  }
  return ::testing::AssertionSuccess();
}

std::wstring RootPrefixWithSlash(const core::NormalizedRoot &root,
                                 bool use_extended) {
  std::wstring p = use_extended ? root.extended_root : root.win32_root;
  if (!p.empty() && p.back() != L'\\') {
    p.push_back(L'\\');
  }
  return p;
}

std::wstring RootNtPrefixWithSlash(const core::NormalizedRoot &root) {
  std::wstring p = root.nt_root;
  if (!p.empty() && p.back() != L'\\') {
    p.push_back(L'\\');
  }
  return p;
}

core::Win32Result<core::UniqueHandle> OpenMountRootHandle(
    const core::NormalizedRoot &root, DWORD access) {
  return core::CreateWin32File(RootPrefixWithSlash(root, /*use_extended=*/true),
                               access, core::kShareAll, OPEN_EXISTING,
                               FILE_FLAG_BACKUP_SEMANTICS);
}

bool IsDirectVolumeRoot(const core::NormalizedRoot &root) noexcept {
  return root.kind != core::RootKind::kSubdirectory &&
         root.kind != core::RootKind::kUncSubdirectory;
}

// Deletes any named alternate streams created on the mount root during a test
// via handle-relative FILE_DELETE_ON_CLOSE so a mid-test ASSERT_* never leaves
// residue on a real volume root (including directory-junction mount points).
class ScopedRootStreamCleanup {
 public:
  explicit ScopedRootStreamCleanup(HANDLE root_handle) noexcept
      : root_handle_(root_handle) {}
  ~ScopedRootStreamCleanup() {
    if (root_handle_ == nullptr || root_handle_ == INVALID_HANDLE_VALUE) {
      return;
    }
    for (const std::wstring &stream_spec : stream_specs_) {
      auto h = core::NtCreateFilePath(
          stream_spec, DELETE | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
          core::kShareAll, nt::kFileOpen,
          nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert |
              nt::kFileDeleteOnClose,
          /*root_directory=*/root_handle_);
      if (!h && h.status != STATUS_OBJECT_NAME_NOT_FOUND) {
        ADD_FAILURE() << "ScopedRootStreamCleanup failed to delete '"
                      << core::WideToUtf8(stream_spec)
                      << "': " << core::FormatNtStatus(h.status);
      }
    }
  }

  ScopedRootStreamCleanup(const ScopedRootStreamCleanup &) = delete;
  ScopedRootStreamCleanup &operator=(const ScopedRootStreamCleanup &) = delete;

  void Track(std::wstring stream_spec) {
    stream_specs_.push_back(std::move(stream_spec));
  }

 private:
  HANDLE root_handle_ = nullptr;
  std::vector<std::wstring> stream_specs_;
};

::testing::AssertionResult CheckUniqueStreamEntry(
    const std::vector<core::StreamEntry> &entries,
    std::wstring_view expected_name, int64_t expected_size,
    int64_t expected_alloc_size) {
  size_t count = 0;
  const core::StreamEntry *matched = nullptr;
  for (const auto &entry : entries) {
    if (entry.name == expected_name) {
      ++count;
      matched = &entry;
    }
  }
  if (count != 1u || matched == nullptr) {
    return ::testing::AssertionFailure()
           << "Expected exactly 1 entry for '"
           << core::WideToUtf8(expected_name) << "', found " << count;
  }
  if (matched->size != expected_size) {
    return ::testing::AssertionFailure()
           << "StreamSize mismatch for '" << core::WideToUtf8(expected_name)
           << "': got " << matched->size << ", expected " << expected_size;
  }
  if (matched->allocation_size < matched->size) {
    return ::testing::AssertionFailure()
           << "StreamAllocationSize (" << matched->allocation_size
           << ") < StreamSize (" << matched->size << ") for '"
           << core::WideToUtf8(expected_name) << "'";
  }
  if (matched->allocation_size != expected_alloc_size) {
    return ::testing::AssertionFailure()
           << "StreamAllocationSize mismatch for '"
           << core::WideToUtf8(expected_name) << "': got "
           << matched->allocation_size << ", expected " << expected_alloc_size;
  }
  return ::testing::AssertionSuccess();
}

bool ContainsStreamName(const std::vector<core::StreamEntry> &entries,
                        std::wstring_view expected_name) {
  for (const auto &entry : entries) {
    if (entry.name == expected_name) {
      return true;
    }
  }
  return false;
}

bool ContainsStreamNameIgnoreCase(const std::vector<core::StreamEntry> &entries,
                                  std::wstring_view expected_name) {
  for (const auto &entry : entries) {
    if (core::EqualsIgnoreCase(entry.name, expected_name)) {
      return true;
    }
  }
  return false;
}

NTSTATUS EnumerateDirNamesNt(HANDLE dir_handle,
                             std::vector<std::wstring> *names_out) {
  names_out->clear();
  const auto &ntdll = core::Ntdll();
  if (ntdll.NtQueryDirectoryFile == nullptr) {
    return STATUS_NOT_IMPLEMENTED;
  }

  std::vector<uint8_t> buf(8192, 0);
  BOOLEAN restart = TRUE;
  for (;;) {
    nt::IoStatusBlock iosb{};
    const NTSTATUS st = ntdll.NtQueryDirectoryFile(
        dir_handle, /*event=*/nullptr, /*apc_routine=*/nullptr,
        /*apc_context=*/nullptr, &iosb, buf.data(),
        static_cast<ULONG>(buf.size()), nt::FileInfoClass::FileNamesInformation,
        /*return_single_entry=*/FALSE, /*file_name=*/nullptr, restart);
    restart = FALSE;
    if (st == STATUS_NO_MORE_FILES) {
      return STATUS_SUCCESS;
    }
    if (st != STATUS_SUCCESS) {
      return st;
    }
    const size_t returned = static_cast<size_t>(iosb.information);
    if (returned == 0 || returned > buf.size()) {
      return STATUS_INTERNAL_ERROR;
    }
    constexpr size_t kHeaderSize = offsetof(nt::FileNamesInfo, file_name);
    size_t offset = 0;
    for (;;) {
      if (offset > returned || kHeaderSize > returned - offset) {
        return STATUS_INTERNAL_ERROR;
      }
      const auto *entry =
          reinterpret_cast<const nt::FileNamesInfo *>(buf.data() + offset);
      const size_t name_bytes = static_cast<size_t>(entry->file_name_length);
      if ((name_bytes % sizeof(wchar_t)) != 0 ||
          name_bytes > returned - offset - kHeaderSize) {
        return STATUS_INTERNAL_ERROR;
      }
      names_out->emplace_back(entry->file_name, name_bytes / sizeof(wchar_t));
      if (entry->next_entry_offset == 0) {
        break;
      }
      const size_t step = static_cast<size_t>(entry->next_entry_offset);
      if (step < kHeaderSize + name_bytes || (step % 4) != 0 ||
          step > returned - offset ||
          returned - (offset + step) < kHeaderSize) {
        return STATUS_INTERNAL_ERROR;
      }
      offset += step;
    }
  }
}

::testing::AssertionResult CheckMountRootEntriesOmitDots(
    const std::vector<std::wstring> &names, std::wstring_view expected_child) {
  bool found_child = false;
  for (const std::wstring &name : names) {
    if (name == L"." || name == L"..") {
      return ::testing::AssertionFailure()
             << "Mount root enumeration unexpectedly returned '"
             << core::WideToUtf8(name) << "'";
    }
    if (core::EqualsIgnoreCase(name, expected_child)) {
      found_child = true;
    }
  }
  if (!found_child) {
    return ::testing::AssertionFailure()
           << "Mount root enumeration missing expected temp dir '"
           << core::WideToUtf8(expected_child) << "'";
  }
  return ::testing::AssertionSuccess();
}

void VerifyRootAliasDeleteDispositionRejected(core::UniqueHandle *handle,
                                              std::string_view label) {
  const auto disp = core::SetDisposition(handle->get(), /*delete_file=*/true);
  if (disp.ok()) {
    // Roll back before the handle closes so a buggy filesystem cannot commit a
    // delete of the volume/mount root.
    const auto undo =
        core::SetDisposition(handle->get(), /*delete_file=*/false);
    if (!undo.ok()) {
      (void)handle->release();
      FAIL() << "Delete disposition was accepted on mount root alias '" << label
             << "' and could not be rolled back ("
             << core::FormatNtStatus(undo.status)
             << "); handle leaked to protect the volume root.";
    }
    handle->reset();
    FAIL() << "Delete disposition was accepted on mount root alias '" << label
           << "' (expected STATUS_DIRECTORY_NOT_EMPTY); it was rolled back.";
  }
  EXPECT_NT_STATUS(disp.status, STATUS_DIRECTORY_NOT_EMPTY) << label;
  handle->reset();
}

}  // namespace

// ---------------------------------------------------------------------------
// Domain 8: Streams — Creation, Metadata Sync, Enumeration & Syntax
// ---------------------------------------------------------------------------

// Spec: [MS-FSA] 2.1.5.1.1 & Win32 File Streams — creating a named ADS on a
// missing file implicitly creates the base file, and both share one FileIndex.
TEST_F(StreamsTest, NamedStreamCreateImplicitlyCreatesBaseFile) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"implicit_a.dat");
  const std::wstring foo = base + L":foo";
  const std::wstring foo_data = base + L":foo:$DATA";

  ASSERT_TRUE(CreateNewEmpty(foo));
  for (const std::wstring &alias : {base, foo, foo_data}) {
    EXPECT_TRUE(CheckCreateNewExists(alias));
  }
  EXPECT_TRUE(CheckSameFileIndex(base, foo));

  EXPECT_WIN32_TRUE(::DeleteFileW(base.c_str()));
  EXPECT_WIN32_ERROR(::DeleteFileW(foo.c_str()), ERROR_FILE_NOT_FOUND);
  EXPECT_WIN32_ERROR(::DeleteFileW(base.c_str()), ERROR_FILE_NOT_FOUND);
}

// Spec: [MS-FSA] 2.1.5.1.1 & Win32 File Streams — "f::$DATA" names the
// default data stream of f, so CREATE_NEW on it fails once f exists.
TEST_F(StreamsTest, DefaultDataStreamAliasCreateNewFailsFileExists) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"implicit_alias.dat");
  ASSERT_TRUE(CreateNewEmpty(base + L":foo"));
  EXPECT_TRUE(CheckCreateNewExists(base + L"::$DATA"));
  EXPECT_WIN32_TRUE(::DeleteFileW(base.c_str()));
}

// Spec: [MS-FSA] 2.1.5.1.1 & Win32 File Streams — creating a stream through
// the explicit ":foo:$DATA" type syntax shares FileIndex with the base file.
TEST_F(StreamsTest, ExplicitDataTypeStreamCreateSharesFileIndex) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"implicit_b.dat");
  ASSERT_TRUE(CreateNewEmpty(base + L":foo:$DATA"));
  EXPECT_TRUE(CheckSameFileIndex(base, base + L":foo"));
  EXPECT_WIN32_TRUE(::DeleteFileW(base.c_str()));
}

// Spec: [MS-FSA] 2.1.5.1.1 & Win32 CreateFileW — CREATE_ALWAYS on a named
// stream reports ERROR_SUCCESS when created and ERROR_ALREADY_EXISTS when
// overwriting.
TEST_F(StreamsTest, NamedStreamCreateAlwaysReportsAlreadyExists) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"implicit_c.dat");
  const std::wstring foo_data = base + L":foo:$DATA";
  ASSERT_WIN32_OK(core::WriteFileContents(base, "base-untouched"));
  {
    auto h = core::CreateWin32FileEx(foo_data, GENERIC_WRITE, 0, CREATE_ALWAYS,
                                     FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h);
    EXPECT_WIN32_ERROR_CODE(h.last_error, ERROR_SUCCESS);
    const std::string initial = "old-stream-bytes";
    ASSERT_WIN32_OK(
        core::WriteAllBytes(h.handle.get(), initial.data(), initial.size()));
  }
  EXPECT_TRUE(helpers::CheckFileContents(foo_data, "old-stream-bytes"));
  {
    auto h = core::CreateWin32FileEx(foo_data, GENERIC_WRITE, 0, CREATE_ALWAYS,
                                     FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h);
    EXPECT_WIN32_ERROR_CODE(h.last_error, ERROR_ALREADY_EXISTS);
  }
  EXPECT_TRUE(helpers::CheckFileContents(foo_data, ""));
  EXPECT_TRUE(helpers::CheckFileContents(base, "base-untouched"));
  EXPECT_TRUE(CheckSameFileIndex(base, base + L":foo"));
  EXPECT_WIN32_TRUE(::DeleteFileW(base.c_str()));
}

// Spec: [MS-FSA] 2.1.5.15.3 & Win32 File Streams — creating and deleting a
// named ADS on an existing file leaves the base file and FileIndex intact.
TEST_F(StreamsTest, FileStreamCreateOnExistingAndDeleteStreamOnly) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"existing_ads.dat");
  const std::wstring foo = base + L":foo";

  ASSERT_TRUE(CreateNewEmpty(base));
  EXPECT_TRUE(CheckCreateNewExists(base));
  ASSERT_TRUE(CreateNewEmpty(foo));
  EXPECT_TRUE(CheckCreateNewExists(foo));

  auto base_info = core::QueryInfoByPath(base);
  ASSERT_WIN32_OK(base_info);
  EXPECT_TRUE(CheckSameFileIndex(base, foo));

  EXPECT_WIN32_TRUE(::DeleteFileW(foo.c_str()));
  EXPECT_WIN32_ERROR(::DeleteFileW(foo.c_str()), ERROR_FILE_NOT_FOUND);

  // Base file must survive stream deletion.
  auto still_there = core::QueryInfoByPath(base);
  ASSERT_WIN32_OK(still_there);
  EXPECT_EQ(core::FileIndexOf(*still_there.value),
            core::FileIndexOf(*base_info.value));

  EXPECT_WIN32_TRUE(::DeleteFileW(base.c_str()));
  EXPECT_WIN32_ERROR(::DeleteFileW(base.c_str()), ERROR_FILE_NOT_FOUND);
}

// Spec: [MS-FSA] 2.1.5.1.1 & Win32 File Streams — attributes passed when a
// named ADS implicitly creates its file are file-level (visible through the
// base file), and attributes passed to OPEN_EXISTING are ignored.
TEST_F(StreamsTest, StreamCreateAttributesApplyToBaseFile) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"meta_create.dat");
  const std::wstring foo = base + L":foo";

  ASSERT_TRUE(CreateNewEmpty(foo, FILE_ATTRIBUTE_HIDDEN));

  BY_HANDLE_FILE_INFORMATION base_info{};
  ASSERT_TRUE(CheckSharedFileIdentity(base, foo, &base_info));
  EXPECT_NE(base_info.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN, DWORD{0});

  // OPEN_EXISTING ignores FILE_ATTRIBUTE_SYSTEM.
  {
    auto h = core::CreateWin32File(foo, GENERIC_WRITE, 0, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_SYSTEM);
    ASSERT_WIN32_OK(h);
  }
  ASSERT_TRUE(CheckSharedFileIdentity(base, foo, &base_info));
  EXPECT_EQ(base_info.dwFileAttributes & FILE_ATTRIBUTE_SYSTEM, DWORD{0});
  EXPECT_NE(base_info.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN, DWORD{0});

  EXPECT_WIN32_TRUE(::DeleteFileW(base.c_str()));
}

// Spec: [MS-FSA] 2.1.5.15.2 & Win32 File Streams -- file attributes are stored
// once per file, so SetFileAttributesW on either the base file or a named ADS
// is observed symmetrically through the base file and sibling streams.
TEST_F(StreamsTest, BaseAttributeChangeVisibleThroughStream) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"meta_attr_sync.dat");
  const std::wstring foo = base + L":foo";
  const std::wstring bar = base + L":bar";

  ASSERT_TRUE(CreateNewEmpty(base));
  ASSERT_TRUE(CreateNewEmpty(foo));
  ASSERT_TRUE(CreateNewEmpty(bar));

  auto expect_hidden_everywhere = [&](bool expected_hidden,
                                      std::string_view label) {
    SCOPED_TRACE(std::string(label));
    for (const std::wstring &target : {base, foo, bar}) {
      auto info = core::QueryInfoByPath(target);
      ASSERT_WIN32_OK(info) << core::WideToUtf8(target);
      const bool is_hidden =
          (info.value->dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) != DWORD{0};
      EXPECT_EQ(is_hidden, expected_hidden) << core::WideToUtf8(target);
    }
    EXPECT_TRUE(CheckSharedFileIdentity(base, foo));
    EXPECT_TRUE(CheckSharedFileIdentity(base, bar));
  };

  ASSERT_WIN32_TRUE(::SetFileAttributesW(base.c_str(), FILE_ATTRIBUTE_HIDDEN));
  ASSERT_NO_FATAL_FAILURE(expect_hidden_everywhere(true, "set on base"));

  ASSERT_WIN32_TRUE(::SetFileAttributesW(base.c_str(), FILE_ATTRIBUTE_NORMAL));
  ASSERT_NO_FATAL_FAILURE(expect_hidden_everywhere(false, "clear on base"));

  ASSERT_WIN32_TRUE(::SetFileAttributesW(foo.c_str(), FILE_ATTRIBUTE_HIDDEN));
  ASSERT_NO_FATAL_FAILURE(expect_hidden_everywhere(true, "set on :foo"));

  ASSERT_WIN32_TRUE(::SetFileAttributesW(foo.c_str(), FILE_ATTRIBUTE_NORMAL));
  ASSERT_NO_FATAL_FAILURE(expect_hidden_everywhere(false, "clear on :foo"));

  EXPECT_WIN32_TRUE(::DeleteFileW(base.c_str()));
}

// Spec: [MS-FSA] 2.1.5.15.2 & Win32 File Streams -- timestamps are stored once
// per file, so updates via SetFileTime or FileBasicInformation on either the
// base file or a named ADS propagate symmetrically across base and sibling
// streams (including ChangeTime). Distinct future values avoid clock
// coincidence; LastAccessTime is not compared (host scanners may bump it).
TEST_F(StreamsTest, BaseTimestampChangeVisibleThroughStream) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"meta_time_sync.dat");
  const std::wstring foo = base + L":foo";
  const std::wstring bar = base + L":bar";

  ASSERT_TRUE(CreateNewEmpty(base));
  ASSERT_TRUE(CreateNewEmpty(foo));
  ASSERT_TRUE(CreateNewEmpty(bar));

  auto expect_times_everywhere =
      [&](int64_t expected_create, int64_t expected_write,
          int64_t expected_change, std::string_view label) {
        SCOPED_TRACE(std::string(label));
        for (const std::wstring &target : {base, foo, bar}) {
          auto basic = helpers::QueryPathBasicInfo(target);
          ASSERT_TRUE(basic)
              << core::WideToUtf8(target) << ": " << basic.Describe();
          EXPECT_EQ(basic.value->creation_time.QuadPart, expected_create)
              << core::WideToUtf8(target);
          EXPECT_EQ(basic.value->last_write_time.QuadPart, expected_write)
              << core::WideToUtf8(target);
          EXPECT_EQ(basic.value->change_time.QuadPart, expected_change)
              << core::WideToUtf8(target);
        }
      };

  const FILETIME ft_create = core::MakeUtcFileTime(2134, 1, 1, 0, 0, 0);
  const FILETIME ft_write = core::MakeUtcFileTime(2135, 10, 11, 12, 34, 56);
  {
    auto h = core::CreateWin32File(base, FILE_WRITE_ATTRIBUTES, core::kShareAll,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h);
    ASSERT_WIN32_TRUE(
        ::SetFileTime(h.value->get(), &ft_create, nullptr, &ft_write));
  }
  auto base_basic = helpers::QueryPathBasicInfo(base);
  ASSERT_TRUE(base_basic) << base_basic.Describe();
  ASSERT_NO_FATAL_FAILURE(expect_times_everywhere(
      core::FileTimeToInt64(ft_create), core::FileTimeToInt64(ft_write),
      base_basic.value->change_time.QuadPart, "set on base"));

  const int64_t rev_create = core::MakeUtcFileTimeInt64(2136, 2, 3, 4, 5, 6);
  const int64_t rev_write = core::MakeUtcFileTimeInt64(2137, 7, 8, 9, 10, 11);
  const int64_t rev_change =
      core::MakeUtcFileTimeInt64(2138, 12, 13, 14, 15, 0);
  {
    auto h = core::CreateWin32File(foo, FILE_WRITE_ATTRIBUTES, core::kShareAll,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h);
    nt::FileBasicInfo info{};
    info.creation_time.QuadPart = rev_create;
    info.last_write_time.QuadPart = rev_write;
    info.change_time.QuadPart = rev_change;
    ASSERT_NT_STATUS(core::SetBasicInfo(h.value->get(), info).status,
                     STATUS_SUCCESS);
  }
  ASSERT_NO_FATAL_FAILURE(expect_times_everywhere(rev_create, rev_write,
                                                  rev_change, "set on :foo"));

  EXPECT_WIN32_TRUE(::DeleteFileW(base.c_str()));
}

// Spec: [MS-FSA] 2.1.5.1 & Win32 File Streams — opening non-$DATA internal
// NTFS attribute types such as :$EA via stream syntax fails access denied.
TEST_F(StreamsTest, FileStreamInternalAttributeTypesRejected) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"internal_attr.dat");
  ASSERT_TRUE(CreateNewEmpty(base + L":foo"));

  for (const std::wstring &bad :
       {base + L":foo:$EA", base + L":bar:$EA",
        base + L"::$STANDARD_INFORMATION", base + L"::$SECURITY_DESCRIPTOR",
        base + L"::$INDEX_ROOT", base + L"::$ATTRIBUTE_LIST"}) {
    auto res_create = core::CreateWin32File(bad, GENERIC_WRITE, 0, CREATE_NEW,
                                            FILE_ATTRIBUTE_NORMAL);
    EXPECT_FALSE(res_create) << core::WideToUtf8(bad);
    EXPECT_WIN32_ERROR_CODE(res_create.error, ERROR_ACCESS_DENIED)
        << core::WideToUtf8(bad);

    auto res_open = core::CreateWin32File(bad, GENERIC_READ, core::kShareAll,
                                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    EXPECT_FALSE(res_open) << core::WideToUtf8(bad);
    EXPECT_WIN32_ERROR_CODE(res_open.error, ERROR_ACCESS_DENIED)
        << core::WideToUtf8(bad);
  }

  EXPECT_WIN32_TRUE(::DeleteFileW(base.c_str()));
}

// Spec: [MS-FSA] 2.1.5.1 & Win32 File Streams — directories accept named
// :$DATA streams sharing FileIndex and remove cleanly with attached streams.
TEST_F(StreamsTest, DirectoryStreamCreateAndDelete) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring dir = TestPath(L"dir_ads");
  const std::wstring dir_foo = dir + L":foo";

  EXPECT_WIN32_ERROR(::CreateDirectoryW(dir_foo.c_str(), nullptr),
                     ERROR_DIRECTORY);
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir.c_str(), nullptr));
  EXPECT_WIN32_ERROR(::CreateDirectoryW(dir.c_str(), nullptr),
                     ERROR_ALREADY_EXISTS);

  ASSERT_TRUE(CreateNewEmpty(dir_foo));
  EXPECT_TRUE(CheckCreateNewExists(dir_foo));
  const std::string dir_payload = "dir-ads-payload";
  ASSERT_WIN32_OK(core::WriteFileContents(dir_foo, dir_payload));
  EXPECT_TRUE(helpers::CheckFileContents(dir_foo, dir_payload));
  EXPECT_TRUE(CheckSameFileIndex(dir, dir_foo, /*a_is_dir=*/true));

  EXPECT_WIN32_ERROR(::RemoveDirectoryW(dir_foo.c_str()), ERROR_DIRECTORY);
  EXPECT_WIN32_TRUE(::DeleteFileW(dir_foo.c_str()));
  EXPECT_WIN32_ERROR(::DeleteFileW(dir_foo.c_str()), ERROR_FILE_NOT_FOUND);
  EXPECT_WIN32_TRUE(::RemoveDirectoryW(dir.c_str()));
  EXPECT_WIN32_ERROR(::RemoveDirectoryW(dir.c_str()), ERROR_FILE_NOT_FOUND);

  // Removing a directory succeeds even while a named data stream is attached.
  const std::wstring dir2 = TestPath(L"dir_ads_remove");
  const std::wstring dir2_foo = dir2 + L":foo";
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir2.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(dir2 + L":foo:$DATA", dir_payload));
  EXPECT_TRUE(helpers::CheckFileContents(dir2_foo, dir_payload));
  EXPECT_TRUE(CheckSameFileIndex(dir2, dir2_foo, /*a_is_dir=*/true));
  EXPECT_WIN32_TRUE(::RemoveDirectoryW(dir2.c_str()));
  EXPECT_TRUE(helpers::CheckFileNotFound(dir2));
  EXPECT_TRUE(streams_internal::CheckStreamAbsent(dir2_foo));
}

// Spec: [MS-FSCC] 2.4.7 & 2.4.47 -- a directory's named $DATA stream is a data
// stream rather than a directory, so NTFS clears FILE_ATTRIBUTE_DIRECTORY in
// FileBasicInformation and reports FileStandardInformation.Directory as FALSE.
TEST_F(StreamsTest, DirectoryStreamStandardInfoReportsNotDirectory) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring dir = TestPath(L"dir_ads_stdinfo");
  const std::wstring dir_foo = dir + L":foo";
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(dir_foo, "dir-ads"));

  auto h = core::CreateWin32File(dir_foo, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                 core::kShareAll, OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h);

  auto basic = core::QueryBasicInfo(h.value->get());
  ASSERT_NT_STATUS(basic.status, STATUS_SUCCESS);
  ASSERT_TRUE(basic.value.has_value());
  EXPECT_EQ(basic.value->file_attributes & FILE_ATTRIBUTE_DIRECTORY, 0u);

  auto std_info = core::QueryStandardInfo(h.value->get());
  ASSERT_NT_STATUS(std_info.status, STATUS_SUCCESS);
  ASSERT_TRUE(std_info.value.has_value());
  EXPECT_EQ(std_info.value->directory, FALSE);
}

// Spec: [MS-FSA] 2.1.5.1 & Win32 File Streams — directory paths alias
// ::$INDEX_ALLOCATION and :$I30:$INDEX_ALLOCATION identically on create.
TEST_F(StreamsTest, DirectoryDefaultIndexAllocationAliases) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  constexpr std::array<std::wstring_view, 3> kAliases = {
      L"", L"::$INDEX_ALLOCATION", L":$I30:$INDEX_ALLOCATION"};

  for (size_t i = 0; i < kAliases.size(); ++i) {
    const std::wstring dir = TestPath(L"idx_alias_" + std::to_wstring(i + 1));
    const std::wstring created = dir + std::wstring(kAliases[i]);
    ASSERT_WIN32_TRUE(::CreateDirectoryW(created.c_str(), nullptr));
    for (size_t j = 0; j < kAliases.size(); ++j) {
      const std::wstring alias = dir + std::wstring(kAliases[j]);
      if (j != i) {
        EXPECT_WIN32_ERROR(::CreateDirectoryW(alias.c_str(), nullptr),
                           ERROR_ALREADY_EXISTS);
        EXPECT_TRUE(CheckSameFileIndex(dir, alias, /*a_is_dir=*/true,
                                       /*b_is_dir=*/true));
      }
    }
    const std::wstring remove_via =
        dir + std::wstring(kAliases[(i + 1) % kAliases.size()]);
    EXPECT_WIN32_TRUE(::RemoveDirectoryW(remove_via.c_str()));
    EXPECT_TRUE(helpers::CheckFileNotFound(dir));
  }

  // ::$INDEX_ALLOCATION is rejected on regular files with ERROR_DIRECTORY.
  const std::wstring probe_file = TestPath(L"idx_alias_probe_file.dat");
  ASSERT_TRUE(CreateNewEmpty(probe_file));
  auto file_idx = core::CreateWin32File(
      probe_file + L"::$INDEX_ALLOCATION", FILE_LIST_DIRECTORY | SYNCHRONIZE,
      core::kShareAll, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  EXPECT_FALSE(file_idx);
  EXPECT_WIN32_ERROR_CODE(file_idx.error, ERROR_DIRECTORY);
}

// Spec: [MS-FSA] 2.1.5.1 & Win32 File Streams -- opening a directory with a
// non-$I30 named $INDEX_ALLOCATION stream fails ERROR_INVALID_PARAMETER
// (STATUS_INVALID_PARAMETER) on NTFS.
TEST_F(StreamsTest, DirectoryNamedIndexAllocationFailsInvalidParameter) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring probe_dir = TestPath(L"idx_named_probe_dir");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(probe_dir.c_str(), nullptr));
  auto bogus_idx =
      core::CreateWin32File(probe_dir + L":bogus:$INDEX_ALLOCATION",
                            FILE_LIST_DIRECTORY | SYNCHRONIZE, core::kShareAll,
                            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  EXPECT_FALSE(bogus_idx);
  EXPECT_WIN32_ERROR_CODE(bogus_idx.error, ERROR_INVALID_PARAMETER);
}

// Spec: Win32 FindFirstStreamW / FindNextStreamW — enumerating a base file
// returns the exact multiset of ::$DATA and named :$DATA streams.
TEST_F(StreamsTest, FindStreamsOnBaseFileStrictMultiset) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  // Plain file reports strictly {"::$DATA"}.
  const std::wstring f1 = TestPath(L"find_file_1.dat");
  ASSERT_TRUE(CreateNewEmpty(f1));
  EXPECT_TRUE(streams_internal::CheckStreamNames(f1, {L"::$DATA"}));
  ASSERT_WIN32_TRUE(::DeleteFileW(f1.c_str()));
  EXPECT_TRUE(streams_internal::CheckStreamsMissing(f1));

  // File with :foo and :bar (short syntax and explicit :$DATA suffix syntax).
  constexpr std::array<std::wstring_view, 2> kSuffixes = {L"", L":$DATA"};
  for (size_t idx = 0; idx < kSuffixes.size(); ++idx) {
    const std::wstring f =
        TestPath(L"find_file_" + std::to_wstring(idx + 2) + L".dat");
    const std::wstring type_sfx(kSuffixes[idx]);
    ASSERT_TRUE(CreateNewEmpty(f + L":foo" + type_sfx));
    ASSERT_TRUE(CreateNewEmpty(f + L":bar" + type_sfx));
    EXPECT_TRUE(streams_internal::CheckStreamNames(
        f, {L"::$DATA", L":foo:$DATA", L":bar:$DATA"}));

    ASSERT_WIN32_TRUE(::DeleteFileW(f.c_str()));
    EXPECT_TRUE(streams_internal::CheckStreamsMissing(f));
  }
}

// Spec: Win32 FindFirstStreamW — passing a stream path ("f:bar") enumerates
// every stream of the owning file f, not just the named stream.
TEST_F(StreamsTest, FindStreamsOnStreamPathEnumeratesAllStreams) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring f = TestPath(L"find_stream_path.dat");
  ASSERT_TRUE(CreateNewEmpty(f + L":foo"));
  ASSERT_TRUE(CreateNewEmpty(f + L":bar"));
  ASSERT_WIN32_TRUE(::DeleteFileW((f + L":foo").c_str()));

  EXPECT_TRUE(streams_internal::CheckStreamNames(f + L":bar",
                                                 {L"::$DATA", L":bar:$DATA"}));

  ASSERT_WIN32_TRUE(::DeleteFileW(f.c_str()));
  EXPECT_TRUE(streams_internal::CheckStreamsMissing(f));
}

// Spec: Win32 FindFirstStreamW — a plain directory returns ERROR_HANDLE_EOF,
// while directories with ADS enumerate only named :$DATA streams.
TEST_F(StreamsTest, FindStreamsOnDirectoryStrictMultiset) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  // Plain directory returns ERROR_HANDLE_EOF directly from FindFirstStreamW.
  const std::wstring d1 = TestPath(L"find_dir_1");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(d1.c_str(), nullptr));
  {
    WIN32_FIND_STREAM_DATA data{};
    ::SetLastError(ERROR_SUCCESS);
    core::UniqueFindHandle find(
        ::FindFirstStreamW(d1.c_str(), FindStreamInfoStandard, &data, 0));
    const DWORD err = ::GetLastError();
    EXPECT_FALSE(find.valid());
    EXPECT_WIN32_ERROR_CODE(err, ERROR_HANDLE_EOF);
  }
  ASSERT_WIN32_TRUE(::RemoveDirectoryW(d1.c_str()));
  EXPECT_TRUE(streams_internal::CheckStreamsMissing(d1));

  // Directories with :foo and :bar (short and explicit :$DATA syntax) have NO
  // ::$DATA entry.
  constexpr std::array<std::wstring_view, 2> kSuffixes = {L"", L":$DATA"};
  for (size_t idx = 0; idx < kSuffixes.size(); ++idx) {
    const std::wstring d = TestPath(L"find_dir_" + std::to_wstring(idx + 2));
    const std::wstring type_sfx(kSuffixes[idx]);
    ASSERT_WIN32_TRUE(::CreateDirectoryW(d.c_str(), nullptr));
    ASSERT_TRUE(CreateNewEmpty(d + L":foo" + type_sfx));
    ASSERT_TRUE(CreateNewEmpty(d + L":bar" + type_sfx));
    EXPECT_TRUE(
        streams_internal::CheckStreamNames(d, {L":foo:$DATA", L":bar:$DATA"}));
    ASSERT_WIN32_TRUE(::RemoveDirectoryW(d.c_str()));
    EXPECT_TRUE(streams_internal::CheckStreamsMissing(d));
  }
}

// Spec: Win32 FindFirstStreamW — stream enumeration scales past 100 named
// alternate streams without drops or duplicate entries.
TEST_F(StreamsTest, FindStreamsHundredStreamsStrictMultiset) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"hundred_streams.dat");
  std::vector<std::wstring> expected;
  expected.reserve(101);
  expected.push_back(L"::$DATA");

  for (int i = 0; i < 100; ++i) {
    const std::wstring suffix = L":strm" + std::to_wstring(i);
    ASSERT_TRUE(CreateNewEmpty(base + suffix)) << "stream index " << i;
    expected.push_back(suffix + L":$DATA");
  }

  EXPECT_TRUE(streams_internal::CheckStreamNames(base, expected));

  ASSERT_WIN32_TRUE(::DeleteFileW(base.c_str()));
  EXPECT_TRUE(streams_internal::CheckStreamsMissing(base));
}

// Spec: [MS-FSA] 2.1.5.12.29 FileStreamInformation — small buffers return
// STATUS_BUFFER_OVERFLOW; plain directories return STATUS_SUCCESS (0 bytes).
TEST_F(StreamsTest, NtQueryFileStreamInformationSmallBufferAndDir) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const auto &ntdll = core::Ntdll();
  ASSERT_NE(ntdll.NtQueryInformationFile, nullptr);

  const std::wstring base = TestPath(L"nt_stream_info.dat");
  const std::string main_data(17, 'P');
  const std::string alpha_data(43, 'Q');
  ASSERT_WIN32_OK(core::WriteFileContents(base, main_data));
  ASSERT_WIN32_OK(core::WriteFileContents(base + L":alpha", alpha_data));

  auto file_h = core::CreateWin32File(base, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                      core::kShareAll, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(file_h);
  auto alpha_h = core::CreateWin32File(
      base + L":alpha", FILE_READ_ATTRIBUTES | SYNCHRONIZE, core::kShareAll,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(alpha_h);

  auto main_std = core::QueryStandardInfo(file_h.value->get());
  auto alpha_std = core::QueryStandardInfo(alpha_h.value->get());
  ASSERT_NT_STATUS(main_std.status, STATUS_SUCCESS);
  ASSERT_NT_STATUS(alpha_std.status, STATUS_SUCCESS);
  const int64_t main_alloc = main_std.value->allocation_size.QuadPart;
  const int64_t alpha_alloc = alpha_std.value->allocation_size.QuadPart;

  // Buffer large enough for the fixed 24-byte header but smaller than the
  // shortest entry (::$DATA requires 24 + 14 = 38 bytes) returns
  // STATUS_BUFFER_OVERFLOW with 0 bytes written.
  {
    std::vector<uint8_t> tiny_buf(32, 0);
    nt::IoStatusBlock tiny_iosb{};
    tiny_iosb.information = 0xDEADBEEFu;
    const NTSTATUS tiny_st = ntdll.NtQueryInformationFile(
        file_h.value->get(), &tiny_iosb, tiny_buf.data(),
        static_cast<ULONG>(tiny_buf.size()),
        nt::FileInfoClass::FileStreamInformation);
    EXPECT_NT_STATUS(tiny_st, STATUS_BUFFER_OVERFLOW);
    EXPECT_EQ(tiny_iosb.information, ULONG_PTR{0});
  }

  // Buffer large enough for one entry (::$DATA = 40 bytes aligned,
  // :alpha:$DATA = 48 bytes) but too small for both streams deterministically
  // returns STATUS_BUFFER_OVERFLOW with the first complete entry populated.
  std::vector<uint8_t> small_buf(48, 0);
  nt::IoStatusBlock iosb{};
  const NTSTATUS small_st =
      ntdll.NtQueryInformationFile(file_h.value->get(), &iosb, small_buf.data(),
                                   static_cast<ULONG>(small_buf.size()),
                                   nt::FileInfoClass::FileStreamInformation);
  EXPECT_NT_STATUS(small_st, STATUS_BUFFER_OVERFLOW);
  ASSERT_GE(static_cast<size_t>(iosb.information),
            offsetof(nt::FileStreamInfo, stream_name));
  ASSERT_LE(static_cast<size_t>(iosb.information), small_buf.size());
  ULONG next_entry_offset = 0;
  std::memcpy(
      &next_entry_offset,
      small_buf.data() + offsetof(nt::FileStreamInfo, next_entry_offset),
      sizeof(next_entry_offset));
  EXPECT_EQ(next_entry_offset, ULONG{0});
  std::string parse_err;
  const auto partial_entries = core::ParseStreamInfoBuffer(
      std::span<const uint8_t>(small_buf.data(),
                               static_cast<size_t>(iosb.information)),
      &parse_err);
  EXPECT_TRUE(parse_err.empty()) << parse_err;
  ASSERT_EQ(partial_entries.size(), size_t{1});
  if (partial_entries[0].name == L"::$DATA") {
    EXPECT_TRUE(
        CheckUniqueStreamEntry(partial_entries, L"::$DATA", 17, main_alloc));
  } else if (partial_entries[0].name == L":alpha:$DATA") {
    EXPECT_TRUE(CheckUniqueStreamEntry(partial_entries, L":alpha:$DATA", 43,
                                       alpha_alloc));
  } else {
    ADD_FAILURE() << "Unexpected partial stream name: '"
                  << core::WideToUtf8(partial_entries[0].name) << "'";
  }

  // Properly sized query returns full multiset with exact StreamSize and
  // StreamAllocationSize matching FileStandardInformation.
  auto nt_streams = core::ListStreamsNt(file_h.value->get());
  ASSERT_NT_SUCCESS(nt_streams.status);
  ASSERT_TRUE(nt_streams.value.has_value());
  EXPECT_MULTISET_EQ(streams_internal::ExtractStreamNames(*nt_streams.value),
                     (std::vector<std::wstring>{L"::$DATA", L":alpha:$DATA"}));
  EXPECT_TRUE(
      CheckUniqueStreamEntry(*nt_streams.value, L"::$DATA", 17, main_alloc));
  EXPECT_TRUE(CheckUniqueStreamEntry(*nt_streams.value, L":alpha:$DATA", 43,
                                     alpha_alloc));

  // Newly created empty streams report both StreamSize and
  // StreamAllocationSize == 0.
  {
    const std::wstring empty_base = TestPath(L"nt_stream_empty.dat");
    ASSERT_TRUE(CreateNewEmpty(empty_base));
    ASSERT_TRUE(CreateNewEmpty(empty_base + L":empty"));
    auto empty_h = core::CreateWin32File(
        empty_base, FILE_READ_ATTRIBUTES | SYNCHRONIZE, core::kShareAll,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(empty_h);
    auto empty_streams = core::ListStreamsNt(empty_h.value->get());
    ASSERT_NT_STATUS(empty_streams.status, STATUS_SUCCESS);
    ASSERT_TRUE(empty_streams.value.has_value());
    EXPECT_TRUE(CheckUniqueStreamEntry(*empty_streams.value, L"::$DATA", 0, 0));
    EXPECT_TRUE(
        CheckUniqueStreamEntry(*empty_streams.value, L":empty:$DATA", 0, 0));
  }

  // Plain directory with no ADS returns STATUS_SUCCESS and Information == 0.
  const std::wstring dir = TestPath(L"nt_stream_empty_dir");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir.c_str(), nullptr));
  auto dir_h = core::CreateWin32File(dir, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                     core::kShareAll, OPEN_EXISTING,
                                     FILE_FLAG_BACKUP_SEMANTICS);
  ASSERT_WIN32_OK(dir_h);

  std::vector<uint8_t> dir_buf(4096, 0);
  nt::IoStatusBlock dir_iosb{};
  const NTSTATUS dir_st = ntdll.NtQueryInformationFile(
      dir_h.value->get(), &dir_iosb, dir_buf.data(),
      static_cast<ULONG>(dir_buf.size()),
      nt::FileInfoClass::FileStreamInformation);
  EXPECT_NT_STATUS(dir_st, STATUS_SUCCESS);
  EXPECT_EQ(dir_iosb.information, ULONG_PTR{0});

  auto dir_streams = core::ListStreamsNt(dir_h.value->get());
  ASSERT_NT_SUCCESS(dir_streams.status);
  ASSERT_TRUE(dir_streams.value.has_value());
  EXPECT_TRUE(dir_streams.value->empty());
}

// Spec: [MS-FSA] 2.1.5.1 & Win32 File Streams — stream names match
// case-insensitively while preserving original creation casing in queries.
TEST_F(StreamsTest, StreamCaseInsensitiveLookupAndPreservation) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"case_stream.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(base + L":MixedStream", "case-data"));

  EXPECT_TRUE(helpers::CheckFileContents(base + L":mixedstream", "case-data"));
  EXPECT_TRUE(helpers::CheckFileContents(base + L":MIXEDSTREAM", "case-data"));
  EXPECT_TRUE(CheckCreateNewExists(base + L":mixedstream"));
  EXPECT_TRUE(streams_internal::CheckStreamNames(
      base, {L"::$DATA", L":MixedStream:$DATA"}));

  // Overwriting via a different-cased alias preserves original stored casing.
  {
    auto h = core::CreateWin32FileEx(base + L":MIXEDSTREAM", GENERIC_WRITE, 0,
                                     CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h);
    EXPECT_WIN32_ERROR_CODE(h.last_error, ERROR_ALREADY_EXISTS);
    const std::string updated = "case-updated";
    ASSERT_WIN32_OK(
        core::WriteAllBytes(h.handle.get(), updated.data(), updated.size()));
  }
  EXPECT_TRUE(
      helpers::CheckFileContents(base + L":MixedStream", "case-updated"));
  EXPECT_TRUE(streams_internal::CheckStreamNames(
      base, {L"::$DATA", L":MixedStream:$DATA"}));

  // Non-ASCII Unicode stream names fold via $UpCase while preserving creation
  // casing.
  const std::wstring uni_lower = base + L":caf\u00E9";
  const std::wstring uni_upper = base + L":CAF\u00C9";
  ASSERT_WIN32_OK(core::WriteFileContents(uni_lower, "uni-data"));
  EXPECT_TRUE(helpers::CheckFileContents(uni_upper, "uni-data"));
  EXPECT_TRUE(CheckCreateNewExists(uni_upper));
  EXPECT_TRUE(streams_internal::CheckStreamNames(
      base, {L"::$DATA", L":MixedStream:$DATA", L":caf\u00E9:$DATA"}));
}

// Spec: [MS-FSA] 2.1.5.15.3 & Win32 File Streams — deleting a named ADS
// removes only that stream, while deleting ::$DATA removes the entire file.
TEST_F(StreamsTest, DeleteDefaultStreamByExplicitName) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring f1 = TestPath(L"del_default_1.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(f1, "main-1"));
  ASSERT_WIN32_OK(core::WriteFileContents(f1 + L":a", "alt-a"));

  // Deleting :a leaves f1 intact.
  ASSERT_WIN32_TRUE(::DeleteFileW((f1 + L":a").c_str()));
  EXPECT_WIN32_ERROR(::DeleteFileW((f1 + L":a").c_str()), ERROR_FILE_NOT_FOUND);
  EXPECT_TRUE(helpers::CheckFileContents(f1, "main-1"));

  // Deleting f1::$DATA deletes the entire file and attached alternate streams.
  ASSERT_WIN32_OK(core::WriteFileContents(f1 + L":b", "alt-b"));
  ASSERT_WIN32_TRUE(::DeleteFileW((f1 + L"::$DATA").c_str()));
  EXPECT_TRUE(helpers::CheckFileNotFound(f1));
  auto r1_b = core::ReadFileContents(f1 + L":b");
  EXPECT_FALSE(r1_b);
  EXPECT_WIN32_ERROR_CODE(r1_b.error, ERROR_FILE_NOT_FOUND);

  // Deleting plain f2 also deletes all attached streams.
  const std::wstring f2 = TestPath(L"del_default_2.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(f2, "main-2"));
  ASSERT_WIN32_OK(core::WriteFileContents(f2 + L":c", "alt-c"));
  ASSERT_WIN32_TRUE(::DeleteFileW(f2.c_str()));
  auto r2_c = core::ReadFileContents(f2 + L":c");
  EXPECT_FALSE(r2_c);
  EXPECT_WIN32_ERROR_CODE(r2_c.error, ERROR_FILE_NOT_FOUND);
}

// Spec: [MS-FSA] 2.1.5.1 & Win32 File Streams — malformed stream syntax
// fails ERROR_INVALID_NAME and dir::$DATA fails STATUS_FILE_IS_A_DIRECTORY.
TEST_F(StreamsTest, InvalidStreamSyntaxAndDirectoryDataStreamRejected) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"invalid_syntax.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(base, "valid"));

  for (const std::wstring &bad :
       {base + L":", base + L"::", base + L":a:", base + L":a:b",
        base + L":a:$BOGUS", base + L"::$BOGUS"}) {
    auto res = core::CreateWin32File(bad, GENERIC_WRITE, core::kShareAll,
                                     CREATE_NEW, FILE_ATTRIBUTE_NORMAL);
    EXPECT_FALSE(res) << "Unexpectedly succeeded on " << core::WideToUtf8(bad);
    EXPECT_WIN32_ERROR_CODE(res.error, ERROR_INVALID_NAME)
        << "Path: " << core::WideToUtf8(bad);
  }

  // Opening/creating default unnamed ::$DATA stream on a directory fails.
  const std::wstring dir = TestPath(L"invalid_dir_data");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir.c_str(), nullptr));

  auto dir_data_win32 =
      core::CreateWin32File(dir + L"::$DATA", GENERIC_WRITE, core::kShareAll,
                            OPEN_ALWAYS, FILE_FLAG_BACKUP_SEMANTICS);
  EXPECT_FALSE(dir_data_win32);
  EXPECT_WIN32_ERROR_CODE(dir_data_win32.error, ERROR_ACCESS_DENIED);

  auto dir_data_nt = core::NtCreateFilePath(
      TestNtPath(L"invalid_dir_data::$DATA"), GENERIC_WRITE | SYNCHRONIZE,
      FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileOpenIf,
      nt::kFileSynchronousIoNonalert);
  EXPECT_FALSE(dir_data_nt);
  EXPECT_NT_STATUS(dir_data_nt.status, STATUS_FILE_IS_A_DIRECTORY);
}

// Spec: [MS-FSA] 2.1.5.1 / WDK NtCreateFile -- opening or creating an alternate
// data stream relative to an open base file handle (RootDirectory = h_base,
// ObjectName = L":rel_ads") attaches the stream to the same file.
TEST_F(StreamsTest, HandleRelativeAlternateStreamOpen) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"rel_ads_base.dat");
  const std::string base_payload = "base-stream-content";
  const std::string rel_payload = "handle-relative-ads-payload";
  ASSERT_WIN32_OK(core::WriteFileContents(base, base_payload));

  {
    auto h_base = core::CreateWin32File(
        base, FILE_READ_ATTRIBUTES | SYNCHRONIZE, core::kShareAll,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h_base);

    // Create :rel_ads relative to the open base file handle.
    {
      auto h_rel = core::NtCreateFilePath(
          L":rel_ads",
          FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
          FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileCreate,
          nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
          /*root_directory=*/h_base.value->get());
      ASSERT_NT_SUCCESS(h_rel.status);
      ASSERT_TRUE(h_rel.value.has_value());
      EXPECT_EQ(h_rel.information, nt::kFileCreated);

      auto wr = core::WriteAllBytes(h_rel.value->get(), rel_payload.data(),
                                    rel_payload.size());
      ASSERT_WIN32_OK(wr);

      auto base_idx = core::GetFileIndex(h_base.value->get());
      auto rel_idx = core::GetFileIndex(h_rel.value->get());
      ASSERT_WIN32_OK(base_idx);
      ASSERT_WIN32_OK(rel_idx);
      EXPECT_EQ(*base_idx.value, *rel_idx.value);
    }

    // Reopen :rel_ads relative to h_base and read back.
    {
      auto h_rel_rd = core::NtCreateFilePath(
          L":rel_ads", FILE_READ_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
          core::kShareAll, nt::kFileOpen,
          nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
          /*root_directory=*/h_base.value->get());
      ASSERT_NT_SUCCESS(h_rel_rd.status);
      ASSERT_TRUE(h_rel_rd.value.has_value());
      auto rd = core::ReadAllBytes(h_rel_rd.value->get());
      ASSERT_WIN32_OK(rd);
      EXPECT_EQ(*rd.value, rel_payload);
    }
  }

  // Verify accessible via full Win32 path and visible in stream enumeration.
  EXPECT_TRUE(helpers::CheckFileContents(base, base_payload));
  EXPECT_TRUE(helpers::CheckFileContents(base + L":rel_ads", rel_payload));
  EXPECT_TRUE(streams_internal::CheckStreamNames(
      base, {L"::$DATA", L":rel_ads:$DATA"}));
}

// Spec: [MS-FSA] 2.1.5.1 / WDK NtCreateFile -- opening or creating ":rel_ads"
// relative to a handle opened via the explicit "base::$DATA" default-stream
// alias attaches the alternate stream identically to opening bare "base".
TEST_F(StreamsTest, HandleRelativeAlternateStreamOpenFromDefaultDataAlias) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"rel_ads_default_alias.dat");
  const std::string base_payload = "base-stream-content";
  const std::string rel_payload = "handle-relative-alias-ads-payload";
  ASSERT_WIN32_OK(core::WriteFileContents(base, base_payload));

  {
    auto h_base = core::CreateWin32File(
        base + L"::$DATA", FILE_READ_ATTRIBUTES | SYNCHRONIZE, core::kShareAll,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h_base);

    {
      auto h_rel = core::NtCreateFilePath(
          L":rel_ads",
          FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
          FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileCreate,
          nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
          /*root_directory=*/h_base.value->get());
      ASSERT_NT_STATUS(h_rel.status, STATUS_SUCCESS);
      ASSERT_TRUE(h_rel.value.has_value());
      EXPECT_EQ(h_rel.information, nt::kFileCreated);

      ASSERT_WIN32_OK(core::WriteAllBytes(
          h_rel.value->get(), rel_payload.data(), rel_payload.size()));

      auto base_idx = core::GetFileIndex(h_base.value->get());
      auto rel_idx = core::GetFileIndex(h_rel.value->get());
      ASSERT_WIN32_OK(base_idx);
      ASSERT_WIN32_OK(rel_idx);
      EXPECT_EQ(*base_idx.value, *rel_idx.value);
    }

    {
      auto h_rel_rd = core::NtCreateFilePath(
          L":rel_ads", FILE_READ_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
          core::kShareAll, nt::kFileOpen,
          nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
          /*root_directory=*/h_base.value->get());
      ASSERT_NT_STATUS(h_rel_rd.status, STATUS_SUCCESS);
      ASSERT_TRUE(h_rel_rd.value.has_value());
      auto rd = core::ReadAllBytes(h_rel_rd.value->get());
      ASSERT_WIN32_OK(rd);
      EXPECT_EQ(*rd.value, rel_payload);
    }
  }

  EXPECT_TRUE(helpers::CheckFileContents(base, base_payload));
  EXPECT_TRUE(helpers::CheckFileContents(base + L":rel_ads", rel_payload));
  EXPECT_TRUE(streams_internal::CheckStreamNames(
      base, {L"::$DATA", L":rel_ads:$DATA"}));
}

// Spec: [MS-FSCC] 2.1.5.3 Streamname — a stream name is at most 255
// characters; a 256-character name is rejected as an invalid name.
TEST_F(StreamsTest, StreamNameLengthLimit255) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  // Extended-length path: base + ':' + 255 characters exceeds MAX_PATH.
  const std::wstring base = TestExtendedPath(L"name_len.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(base, "base"));

  const std::wstring max_name = L":" + std::wstring(255, L'n');
  const std::wstring over_name = L":" + std::wstring(256, L'n');

  ASSERT_WIN32_OK(core::WriteFileContents(base + max_name, "max-name"));
  EXPECT_TRUE(helpers::CheckFileContents(base + max_name, "max-name"));
  EXPECT_TRUE(
      helpers::CheckFileContents(base + max_name + L":$DATA", "max-name"));
  EXPECT_TRUE(CheckCreateNewExists(base + max_name + L":$DATA"));
  EXPECT_TRUE(streams_internal::CheckStreamNames(
      base, {L"::$DATA", max_name + L":$DATA"}));

  for (const std::wstring &bad_over :
       {base + over_name, base + over_name + L":$DATA"}) {
    auto over = core::CreateWin32File(bad_over, GENERIC_WRITE, core::kShareAll,
                                      CREATE_NEW, FILE_ATTRIBUTE_NORMAL);
    EXPECT_FALSE(over) << core::WideToUtf8(bad_over);
    EXPECT_WIN32_ERROR_CODE(over.error, ERROR_INVALID_NAME)
        << core::WideToUtf8(bad_over);
  }
  EXPECT_TRUE(streams_internal::CheckStreamNames(
      base, {L"::$DATA", max_name + L":$DATA"}));
}

// Spec: [MS-FSCC] 2.1.5.3 Streamname — unlike file names, stream names may
// contain control characters (OLE property sets rely on
// ":\x05SummaryInformation").
TEST_F(StreamsTest, StreamNameAllowsControlCharacters) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"ctrl_name.dat");
  const std::wstring stream_name =
      std::wstring(L":\x05") + L"SummaryInformation";

  ASSERT_WIN32_OK(
      core::WriteFileContents(base + stream_name, "ole-property-set"));
  EXPECT_TRUE(
      helpers::CheckFileContents(base + stream_name, "ole-property-set"));
  EXPECT_TRUE(streams_internal::CheckStreamNames(
      base, {L"::$DATA", stream_name + L":$DATA"}));
}

// Spec: Win32 CopyFileW — copying a file copies its default data stream and
// every named alternate data stream, leaving the source untouched.
TEST_F(StreamsTest, CopyFileWPreservesAlternateStreams) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring src = TestPath(L"copy_src.dat");
  const std::wstring dst = TestPath(L"copy_dst.dat");
  const std::string primary_payload = "copy-primary-payload";
  const std::string meta_payload = "copy-meta-payload";
  const std::string extra_payload(4096, 'E');

  ASSERT_WIN32_OK(core::WriteFileContents(src, primary_payload));
  ASSERT_WIN32_OK(core::WriteFileContents(src + L":meta", meta_payload));
  ASSERT_WIN32_OK(core::WriteFileContents(src + L":extra", extra_payload));

  ASSERT_WIN32_TRUE(
      ::CopyFileW(src.c_str(), dst.c_str(), /*bFailIfExists=*/TRUE));

  EXPECT_TRUE(streams_internal::CheckStreamNames(
      dst, {L"::$DATA", L":meta:$DATA", L":extra:$DATA"}));
  EXPECT_TRUE(helpers::CheckFileContents(dst, primary_payload));
  EXPECT_TRUE(helpers::CheckFileContents(dst + L":meta", meta_payload));
  EXPECT_TRUE(helpers::CheckFileContents(dst + L":extra", extra_payload));

  EXPECT_TRUE(streams_internal::CheckStreamNames(
      src, {L"::$DATA", L":meta:$DATA", L":extra:$DATA"}));
  EXPECT_TRUE(helpers::CheckFileContents(src, primary_payload));
  EXPECT_TRUE(helpers::CheckFileContents(src + L":meta", meta_payload));
  EXPECT_TRUE(helpers::CheckFileContents(src + L":extra", extra_payload));
}

// Spec: [MS-FSA] 2.1.5.1 & [MS-FSCC] 2.1.5.3 / CreateFileW & NtCreateFile -- a
// volume/mount root accepts named :$DATA streams via both slash-prefixed
// ("\:<stream>") and handle-relative (":<stream>") opens, shares FileIndex with
// the root, enumerates in FileStreamInformation (without ::$DATA), supports
// same-base stream rename, and deletes cleanly via DeleteFileW and
// FILE_DELETE_ON_CLOSE without disturbing the mount root.
TEST_F(StreamsTest, MountRootNamedDataStreams) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);
  REQUIRE_VOLUME_ROOT();
  // Standard users lack FILE_WRITE_DATA on an NTFS volume root.
  REQUIRE_ADMIN();

  const bool is_direct_root = IsDirectVolumeRoot(Root());
  const std::wstring root_prefix =
      RootPrefixWithSlash(Root(), /*use_extended=*/false);
  const std::wstring tag = TempDir().Basename();
  const std::wstring name_a = L"root_ads_a_" + tag;
  const std::wstring name_b = L"root_ads_b_" + tag;
  const std::wstring name_ren = L"root_ads_ren_" + tag;
  const std::wstring spec_a = L":" + name_a;
  const std::wstring spec_b = L":" + name_b;
  const std::wstring spec_ren = L":" + name_ren;
  const std::wstring path_a = root_prefix + spec_a;
  const std::wstring path_b = root_prefix + spec_b;
  const std::wstring path_ren = root_prefix + spec_ren;

  auto root_h = OpenMountRootHandle(Root(), FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_WIN32_OK(root_h);
  auto root_idx = core::GetFileIndex(root_h.value->get());
  ASSERT_WIN32_OK(root_idx);

  // Declared after root_h so destructor cleans up before root_h closes.
  ScopedRootStreamCleanup cleanup(root_h.value->get());
  cleanup.Track(spec_a);
  cleanup.Track(spec_b);
  cleanup.Track(spec_ren);

  const std::string payload_a = "mount-root-path-stream-payload";
  if (is_direct_root) {
    // Path-based create, write, read, explicit :$DATA alias, and FileIndex.
    // Skipped on directory-junction mount points because the hosting NTFS
    // volume rejects "<junction>\:<stream>" before traversing the junction.
    ASSERT_TRUE(CreateNewEmpty(path_a));
    EXPECT_TRUE(CheckCreateNewExists(path_a));
    EXPECT_TRUE(CheckCreateNewExists(path_a + L":$DATA"));
    ASSERT_WIN32_OK(core::WriteFileContents(path_a, payload_a));
    EXPECT_TRUE(helpers::CheckFileContents(path_a, payload_a));
    EXPECT_TRUE(helpers::CheckFileContents(path_a + L":$DATA", payload_a));

    auto idx_a = core::QueryPathFileIndex(path_a);
    ASSERT_WIN32_OK(idx_a);
    EXPECT_EQ(*idx_a.value, *root_idx.value);
  } else {
    auto rel_a_create = core::NtCreateFilePath(
        spec_a,
        FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileCreate,
        nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
        /*root_directory=*/root_h.value->get());
    ASSERT_NT_SUCCESS(rel_a_create.status);
    ASSERT_TRUE(rel_a_create.value.has_value());
    EXPECT_EQ(rel_a_create.information, nt::kFileCreated);
    ASSERT_WIN32_OK(core::WriteAllBytes(rel_a_create.value->get(),
                                        payload_a.data(), payload_a.size()));
    auto idx_a = core::GetFileIndex(rel_a_create.value->get());
    ASSERT_WIN32_OK(idx_a);
    EXPECT_EQ(*idx_a.value, *root_idx.value);
  }

  // Handle-relative NT open on the mount root handle reads spec_a (and checks
  // its explicit :$DATA alias) and creates spec_b (exercising ":<stream>"
  // without a leading '\').
  int64_t alloc_a = -1;
  {
    auto rel_a = core::NtCreateFilePath(
        spec_a, FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileOpen,
        nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
        /*root_directory=*/root_h.value->get());
    ASSERT_NT_SUCCESS(rel_a.status);
    ASSERT_TRUE(rel_a.value.has_value());
    auto bytes = core::ReadAllBytes(rel_a.value->get());
    ASSERT_WIN32_OK(bytes);
    EXPECT_EQ(*bytes.value, payload_a);
    auto std_a = core::QueryStandardInfo(rel_a.value->get());
    ASSERT_NT_STATUS(std_a.status, STATUS_SUCCESS);
    alloc_a = std_a.value->allocation_size.QuadPart;

    auto rel_a_dup = core::NtCreateFilePath(
        spec_a + L":$DATA", FILE_WRITE_DATA | SYNCHRONIZE,
        FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileCreate,
        nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
        /*root_directory=*/root_h.value->get());
    EXPECT_FALSE(rel_a_dup);
    EXPECT_NT_STATUS(rel_a_dup.status, STATUS_OBJECT_NAME_COLLISION);
  }

  const std::string payload_b = "mount-root-relative-stream-payload";
  int64_t alloc_b = -1;
  {
    auto rel_b = core::NtCreateFilePath(
        spec_b,
        FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileCreate,
        nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
        /*root_directory=*/root_h.value->get());
    ASSERT_NT_SUCCESS(rel_b.status);
    ASSERT_TRUE(rel_b.value.has_value());
    EXPECT_EQ(rel_b.information, nt::kFileCreated);
    ASSERT_WIN32_OK(core::WriteAllBytes(rel_b.value->get(), payload_b.data(),
                                        payload_b.size()));
    auto std_b = core::QueryStandardInfo(rel_b.value->get());
    ASSERT_NT_STATUS(std_b.status, STATUS_SUCCESS);
    alloc_b = std_b.value->allocation_size.QuadPart;
    auto idx_b = core::GetFileIndex(rel_b.value->get());
    ASSERT_WIN32_OK(idx_b);
    EXPECT_EQ(*idx_b.value, *root_idx.value);
  }
  if (is_direct_root) {
    EXPECT_TRUE(helpers::CheckFileContents(path_b, payload_b));
  }

  // FileStreamInformation on the mount root lists each named stream exactly
  // once with matching StreamSize and StreamAllocationSize, and never includes
  // an unnamed ::$DATA stream (directories have no default $DATA).
  {
    auto streams = core::ListStreamsNt(root_h.value->get());
    ASSERT_NT_SUCCESS(streams.status);
    ASSERT_TRUE(streams.value.has_value());
    EXPECT_TRUE(CheckUniqueStreamEntry(*streams.value, spec_a + L":$DATA",
                                       static_cast<int64_t>(payload_a.size()),
                                       alloc_a));
    EXPECT_TRUE(CheckUniqueStreamEntry(*streams.value, spec_b + L":$DATA",
                                       static_cast<int64_t>(payload_b.size()),
                                       alloc_b));
    EXPECT_FALSE(ContainsStreamNameIgnoreCase(*streams.value, L"::$DATA"));
  }

  // Same-base stream rename and DeleteFileW on direct volume roots; on
  // junction mount points, delete spec_a via handle-relative SetDisposition.
  if (is_direct_root) {
    {
      auto h_ren =
          core::CreateWin32File(path_a, DELETE | SYNCHRONIZE, core::kShareAll,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
      ASSERT_WIN32_OK(h_ren);
      auto ren_res = core::SetRenameInfo(h_ren.value->get(), spec_ren,
                                         /*root_dir=*/nullptr,
                                         /*replace_if_exists=*/false);
      ASSERT_NT_SUCCESS(ren_res.status);
    }
    EXPECT_TRUE(streams_internal::CheckStreamAbsent(path_a));
    EXPECT_TRUE(helpers::CheckFileContents(path_ren, payload_a));

    ASSERT_WIN32_TRUE(::DeleteFileW(path_ren.c_str()));
    EXPECT_TRUE(streams_internal::CheckStreamAbsent(path_ren));
  } else {
    {
      auto h_del = core::NtCreateFilePath(
          spec_a, DELETE | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL, core::kShareAll,
          nt::kFileOpen,
          nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
          /*root_directory=*/root_h.value->get());
      ASSERT_NT_STATUS(h_del.status, STATUS_SUCCESS);
      ASSERT_TRUE(h_del.value.has_value());
      auto disp =
          core::SetDisposition(h_del.value->get(), /*delete_file=*/true);
      ASSERT_NT_STATUS(disp.status, STATUS_SUCCESS);
    }
    auto missing_a = core::NtCreateFilePath(
        spec_a, FILE_READ_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
        core::kShareAll, nt::kFileOpen,
        nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
        /*root_directory=*/root_h.value->get());
    EXPECT_FALSE(missing_a);
    EXPECT_NT_STATUS(missing_a.status, STATUS_OBJECT_NAME_NOT_FOUND);
  }

  // Delete spec_b via handle-relative FILE_DELETE_ON_CLOSE; verify absent.
  {
    auto h_doc = core::NtCreateFilePath(
        spec_b, DELETE | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL, core::kShareAll,
        nt::kFileOpen,
        nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert |
            nt::kFileDeleteOnClose,
        /*root_directory=*/root_h.value->get());
    ASSERT_NT_SUCCESS(h_doc.status);
    ASSERT_TRUE(h_doc.value.has_value());
  }
  {
    auto missing_b = core::NtCreateFilePath(
        spec_b, FILE_READ_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
        core::kShareAll, nt::kFileOpen,
        nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
        /*root_directory=*/root_h.value->get());
    EXPECT_FALSE(missing_b);
    EXPECT_NT_STATUS(missing_b.status, STATUS_OBJECT_NAME_NOT_FOUND);
  }

  {
    auto streams_after = core::ListStreamsNt(root_h.value->get());
    ASSERT_NT_SUCCESS(streams_after.status);
    ASSERT_TRUE(streams_after.value.has_value());
    EXPECT_FALSE(
        ContainsStreamNameIgnoreCase(*streams_after.value, spec_a + L":$DATA"));
    EXPECT_FALSE(
        ContainsStreamNameIgnoreCase(*streams_after.value, spec_b + L":$DATA"));
    EXPECT_FALSE(ContainsStreamNameIgnoreCase(*streams_after.value,
                                              spec_ren + L":$DATA"));
  }

  const std::wstring sentinel = TestPath(L"root_stream_intact.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(sentinel, "root-healthy"));
  EXPECT_TRUE(helpers::CheckFileContents(sentinel, "root-healthy"));
}

// Spec: [MS-FSA] 2.1.5.1 & [MS-FSA] 2.1.5.6.3 / NtCreateFile &
// FileDispositionInformation -- a volume/mount root opens through its
// ::$INDEX_ALLOCATION and :$I30:$INDEX_ALLOCATION directory index aliases (both
// slash-prefixed and handle-relative), shares FileIndex, omits '.' and '..'
// during enumeration, rejects ::$DATA (and FILE_NON_DIRECTORY_FILE on
// build 26100+) with STATUS_FILE_IS_A_DIRECTORY, and rejects delete disposition
// while non-empty.
TEST_F(StreamsTest, MountRootIndexAllocationAliases) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);
  REQUIRE_VOLUME_ROOT();
  // Standard users lack DELETE right on an NTFS volume root.
  REQUIRE_ADMIN();

  const bool is_direct_root = IsDirectVolumeRoot(Root());
  const std::wstring root_prefix =
      RootPrefixWithSlash(Root(), /*use_extended=*/false);
  const std::wstring nt_root_prefix = RootNtPrefixWithSlash(Root());

  auto root_h = OpenMountRootHandle(
      Root(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_WIN32_OK(root_h);
  auto root_idx = core::GetFileIndex(root_h.value->get());
  ASSERT_WIN32_OK(root_idx);

  constexpr std::array<std::wstring_view, 2> kAliases = {
      L"::$INDEX_ALLOCATION", L":$I30:$INDEX_ALLOCATION"};

  for (const std::wstring_view alias : kAliases) {
    const std::string alias_utf8 = core::WideToUtf8(alias);
    SCOPED_TRACE(alias_utf8);

    // Path-based Win32 open, FileIndex check, and directory enumeration
    // (direct volume roots only; hosting NTFS rejects "<junction>\:<alias>").
    const std::wstring full_alias = root_prefix + std::wstring(alias);
    if (is_direct_root) {
      auto h_path = core::CreateWin32File(
          full_alias, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
          core::kShareAll, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
      ASSERT_WIN32_OK(h_path) << "Path open failed for " << alias_utf8;

      auto info = core::GetByHandleInfo(h_path.value->get());
      ASSERT_WIN32_OK(info);
      EXPECT_NE(info.value->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY,
                DWORD{0});
      EXPECT_EQ(core::FileIndexOf(*info.value), *root_idx.value);

      std::vector<std::wstring> entries;
      ASSERT_NT_SUCCESS(EnumerateDirNamesNt(h_path.value->get(), &entries));
      EXPECT_TRUE(CheckMountRootEntriesOmitDots(entries, TempDir().Basename()));
    }

    // Handle-relative NT open on root_h, FileIndex check, and enumeration.
    {
      auto h_rel = core::NtCreateFilePath(
          alias, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
          FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileOpen,
          nt::kFileDirectoryFile | nt::kFileSynchronousIoNonalert,
          /*root_directory=*/root_h.value->get());
      ASSERT_NT_SUCCESS(h_rel.status)
          << "Relative open failed for " << alias_utf8;
      ASSERT_TRUE(h_rel.value.has_value());

      auto info = core::GetByHandleInfo(h_rel.value->get());
      ASSERT_WIN32_OK(info);
      EXPECT_NE(info.value->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY,
                DWORD{0});
      EXPECT_EQ(core::FileIndexOf(*info.value), *root_idx.value);

      std::vector<std::wstring> entries;
      ASSERT_NT_SUCCESS(EnumerateDirNamesNt(h_rel.value->get(), &entries));
      EXPECT_TRUE(CheckMountRootEntriesOmitDots(entries, TempDir().Basename()));
    }

    // FILE_NON_DIRECTORY_FILE on directory index aliases: Windows 11 24H2 /
    // Server 2025 (build 26100+) NTFS rejects both full and handle-relative
    // opens with STATUS_FILE_IS_A_DIRECTORY, whereas pre-24H2 NTFS (Server
    // 2016-2022, builds 14393-20348) returns STATUS_SUCCESS. On pre-24H2
    // builds accept either status so filesystems following [MS-FSA] do not
    // need an OS-version-dependent branch, while still rejecting path-syntax
    // errors such as STATUS_OBJECT_NAME_INVALID.
    {
      const auto check_non_dir_open = [&](const auto &res,
                                          std::string_view label) {
        if (Os().build >= core::kBuildWin11_24H2) {
          EXPECT_FALSE(res) << label;
          EXPECT_NT_STATUS(res.status, STATUS_FILE_IS_A_DIRECTORY) << label;
        } else {
          EXPECT_TRUE(res.status == STATUS_FILE_IS_A_DIRECTORY ||
                      res.status == STATUS_SUCCESS)
              << label << ": expected STATUS_FILE_IS_A_DIRECTORY or "
              << "STATUS_SUCCESS on pre-24H2 builds, got "
              << core::FormatNtStatus(res.status);
        }
      };

      if (is_direct_root) {
        auto bad_full = core::NtCreateFilePath(
            nt_root_prefix + std::wstring(alias),
            FILE_READ_ATTRIBUTES | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
            core::kShareAll, nt::kFileOpen,
            nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert);
        check_non_dir_open(bad_full, "full");
      }

      auto bad_rel = core::NtCreateFilePath(
          alias, FILE_READ_ATTRIBUTES | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
          core::kShareAll, nt::kFileOpen,
          nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
          /*root_directory=*/root_h.value->get());
      check_non_dir_open(bad_rel, "relative");
    }

    // Delete disposition on a non-empty mount root via index aliases fails
    // STATUS_DIRECTORY_NOT_EMPTY (TempDir() guarantees non-emptiness).
    {
      if (is_direct_root) {
        auto del_path = core::CreateWin32File(
            full_alias, DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
            core::kShareAll, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
        ASSERT_WIN32_OK(del_path);
        VerifyRootAliasDeleteDispositionRejected(&*del_path.value,
                                                 "path:" + alias_utf8);
      }

      auto del_rel = core::NtCreateFilePath(
          alias, DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
          FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileOpen,
          nt::kFileDirectoryFile | nt::kFileSynchronousIoNonalert,
          /*root_directory=*/root_h.value->get());
      ASSERT_NT_SUCCESS(del_rel.status);
      ASSERT_TRUE(del_rel.value.has_value());
      VerifyRootAliasDeleteDispositionRejected(&*del_rel.value,
                                               "relative:" + alias_utf8);
    }
  }

  // Opening or creating the unnamed default ::$DATA stream on the mount root
  // fails STATUS_FILE_IS_A_DIRECTORY for both full and handle-relative paths.
  {
    if (is_direct_root) {
      auto data_full = core::NtCreateFilePath(
          nt_root_prefix + L"::$DATA", GENERIC_WRITE | SYNCHRONIZE,
          FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileOpenIf,
          nt::kFileSynchronousIoNonalert);
      EXPECT_FALSE(data_full);
      EXPECT_NT_STATUS(data_full.status, STATUS_FILE_IS_A_DIRECTORY);
    }

    auto data_rel = core::NtCreateFilePath(
        L"::$DATA", GENERIC_WRITE | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
        core::kShareAll, nt::kFileOpenIf, nt::kFileSynchronousIoNonalert,
        /*root_directory=*/root_h.value->get());
    EXPECT_FALSE(data_rel);
    EXPECT_NT_STATUS(data_rel.status, STATUS_FILE_IS_A_DIRECTORY);
  }

  const std::wstring sentinel = TestPath(L"root_alias_intact.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(sentinel, "root-healthy"));
  EXPECT_TRUE(helpers::CheckFileContents(sentinel, "root-healthy"));
}

// Spec: [MS-FSA] 2.1.5.1 & 2.1.5.15.12.1 / NtCreateFile &
// FileRenameInformation -- a mount-root named alternate data stream opened
// handle-relative to a root handle (RootDirectory = root_h, ObjectName =
// ":<stream>") supports same-base stream rename and updates stream enumeration.
TEST_F(StreamsTest, MountRootHandleRelativeStreamRename) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);
  REQUIRE_VOLUME_ROOT();
  // Standard users lack FILE_WRITE_DATA on an NTFS volume root.
  REQUIRE_ADMIN();

  auto root_h = OpenMountRootHandle(Root(), FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_WIN32_OK(root_h);

  const std::wstring tag = TempDir().Basename();
  const std::wstring spec_src = L":rel_src_" + tag;
  const std::wstring spec_dst = L":rel_dst_" + tag;
  const std::string payload = "mount-root-handle-relative-stream-payload";

  // Declared after root_h so destructor cleans up before root_h closes.
  ScopedRootStreamCleanup cleanup(root_h.value->get());
  cleanup.Track(spec_src);
  cleanup.Track(spec_dst);

  {
    auto h_create = core::NtCreateFilePath(
        spec_src,
        FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileCreate,
        nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
        /*root_directory=*/root_h.value->get());
    ASSERT_NT_STATUS(h_create.status, STATUS_SUCCESS);
    ASSERT_TRUE(h_create.value.has_value());
    EXPECT_EQ(h_create.information, nt::kFileCreated);
    ASSERT_WIN32_OK(core::WriteAllBytes(h_create.value->get(), payload.data(),
                                        payload.size()));
  }

  {
    auto h_ren = core::NtCreateFilePath(
        spec_src, DELETE | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL, core::kShareAll,
        nt::kFileOpen,
        nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
        /*root_directory=*/root_h.value->get());
    ASSERT_NT_STATUS(h_ren.status, STATUS_SUCCESS);
    ASSERT_TRUE(h_ren.value.has_value());
    auto ren_res = core::SetRenameInfo(h_ren.value->get(), spec_dst,
                                       /*root_dir=*/nullptr,
                                       /*replace_if_exists=*/false);
    ASSERT_NT_STATUS(ren_res.status, STATUS_SUCCESS);
  }

  auto missing_src = core::NtCreateFilePath(
      spec_src, FILE_READ_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
      core::kShareAll, nt::kFileOpen,
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
      /*root_directory=*/root_h.value->get());
  EXPECT_FALSE(missing_src);
  EXPECT_NT_STATUS(missing_src.status, STATUS_OBJECT_NAME_NOT_FOUND);

  auto h_dst = core::NtCreateFilePath(
      spec_dst, FILE_READ_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
      core::kShareAll, nt::kFileOpen,
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
      /*root_directory=*/root_h.value->get());
  ASSERT_NT_STATUS(h_dst.status, STATUS_SUCCESS);
  ASSERT_TRUE(h_dst.value.has_value());
  auto rd = core::ReadAllBytes(h_dst.value->get());
  ASSERT_WIN32_OK(rd);
  EXPECT_EQ(*rd.value, payload);

  auto streams = core::ListStreamsNt(root_h.value->get());
  ASSERT_NT_STATUS(streams.status, STATUS_SUCCESS);
  ASSERT_TRUE(streams.value.has_value());
  EXPECT_FALSE(
      ContainsStreamNameIgnoreCase(*streams.value, spec_src + L":$DATA"));
  EXPECT_TRUE(ContainsStreamName(*streams.value, spec_dst + L":$DATA"));
}

// Spec: [MS-FSA] 2.1.5.1, 2.1.5.8 & 2.1.5.15.3 -- a mount-root named ADS
// opened handle-relative to a root handle reports a leading '\' with no
// embedded NUL in FileNameInformation (including on junction mounts), and on
// direct volume roots shares share-access, byte-range locks, and DeletePending
// state with an absolute "\:<stream>" open.
TEST_F(StreamsTest, MountRootHandleRelativeStreamFcbIdentity) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);
  REQUIRE_VOLUME_ROOT();
  // Standard users lack FILE_WRITE_DATA on an NTFS volume root.
  REQUIRE_ADMIN();

  auto root_h = OpenMountRootHandle(Root(), FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_WIN32_OK(root_h);

  const std::wstring tag = TempDir().Basename();
  const std::wstring spec = L":rel_id_" + tag;
  const std::string payload = "mount-root-fcb-identity-payload!";

  // Declared after root_h so destructor cleans up before root_h closes.
  ScopedRootStreamCleanup cleanup(root_h.value->get());
  cleanup.Track(spec);

  {
    auto h_create = core::NtCreateFilePath(
        spec,
        FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileCreate,
        nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
        /*root_directory=*/root_h.value->get());
    ASSERT_NT_STATUS(h_create.status, STATUS_SUCCESS);
    ASSERT_TRUE(h_create.value.has_value());
    ASSERT_WIN32_OK(core::WriteAllBytes(h_create.value->get(), payload.data(),
                                        payload.size()));
  }

  // FileNameInformation must begin with '\' and contain no embedded NUL.
  {
    auto h_rel = core::NtCreateFilePath(
        spec, FILE_READ_ATTRIBUTES | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
        core::kShareAll, nt::kFileOpen,
        nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
        /*root_directory=*/root_h.value->get());
    ASSERT_NT_STATUS(h_rel.status, STATUS_SUCCESS);
    ASSERT_TRUE(h_rel.value.has_value());
    auto name =
        core::QueryFileNameInfo(h_rel.value->get(), /*normalized=*/false);
    ASSERT_NT_STATUS(name.status, STATUS_SUCCESS);
    ASSERT_TRUE(name.value.has_value());
    ASSERT_FALSE(name.value->empty());
    EXPECT_EQ((*name.value)[0], L'\\')
        << "FileNameInformation: '" << core::WideToUtf8(*name.value) << "'";
    EXPECT_EQ(name.value->find(L'\0'), std::wstring::npos)
        << "FileNameInformation contains an embedded NUL (length="
        << name.value->size() << ")";
    EXPECT_TRUE(core::EndsWithExact(*name.value, L"\\" + spec))
        << "FileNameInformation '" << core::WideToUtf8(*name.value)
        << "' expected suffix '" << core::WideToUtf8(L"\\" + spec) << "'";
  }

  if (!IsDirectVolumeRoot(Root())) {
    return;
  }

  const std::wstring abs_nt_path = RootNtPrefixWithSlash(Root()) + spec;

  // Share-access reservation across handle-relative and absolute opens.
  {
    auto h_rel_excl = core::NtCreateFilePath(
        spec, FILE_READ_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
        /*share_access=*/0, nt::kFileOpen,
        nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
        /*root_directory=*/root_h.value->get());
    ASSERT_NT_STATUS(h_rel_excl.status, STATUS_SUCCESS);
    ASSERT_TRUE(h_rel_excl.value.has_value());

    auto h_abs = core::NtCreateFilePath(
        abs_nt_path, FILE_READ_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
        core::kShareAll, nt::kFileOpen,
        nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert);
    EXPECT_FALSE(h_abs);
    EXPECT_NT_STATUS(h_abs.status, STATUS_SHARING_VIOLATION);
  }

  // Kernel byte-range lock and DeletePending identity across both open forms.
  {
    constexpr ACCESS_MASK kAccess = FILE_READ_DATA | FILE_WRITE_DATA |
                                    FILE_READ_ATTRIBUTES | DELETE | SYNCHRONIZE;
    auto h_rel = core::NtCreateFilePath(
        spec, kAccess, FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileOpen,
        nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
        /*root_directory=*/root_h.value->get());
    ASSERT_NT_STATUS(h_rel.status, STATUS_SUCCESS);
    ASSERT_TRUE(h_rel.value.has_value());

    auto h_abs = core::NtCreateFilePath(
        abs_nt_path, kAccess, FILE_ATTRIBUTE_NORMAL, core::kShareAll,
        nt::kFileOpen,
        nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert);
    ASSERT_NT_STATUS(h_abs.status, STATUS_SUCCESS);
    ASSERT_TRUE(h_abs.value.has_value());

    OVERLAPPED ov{};
    ASSERT_WIN32_TRUE(::LockFileEx(
        h_rel.value->get(), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
        0, 16, 0, &ov));

    OVERLAPPED ov_try{};
    EXPECT_WIN32_ERROR(
        ::LockFileEx(h_abs.value->get(),
                     LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 16,
                     0, &ov_try),
        ERROR_LOCK_VIOLATION);
    char buf[16]{};
    DWORD xfer = 0;
    EXPECT_WIN32_ERROR(
        ::ReadFile(h_abs.value->get(), buf, sizeof(buf), &xfer, nullptr),
        ERROR_LOCK_VIOLATION);
    ASSERT_WIN32_TRUE(::UnlockFileEx(h_rel.value->get(), 0, 16, 0, &ov));

    auto set_del =
        core::SetDisposition(h_rel.value->get(), /*delete_file=*/true);
    ASSERT_NT_STATUS(set_del.status, STATUS_SUCCESS);
    auto std_del = core::QueryStandardInfo(h_abs.value->get());
    ASSERT_NT_STATUS(std_del.status, STATUS_SUCCESS);
    ASSERT_TRUE(std_del.value.has_value());
    EXPECT_NE(std_del.value->delete_pending, FALSE);

    auto clr_del =
        core::SetDisposition(h_abs.value->get(), /*delete_file=*/false);
    ASSERT_NT_STATUS(clr_del.status, STATUS_SUCCESS);
    auto std_clr = core::QueryStandardInfo(h_abs.value->get());
    ASSERT_NT_STATUS(std_clr.status, STATUS_SUCCESS);
    ASSERT_TRUE(std_clr.value.has_value());
    EXPECT_EQ(std_clr.value->delete_pending, FALSE);
  }

  auto h_survive = core::NtCreateFilePath(
      spec, FILE_READ_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
      core::kShareAll, nt::kFileOpen,
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert,
      /*root_directory=*/root_h.value->get());
  ASSERT_NT_STATUS(h_survive.status, STATUS_SUCCESS);
  ASSERT_TRUE(h_survive.value.has_value());
  auto rd = core::ReadAllBytes(h_survive.value->get());
  ASSERT_WIN32_OK(rd);
  EXPECT_EQ(*rd.value, payload);
}

void ForceLink_Streams() {}

}  // namespace fstest
