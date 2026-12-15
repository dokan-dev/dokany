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
#include "streams_helpers.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ios>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace fstest {

namespace {

bool RenameStreamViaFileRenameInfo(HANDLE h, std::wstring_view new_stream_name,
                                   bool replace_if_exists, DWORD *error_out) {
  const size_t name_bytes = new_stream_name.size() * sizeof(wchar_t);
  const size_t total_size = std::max<size_t>(
      sizeof(FILE_RENAME_INFO),
      offsetof(FILE_RENAME_INFO, FileName) + name_bytes + sizeof(wchar_t));
  std::vector<uint8_t> buf(total_size, 0);
  auto *info = reinterpret_cast<FILE_RENAME_INFO *>(buf.data());
  info->ReplaceIfExists = replace_if_exists ? TRUE : FALSE;
  info->RootDirectory = nullptr;
  info->FileNameLength = static_cast<DWORD>(name_bytes);
  if (name_bytes > 0) {
    std::memcpy(info->FileName, new_stream_name.data(), name_bytes);
  }
  ::SetLastError(ERROR_SUCCESS);
  const BOOL ok = ::SetFileInformationByHandle(h, FileRenameInfo, buf.data(),
                                               static_cast<DWORD>(buf.size()));
  const DWORD err = ok ? ERROR_SUCCESS : ::GetLastError();
  if (error_out != nullptr) {
    *error_out = err;
  }
  return ok != FALSE;
}

// Outcome of RenameStreamByPath: the open of the source stream and the
// FileRenameInfo call are reported separately so a failed open can never be
// mistaken for the rename status under test.
struct StreamRenameResult {
  DWORD open_error = ERROR_SUCCESS;
  DWORD rename_error = ERROR_SUCCESS;

  bool ok() const noexcept {
    return open_error == ERROR_SUCCESS && rename_error == ERROR_SUCCESS;
  }

  std::string Describe() const {
    std::ostringstream oss;
    if (open_error != ERROR_SUCCESS) {
      oss << "open(DELETE) failed: " << core::FormatWin32Error(open_error);
    } else {
      oss << "FileRenameInfo: " << core::FormatWin32Error(rename_error);
    }
    return oss.str();
  }
};

// Opens `source_path` (a stream or base-file path) with DELETE access, renames
// the opened stream to `new_stream_name` (e.g. L":new") via FileRenameInfo,
// and closes the handle before returning.
StreamRenameResult RenameStreamByPath(std::wstring_view source_path,
                                      std::wstring_view new_stream_name,
                                      bool replace_if_exists) {
  StreamRenameResult res{};
  auto h =
      core::CreateWin32File(source_path, DELETE | SYNCHRONIZE, core::kShareAll,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  if (!h) {
    res.open_error = (h.error != ERROR_SUCCESS)
                         ? h.error
                         : static_cast<DWORD>(ERROR_GEN_FAILURE);
    return res;
  }
  const bool ok = RenameStreamViaFileRenameInfo(
      h.value->get(), new_stream_name, replace_if_exists, &res.rename_error);
  if (!ok && res.rename_error == ERROR_SUCCESS) {
    res.rename_error = ERROR_GEN_FAILURE;
  }
  return res;
}

class ScopedBackupContext {
 public:
  ScopedBackupContext(HANDLE h, bool is_write) noexcept
      : handle_(h), is_write_(is_write) {}
  ~ScopedBackupContext() { Abort(); }

  ScopedBackupContext(const ScopedBackupContext &) = delete;
  ScopedBackupContext &operator=(const ScopedBackupContext &) = delete;

  LPVOID *put() noexcept { return &ctx_; }

  void Abort() noexcept {
    if (ctx_ != nullptr && handle_ != nullptr &&
        handle_ != INVALID_HANDLE_VALUE) {
      DWORD ignored = 0;
      if (is_write_) {
        ::BackupWrite(handle_, nullptr, 0, &ignored, /*bAbort=*/TRUE,
                      /*bProcessSecurity=*/FALSE, &ctx_);
      } else {
        ::BackupRead(handle_, nullptr, 0, &ignored, /*bAbort=*/TRUE,
                     /*bProcessSecurity=*/FALSE, &ctx_);
      }
      ctx_ = nullptr;
    }
  }

 private:
  HANDLE handle_ = nullptr;
  bool is_write_ = false;
  LPVOID ctx_ = nullptr;
};

}  // namespace

// ---------------------------------------------------------------------------
// Domain 8: Streams -- Operations, Locking, Sparse ADS, Backup & Security
// ---------------------------------------------------------------------------

// Spec: [MS-FSA] 2.1.5.12.29 & Win32 File Streams -- each stream stores
// independent bytes and size while sharing FileIndex, attributes, and times.
TEST_F(StreamsTest, PerStreamDataAndSizeIndependentOfDefaultStream) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"per_stream_sizes.dat");
  const std::wstring stream_a = base + L":a";
  const std::wstring stream_b = base + L":b";

  const std::string data_main(100, 'M');
  const std::string data_a(250, 'A');
  const std::string data_b = "1234567";

  ASSERT_WIN32_OK(core::WriteFileContents(base, data_main));
  const int64_t backdated_time = core::MakeUtcFileTimeInt64(2020, 6, 1);
  ASSERT_TRUE(BackdateAllTimes(base, backdated_time));
  ASSERT_WIN32_OK(core::WriteFileContents(stream_a, data_a));
  ASSERT_WIN32_OK(core::WriteFileContents(stream_b, data_b));

  EXPECT_TRUE(helpers::CheckFileContents(base, data_main));
  EXPECT_TRUE(helpers::CheckFileContents(stream_a, data_a));
  EXPECT_TRUE(helpers::CheckFileContents(stream_b, data_b));

  auto info_main = core::QueryInfoByPath(base);
  auto info_a = core::QueryInfoByPath(stream_a);
  auto info_b = core::QueryInfoByPath(stream_b);
  ASSERT_WIN32_OK(info_main);
  ASSERT_WIN32_OK(info_a);
  ASSERT_WIN32_OK(info_b);

  // Sizes are independent per stream.
  EXPECT_EQ(core::FileSizeOf(*info_main.value), uint64_t{100});
  EXPECT_EQ(core::FileSizeOf(*info_a.value), uint64_t{250});
  EXPECT_EQ(core::FileSizeOf(*info_b.value), uint64_t{7});

  // FileIndex, attributes, and timestamps are shared across all streams.
  // Because base was backdated to 2020-06-01 before creating :a and :b,
  // filesystems that stamp per-stream creation times independently will
  // deterministically mismatch instead of passing within one clock tick.
  EXPECT_EQ(core::FileIndexOf(*info_main.value),
            core::FileIndexOf(*info_a.value));
  EXPECT_EQ(core::FileIndexOf(*info_main.value),
            core::FileIndexOf(*info_b.value));
  EXPECT_EQ(MaskPolicyAttributes(info_main.value->dwFileAttributes),
            MaskPolicyAttributes(info_a.value->dwFileAttributes));
  EXPECT_EQ(MaskPolicyAttributes(info_main.value->dwFileAttributes),
            MaskPolicyAttributes(info_b.value->dwFileAttributes));
  EXPECT_EQ(core::FileTimeToU64(info_main.value->ftCreationTime),
            static_cast<uint64_t>(backdated_time));
  EXPECT_EQ(core::FileTimeToU64(info_main.value->ftCreationTime),
            core::FileTimeToU64(info_a.value->ftCreationTime));
  EXPECT_EQ(core::FileTimeToU64(info_main.value->ftCreationTime),
            core::FileTimeToU64(info_b.value->ftCreationTime));
  EXPECT_GT(core::FileTimeToU64(info_main.value->ftLastWriteTime),
            static_cast<uint64_t>(backdated_time));
  EXPECT_EQ(core::FileTimeToU64(info_main.value->ftLastWriteTime),
            core::FileTimeToU64(info_a.value->ftLastWriteTime));
  EXPECT_EQ(core::FileTimeToU64(info_main.value->ftLastWriteTime),
            core::FileTimeToU64(info_b.value->ftLastWriteTime));

  // FindFirstStreamW reports accurate per-stream StreamSize as well.
  auto streams = core::ListStreamsWin32(base);
  ASSERT_WIN32_OK(streams);
  EXPECT_MULTISET_EQ(
      streams_internal::ExtractStreamNames(*streams.value),
      (std::vector<std::wstring>{L"::$DATA", L":a:$DATA", L":b:$DATA"}));
  for (const auto &entry : *streams.value) {
    if (entry.name == L"::$DATA") {
      EXPECT_EQ(entry.size, int64_t{100});
    } else if (entry.name == L":a:$DATA") {
      EXPECT_EQ(entry.size, int64_t{250});
    } else if (entry.name == L":b:$DATA") {
      EXPECT_EQ(entry.size, int64_t{7});
    }
  }
}

// Spec: [MS-FSA] 2.1.5.15.12 FileRenameInformation -- stream renames move the
// payload to the new name and enforce ReplaceIfExists on collisions.
TEST_F(StreamsTest, StreamRenameReplaceAndNoReplace) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"rename_stream.dat");
  const std::wstring old_stream = base + L":old";
  const std::wstring new_stream = base + L":new";
  const std::wstring dst_stream = base + L":dst";

  ASSERT_WIN32_OK(core::WriteFileContents(base, "primary"));
  ASSERT_WIN32_OK(core::WriteFileContents(old_stream, "payload-old"));
  // Per WDK / [MS-FSA] FILE_RENAME_INFORMATION, ReplaceIfExists=TRUE replaces
  // an existing stream when it is a zero-length data stream.
  {
    auto dst_h =
        core::CreateWin32File(dst_stream, GENERIC_WRITE, core::kShareAll,
                              CREATE_NEW, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(dst_h);
  }

  // Rename :old -> :new (no collision).
  {
    const auto renamed = RenameStreamByPath(old_stream, L":new",
                                            /*replace_if_exists=*/false);
    ASSERT_TRUE(renamed.ok()) << renamed.Describe();
  }
  EXPECT_TRUE(streams_internal::CheckStreamAbsent(old_stream));
  EXPECT_TRUE(helpers::CheckFileContents(base, "primary"));
  EXPECT_TRUE(helpers::CheckFileContents(new_stream, "payload-old"));

  // Collision with :dst when ReplaceIfExists=FALSE fails ERROR_ALREADY_EXISTS
  // and leaves base, :new, and :dst untouched.
  {
    const auto collided = RenameStreamByPath(new_stream, L":dst",
                                             /*replace_if_exists=*/false);
    ASSERT_WIN32_ERROR_CODE(collided.open_error, ERROR_SUCCESS);
    EXPECT_WIN32_ERROR_CODE(collided.rename_error, ERROR_ALREADY_EXISTS);
  }
  EXPECT_TRUE(helpers::CheckFileContents(base, "primary"));
  EXPECT_TRUE(helpers::CheckFileContents(new_stream, "payload-old"));
  EXPECT_TRUE(helpers::CheckFileContents(dst_stream, ""));
  EXPECT_TRUE(streams_internal::CheckStreamNames(
      base, {L"::$DATA", L":new:$DATA", L":dst:$DATA"}));

  // Collision with :dst when ReplaceIfExists=TRUE succeeds and moves payload.
  {
    const auto replaced = RenameStreamByPath(new_stream, L":dst",
                                             /*replace_if_exists=*/true);
    ASSERT_TRUE(replaced.ok()) << replaced.Describe();
  }
  EXPECT_TRUE(streams_internal::CheckStreamAbsent(new_stream));
  EXPECT_TRUE(helpers::CheckFileContents(base, "primary"));
  EXPECT_TRUE(helpers::CheckFileContents(dst_stream, "payload-old"));
  EXPECT_TRUE(
      streams_internal::CheckStreamNames(base, {L"::$DATA", L":dst:$DATA"}));
}

// Spec: [MS-FSA] 2.1.5.15.12 FileRenameInformation -- a stream handle can only
// be renamed to another stream of the same file: a target without a leading
// ':' fails STATUS_INVALID_PARAMETER and leaves the stream untouched.
TEST_F(StreamsTest, StreamRenameToNonStreamTargetFailsInvalidParameter) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"rename_nonstream.dat");
  const std::wstring src_stream = base + L":src";

  ASSERT_WIN32_OK(core::WriteFileContents(base, "primary"));
  ASSERT_WIN32_OK(core::WriteFileContents(src_stream, "payload-src"));

  // Same-volume targets avoid CWD cross-device resolution.
  {
    auto h =
        core::CreateWin32File(src_stream, DELETE | SYNCHRONIZE, core::kShareAll,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h);

    auto nt_bad =
        core::SetRenameInfo(h.value->get(), TestNtPath(L"missing_colon"),
                            /*root_dir=*/nullptr,
                            /*replace_if_exists=*/false);
    EXPECT_NT_STATUS(nt_bad.status, STATUS_INVALID_PARAMETER);

    DWORD err = ERROR_SUCCESS;
    EXPECT_FALSE(RenameStreamViaFileRenameInfo(
        h.value->get(), TestPath(L"missing_colon"),
        /*replace_if_exists=*/false, &err));
    EXPECT_WIN32_ERROR_CODE(err, ERROR_INVALID_PARAMETER);

    auto nt_bare = core::SetRenameInfo(h.value->get(), L"missing_colon",
                                       /*root_dir=*/nullptr,
                                       /*replace_if_exists=*/false);
    EXPECT_NT_STATUS(nt_bare.status, STATUS_INVALID_PARAMETER);

    auto nt_other =
        core::SetRenameInfo(h.value->get(), TestNtPath(L"other_file.dat:dst"),
                            /*root_dir=*/nullptr,
                            /*replace_if_exists=*/false);
    EXPECT_NT_STATUS(nt_other.status, STATUS_INVALID_PARAMETER);
  }

  EXPECT_TRUE(helpers::CheckFileContents(src_stream, "payload-src"));
  EXPECT_TRUE(helpers::CheckFileNotFound(TestPath(L"missing_colon")));
  EXPECT_TRUE(helpers::CheckFileNotFound(TestPath(L"other_file.dat")));
  EXPECT_TRUE(
      streams_internal::CheckStreamNames(base, {L"::$DATA", L":src:$DATA"}));
}

// Spec: [MS-FSA] 2.1.5.15.12 & WDK FILE_RENAME_INFORMATION -- stream renames
// must pass a bare ":<stream>" target with RootDirectory == NULL; fully
// qualified and directory-relative same-file stream targets fail with
// STATUS_INVALID_PARAMETER on named-stream handles and
// STATUS_OBJECT_NAME_INVALID on default-stream handles.
TEST_F(StreamsTest, StreamRenameQualifiedSameFileTargetRejected) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  auto h_dir = core::CreateWin32File(
      TempDir().Path(), FILE_LIST_DIRECTORY | SYNCHRONIZE, core::kShareAll,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  ASSERT_WIN32_OK(h_dir);

  struct Case {
    const char *label;
    const wchar_t *rel_file;
    bool open_named;
    bool use_root_dir;
    NTSTATUS expected_status;
  };
  constexpr std::array<Case, 4> kCases = {{
      {"named_stream_full", L"rename_qual_named_full.dat", true, false,
       STATUS_INVALID_PARAMETER},
      {"named_stream_rel", L"rename_qual_named_rel.dat", true, true,
       STATUS_INVALID_PARAMETER},
      {"default_stream_full", L"rename_qual_default_full.dat", false, false,
       STATUS_OBJECT_NAME_INVALID},
      {"default_stream_rel", L"rename_qual_default_rel.dat", false, true,
       STATUS_OBJECT_NAME_INVALID},
  }};

  for (const Case &tc : kCases) {
    SCOPED_TRACE(tc.label);
    const std::wstring rel_file(tc.rel_file);
    const std::wstring base = TestPath(rel_file);
    const std::wstring src_stream = base + L":src";
    ASSERT_WIN32_OK(core::WriteFileContents(base, "primary"));
    ASSERT_WIN32_OK(core::WriteFileContents(src_stream, "payload-src"));

    const std::wstring &open_path = tc.open_named ? src_stream : base;
    const std::wstring target =
        tc.use_root_dir ? (rel_file + L":dst") : TestNtPath(rel_file + L":dst");
    HANDLE root_dir = tc.use_root_dir ? h_dir.value->get() : nullptr;
    {
      auto h = core::CreateWin32File(open_path, DELETE | SYNCHRONIZE,
                                     core::kShareAll, OPEN_EXISTING,
                                     FILE_ATTRIBUTE_NORMAL);
      ASSERT_WIN32_OK(h);

      auto res = core::SetRenameInfo(h.value->get(), target, root_dir,
                                     /*replace_if_exists=*/false);
      EXPECT_NT_STATUS(res.status, tc.expected_status);
    }

    EXPECT_TRUE(helpers::CheckFileContents(base, "primary"));
    EXPECT_TRUE(helpers::CheckFileContents(src_stream, "payload-src"));
    EXPECT_TRUE(
        streams_internal::CheckStreamNames(base, {L"::$DATA", L":src:$DATA"}));
  }
}

// Spec: [MS-FSA] 2.1.5.15.12 FileRenameInformation -- replacing
// a non-empty target stream with ReplaceIfExists=TRUE fails
// STATUS_INVALID_PARAMETER and leaves both streams intact.
TEST_F(StreamsTest, StreamRenameReplaceNonEmptyTargetFailsInvalidParameter) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"rename_nonempty_dst.dat");
  const std::wstring src_stream = base + L":src";
  const std::wstring dst_stream = base + L":dst";
  const std::string base_data = "base-data";
  const std::string src_data = "source-stream-payload";
  const std::string dst_data = "non-empty-target-payload";

  ASSERT_WIN32_OK(core::WriteFileContents(base, base_data));
  ASSERT_WIN32_OK(core::WriteFileContents(src_stream, src_data));
  ASSERT_WIN32_OK(core::WriteFileContents(dst_stream, dst_data));

  {
    auto h =
        core::CreateWin32File(src_stream, DELETE | SYNCHRONIZE, core::kShareAll,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h);

    auto nt_res = core::SetRenameInfo(h.value->get(), L":dst",
                                      /*root_dir=*/nullptr,
                                      /*replace_if_exists=*/true);
    ASSERT_NT_STATUS(nt_res.status, STATUS_INVALID_PARAMETER);

    DWORD err = ERROR_SUCCESS;
    EXPECT_FALSE(RenameStreamViaFileRenameInfo(h.value->get(), L":dst",
                                               /*replace_if_exists=*/true,
                                               &err));
    EXPECT_WIN32_ERROR_CODE(err, ERROR_INVALID_PARAMETER);
  }

  // Both streams and primary stream remain untouched.
  EXPECT_TRUE(helpers::CheckFileContents(base, base_data));
  EXPECT_TRUE(helpers::CheckFileContents(src_stream, src_data));
  EXPECT_TRUE(helpers::CheckFileContents(dst_stream, dst_data));
  EXPECT_TRUE(streams_internal::CheckStreamNames(
      base, {L"::$DATA", L":src:$DATA", L":dst:$DATA"}));
}

// Spec: [MS-FSA] 2.1.5.15.5 FileEndOfFileInformation -- truncating one stream
// via TRUNCATE_EXISTING or SetEndOfFile leaves sibling streams untouched.
TEST_F(StreamsTest, StreamTruncationIndependent) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"trunc_stream.dat");
  const std::wstring stream_a = base + L":a";
  const std::wstring stream_b = base + L":b";

  const std::string payload_main(500, 'D');
  const std::string payload_a(300, 'A');
  const std::string payload_b(200, 'B');

  ASSERT_WIN32_OK(core::WriteFileContents(base, payload_main));
  ASSERT_WIN32_OK(core::WriteFileContents(stream_a, payload_a));
  ASSERT_WIN32_OK(core::WriteFileContents(stream_b, payload_b));

  // TRUNCATE_EXISTING on default stream leaves :a and :b intact.
  {
    auto h = core::CreateWin32File(base, GENERIC_WRITE, core::kShareAll,
                                   TRUNCATE_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h);
  }
  EXPECT_TRUE(helpers::CheckFileContents(base, ""));
  EXPECT_TRUE(helpers::CheckFileContents(stream_a, payload_a));
  EXPECT_TRUE(helpers::CheckFileContents(stream_b, payload_b));

  // SetEndOfFile(0) on :a leaves :b intact.
  {
    auto h = core::CreateWin32File(stream_a, GENERIC_WRITE, core::kShareAll,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h);
    ASSERT_WIN32_TRUE(SeekBegin(h.value->get(), 0));
    ASSERT_WIN32_TRUE(::SetEndOfFile(h.value->get()));
  }
  EXPECT_TRUE(helpers::CheckFileContents(stream_a, ""));
  EXPECT_TRUE(helpers::CheckFileContents(stream_b, payload_b));
}

// Spec: [MS-FSA] 2.1.5.1.2 Open of an Existing File -- share modes are
// enforced independently per stream across ::$DATA and sibling ADS.
TEST_F(StreamsTest, StreamSharingModeIndependentPerStream) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"share_stream.dat");
  const std::wstring stream_a = base + L":a";
  const std::wstring stream_b = base + L":b";
  const std::wstring stream_default = base + L"::$DATA";

  ASSERT_WIN32_OK(core::WriteFileContents(base, "main"));
  ASSERT_WIN32_OK(core::WriteFileContents(stream_a, "alpha"));
  ASSERT_WIN32_OK(core::WriteFileContents(stream_b, "beta"));

  // Exclusive write handle on :a.
  auto h_a1 = core::CreateWin32File(stream_a, GENERIC_WRITE, 0, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_a1);

  // Second open of :a (and its explicit :$DATA alias) fails sharing violation.
  auto h_a2 = core::CreateWin32File(stream_a, GENERIC_READ, core::kShareAll,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(h_a2);
  EXPECT_WIN32_ERROR_CODE(h_a2.error, ERROR_SHARING_VIOLATION);

  auto h_a_alias =
      core::CreateWin32File(stream_a + L":$DATA", GENERIC_READ, core::kShareAll,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(h_a_alias);
  EXPECT_WIN32_ERROR_CODE(h_a_alias.error, ERROR_SHARING_VIOLATION);

  // Exclusive opens on :b and ::$DATA succeed independently.
  auto h_b = core::CreateWin32File(stream_b, GENERIC_READ | GENERIC_WRITE, 0,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  EXPECT_WIN32_OK(h_b);

  auto h_def =
      core::CreateWin32File(stream_default, GENERIC_READ | GENERIC_WRITE, 0,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  EXPECT_WIN32_OK(h_def);

  // Bare base path aliases ::$DATA and must fail sharing violation.
  auto h_base_alias =
      core::CreateWin32File(base, GENERIC_READ, core::kShareAll, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(h_base_alias);
  EXPECT_WIN32_ERROR_CODE(h_base_alias.error, ERROR_SHARING_VIOLATION);
}

// Spec: [MS-FSA] 2.1.5.1.2 & 2.1.5.15.3 -- FILE_ATTRIBUTE_READONLY blocks
// creating, writing, and deleting alternate streams while allowing reads.
TEST_F(StreamsTest, ReadOnlyFileBlocksStreamCreateModifyAndDelete) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"ro_streams.dat");
  const std::wstring existing_ads = base + L":existing";
  const std::wstring new_ads = base + L":newads";

  ASSERT_WIN32_OK(core::WriteFileContents(base, "base-ro"));
  ASSERT_WIN32_OK(core::WriteFileContents(existing_ads, "orig-ads"));
  ASSERT_WIN32_TRUE(
      ::SetFileAttributesW(base.c_str(), FILE_ATTRIBUTE_READONLY));

  // Creating a new ADS on a READONLY file fails ERROR_ACCESS_DENIED.
  auto create_res =
      core::CreateWin32File(new_ads, GENERIC_WRITE, core::kShareAll, CREATE_NEW,
                            FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(create_res);
  EXPECT_WIN32_ERROR_CODE(create_res.error, ERROR_ACCESS_DENIED);

  // Opening an existing ADS for write fails ERROR_ACCESS_DENIED.
  auto write_res =
      core::CreateWin32File(existing_ads, GENERIC_WRITE, core::kShareAll,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(write_res);
  EXPECT_WIN32_ERROR_CODE(write_res.error, ERROR_ACCESS_DENIED);

  // Reading the existing ADS still succeeds.
  EXPECT_TRUE(helpers::CheckFileContents(existing_ads, "orig-ads"));

  // Deleting an existing ADS on a READONLY file fails ERROR_ACCESS_DENIED.
  EXPECT_WIN32_ERROR(::DeleteFileW(existing_ads.c_str()), ERROR_ACCESS_DENIED);

  // Clearing READONLY restores stream create/delete operations.
  ASSERT_WIN32_TRUE(::SetFileAttributesW(base.c_str(), FILE_ATTRIBUTE_NORMAL));
  const std::wstring sib_ads = base + L":sib";
  ASSERT_WIN32_OK(core::WriteFileContents(new_ads, "now-writable"));
  ASSERT_WIN32_OK(core::WriteFileContents(sib_ads, "sib-ads"));
  EXPECT_WIN32_TRUE(::DeleteFileW(existing_ads.c_str()));

  // Setting READONLY through a named ADS applies symmetrically to the base file
  // and sibling streams.
  ASSERT_WIN32_TRUE(
      ::SetFileAttributesW(new_ads.c_str(), FILE_ATTRIBUTE_READONLY));
  auto base_write_ro =
      core::CreateWin32File(base, GENERIC_WRITE, core::kShareAll, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(base_write_ro);
  EXPECT_WIN32_ERROR_CODE(base_write_ro.error, ERROR_ACCESS_DENIED);
  EXPECT_WIN32_ERROR(::DeleteFileW(base.c_str()), ERROR_ACCESS_DENIED);
  auto sib_write_ro =
      core::CreateWin32File(sib_ads, GENERIC_WRITE, core::kShareAll,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(sib_write_ro);
  EXPECT_WIN32_ERROR_CODE(sib_write_ro.error, ERROR_ACCESS_DENIED);
  EXPECT_WIN32_ERROR(::DeleteFileW(sib_ads.c_str()), ERROR_ACCESS_DENIED);
  auto new2_ro =
      core::CreateWin32File(base + L":newads2", GENERIC_WRITE, core::kShareAll,
                            CREATE_NEW, FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(new2_ro);
  EXPECT_WIN32_ERROR_CODE(new2_ro.error, ERROR_ACCESS_DENIED);
  EXPECT_TRUE(helpers::CheckFileContents(base, "base-ro"));

  ASSERT_WIN32_TRUE(
      ::SetFileAttributesW(new_ads.c_str(), FILE_ATTRIBUTE_NORMAL));
  // Delete :sib before WriteFileContents(base, ...), because WriteFileContents
  // opens with CREATE_ALWAYS (FILE_OVERWRITE_IF), which removes existing named
  // data streams on NTFS ([MS-FSA] 2.1.5.1.2.1).
  EXPECT_WIN32_TRUE(::DeleteFileW(sib_ads.c_str()));
  ASSERT_WIN32_OK(core::WriteFileContents(base, "base-writable"));
}

// Spec: [MS-FSA] 2.1.5.1.2 & 2.1.5.1.2.1 -- FILE_SUPERSEDE and
// FILE_OVERWRITE_IF on an existing named alternate data stream truncate only
// that stream without requiring HIDDEN/SYSTEM re-specification or merging
// requested attributes onto the base file; on a FILE_ATTRIBUTE_READONLY file,
// FILE_SUPERSEDE succeeds without data-write access (unless
// FILE_DELETE_ON_CLOSE is also set, which fails STATUS_CANNOT_DELETE without
// truncating the stream) while data-write opens and FILE_OVERWRITE_IF fail
// STATUS_ACCESS_DENIED.
TEST_F(StreamsTest, NamedStreamSupersedeAndOverwriteOnReadOnlyHiddenFile) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  constexpr ULONG kSyncFile =
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert;

  const std::wstring base = TestPath(L"ads_sup_ro_hid.dat");
  const std::wstring ads = base + L":ads";
  const std::wstring nt_ads = TestNtPath(L"ads_sup_ro_hid.dat:ads");
  ASSERT_WIN32_OK(core::WriteFileContents(base, "base-intact"));
  ASSERT_WIN32_OK(core::WriteFileContents(ads, "ads-payload"));
  ASSERT_WIN32_TRUE(::SetFileAttributesW(
      base.c_str(), FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN));

  // Data-write FILE_SUPERSEDE and FILE_OVERWRITE_IF on :ads fail
  // STATUS_ACCESS_DENIED while the base file is READONLY.
  auto sup_write = core::NtCreateFilePath(
      nt_ads, DELETE | FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
      core::kShareAll, nt::kFileSupersede, kSyncFile);
  EXPECT_NT_STATUS(sup_write.status, STATUS_ACCESS_DENIED);
  if (sup_write) {
    sup_write.value->reset();
  }

  auto ovr_ro = core::NtCreateFilePath(nt_ads, FILE_WRITE_DATA | SYNCHRONIZE,
                                       FILE_ATTRIBUTE_NORMAL, core::kShareAll,
                                       nt::kFileOverwriteIf, kSyncFile);
  EXPECT_NT_STATUS(ovr_ro.status, STATUS_ACCESS_DENIED);
  if (ovr_ro) {
    ovr_ro.value->reset();
  }

  // FILE_SUPERSEDE | FILE_DELETE_ON_CLOSE on :ads while the base file is
  // READONLY | HIDDEN fails STATUS_CANNOT_DELETE for non-write opens (named
  // streams do not require re-specifying base HIDDEN) and STATUS_ACCESS_DENIED
  // for data-write opens, leaving :ads bytes and base attributes intact.
  auto sup_doc_ro = core::NtCreateFilePath(
      nt_ads, DELETE | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL, core::kShareAll,
      nt::kFileSupersede, kSyncFile | nt::kFileDeleteOnClose);
  EXPECT_NT_STATUS(sup_doc_ro.status, STATUS_CANNOT_DELETE);
  if (sup_doc_ro) {
    sup_doc_ro.value->reset();
  }

  auto sup_doc_write_ro = core::NtCreateFilePath(
      nt_ads, DELETE | FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
      core::kShareAll, nt::kFileSupersede, kSyncFile | nt::kFileDeleteOnClose);
  EXPECT_NT_STATUS(sup_doc_write_ro.status, STATUS_ACCESS_DENIED);
  if (sup_doc_write_ro) {
    sup_doc_write_ro.value->reset();
  }
  EXPECT_TRUE(helpers::CheckFileContents(ads, "ads-payload"));
  EXPECT_TRUE(helpers::CheckFileContents(base, "base-intact"));
  auto attrs_before_sup = core::QueryWin32Attributes(base);
  ASSERT_WIN32_OK(attrs_before_sup);
  EXPECT_EQ(MaskPolicyAttributes(*attrs_before_sup.value),
            DWORD{FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN});

  // Non-write FILE_SUPERSEDE on :ads succeeds even though NORMAL omits HIDDEN
  // and READONLY: only :ads is truncated, base data is untouched, and base
  // attributes keep READONLY | HIDDEN while setting ARCHIVE.
  auto sup_ok = core::NtCreateFilePath(nt_ads, DELETE | SYNCHRONIZE,
                                       FILE_ATTRIBUTE_NORMAL, core::kShareAll,
                                       nt::kFileSupersede, kSyncFile);
  ASSERT_NT_STATUS(sup_ok.status, STATUS_SUCCESS);
  EXPECT_EQ(sup_ok.information, nt::kFileSuperseded);
  sup_ok.value->reset();

  EXPECT_TRUE(helpers::CheckFileContents(ads, ""));
  EXPECT_TRUE(helpers::CheckFileContents(base, "base-intact"));
  auto attrs_after_sup = core::QueryWin32Attributes(base);
  ASSERT_WIN32_OK(attrs_after_sup);
  EXPECT_EQ(MaskPolicyAttributes(*attrs_after_sup.value),
            DWORD{FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_READONLY |
                  FILE_ATTRIBUTE_HIDDEN});

  // Clear READONLY (keeping HIDDEN), re-seed :ads, clear ARCHIVE, and verify
  // FILE_OVERWRITE_IF with OFFLINE (omitting HIDDEN) truncates :ads without
  // failing HIDDEN mismatch or merging OFFLINE onto the base file.
  ASSERT_WIN32_TRUE(::SetFileAttributesW(base.c_str(), FILE_ATTRIBUTE_HIDDEN));
  ASSERT_WIN32_OK(core::WriteFileContents(ads, "ads-reseeded"));
  ASSERT_WIN32_TRUE(::SetFileAttributesW(base.c_str(), FILE_ATTRIBUTE_HIDDEN));

  auto ovr_ok = core::NtCreateFilePath(nt_ads, FILE_WRITE_DATA | SYNCHRONIZE,
                                       FILE_ATTRIBUTE_OFFLINE, core::kShareAll,
                                       nt::kFileOverwriteIf, kSyncFile);
  ASSERT_NT_STATUS(ovr_ok.status, STATUS_SUCCESS);
  EXPECT_EQ(ovr_ok.information, nt::kFileOverwritten);
  ovr_ok.value->reset();

  EXPECT_TRUE(helpers::CheckFileContents(ads, ""));
  EXPECT_TRUE(helpers::CheckFileContents(base, "base-intact"));
  auto attrs_after_ovr = core::QueryWin32Attributes(base);
  ASSERT_WIN32_OK(attrs_after_ovr);
  EXPECT_EQ(MaskPolicyAttributes(*attrs_after_ovr.value),
            DWORD{FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_HIDDEN});
}

// Spec: [MS-FSA] 2.1.5.15.3 FileDispositionInformation -- deleting a named ADS
// that another handle holds open leaves it delete-pending (new opens fail
// STATUS_DELETE_PENDING) until the last handle closes; the default stream
// stays accessible throughout.
TEST_F(StreamsTest, StreamDeleteWhileOpenLegacyDeletePending) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"del_open_stream.dat");
  const std::wstring s = base + L":s";
  ASSERT_WIN32_OK(core::WriteFileContents(base, "default-payload"));
  ASSERT_WIN32_OK(core::WriteFileContents(s, "stream-payload"));

  {
    auto h1 = core::CreateWin32File(s, GENERIC_READ, core::kShareAll,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h1);

    {
      auto h2 = core::CreateWin32File(s, DELETE, core::kShareAll, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL);
      ASSERT_WIN32_OK(h2);
      auto disp = core::SetDisposition(h2.value->get(), /*delete_file=*/true);
      ASSERT_NT_SUCCESS(disp.status);
    }

    // While H1 remains open, f:s is STATUS_DELETE_PENDING.
    auto reopen_s = core::NtOpenFilePath(
        TestNtPath(L"del_open_stream.dat:s"), FILE_READ_DATA | SYNCHRONIZE,
        core::kShareAll, nt::kFileSynchronousIoNonalert);
    EXPECT_FALSE(reopen_s);
    EXPECT_NT_STATUS(reopen_s.status, STATUS_DELETE_PENDING);

    // Default stream f::$DATA remains fully accessible.
    EXPECT_TRUE(
        helpers::CheckFileContents(base + L"::$DATA", "default-payload"));

    // Existing handle H1 continues reading stream bytes.
    auto read_h1 = core::ReadAllBytes(h1.value->get());
    ASSERT_WIN32_OK(read_h1);
    EXPECT_EQ(*read_h1.value, "stream-payload");
  }

  // Once H1 closes, :s is completely removed while base survives.
  EXPECT_TRUE(streams_internal::CheckStreamAbsent(s));
  EXPECT_TRUE(streams_internal::CheckStreamNames(base, {L"::$DATA"}));
}

// Spec: [MS-FSA] 2.1.5.15.3 FileDispositionInformation -- "f:s" and "f:s:$DATA"
// (and "f" and "f::$DATA") name the same stream, so DeletePending is visible
// across the alias and clearing disposition through the alias preserves it.
TEST_F(StreamsTest, StreamDeletePendingSharedAcrossDataTypeAlias) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  auto check_pair = [](const char *label, std::wstring_view primary_path,
                       std::wstring_view alias_path,
                       std::string_view expected_payload) {
    SCOPED_TRACE(label);
    {
      auto h_alias = core::CreateWin32File(
          alias_path,
          FILE_READ_DATA | FILE_READ_ATTRIBUTES | DELETE | SYNCHRONIZE,
          core::kShareAll, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
      ASSERT_WIN32_OK(h_alias);

      {
        auto h_del = core::CreateWin32File(primary_path, DELETE | SYNCHRONIZE,
                                           core::kShareAll, OPEN_EXISTING,
                                           FILE_ATTRIBUTE_NORMAL);
        ASSERT_WIN32_OK(h_del);
        auto set_res =
            core::SetDisposition(h_del.value->get(), /*delete_file=*/true);
        ASSERT_NT_STATUS(set_res.status, STATUS_SUCCESS);
      }

      auto pending = core::QueryStandardInfo(h_alias.value->get());
      ASSERT_NT_STATUS(pending.status, STATUS_SUCCESS);
      ASSERT_TRUE(pending.value.has_value());
      EXPECT_NE(pending.value->delete_pending, FALSE);

      auto clear_res =
          core::SetDisposition(h_alias.value->get(), /*delete_file=*/false);
      ASSERT_NT_STATUS(clear_res.status, STATUS_SUCCESS);

      auto cleared = core::QueryStandardInfo(h_alias.value->get());
      ASSERT_NT_STATUS(cleared.status, STATUS_SUCCESS);
      ASSERT_TRUE(cleared.value.has_value());
      EXPECT_EQ(cleared.value->delete_pending, FALSE);
    }

    EXPECT_TRUE(helpers::CheckFileContents(primary_path, expected_payload));
  };

  const std::wstring base = TestPath(L"del_pending_alias.dat");
  const std::wstring s = base + L":s";
  ASSERT_WIN32_OK(core::WriteFileContents(base, "default-payload"));
  ASSERT_WIN32_OK(core::WriteFileContents(s, "stream-payload"));

  check_pair("named_stream", s, s + L":$DATA", "stream-payload");
  EXPECT_TRUE(
      streams_internal::CheckStreamNames(base, {L"::$DATA", L":s:$DATA"}));

  check_pair("default_stream", base, base + L"::$DATA", "default-payload");
  EXPECT_TRUE(
      streams_internal::CheckStreamNames(base, {L"::$DATA", L":s:$DATA"}));
}

// Spec: [MS-FSA] 2.1.5.15.3 & [MS-FSCC] 2.4.47 -- marking the base file for
// deletion propagates DeletePending to FileStandardInformation queried on an
// already-open named $DATA stream handle (tracked separately from :$DATA alias
// canonicalization because the base file and named stream are distinct FCBs).
TEST_F(StreamsTest, BaseFileDeletePendingVisibleOnOpenNamedStream) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"del_pending_base_visible.dat");
  const std::wstring stream = base + L":s";
  ASSERT_WIN32_OK(core::WriteFileContents(base, "default-payload"));
  ASSERT_WIN32_OK(core::WriteFileContents(stream, "stream-payload"));
  {
    auto h_stream = core::CreateWin32File(
        stream, FILE_READ_ATTRIBUTES | SYNCHRONIZE, core::kShareAll,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h_stream);
    auto h_base =
        core::CreateWin32File(base, DELETE | SYNCHRONIZE, core::kShareAll,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h_base);
    ASSERT_NT_STATUS(
        core::SetDisposition(h_base.value->get(), /*delete_file=*/true).status,
        STATUS_SUCCESS);
    auto stream_info = core::QueryStandardInfo(h_stream.value->get());
    ASSERT_NT_STATUS(stream_info.status, STATUS_SUCCESS);
    ASSERT_TRUE(stream_info.value.has_value());
    EXPECT_NE(stream_info.value->delete_pending, FALSE);
  }
  EXPECT_TRUE(helpers::CheckFileNotFound(base));
}

// Spec: [MS-FSA] 2.1.5.15.3 / 2.1.5.1.2 FileDispositionInformation -- marking a
// base file for legacy deletion while a named ADS handle is open keeps the
// file alive until the ADS handle closes and fails new opens of the base file
// and any stream with STATUS_DELETE_PENDING.
TEST_F(StreamsTest, BaseFileLegacyDeletePendingWhileNamedStreamOpen) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"del_base_open_ads.dat");
  const std::wstring keep = base + L":keep";
  ASSERT_WIN32_OK(core::WriteFileContents(base, "base-payload"));
  ASSERT_WIN32_OK(core::WriteFileContents(keep, "keep-stream-payload"));

  {
    auto h_stream = core::CreateWin32File(keep, GENERIC_READ, core::kShareAll,
                                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h_stream);

    {
      auto h_base = core::CreateWin32File(base, DELETE, core::kShareAll,
                                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
      ASSERT_WIN32_OK(h_base);
      auto disp =
          core::SetDisposition(h_base.value->get(), /*delete_file=*/true);
      ASSERT_NT_SUCCESS(disp.status);
    }

    // Open ADS handle continues reading while the base file is delete-pending.
    auto read_stream = core::ReadAllBytes(h_stream.value->get());
    ASSERT_WIN32_OK(read_stream);
    EXPECT_EQ(*read_stream.value, "keep-stream-payload");

    // New opens of the base file, open ADS, and sibling ADS fail
    // STATUS_DELETE_PENDING.
    for (const std::wstring_view rel :
         {std::wstring_view(L"del_base_open_ads.dat"),
          std::wstring_view(L"del_base_open_ads.dat:keep"),
          std::wstring_view(L"del_base_open_ads.dat:extra")}) {
      SCOPED_TRACE(core::WideToUtf8(rel));
      auto reopen =
          core::NtOpenFilePath(TestNtPath(rel), FILE_READ_DATA | SYNCHRONIZE,
                               core::kShareAll, nt::kFileSynchronousIoNonalert);
      EXPECT_FALSE(reopen);
      EXPECT_NT_STATUS(reopen.status, STATUS_DELETE_PENDING);
    }

    // Creating a new stream (FILE_CREATE) also fails STATUS_DELETE_PENDING.
    auto create_extra = core::NtCreateFilePath(
        TestNtPath(L"del_base_open_ads.dat:extra"),
        FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL, core::kShareAll,
        nt::kFileCreate,
        nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert);
    EXPECT_FALSE(create_extra);
    EXPECT_NT_STATUS(create_extra.status, STATUS_DELETE_PENDING);
  }

  // Once the last stream handle closes, the entire file is removed.
  EXPECT_TRUE(helpers::CheckFileNotFound(base));
  EXPECT_TRUE(streams_internal::CheckStreamAbsent(keep));
}

// Spec: [MS-FSA] 2.1.5.15.4 FileDispositionInformationEx -- on NTFS,
// FILE_DISPOSITION_POSIX_SEMANTICS applied to a named ADS that another handle
// holds open does NOT unlink the stream name immediately: the stream stays
// delete-pending (new opens fail STATUS_DELETE_PENDING) until the last stream
// handle closes, then it is removed. Note: a filesystem that silently ignores
// FILE_DISPOSITION_POSIX_SEMANTICS and falls back to legacy delete-pending also
// passes this test, so pair it with
// PosixDeleteFileWhileStreamHandleOpenUnlinksName rather than treating it as
// standalone proof of POSIX-delete support.
TEST_F(StreamsTest, StreamPosixDeleteWhileOpenStaysDeletePending) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);
  REQUIRE_FS_CAPABILITY(FsCapability::kPosixUnlinkRename);
  // FileDispositionInformationEx requires Windows 10 1709 (build 16299).
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1709);

  const std::wstring base = TestPath(L"del_open_posix_stream.dat");
  const std::wstring p = base + L":p";
  ASSERT_WIN32_OK(core::WriteFileContents(base, "default-payload"));
  ASSERT_WIN32_OK(core::WriteFileContents(p, "posix-stream"));

  {
    auto h1 = core::CreateWin32File(p, GENERIC_READ, core::kShareAll,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h1);
    {
      auto h2 = core::CreateWin32File(p, DELETE, core::kShareAll, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL);
      ASSERT_WIN32_OK(h2);
      auto disp = core::SetDispositionEx(
          h2.value->get(),
          nt::kFileDispositionDelete | nt::kFileDispositionPosixSemantics);
      ASSERT_NT_SUCCESS(disp.status);
    }

    auto reopen_p =
        core::NtOpenFilePath(TestNtPath(L"del_open_posix_stream.dat:p"),
                             FILE_READ_DATA | SYNCHRONIZE, core::kShareAll,
                             nt::kFileSynchronousIoNonalert);
    EXPECT_FALSE(reopen_p);
    EXPECT_NT_STATUS(reopen_p.status, STATUS_DELETE_PENDING);

    EXPECT_TRUE(
        helpers::CheckFileContents(base + L"::$DATA", "default-payload"));

    auto read_h1 = core::ReadAllBytes(h1.value->get());
    ASSERT_WIN32_OK(read_h1);
    EXPECT_EQ(*read_h1.value, "posix-stream");
  }

  EXPECT_TRUE(streams_internal::CheckStreamAbsent(p));
  EXPECT_TRUE(streams_internal::CheckStreamNames(base, {L"::$DATA"}));
  EXPECT_TRUE(helpers::CheckFileContents(base + L"::$DATA", "default-payload"));
}

// Spec: [MS-FSA] 2.1.5.15.4 FileDispositionInformationEx -- POSIX-semantics
// deletion of a file whose ADS another handle holds open unlinks the file
// name immediately while the open ADS handle keeps reading its data.
TEST_F(StreamsTest, PosixDeleteFileWhileStreamHandleOpenUnlinksName) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);
  REQUIRE_FS_CAPABILITY(FsCapability::kPosixUnlinkRename);
  // FileDispositionInformationEx requires Windows 10 1709 (build 16299).
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1709);

  const std::wstring f2 = TestPath(L"del_open_posix_file.dat");
  const std::wstring f2_ads = f2 + L":keep";
  ASSERT_WIN32_OK(core::WriteFileContents(f2, "file-main"));
  ASSERT_WIN32_OK(core::WriteFileContents(f2_ads, "file-ads-alive"));
  {
    auto h_ads = core::CreateWin32File(f2_ads, GENERIC_READ, core::kShareAll,
                                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h_ads);
    {
      auto h_del = core::CreateWin32File(f2, DELETE, core::kShareAll,
                                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
      ASSERT_WIN32_OK(h_del);
      auto disp = core::SetDispositionEx(
          h_del.value->get(),
          nt::kFileDispositionDelete | nt::kFileDispositionPosixSemantics);
      ASSERT_NT_SUCCESS(disp.status);
    }

    // Namespace entry and its ADS are immediately gone while h_ads stays
    // readable, allowing a fresh file to be created at f2 without disturbing
    // h_ads.
    EXPECT_TRUE(helpers::CheckFileNotFound(f2));
    EXPECT_TRUE(streams_internal::CheckStreamAbsent(f2_ads));

    ASSERT_WIN32_OK(core::WriteFileContents(f2, "recreated-main"));
    EXPECT_TRUE(helpers::CheckFileContents(f2, "recreated-main"));
    EXPECT_TRUE(streams_internal::CheckStreamAbsent(f2_ads));

    auto read_ads = core::ReadAllBytes(h_ads.value->get());
    ASSERT_WIN32_OK(read_ads);
    EXPECT_EQ(*read_ads.value, "file-ads-alive");
  }
  EXPECT_TRUE(helpers::CheckFileContents(f2, "recreated-main"));
  EXPECT_TRUE(streams_internal::CheckStreamAbsent(f2_ads));
  EXPECT_TRUE(streams_internal::CheckStreamNames(f2, {L"::$DATA"}));
}

// Spec: [MS-FSA] 2.1.5.15.12 FileRenameInformation -- direct case-only and
// self stream renames succeed as no-ops; two-step renames update casing.
TEST_F(StreamsTest, StreamCaseOnlyRenameAndSelfRename) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"case_rename_stream.dat");
  const std::wstring lower = base + L":mixed";
  const std::wstring mixed = base + L":MiXeD";

  ASSERT_WIN32_OK(core::WriteFileContents(lower, "preserve-bytes"));

  // On NTFS, a direct case-only stream rename (:mixed -> :MiXeD) succeeds as a
  // same-stream no-op (preserving bytes and original :mixed:$DATA casing) for
  // both replace_if_exists=false and replace_if_exists=true, whereas a
  // two-step rename (:mixed -> :tmp -> :MiXeD) updates stream casing.
  for (bool replace : {false, true}) {
    const auto renamed = RenameStreamByPath(lower, L":MiXeD", replace);
    ASSERT_TRUE(renamed.ok()) << "Case-only rename failed (replace=" << replace
                              << "): " << renamed.Describe();
    EXPECT_TRUE(streams_internal::CheckStreamNames(
        base, {L"::$DATA", L":mixed:$DATA"}));
    EXPECT_TRUE(helpers::CheckFileContents(mixed, "preserve-bytes"));
  }

  // Two-step rename (:mixed -> :tmp_case -> :MiXeD) updates exact stream case.
  {
    const auto to_tmp =
        RenameStreamByPath(lower, L":tmp_case", /*replace_if_exists=*/false);
    ASSERT_TRUE(to_tmp.ok()) << to_tmp.Describe();
    const auto to_mixed = RenameStreamByPath(base + L":tmp_case", L":MiXeD",
                                             /*replace_if_exists=*/false);
    ASSERT_TRUE(to_mixed.ok()) << to_mixed.Describe();
  }
  EXPECT_TRUE(
      streams_internal::CheckStreamNames(base, {L"::$DATA", L":MiXeD:$DATA"}));

  // Self-rename (:MiXeD -> :MiXeD) succeeds as a no-op.
  for (bool replace : {false, true}) {
    const auto self_rename = RenameStreamByPath(mixed, L":MiXeD", replace);
    ASSERT_TRUE(self_rename.ok()) << "Self-rename failed (replace=" << replace
                                  << "): " << self_rename.Describe();
  }
  EXPECT_TRUE(
      streams_internal::CheckStreamNames(base, {L"::$DATA", L":MiXeD:$DATA"}));
  EXPECT_TRUE(helpers::CheckFileContents(mixed, "preserve-bytes"));
}

// Spec: [MS-FSA] 2.1.5.15.12 FileRenameInformation -- renaming the default
// data stream (handle opened on the base file) to a named stream moves the
// file's bytes into the named stream and leaves an empty default stream.
TEST_F(StreamsTest, DefaultStreamRenameToNamedStreamMovesData) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"rename_default_to_named.dat");
  const std::string payload = "default-stream-payload";
  ASSERT_WIN32_OK(core::WriteFileContents(base, payload));

  {
    const auto renamed =
        RenameStreamByPath(base, L":moved", /*replace_if_exists=*/false);
    ASSERT_TRUE(renamed.ok()) << renamed.Describe();
  }

  EXPECT_TRUE(helpers::CheckFileContents(base + L":moved", payload));
  EXPECT_TRUE(helpers::CheckFileContents(base, ""));
  EXPECT_TRUE(
      streams_internal::CheckStreamNames(base, {L"::$DATA", L":moved:$DATA"}));
}

// Spec: [MS-FSA] 2.1.5.15.12 FileRenameInformation -- renaming a named stream
// onto the default data stream ("::$DATA") collides unless ReplaceIfExists is
// set, and with ReplaceIfExists replaces a zero-length default stream.
TEST_F(StreamsTest, NamedStreamRenameOntoEmptyDefaultStream) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"rename_named_to_default.dat");
  const std::wstring named = base + L":named";
  const std::string payload = "named-stream-payload";
  ASSERT_WIN32_OK(core::WriteFileContents(base, ""));
  ASSERT_WIN32_OK(core::WriteFileContents(named, payload));

  // The default stream always exists, so ReplaceIfExists=FALSE collides.
  {
    const auto collided =
        RenameStreamByPath(named, L"::$DATA", /*replace_if_exists=*/false);
    ASSERT_WIN32_ERROR_CODE(collided.open_error, ERROR_SUCCESS);
    EXPECT_WIN32_ERROR_CODE(collided.rename_error, ERROR_ALREADY_EXISTS);
  }
  EXPECT_TRUE(helpers::CheckFileContents(named, payload));

  {
    const auto replaced =
        RenameStreamByPath(named, L"::$DATA", /*replace_if_exists=*/true);
    ASSERT_TRUE(replaced.ok()) << replaced.Describe();
  }
  EXPECT_TRUE(helpers::CheckFileContents(base, payload));
  EXPECT_TRUE(streams_internal::CheckStreamAbsent(named));
  EXPECT_TRUE(streams_internal::CheckStreamNames(base, {L"::$DATA"}));

  // Negative counterpart: renaming onto a non-empty ::$DATA with
  // ReplaceIfExists=TRUE fails STATUS_INVALID_PARAMETER, leaving both intact.
  const std::wstring nonempty_base =
      TestPath(L"rename_named_to_nonempty_default.dat");
  const std::wstring nonempty_named = nonempty_base + L":named";
  ASSERT_WIN32_OK(core::WriteFileContents(nonempty_base, "existing-default"));
  ASSERT_WIN32_OK(core::WriteFileContents(nonempty_named, payload));
  {
    auto h = core::CreateWin32File(nonempty_named, DELETE | SYNCHRONIZE,
                                   core::kShareAll, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h);
    auto res = core::SetRenameInfo(h.value->get(), L"::$DATA",
                                   /*root_dir=*/nullptr,
                                   /*replace_if_exists=*/true);
    EXPECT_NT_STATUS(res.status, STATUS_INVALID_PARAMETER);
  }
  EXPECT_TRUE(helpers::CheckFileContents(nonempty_base, "existing-default"));
  EXPECT_TRUE(helpers::CheckFileContents(nonempty_named, payload));
  EXPECT_TRUE(streams_internal::CheckStreamNames(
      nonempty_base, {L"::$DATA", L":named:$DATA"}));
}

// Spec: [MS-FSA] 2.1.5.15.12 FileRenameInformation -- opening the source stream
// with an explicit ":$DATA" or "::$DATA" type suffix renames identically to the
// shorthand form.
TEST_F(StreamsTest, StreamRenameFromExplicitDataTypeAlias) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  // Named stream opened via :old:$DATA -> :new.
  {
    const std::wstring f1 = TestPath(L"rename_alias_named.dat");
    ASSERT_WIN32_OK(core::WriteFileContents(f1, "primary"));
    ASSERT_WIN32_OK(core::WriteFileContents(f1 + L":old", "payload-old"));
    const auto res = RenameStreamByPath(f1 + L":old:$DATA", L":new",
                                        /*replace_if_exists=*/false);
    ASSERT_TRUE(res.ok()) << res.Describe();
    EXPECT_TRUE(streams_internal::CheckStreamAbsent(f1 + L":old"));
    EXPECT_TRUE(helpers::CheckFileContents(f1, "primary"));
    EXPECT_TRUE(helpers::CheckFileContents(f1 + L":new", "payload-old"));
    EXPECT_TRUE(
        streams_internal::CheckStreamNames(f1, {L"::$DATA", L":new:$DATA"}));
  }

  // Default stream opened via ::$DATA -> :moved.
  {
    const std::wstring f2 = TestPath(L"rename_alias_default.dat");
    ASSERT_WIN32_OK(core::WriteFileContents(f2, "default-payload"));
    const auto res = RenameStreamByPath(f2 + L"::$DATA", L":moved",
                                        /*replace_if_exists=*/false);
    ASSERT_TRUE(res.ok()) << res.Describe();
    EXPECT_TRUE(helpers::CheckFileContents(f2, ""));
    EXPECT_TRUE(helpers::CheckFileContents(f2 + L":moved", "default-payload"));
    EXPECT_TRUE(
        streams_internal::CheckStreamNames(f2, {L"::$DATA", L":moved:$DATA"}));
  }

  // Named stream opened via :named:$DATA -> ::$DATA (replacing empty default).
  {
    const std::wstring f3 = TestPath(L"rename_alias_to_default.dat");
    ASSERT_WIN32_OK(core::WriteFileContents(f3, ""));
    ASSERT_WIN32_OK(core::WriteFileContents(f3 + L":named", "named-payload"));
    const auto res = RenameStreamByPath(f3 + L":named:$DATA", L"::$DATA",
                                        /*replace_if_exists=*/true);
    ASSERT_TRUE(res.ok()) << res.Describe();
    EXPECT_TRUE(helpers::CheckFileContents(f3, "named-payload"));
    EXPECT_TRUE(streams_internal::CheckStreamAbsent(f3 + L":named"));
    EXPECT_TRUE(streams_internal::CheckStreamNames(f3, {L"::$DATA"}));
  }
}

// Spec: [MS-FSA] 2.1.5.4 -- writing to an ADS advances base file LastWriteTime
// and ChangeTime and sets ARCHIVE without altering CreationTime or ::$DATA.
TEST_F(StreamsTest, StreamWriteUpdatesBaseMetadata) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"ads_meta_update.dat");
  const std::wstring ads = base + L":meta_stream";
  const std::string base_payload = "base-unchanged-bytes";
  const std::string ads_updated = "ads-updated-payload-bytes";

  ASSERT_WIN32_OK(core::WriteFileContents(base, base_payload));
  ASSERT_WIN32_OK(core::WriteFileContents(ads, "ads-initial"));

  // Clear ARCHIVE and backdate all four timestamps on the base file.
  ASSERT_WIN32_TRUE(::SetFileAttributesW(base.c_str(), FILE_ATTRIBUTE_NORMAL));
  const int64_t kPast = core::MakeUtcFileTimeInt64(2020, 1, 1);
  ASSERT_TRUE(BackdateAllTimes(base, kPast));

  {
    auto h_check = core::CreateWin32File(
        base, FILE_READ_ATTRIBUTES | SYNCHRONIZE, core::kShareAll,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h_check);
    auto before = core::QueryBasicInfo(h_check.value->get());
    ASSERT_NT_STATUS(before.status, STATUS_SUCCESS);
    ASSERT_TRUE(before.value.has_value());
    ASSERT_EQ(before.value->last_write_time.QuadPart, kPast);
    ASSERT_EQ(before.value->change_time.QuadPart, kPast);
    ASSERT_EQ(before.value->file_attributes & FILE_ATTRIBUTE_ARCHIVE, 0u);
  }

  {
    auto h_ads = core::CreateWin32File(ads, GENERIC_READ | GENERIC_WRITE,
                                       core::kShareAll, OPEN_EXISTING,
                                       FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h_ads);
    ASSERT_WIN32_OK(core::WriteAllBytes(h_ads.value->get(), ads_updated.data(),
                                        ads_updated.size()));
    ASSERT_WIN32_TRUE(::FlushFileBuffers(h_ads.value->get()));
  }

  // Base file LastWriteTime and ChangeTime must advance and ARCHIVE must be
  // set while CreationTime and default stream contents remain unchanged.
  {
    auto h_base = core::CreateWin32File(
        base, FILE_READ_ATTRIBUTES | SYNCHRONIZE, core::kShareAll,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h_base);
    auto after = core::QueryBasicInfo(h_base.value->get());
    ASSERT_NT_STATUS(after.status, STATUS_SUCCESS);
    ASSERT_TRUE(after.value.has_value());
    EXPECT_GT(after.value->last_write_time.QuadPart, kPast);
    EXPECT_GT(after.value->change_time.QuadPart, kPast);
    EXPECT_EQ(after.value->creation_time.QuadPart, kPast);
    EXPECT_NE(after.value->file_attributes & FILE_ATTRIBUTE_ARCHIVE, 0u);
  }

  EXPECT_TRUE(helpers::CheckFileContents(base, base_payload));
  EXPECT_TRUE(helpers::CheckFileContents(ads, ads_updated));
}

// Spec: [MS-FSA] 2.1.5.12.11 & Win32 GetFinalPathNameByHandleW -- open named
// $DATA stream handles omit the ":$DATA" type suffix in FileNameInformation
// and GetFinalPathNameByHandleW(VOLUME_NAME_NONE | FILE_NAME_NORMALIZED).
// Opens canonical casing so suffix and prefix checks stay gated separately
// from wrong-case normalization (StreamNormalizedNameReturnsStoredCasing).
TEST_F(StreamsTest, StreamQueryNameInfoAndVolumeNameNone) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"ads_name_query.dat");
  const std::wstring canonical_ads = base + L":Meta_Stream";
  const std::wstring expected_suffix =
      L"\\" + TempDir().Basename() + L"\\ads_name_query.dat:Meta_Stream";

  ASSERT_WIN32_OK(core::WriteFileContents(base, "base"));
  ASSERT_WIN32_OK(core::WriteFileContents(canonical_ads, "stream"));

  auto h_ads = core::CreateWin32File(
      canonical_ads, FILE_READ_ATTRIBUTES | SYNCHRONIZE, core::kShareAll,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_ads);

  auto nt_name =
      core::QueryFileNameInfo(h_ads.value->get(), /*normalized=*/false);
  ASSERT_NT_STATUS(nt_name.status, STATUS_SUCCESS);
  ASSERT_TRUE(nt_name.value.has_value());
  EXPECT_TRUE(core::EndsWithExact(*nt_name.value, expected_suffix))
      << "FileNameInformation '" << core::WideToUtf8(*nt_name.value)
      << "' expected exact suffix '" << core::WideToUtf8(expected_suffix)
      << "'";

  auto final_none = core::QueryFinalPath(
      h_ads.value->get(), VOLUME_NAME_NONE | FILE_NAME_NORMALIZED);
  ASSERT_WIN32_OK(final_none);
  ASSERT_FALSE(final_none.value->empty());
  EXPECT_EQ((*final_none.value)[0], L'\\');
  EXPECT_NE(final_none.value->rfind(L"\\\\?\\", 0), size_t{0});
  EXPECT_TRUE(core::EndsWithExact(*final_none.value, expected_suffix))
      << "GetFinalPathNameByHandleW(VOLUME_NAME_NONE) '"
      << core::WideToUtf8(*final_none.value) << "' expected exact suffix '"
      << core::WideToUtf8(expected_suffix) << "'";
}

// Spec: [MS-FSA] 2.1.5.12.30 & Win32 GetFinalPathNameByHandleW -- normalized
// name queries on a wrong-case named $DATA stream handle return the stream's
// stored casing without a ":$DATA" suffix.
TEST_F(StreamsTest, StreamNormalizedNameReturnsStoredCasing) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);
  // FileNormalizedNameInformation (class 48) is supported on local volumes on
  // all builds and over SMB/UNC starting in Windows 10 1809 / Server 2019.
  if (!IsLocalVolume()) {
    REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1809);
  }

  const std::wstring base = TestPath(L"ads_norm_name.dat");
  const std::wstring canonical_ads = base + L":Meta_Stream";
  const std::wstring lower_ads = base + L":meta_stream";
  const std::wstring expected_suffix =
      L"\\" + TempDir().Basename() + L"\\ads_norm_name.dat:Meta_Stream";

  ASSERT_WIN32_OK(core::WriteFileContents(base, "base"));
  ASSERT_WIN32_OK(core::WriteFileContents(canonical_ads, "stream"));

  auto h_ads = core::CreateWin32File(
      lower_ads, FILE_READ_ATTRIBUTES | SYNCHRONIZE, core::kShareAll,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_ads);

  auto norm_name =
      core::QueryFileNameInfo(h_ads.value->get(), /*normalized=*/true);
  ASSERT_NT_STATUS(norm_name.status, STATUS_SUCCESS);
  ASSERT_TRUE(norm_name.value.has_value());
  EXPECT_TRUE(core::EndsWithExact(*norm_name.value, expected_suffix))
      << "FileNormalizedNameInformation '" << core::WideToUtf8(*norm_name.value)
      << "' expected exact suffix '" << core::WideToUtf8(expected_suffix)
      << "'";

  auto final_none = core::QueryFinalPath(
      h_ads.value->get(), VOLUME_NAME_NONE | FILE_NAME_NORMALIZED);
  ASSERT_WIN32_OK(final_none);
  EXPECT_TRUE(core::EndsWithExact(*final_none.value, expected_suffix))
      << "GetFinalPathNameByHandleW(VOLUME_NAME_NONE) '"
      << core::WideToUtf8(*final_none.value) << "' expected exact suffix '"
      << core::WideToUtf8(expected_suffix) << "'";
}

// Spec: Win32 GetFinalPathNameByHandleW -- VOLUME_NAME_DOS |
// FILE_NAME_NORMALIZED on an open named $DATA stream returns a "\\?\"-prefixed
// path ending in ":<stream>" without a ":$DATA" suffix. Opens canonical casing
// so Mount-Manager-registered targets stay gated separately from wrong-case
// normalization (covered by StreamNormalizedNameReturnsStoredCasing).
TEST_F(StreamsTest, StreamGetFinalPathNameDos) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"ads_final_dos.dat");
  const std::wstring canonical_ads = base + L":Meta_Stream";
  const std::wstring expected_suffix =
      L"\\" + TempDir().Basename() + L"\\ads_final_dos.dat:Meta_Stream";

  ASSERT_WIN32_OK(core::WriteFileContents(base, "base"));
  ASSERT_WIN32_OK(core::WriteFileContents(canonical_ads, "stream"));

  auto h_ads = core::CreateWin32File(
      canonical_ads, FILE_READ_ATTRIBUTES | SYNCHRONIZE, core::kShareAll,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_ads);

  auto final_dos = core::QueryFinalPath(h_ads.value->get(),
                                        VOLUME_NAME_DOS | FILE_NAME_NORMALIZED);
  ASSERT_WIN32_OK(final_dos);
  EXPECT_EQ(final_dos.value->rfind(L"\\\\?\\", 0), size_t{0})
      << "VOLUME_NAME_DOS path: " << core::WideToUtf8(*final_dos.value);
  EXPECT_TRUE(core::EndsWithExact(*final_dos.value, expected_suffix))
      << "GetFinalPathNameByHandleW(VOLUME_NAME_DOS) '"
      << core::WideToUtf8(*final_dos.value) << "' expected exact suffix '"
      << core::WideToUtf8(expected_suffix) << "'";
}

// Spec: [MS-FSA] 2.1.5.8 Byte-Range Lock -- exclusive byte-range locks on
// one stream block peer handles on that stream without affecting siblings.
TEST_F(StreamsTest, StreamIndependentByteRangeLocks) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"lock_streams.dat");
  const std::wstring stream_a = base + L":a";
  const std::wstring stream_b = base + L":b";
  const std::wstring stream_def = base + L"::$DATA";

  ASSERT_WIN32_OK(core::WriteFileContents(base, std::string(64, '0')));
  ASSERT_WIN32_OK(core::WriteFileContents(stream_a, std::string(64, 'A')));
  ASSERT_WIN32_OK(core::WriteFileContents(stream_b, std::string(64, 'B')));

  auto h_a1 = core::CreateWin32File(stream_a, GENERIC_READ | GENERIC_WRITE,
                                    core::kShareAll, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL);
  auto h_a2 = core::CreateWin32File(stream_a, GENERIC_READ | GENERIC_WRITE,
                                    core::kShareAll, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL);
  auto h_def = core::CreateWin32File(stream_def, GENERIC_READ | GENERIC_WRITE,
                                     core::kShareAll, OPEN_EXISTING,
                                     FILE_ATTRIBUTE_NORMAL);
  auto h_b = core::CreateWin32File(stream_b, GENERIC_READ | GENERIC_WRITE,
                                   core::kShareAll, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_a1);
  ASSERT_WIN32_OK(h_a2);
  ASSERT_WIN32_OK(h_def);
  ASSERT_WIN32_OK(h_b);

  // Exclusive lock on [0, 32) of f:a via h_a1.
  OVERLAPPED ov{};
  ASSERT_WIN32_TRUE(::LockFileEx(
      h_a1.value->get(), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0,
      32, 0, &ov));

  // Second handle on f:a is blocked for lock and read in [0, 32) (conflicting
  // WriteFile is covered separately by
  // StreamByteRangeLockBlocksConflictingWrite so GAP-07 does not mask lock,
  // read, sibling-isolation, or unlock checks).
  OVERLAPPED ov_try{};
  EXPECT_WIN32_ERROR(
      ::LockFileEx(h_a2.value->get(),
                   LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 32,
                   0, &ov_try),
      ERROR_LOCK_VIOLATION);

  char buf[16]{};
  DWORD xfer = 0;
  EXPECT_WIN32_ERROR(::ReadFile(h_a2.value->get(), buf, 16, &xfer, nullptr),
                     ERROR_LOCK_VIOLATION);
  auto pos_after_fail = core::QueryFixedFileInfo<nt::FilePositionInfo>(
      h_a2.value->get(), nt::FileInfoClass::FilePositionInformation);
  ASSERT_NT_STATUS(pos_after_fail.status, STATUS_SUCCESS);
  EXPECT_EQ(pos_after_fail.value->current_byte_offset.QuadPart, int64_t{0});

  // Lock owner h_a1 can still read and write inside locked [0, 32).
  const std::string owner_data = "OWNER_WRITE_0123";
  ASSERT_WIN32_TRUE(SeekBegin(h_a1.value->get(), 0));
  ASSERT_WIN32_TRUE(::ReadFile(h_a1.value->get(), buf, 16, &xfer, nullptr));
  EXPECT_EQ(xfer, DWORD{16});
  EXPECT_EQ(std::string(buf, xfer), std::string(16, 'A'));
  ASSERT_WIN32_TRUE(SeekBegin(h_a1.value->get(), 0));
  ASSERT_WIN32_TRUE(
      ::WriteFile(h_a1.value->get(), owner_data.data(), 16, &xfer, nullptr));
  EXPECT_EQ(xfer, DWORD{16});
  ASSERT_WIN32_TRUE(SeekBegin(h_a1.value->get(), 0));
  ASSERT_WIN32_TRUE(::ReadFile(h_a1.value->get(), buf, 16, &xfer, nullptr));
  EXPECT_EQ(xfer, DWORD{16});
  EXPECT_EQ(std::string(buf, xfer), owner_data);

  // Non-owner h_a2 can read and write the unlocked tail [32, 64).
  const std::string peer_data = "PEER_UNLOCKED_32";
  ASSERT_WIN32_TRUE(SeekBegin(h_a2.value->get(), 32));
  ASSERT_WIN32_TRUE(::ReadFile(h_a2.value->get(), buf, 16, &xfer, nullptr));
  EXPECT_EQ(xfer, DWORD{16});
  EXPECT_EQ(std::string(buf, xfer), std::string(16, 'A'));
  ASSERT_WIN32_TRUE(SeekBegin(h_a2.value->get(), 32));
  ASSERT_WIN32_TRUE(
      ::WriteFile(h_a2.value->get(), peer_data.data(), 16, &xfer, nullptr));
  EXPECT_EQ(xfer, DWORD{16});
  ASSERT_WIN32_TRUE(SeekBegin(h_a2.value->get(), 32));
  ASSERT_WIN32_TRUE(::ReadFile(h_a2.value->get(), buf, 16, &xfer, nullptr));
  EXPECT_EQ(xfer, DWORD{16});
  EXPECT_EQ(std::string(buf, xfer), peer_data);

  // Default stream f::$DATA and sibling stream f:b are completely unaffected.
  struct SiblingCase {
    const char *label;
    HANDLE handle;
    char initial_fill;
  };
  const std::array<SiblingCase, 2> siblings = {{
      {"default", h_def.value->get(), '0'},
      {"stream_b", h_b.value->get(), 'B'},
  }};
  for (const auto &sib : siblings) {
    SCOPED_TRACE(sib.label);
    OVERLAPPED ov_sib{};
    ASSERT_WIN32_TRUE(::LockFileEx(
        sib.handle, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 32,
        0, &ov_sib));
    ASSERT_WIN32_TRUE(SeekBegin(sib.handle, 0));
    ASSERT_WIN32_TRUE(::ReadFile(sib.handle, buf, 16, &xfer, nullptr));
    EXPECT_EQ(xfer, DWORD{16});
    EXPECT_EQ(std::string(buf, xfer), std::string(16, sib.initial_fill));
    ASSERT_WIN32_TRUE(SeekBegin(sib.handle, 0));
    ASSERT_WIN32_TRUE(
        ::WriteFile(sib.handle, "fedcba9876543210", 16, &xfer, nullptr));
    EXPECT_EQ(xfer, DWORD{16});
    ASSERT_WIN32_TRUE(SeekBegin(sib.handle, 0));
    ASSERT_WIN32_TRUE(::ReadFile(sib.handle, buf, 16, &xfer, nullptr));
    EXPECT_EQ(xfer, DWORD{16});
    EXPECT_EQ(std::string(buf, xfer), "fedcba9876543210");
    ASSERT_WIN32_TRUE(::UnlockFileEx(sib.handle, 0, 32, 0, &ov_sib));
  }

  // Unlocking h_a1 unblocks h_a2 immediately and exposes owner_data.
  ASSERT_WIN32_TRUE(::UnlockFileEx(h_a1.value->get(), 0, 32, 0, &ov));
  ASSERT_WIN32_TRUE(::LockFileEx(
      h_a2.value->get(), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0,
      32, 0, &ov_try));
  ASSERT_WIN32_TRUE(SeekBegin(h_a2.value->get(), 0));
  ASSERT_WIN32_TRUE(::ReadFile(h_a2.value->get(), buf, 16, &xfer, nullptr));
  EXPECT_EQ(xfer, DWORD{16});
  EXPECT_EQ(std::string(buf, xfer), owner_data);
  ASSERT_WIN32_TRUE(::UnlockFileEx(h_a2.value->get(), 0, 32, 0, &ov_try));
}

// Spec: [MS-FSA] 2.1.5.4 & 2.1.5.8 -- an exclusive byte-range lock on a named
// ADS blocks overlapping WriteFile from a peer handle without modifying bytes.
TEST_F(StreamsTest, StreamByteRangeLockBlocksConflictingWrite) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring base = TestPath(L"lock_stream_write.dat");
  const std::wstring stream_a = base + L":a";
  const std::string initial(64, 'A');
  ASSERT_WIN32_OK(core::WriteFileContents(base, "base"));
  ASSERT_WIN32_OK(core::WriteFileContents(stream_a, initial));

  auto h_a1 = core::CreateWin32File(stream_a, GENERIC_READ | GENERIC_WRITE,
                                    core::kShareAll, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL);
  auto h_a2 = core::CreateWin32File(stream_a, GENERIC_READ | GENERIC_WRITE,
                                    core::kShareAll, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_a1);
  ASSERT_WIN32_OK(h_a2);

  OVERLAPPED ov{};
  ASSERT_WIN32_TRUE(::LockFileEx(
      h_a1.value->get(), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0,
      32, 0, &ov));

  DWORD xfer = 99;
  EXPECT_WIN32_ERROR(
      ::WriteFile(h_a2.value->get(), "0123456789abcdef", 16, &xfer, nullptr),
      ERROR_LOCK_VIOLATION);
  EXPECT_EQ(xfer, DWORD{0});
  auto pos_after_fail = core::QueryFixedFileInfo<nt::FilePositionInfo>(
      h_a2.value->get(), nt::FileInfoClass::FilePositionInformation);
  ASSERT_NT_STATUS(pos_after_fail.status, STATUS_SUCCESS);
  EXPECT_EQ(pos_after_fail.value->current_byte_offset.QuadPart, int64_t{0});

  ASSERT_WIN32_TRUE(::UnlockFileEx(h_a1.value->get(), 0, 32, 0, &ov));
  EXPECT_TRUE(helpers::CheckFileContents(stream_a, initial));
  ASSERT_WIN32_TRUE(SeekBegin(h_a2.value->get(), 0));
  ASSERT_WIN32_TRUE(
      ::WriteFile(h_a2.value->get(), "0123456789abcdef", 16, &xfer, nullptr));
  EXPECT_EQ(xfer, DWORD{16});
  std::string expected = initial;
  expected.replace(0, 16, "0123456789abcdef");
  EXPECT_TRUE(helpers::CheckFileContents(stream_a, expected));
}

// Spec: [MS-FSA] 2.1.5.8 Byte-Range Lock -- "f:a" and "f:a:$DATA" (and "f" and
// "f::$DATA") share byte-range lock enforcement across handles.
TEST_F(StreamsTest, StreamByteRangeLockSharedAcrossDataTypeAlias) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  auto check_pair = [](const char *label, std::wstring_view primary_path,
                       std::wstring_view alias_path, char fill) {
    SCOPED_TRACE(label);
    auto h1 = core::CreateWin32File(primary_path, GENERIC_READ | GENERIC_WRITE,
                                    core::kShareAll, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL);
    auto h2 = core::CreateWin32File(alias_path, GENERIC_READ | GENERIC_WRITE,
                                    core::kShareAll, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h1);
    ASSERT_WIN32_OK(h2);

    OVERLAPPED ov{};
    ASSERT_WIN32_TRUE(::LockFileEx(
        h1.value->get(), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0,
        32, 0, &ov));

    OVERLAPPED ov_try{};
    const BOOL lock_ok = ::LockFileEx(
        h2.value->get(), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0,
        32, 0, &ov_try);
    const DWORD lock_err = ::GetLastError();
    EXPECT_FALSE(lock_ok);
    if (lock_ok) {
      ASSERT_WIN32_TRUE(::UnlockFileEx(h2.value->get(), 0, 32, 0, &ov_try));
    } else {
      EXPECT_WIN32_ERROR_CODE(lock_err, ERROR_LOCK_VIOLATION);
    }
    char buf[16]{};
    DWORD xfer = 0;
    EXPECT_WIN32_ERROR(
        ::ReadFile(h2.value->get(), buf, sizeof(buf), &xfer, nullptr),
        ERROR_LOCK_VIOLATION);

    ASSERT_WIN32_TRUE(::UnlockFileEx(h1.value->get(), 0, 32, 0, &ov));
    ASSERT_WIN32_TRUE(::LockFileEx(
        h2.value->get(), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0,
        32, 0, &ov_try));
    ASSERT_WIN32_TRUE(
        ::ReadFile(h2.value->get(), buf, sizeof(buf), &xfer, nullptr));
    EXPECT_EQ(xfer, DWORD{16});
    EXPECT_EQ(std::string(buf, xfer), std::string(16, fill));
    ASSERT_WIN32_TRUE(::UnlockFileEx(h2.value->get(), 0, 32, 0, &ov_try));
  };

  const std::wstring base = TestPath(L"lock_stream_alias.dat");
  const std::wstring stream_a = base + L":a";
  ASSERT_WIN32_OK(core::WriteFileContents(base, std::string(64, '0')));
  ASSERT_WIN32_OK(core::WriteFileContents(stream_a, std::string(64, 'A')));

  check_pair("named_stream", stream_a, stream_a + L":$DATA", 'A');
  check_pair("default_stream", base, base + L"::$DATA", '0');
}

// Spec: [MS-FSA] 2.1.5.10 & [MS-FSCC] 2.3 -- sparse FSCTLs deallocate holes
// and report allocated ranges on a named ADS without altering ::$DATA.
TEST_F(StreamsTest, SparseNamedStreamZeroDataAndAllocatedRanges) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);
  REQUIRE_FS_CAPABILITY(FsCapability::kSparseFiles);

  // Align chunks to at least a 16-cluster NTFS compression unit (64 KiB on
  // 4 KiB clusters); skip extremely large cluster sizes to avoid huge writes.
  if (Caps().bytes_per_cluster > 65536u) {
    RecordSkipCategory("volume_policy");
    GTEST_SKIP() << "Cluster size " << Caps().bytes_per_cluster
                 << " exceeds 64 KiB.";
  }
  const int64_t chunk =
      (std::max)(int64_t{64 * 1024},
                 static_cast<int64_t>(Caps().bytes_per_cluster) * 16);
  const int64_t total_size = 16 * chunk;
  const int64_t hole_start = 4 * chunk;
  const int64_t hole_end = 12 * chunk;

  const std::wstring base = TestPath(L"sparse_ads.dat");
  const std::wstring sparse_ads = base + L":sparse";
  ASSERT_WIN32_OK(core::WriteFileContents(base, "primary-untouched"));

  auto h =
      core::CreateWin32File(sparse_ads, GENERIC_READ | GENERIC_WRITE,
                            core::kShareAll, CREATE_NEW, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h);

  auto set_sparse = core::SetSparseFile(h.value->get(), /*sparse=*/true);
  ASSERT_WIN32_OK(set_sparse);

  auto info = core::GetByHandleInfo(h.value->get());
  ASSERT_WIN32_OK(info);
  EXPECT_NE(info.value->dwFileAttributes & FILE_ATTRIBUTE_SPARSE_FILE,
            DWORD{0});

  // Allocate all 16 chunks.
  const std::vector<uint8_t> fill_chunk(static_cast<size_t>(chunk), 0x5A);
  for (int i = 0; i < 16; ++i) {
    ASSERT_WIN32_OK(core::WriteAllBytes(h.value->get(), fill_chunk.data(),
                                        fill_chunk.size()));
  }

  // Punch an 8-chunk sparse hole aligned to compression-unit boundaries.
  auto zero_res = core::SetZeroData(h.value->get(), hole_start, hole_end);
  ASSERT_WIN32_OK(zero_res);

  auto std_info = core::QueryStandardInfo(h.value->get());
  ASSERT_NT_STATUS(std_info.status, STATUS_SUCCESS);
  EXPECT_EQ(std_info.value->end_of_file.QuadPart, total_size);
  EXPECT_LT(std_info.value->allocation_size.QuadPart, total_size);

  // Query allocated ranges across the full stream.
  auto ranges = core::QueryAllocatedRanges(h.value->get(), 0, total_size);
  ASSERT_WIN32_OK(ranges);
  ASSERT_GE(ranges.value->size(), size_t{2});

  int64_t total_allocated = 0;
  int64_t prev_end = 0;
  bool covers_head = false;
  bool covers_tail = false;
  for (const auto &range : *ranges.value) {
    const int64_t start = range.FileOffset.QuadPart;
    const int64_t len = range.Length.QuadPart;
    ASSERT_GE(start, int64_t{0});
    ASSERT_GT(len, int64_t{0});
    ASSERT_LE(len, total_size - start);
    ASSERT_GE(start, prev_end);
    const int64_t end = start + len;
    prev_end = end;
    total_allocated += len;
    // No allocated range may overlap the zeroed [hole_start, hole_end) hole.
    EXPECT_TRUE(end <= hole_start || start >= hole_end)
        << "Range [" << start << ", " << end << ") overlaps zeroed hole ["
        << hole_start << ", " << hole_end << ")";
    if (start <= 0 && end >= hole_start) {
      covers_head = true;
    }
    if (start <= hole_end && end >= total_size) {
      covers_tail = true;
    }
  }
  EXPECT_TRUE(covers_head);
  EXPECT_TRUE(covers_tail);
  EXPECT_LT(total_allocated, total_size);

  // Verify all 16 chunks: head == 0x5A, hole == 0x00, tail == 0x5A.
  auto read_chunk_at =
      [&](int64_t offset, uint8_t expected_byte) -> ::testing::AssertionResult {
    if (!SeekBegin(h.value->get(), offset)) {
      const DWORD seek_err = ::GetLastError();
      return ::testing::AssertionFailure()
             << "SetFilePointerEx(" << offset
             << ") failed: " << core::FormatWin32Error(seek_err);
    }
    std::vector<uint8_t> buf(static_cast<size_t>(chunk), 0xFF);
    DWORD read = 0;
    if (::ReadFile(h.value->get(), buf.data(), static_cast<DWORD>(buf.size()),
                   &read, nullptr) == FALSE) {
      const DWORD read_err = ::GetLastError();
      return ::testing::AssertionFailure()
             << "ReadFile at offset " << offset
             << " failed: " << core::FormatWin32Error(read_err);
    }
    if (read != static_cast<DWORD>(chunk)) {
      return ::testing::AssertionFailure()
             << "Short read at offset " << offset << ": got " << read
             << " bytes, expected " << chunk;
    }
    if (!helpers::AllBytesEqual(buf, expected_byte)) {
      return ::testing::AssertionFailure()
             << "Chunk at offset " << offset
             << " did not match expected byte 0x" << std::hex
             << static_cast<unsigned int>(expected_byte);
    }
    return ::testing::AssertionSuccess();
  };
  for (int64_t i = 0; i < 16; ++i) {
    const uint8_t expected_byte = (i >= 4 && i < 12) ? 0x00u : 0x5Au;
    EXPECT_TRUE(read_chunk_at(i * chunk, expected_byte));
  }

  // Primary stream remains completely unaffected.
  EXPECT_TRUE(helpers::CheckFileContents(base, "primary-untouched"));
}

// Spec: Win32 BackupRead / BackupWrite -- backup-stream serialization and
// restore preserve primary and alternate data stream names and payloads.
TEST_F(StreamsTest, BackupReadAndBackupWritePreservesStreams) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring src = TestPath(L"backup_src.dat");
  const std::wstring dst = TestPath(L"backup_dst.dat");
  const std::string primary_payload = "Primary stream data for backup test.";
  const std::string meta_payload = "Alternate stream :meta payload 12345.";
  const std::string extra_payload(4096, 'X');

  ASSERT_WIN32_OK(core::WriteFileContents(src, primary_payload));
  ASSERT_WIN32_OK(core::WriteFileContents(src + L":meta", meta_payload));
  ASSERT_WIN32_OK(core::WriteFileContents(src + L":extra", extra_payload));
  ASSERT_WIN32_OK(core::WriteFileContents(src + L":empty", ""));

  // Read primary + all named ADS (including zero-length :empty) via BackupRead.
  std::vector<uint8_t> backup_bytes;
  {
    auto h_src =
        core::CreateWin32File(src, GENERIC_READ, core::kShareAll, OPEN_EXISTING,
                              FILE_FLAG_BACKUP_SEMANTICS);
    ASSERT_WIN32_OK(h_src);
    ScopedBackupContext read_ctx(h_src.value->get(), /*is_write=*/false);

    std::vector<uint8_t> chunk(8192, 0);
    for (;;) {
      DWORD bytes_read = 0;
      ASSERT_WIN32_TRUE(::BackupRead(
          h_src.value->get(), reinterpret_cast<LPBYTE>(chunk.data()),
          static_cast<DWORD>(chunk.size()), &bytes_read, /*bAbort=*/FALSE,
          /*bProcessSecurity=*/FALSE, read_ctx.put()));
      if (bytes_read == 0) {
        break;
      }
      backup_bytes.insert(backup_bytes.end(), chunk.begin(),
                          chunk.begin() + bytes_read);
    }
  }
  ASSERT_FALSE(backup_bytes.empty());

  // Restore into a brand-new file via BackupWrite.
  {
    auto h_dst = core::CreateWin32File(dst, GENERIC_WRITE, core::kShareAll,
                                       CREATE_NEW, FILE_FLAG_BACKUP_SEMANTICS);
    ASSERT_WIN32_OK(h_dst);
    ScopedBackupContext write_ctx(h_dst.value->get(), /*is_write=*/true);

    size_t offset = 0;
    while (offset < backup_bytes.size()) {
      const DWORD to_write = static_cast<DWORD>(
          std::min<size_t>(backup_bytes.size() - offset, 8192));
      DWORD bytes_written = 0;
      ASSERT_WIN32_TRUE(
          ::BackupWrite(h_dst.value->get(),
                        reinterpret_cast<LPBYTE>(backup_bytes.data() + offset),
                        to_write, &bytes_written, /*bAbort=*/FALSE,
                        /*bProcessSecurity=*/FALSE, write_ctx.put()));
      ASSERT_GT(bytes_written, DWORD{0});
      offset += bytes_written;
    }
  }

  // Verify destination stream multiset and exact payloads match verbatim.
  EXPECT_TRUE(streams_internal::CheckStreamNames(
      dst, {L"::$DATA", L":meta:$DATA", L":extra:$DATA", L":empty:$DATA"}));
  EXPECT_TRUE(helpers::CheckFileContents(dst, primary_payload));
  EXPECT_TRUE(helpers::CheckFileContents(dst + L":meta", meta_payload));
  EXPECT_TRUE(helpers::CheckFileContents(dst + L":extra", extra_payload));
  EXPECT_TRUE(helpers::CheckFileContents(dst + L":empty", ""));

  // Directory ADS round-trip via BackupRead / BackupWrite.
  const std::wstring dir_src = TestPath(L"backup_dir_src");
  const std::wstring dir_dst = TestPath(L"backup_dir_dst");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir_src.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(dir_src + L":dmeta", "dir-backup"));
  ASSERT_WIN32_OK(core::WriteFileContents(dir_src + L":dempty", ""));

  std::vector<uint8_t> dir_backup_bytes;
  {
    auto h_dir_src =
        core::CreateWin32File(dir_src, GENERIC_READ, core::kShareAll,
                              OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    ASSERT_WIN32_OK(h_dir_src);
    ScopedBackupContext read_ctx(h_dir_src.value->get(), /*is_write=*/false);

    std::vector<uint8_t> chunk(8192, 0);
    for (;;) {
      DWORD bytes_read = 0;
      ASSERT_WIN32_TRUE(::BackupRead(
          h_dir_src.value->get(), reinterpret_cast<LPBYTE>(chunk.data()),
          static_cast<DWORD>(chunk.size()), &bytes_read, /*bAbort=*/FALSE,
          /*bProcessSecurity=*/FALSE, read_ctx.put()));
      if (bytes_read == 0) {
        break;
      }
      dir_backup_bytes.insert(dir_backup_bytes.end(), chunk.begin(),
                              chunk.begin() + bytes_read);
    }
  }
  ASSERT_FALSE(dir_backup_bytes.empty());

  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir_dst.c_str(), nullptr));
  {
    auto h_dir_dst =
        core::CreateWin32File(dir_dst, GENERIC_WRITE, core::kShareAll,
                              OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    ASSERT_WIN32_OK(h_dir_dst);
    ScopedBackupContext write_ctx(h_dir_dst.value->get(), /*is_write=*/true);

    size_t offset = 0;
    while (offset < dir_backup_bytes.size()) {
      const DWORD to_write = static_cast<DWORD>(
          std::min<size_t>(dir_backup_bytes.size() - offset, 8192));
      DWORD bytes_written = 0;
      ASSERT_WIN32_TRUE(::BackupWrite(
          h_dir_dst.value->get(),
          reinterpret_cast<LPBYTE>(dir_backup_bytes.data() + offset), to_write,
          &bytes_written, /*bAbort=*/FALSE, /*bProcessSecurity=*/FALSE,
          write_ctx.put()));
      ASSERT_GT(bytes_written, DWORD{0});
      offset += bytes_written;
    }
  }
  EXPECT_TRUE(streams_internal::CheckStreamNames(
      dir_dst, {L":dmeta:$DATA", L":dempty:$DATA"}));
  EXPECT_TRUE(helpers::CheckFileContents(dir_dst + L":dmeta", "dir-backup"));
  EXPECT_TRUE(helpers::CheckFileContents(dir_dst + L":dempty", ""));
}

// Spec: [MS-FSA] 2.1.5.14 / 2.1.5.17 -- base files and alternate data
// streams share a single security descriptor across DACL updates.
TEST_F(StreamsTest, SecurityDescriptorSharedBetweenBaseFileAndAlternateStream) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);
  REQUIRE_FS_CAPABILITY(FsCapability::kPersistentAcls);

  auto user_sid = core::GetCurrentUserSidString();
  ASSERT_WIN32_OK(user_sid);

  const std::wstring base_path = TestPath(L"sd_ads.dat");
  const std::wstring stream_path = base_path + L":meta";
  ASSERT_WIN32_OK(core::WriteFileContents(base_path, "base-sd"));
  ASSERT_WIN32_OK(core::WriteFileContents(stream_path, "ads-sd"));

  auto dacl_guard = core::ScopedDaclRestore::Arm(TestNtPath(L"sd_ads.dat"));
  ASSERT_TRUE(dacl_guard.armed());

  auto canonicalize_dacl =
      [](std::wstring_view sddl) -> core::Win32Result<std::wstring> {
    auto sd = core::SddlToSecurityDescriptor(sddl);
    if (!sd) {
      core::Win32Result<std::wstring> res{};
      res.error = sd.error;
      return res;
    }
    return core::SecurityDescriptorToSddl(sd.value->get(),
                                          DACL_SECURITY_INFORMATION);
  };

  // Apply a distinct DACL via the alternate stream path (including the current
  // user SID so both elevated and non-elevated runs retain full control).
  const std::wstring sddl_one =
      L"D:P(A;;FA;;;" + *user_sid.value + L")(A;;FR;;;WD)";
  auto expected_one = canonicalize_dacl(sddl_one);
  ASSERT_WIN32_OK(expected_one);

  auto set_stream =
      core::SetFileSddl(stream_path, DACL_SECURITY_INFORMATION, sddl_one);
  ASSERT_WIN32_OK(set_stream);

  auto base_sddl1 = core::GetFileSddl(base_path, DACL_SECURITY_INFORMATION);
  auto stream_sddl1 = core::GetFileSddl(stream_path, DACL_SECURITY_INFORMATION);
  ASSERT_WIN32_OK(base_sddl1);
  ASSERT_WIN32_OK(stream_sddl1);
  EXPECT_EQ(*base_sddl1.value, *expected_one.value);
  EXPECT_EQ(*stream_sddl1.value, *base_sddl1.value);

  // Update the DACL on the base file to a second distinct SDDL and verify the
  // alternate stream immediately reflects the change.
  const std::wstring sddl_two = L"D:P(A;;FA;;;" + *user_sid.value + L")";
  auto expected_two = canonicalize_dacl(sddl_two);
  ASSERT_WIN32_OK(expected_two);

  auto set_base =
      core::SetFileSddl(base_path, DACL_SECURITY_INFORMATION, sddl_two);
  ASSERT_WIN32_OK(set_base);

  auto base_sddl2 = core::GetFileSddl(base_path, DACL_SECURITY_INFORMATION);
  auto stream_sddl2 = core::GetFileSddl(stream_path, DACL_SECURITY_INFORMATION);
  ASSERT_WIN32_OK(base_sddl2);
  ASSERT_WIN32_OK(stream_sddl2);
  EXPECT_EQ(*base_sddl2.value, *expected_two.value);
  EXPECT_EQ(*stream_sddl2.value, *base_sddl2.value);
  EXPECT_NE(*stream_sddl2.value, *stream_sddl1.value);

  // OWNER and GROUP security information also match across base file and ADS.
  const SECURITY_INFORMATION owner_group =
      OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION;
  auto base_og = core::GetFileSddl(base_path, owner_group);
  auto stream_og = core::GetFileSddl(stream_path, owner_group);
  ASSERT_WIN32_OK(base_og);
  ASSERT_WIN32_OK(stream_og);
  EXPECT_EQ(*stream_og.value, *base_og.value);

  // Applying a read-only DACL (retaining WRITE_DAC for restore) to the base
  // file denies write opens on the alternate stream as well.
  const std::wstring sddl_ro = L"D:P(A;;FRWD;;;" + *user_sid.value + L")";
  ASSERT_WIN32_OK(
      core::SetFileSddl(base_path, DACL_SECURITY_INFORMATION, sddl_ro));
  auto denied_ads =
      core::CreateWin32File(stream_path, FILE_WRITE_DATA, core::kShareAll,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(denied_ads);
  EXPECT_WIN32_ERROR_CODE(denied_ads.error, ERROR_ACCESS_DENIED);

  dacl_guard.RestoreNow();
}

void ForceLink_StreamsOps() {}

}  // namespace fstest
