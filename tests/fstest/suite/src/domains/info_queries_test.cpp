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

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ios>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fstest {
namespace {

// Opens the directory `dir_path` with FILE_READ_ATTRIBUTES | SYNCHRONIZE and
// full sharing for handle-based metadata and volume-information queries.
core::Win32Result<core::UniqueHandle> OpenDirectoryForQuery(
    std::wstring_view dir_path) {
  return core::CreateWin32File(dir_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                               core::kShareAll, OPEN_EXISTING,
                               FILE_FLAG_BACKUP_SEMANTICS);
}

// [MS-FSCC] FILE_FS_CONTROL_INFORMATION (FileFsControlInformation).
struct FileFsControlInfo {
  LARGE_INTEGER free_space_start_filtering;
  LARGE_INTEGER free_space_threshold;
  LARGE_INTEGER free_space_stop_filtering;
  LARGE_INTEGER default_quota_threshold;
  LARGE_INTEGER default_quota_limit;
  ULONG file_system_control_flags;
};
static_assert(sizeof(FileFsControlInfo) == 48);
static_assert(offsetof(FileFsControlInfo, file_system_control_flags) == 40);

// FILE_VC_VALID_MASK: every FileSystemControlFlags bit defined for
// FILE_FS_CONTROL_INFORMATION (FILE_VC_QUOTA_TRACK through
// FILE_VC_QUOTAS_REBUILDING).
constexpr ULONG kFileVcValidMask = 0x000003FFUL;

core::NtResult<std::wstring> QueryVolumeLabelString(HANDLE handle) {
  core::NtResult<std::wstring> result{};
  const auto &ntdll = core::Ntdll();
  if (ntdll.NtQueryVolumeInformationFile == nullptr) {
    result.status = STATUS_PROCEDURE_NOT_FOUND;
    return result;
  }
  std::vector<uint64_t> words(128, 0ULL);
  const size_t buf_bytes = words.size() * sizeof(uint64_t);
  nt::IoStatusBlock iosb{};
  result.status = ntdll.NtQueryVolumeInformationFile(
      handle, &iosb, words.data(), static_cast<ULONG>(buf_bytes),
      nt::FsInfoClass::FileFsVolumeInformation);
  result.information = iosb.information;
  if (result.status != STATUS_SUCCESS) {
    return result;
  }
  constexpr size_t kLabelOffset = offsetof(nt::FileFsVolumeInfo, volume_label);
  if (iosb.information < kLabelOffset || iosb.information > buf_bytes) {
    result.status = STATUS_DATA_ERROR;
    return result;
  }
  const auto *info =
      reinterpret_cast<const nt::FileFsVolumeInfo *>(words.data());
  const size_t label_bytes = static_cast<size_t>(info->volume_label_length);
  if (label_bytes % sizeof(wchar_t) != 0 ||
      kLabelOffset + label_bytes != static_cast<size_t>(iosb.information)) {
    result.status = STATUS_DATA_ERROR;
    return result;
  }
  result.value.emplace(info->volume_label, label_bytes / sizeof(wchar_t));
  return result;
}

NTSTATUS SetVolumeLabelRaw(HANDLE handle, ULONG declared_length,
                           const void *payload, size_t payload_bytes,
                           ULONG total_input_length) {
  const auto &ntdll = core::Ntdll();
  if (ntdll.NtSetVolumeInformationFile == nullptr) {
    return STATUS_PROCEDURE_NOT_FOUND;
  }
  const size_t alloc_bytes = std::max<size_t>(
      std::max<size_t>(
          total_input_length,
          offsetof(nt::FileFsLabelInfo, volume_label) + payload_bytes),
      sizeof(uint64_t));
  std::vector<uint64_t> words(
      (alloc_bytes + sizeof(uint64_t) - 1) / sizeof(uint64_t), 0ULL);
  auto *bytes = reinterpret_cast<uint8_t *>(words.data());
  std::memcpy(bytes, &declared_length, sizeof(declared_length));
  if (payload != nullptr && payload_bytes > 0) {
    std::memcpy(bytes + offsetof(nt::FileFsLabelInfo, volume_label), payload,
                payload_bytes);
  }
  nt::IoStatusBlock iosb{};
  return ntdll.NtSetVolumeInformationFile(
      handle, &iosb, words.data(), total_input_length,
      nt::FsInfoClass::FileFsLabelInformation);
}

NTSTATUS SetVolumeLabelString(HANDLE handle, std::wstring_view label) {
  const size_t byte_len = label.size() * sizeof(wchar_t);
  // The I/O manager enforces a minimum buffer size of
  // sizeof(FILE_FS_LABEL_INFORMATION) (including the trailing WCHAR[1] slot
  // and padding) even when VolumeLabelLength is 0 to clear the label.
  const ULONG total_len = static_cast<ULONG>(
      std::max<size_t>(sizeof(nt::FileFsLabelInfo),
                       offsetof(nt::FileFsLabelInfo, volume_label) + byte_len));
  return SetVolumeLabelRaw(handle, static_cast<ULONG>(byte_len), label.data(),
                           byte_len, total_len);
}

core::Win32Result<core::UniqueHandle> OpenVolumeForLabelWrite(
    const core::NormalizedRoot &root) {
  std::wstring target = root.extended_root;
  if (root.kind != core::RootKind::kDriveLetter &&
      root.kind != core::RootKind::kVolumeGuid) {
    std::wstring with_slash = root.extended_root;
    if (!with_slash.empty() && with_slash.back() != L'\\') {
      with_slash.push_back(L'\\');
    }
    wchar_t volume_guid[MAX_PATH] = {};
    if (::GetVolumeNameForVolumeMountPointW(
            with_slash.c_str(), volume_guid,
            static_cast<DWORD>(std::size(volume_guid))) != FALSE) {
      target = volume_guid;
    }
  }
  while (target.size() > 1 && target.back() == L'\\') {
    target.pop_back();
  }
  // NtSetVolumeInformationFile(FileFsLabelInformation) requires a volume
  // (UserVolumeOpen / DASD) handle with no trailing backslash (for example,
  // "\\\\?\\V:" or "\\\\?\\Volume{GUID}"). Non-drive mount-point roots resolve
  // through GetVolumeNameForVolumeMountPointW above, falling back to the
  // stripped root when no Mount Manager volume GUID is registered.
  return core::CreateWin32File(
      target, FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      core::kShareAll, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
}

constexpr bool IsPowerOfTwo(ULONG value) noexcept {
  return value != 0u && (value & (value - 1u)) == 0u;
}

void ExpectReadOnlyEffectiveAccess(HANDLE handle) {
  auto stat_res = core::QueryFixedFileInfo<nt::FileStatInfo>(
      handle, nt::FileInfoClass::FileStatInformation);
  ASSERT_NT_SUCCESS(stat_res.status);
  const ACCESS_MASK ea = stat_res.value->effective_access;
  EXPECT_NE(ea & FILE_READ_DATA, 0u) << "ea=0x" << std::hex << ea;
  EXPECT_EQ(ea & (FILE_WRITE_DATA | FILE_APPEND_DATA | DELETE), 0u)
      << "ea=0x" << std::hex << ea;

  auto stat_lx_res = core::QueryFixedFileInfo<nt::FileStatLxInfo>(
      handle, nt::FileInfoClass::FileStatLxInformation);
  ASSERT_NT_SUCCESS(stat_lx_res.status);
  const ACCESS_MASK ea_lx = stat_lx_res.value->effective_access;
  EXPECT_NE(ea_lx & FILE_READ_DATA, 0u) << "ea_lx=0x" << std::hex << ea_lx;
  EXPECT_EQ(ea_lx & (FILE_WRITE_DATA | FILE_APPEND_DATA | DELETE), 0u)
      << "ea_lx=0x" << std::hex << ea_lx;
}

class ScopedVolumeLabelRestore {
 public:
  ScopedVolumeLabelRestore(HANDLE handle, std::wstring original)
      : handle_(handle), original_(std::move(original)) {}
  ~ScopedVolumeLabelRestore() {
    if (handle_ != nullptr) {
      EXPECT_NT_STATUS(SetVolumeLabelString(handle_, original_), STATUS_SUCCESS)
          << "Failed to restore original volume label";
    }
  }
  ScopedVolumeLabelRestore(const ScopedVolumeLabelRestore &) = delete;
  ScopedVolumeLabelRestore &operator=(const ScopedVolumeLabelRestore &) =
      delete;

 private:
  HANDLE handle_ = nullptr;
  std::wstring original_;
};

}  // namespace

// Spec: GetVolumeInformationByHandleW agrees with FileFsAttributeInformation
// on filesystem name, MaxComponentLength (255), and volume capability flags.
TEST_F(InfoQueriesTest, GetVolumeInformationBasicFields) {
  auto dir_h = OpenDirectoryForQuery(TempDir().ExtendedPath());
  ASSERT_WIN32_OK(dir_h);

  wchar_t vol_name[MAX_PATH + 1]{};
  wchar_t fs_name[MAX_PATH + 1]{};
  DWORD serial = 0;
  DWORD max_comp = 0;
  DWORD flags = 0;
  ASSERT_WIN32_TRUE(::GetVolumeInformationByHandleW(
      dir_h.value->get(), vol_name,
      static_cast<DWORD>(sizeof(vol_name) / sizeof(vol_name[0])), &serial,
      &max_comp, &flags, fs_name,
      static_cast<DWORD>(sizeof(fs_name) / sizeof(fs_name[0]))));

  const std::wstring win32_fs(fs_name);
  EXPECT_FALSE(win32_fs.empty());
  EXPECT_EQ(max_comp, 255u);

  const auto &ntdll = core::Ntdll();
  ASSERT_NE(ntdll.NtQueryVolumeInformationFile, nullptr);
  std::vector<uint8_t> buf(1024, 0);
  nt::IoStatusBlock iosb{};
  const NTSTATUS st = ntdll.NtQueryVolumeInformationFile(
      dir_h.value->get(), &iosb, buf.data(), static_cast<ULONG>(buf.size()),
      nt::FsInfoClass::FileFsAttributeInformation);
  ASSERT_NT_STATUS(st, STATUS_SUCCESS);

  constexpr size_t kNameOffset =
      offsetof(nt::FileFsAttributeInfo, file_system_name);
  ASSERT_GE(static_cast<size_t>(iosb.information), kNameOffset);
  ASSERT_LE(static_cast<size_t>(iosb.information), buf.size());
  const auto *attr =
      reinterpret_cast<const nt::FileFsAttributeInfo *>(buf.data());
  const size_t name_bytes = static_cast<size_t>(attr->file_system_name_length);
  ASSERT_EQ(name_bytes % sizeof(wchar_t), size_t{0});
  ASSERT_EQ(static_cast<size_t>(iosb.information), kNameOffset + name_bytes);
  const std::wstring nt_fs(attr->file_system_name,
                           name_bytes / sizeof(wchar_t));
  EXPECT_FALSE(nt_fs.empty());
  EXPECT_EQ(nt_fs, win32_fs);
  EXPECT_EQ(attr->maximum_component_name_length, 255L);
  EXPECT_EQ(attr->file_system_attributes, flags);
}

// Spec: [MS-FSCC] 2.5.1 / Win32 GetVolumeInformationByHandleW -- core volume
// flags advertise named streams, persistent ACLs, case preservation, and
// Unicode on disk.
TEST_F(InfoQueriesTest, GetVolumeInformationCoreFlags) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);
  REQUIRE_FS_CAPABILITY(FsCapability::kPersistentAcls);
  REQUIRE_FS_CAPABILITY(FsCapability::kCasePreservedNames);
  if (Config().respect_fs_capabilities &&
      (Caps().fs_flags & nt::kFileUnicodeOnDisk) == 0) {
    RecordSkipCategory("fs_capability");
    GTEST_SKIP() << "Target filesystem does not advertise capability: "
                    "FILE_UNICODE_ON_DISK";
  }

  auto dir_h = OpenDirectoryForQuery(TempDir().ExtendedPath());
  ASSERT_WIN32_OK(dir_h);

  DWORD max_comp = 0;
  DWORD flags = 0;
  ASSERT_WIN32_TRUE(::GetVolumeInformationByHandleW(
      dir_h.value->get(), nullptr, 0, nullptr, &max_comp, &flags, nullptr, 0));

  EXPECT_NE(flags & nt::kFileNamedStreams, 0u) << "Missing FILE_NAMED_STREAMS";
  EXPECT_NE(flags & nt::kFilePersistentAcls, 0u)
      << "Missing FILE_PERSISTENT_ACLS";
  EXPECT_NE(flags & nt::kFileCasePreservedNames, 0u)
      << "Missing FILE_CASE_PRESERVED_NAMES";
  EXPECT_NE(flags & nt::kFileUnicodeOnDisk, 0u)
      << "Missing FILE_UNICODE_ON_DISK";
}

// Spec: [MS-FSCC] 2.5.1 / Win32 GetVolumeInformationByHandleW -- full-NTFS
// volumes also advertise sparse files, reparse points, hard links, and EAs.
TEST_F(InfoQueriesTest, GetVolumeInformationNtfsFeatureFlags) {
  REQUIRE_FULL_NTFS_FLAGS();

  auto dir_h = OpenDirectoryForQuery(TempDir().ExtendedPath());
  ASSERT_WIN32_OK(dir_h);

  DWORD max_comp = 0;
  DWORD flags = 0;
  ASSERT_WIN32_TRUE(::GetVolumeInformationByHandleW(
      dir_h.value->get(), nullptr, 0, nullptr, &max_comp, &flags, nullptr, 0));

  EXPECT_NE(flags & nt::kFileSupportsSparseFiles, 0u)
      << "Missing FILE_SUPPORTS_SPARSE_FILES";
  EXPECT_NE(flags & nt::kFileSupportsReparsePoints, 0u)
      << "Missing FILE_SUPPORTS_REPARSE_POINTS";
  EXPECT_NE(flags & nt::kFileSupportsHardLinks, 0u)
      << "Missing FILE_SUPPORTS_HARD_LINKS";
  EXPECT_NE(flags & nt::kFileSupportsExtendedAttributes, 0u)
      << "Missing FILE_SUPPORTS_EXTENDED_ATTRIBUTES";
}

// Spec: GetDiskFreeSpaceExW and FileFsSizeInformation report consistent
// non-zero volume capacity and power-of-two sector geometry (>= 512 bytes).
TEST_F(InfoQueriesTest, GetDiskFreeSpaceExValidGeometry) {
  ULARGE_INTEGER free_avail{};
  ULARGE_INTEGER total_bytes{};
  ULARGE_INTEGER total_free{};
  ASSERT_WIN32_TRUE(::GetDiskFreeSpaceExW(TempDir().Path().c_str(), &free_avail,
                                          &total_bytes, &total_free));
  EXPECT_GT(total_bytes.QuadPart, 0ULL);
  EXPECT_LE(free_avail.QuadPart, total_free.QuadPart);
  EXPECT_LE(total_free.QuadPart, total_bytes.QuadPart);

  auto dir_h = OpenDirectoryForQuery(TempDir().ExtendedPath());
  ASSERT_WIN32_OK(dir_h);

  auto fs_size_res = core::QueryFixedVolumeInfo<nt::FileFsSizeInfo>(
      dir_h.value->get(), nt::FsInfoClass::FileFsSizeInformation);
  ASSERT_NT_SUCCESS(fs_size_res.status);
  const nt::FileFsSizeInfo &fs_size = *fs_size_res.value;

  EXPECT_GT(fs_size.total_allocation_units.QuadPart, 0LL);
  EXPECT_GE(fs_size.available_allocation_units.QuadPart, 0LL);
  EXPECT_LE(fs_size.available_allocation_units.QuadPart,
            fs_size.total_allocation_units.QuadPart);
  EXPECT_GE(fs_size.bytes_per_sector, 512u);
  EXPECT_TRUE(IsPowerOfTwo(fs_size.bytes_per_sector))
      << "BytesPerSector is not a power of two: " << fs_size.bytes_per_sector;
  EXPECT_GE(fs_size.sectors_per_allocation_unit, 1u);
  EXPECT_TRUE(IsPowerOfTwo(fs_size.sectors_per_allocation_unit))
      << "SectorsPerAllocationUnit is not a power of two: "
      << fs_size.sectors_per_allocation_unit;

  if (fs_size.total_allocation_units.QuadPart > 0LL &&
      fs_size.bytes_per_sector > 0u &&
      fs_size.sectors_per_allocation_unit > 0u) {
    const uint64_t units =
        static_cast<uint64_t>(fs_size.total_allocation_units.QuadPart);
    const uint64_t cluster_bytes =
        static_cast<uint64_t>(fs_size.bytes_per_sector) *
        static_cast<uint64_t>(fs_size.sectors_per_allocation_unit);
    ASSERT_LE(units, (std::numeric_limits<uint64_t>::max)() / cluster_bytes);
    const uint64_t computed_total = units * cluster_bytes;
    if (free_avail.QuadPart == total_free.QuadPart) {
      EXPECT_EQ(total_bytes.QuadPart, computed_total);
    } else {
      EXPECT_LE(total_bytes.QuadPart, computed_total);
    }
  }
}

// Spec: [MS-FSCC] 2.5.8/4 (FileFsSizeInformation / FileFsFullSizeInformation)
// & [MS-FSA] 2.1.5.15.1 (FileAllocationInformation) -- non-resident file
// AllocationSize in FileStandardInformation and FileNetworkOpenInformation is
// rounded to the volume's advertised allocation unit (BytesPerSector *
// SectorsPerAllocationUnit).
TEST_F(InfoQueriesTest, FileAllocationSizeMatchesVolumeAllocationUnit) {
  auto dir_h = OpenDirectoryForQuery(TempDir().ExtendedPath());
  ASSERT_WIN32_OK(dir_h);

  auto fs_size_res = core::QueryFixedVolumeInfo<nt::FileFsSizeInfo>(
      dir_h.value->get(), nt::FsInfoClass::FileFsSizeInformation);
  ASSERT_NT_SUCCESS(fs_size_res.status);
  const nt::FileFsSizeInfo &fs_size = *fs_size_res.value;

  auto full_size_res = core::QueryFixedVolumeInfo<nt::FileFsFullSizeInfo>(
      dir_h.value->get(), nt::FsInfoClass::FileFsFullSizeInformation);
  ASSERT_NT_SUCCESS(full_size_res.status);
  const nt::FileFsFullSizeInfo &full_size = *full_size_res.value;

  EXPECT_EQ(full_size.bytes_per_sector, fs_size.bytes_per_sector);
  EXPECT_EQ(full_size.sectors_per_allocation_unit,
            fs_size.sectors_per_allocation_unit);
  ASSERT_GE(fs_size.bytes_per_sector, 512u);
  ASSERT_GE(fs_size.sectors_per_allocation_unit, 1u);

  const uint64_t alloc_unit =
      static_cast<uint64_t>(fs_size.bytes_per_sector) *
      static_cast<uint64_t>(fs_size.sectors_per_allocation_unit);
  ASSERT_GE(alloc_unit, 512ULL);
  ASSERT_EQ(alloc_unit & (alloc_unit - 1ULL), 0ULL)
      << "Volume allocation unit is not a power of two: " << alloc_unit;
  ASSERT_LE(alloc_unit, 32ULL * 1024ULL * 1024ULL)
      << "Unexpectedly large allocation unit: " << alloc_unit;

  // Choose an unaligned size > max(alloc_unit, 4 KiB) so NTFS stores the file
  // non-resident rather than inline in the MFT record.
  const uint64_t payload_size = std::max<uint64_t>(alloc_unit, 4096ULL) + 1ULL;
  const uint64_t expected_alloc =
      ((payload_size + alloc_unit - 1ULL) / alloc_unit) * alloc_unit;

  const std::wstring file_path = TestPath(L"alloc_unit_match.dat");
  const std::string payload(static_cast<size_t>(payload_size), 'A');
  // WriteFileContents closes the writer handle so NTFS trims any speculative
  // write-time preallocation before we query AllocationSize.
  ASSERT_WIN32_OK(core::WriteFileContents(file_path, payload));

  {
    auto fh = core::CreateWin32File(
        file_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE, core::kShareAll,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(fh);

    auto std_info = core::QueryStandardInfo(fh.value->get());
    ASSERT_NT_SUCCESS(std_info.status);
    EXPECT_EQ(std_info.value->end_of_file.QuadPart,
              static_cast<LONGLONG>(payload_size));
    EXPECT_EQ(std_info.value->allocation_size.QuadPart,
              static_cast<LONGLONG>(expected_alloc));

    auto net_open_res = core::QueryFixedFileInfo<nt::FileNetworkOpenInfo>(
        fh.value->get(), nt::FileInfoClass::FileNetworkOpenInformation);
    ASSERT_NT_SUCCESS(net_open_res.status);
    EXPECT_EQ(net_open_res.value->end_of_file.QuadPart,
              static_cast<LONGLONG>(payload_size));
    EXPECT_EQ(net_open_res.value->allocation_size.QuadPart,
              static_cast<LONGLONG>(expected_alloc));
  }

  // Verify FileAllocationInformation rounds unaligned preallocation and shrink
  // requests to multiples of the advertised volume allocation unit.
  {
    auto fh = core::CreateWin32File(
        file_path, FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        core::kShareAll, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(fh);

    ASSERT_NT_SUCCESS(
        core::SetAllocationSizeNt(fh.value->get(),
                                  static_cast<int64_t>(expected_alloc + 1ULL))
            .status);
    auto grown = core::QueryStandardInfo(fh.value->get());
    ASSERT_NT_SUCCESS(grown.status);
    EXPECT_EQ(grown.value->end_of_file.QuadPart,
              static_cast<LONGLONG>(payload_size));
    EXPECT_EQ(grown.value->allocation_size.QuadPart,
              static_cast<LONGLONG>(expected_alloc + alloc_unit));

    ASSERT_NT_SUCCESS(core::SetAllocationSizeNt(
                          fh.value->get(), static_cast<int64_t>(payload_size))
                          .status);
    auto shrunk = core::QueryStandardInfo(fh.value->get());
    ASSERT_NT_SUCCESS(shrunk.status);
    EXPECT_EQ(shrunk.value->end_of_file.QuadPart,
              static_cast<LONGLONG>(payload_size));
    EXPECT_EQ(shrunk.value->allocation_size.QuadPart,
              static_cast<LONGLONG>(expected_alloc));
  }
}

// Spec: GetFileInformationByHandle returns a non-zero FileIndex that is
// distinct across files and identical across handles (rename stability is
// tested separately in FileIndexStableAcrossRename).
TEST_F(InfoQueriesTest, FileIndexStabilityAndUniqueness) {
  const std::wstring path_a = TestPath(L"idx_a.dat");
  const std::wstring path_b = TestPath(L"idx_b.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path_a, "alpha"));
  ASSERT_WIN32_OK(core::WriteFileContents(path_b, "beta"));

  auto ha1 = core::CreateWin32File(path_a, GENERIC_READ, core::kShareAll,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  auto ha2 = core::CreateWin32File(path_a, GENERIC_READ, core::kShareAll,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  auto hb = core::CreateWin32File(path_b, GENERIC_READ, core::kShareAll,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(ha1);
  ASSERT_WIN32_OK(ha2);
  ASSERT_WIN32_OK(hb);

  auto r_a1 = core::GetFileIndex(ha1.value->get());
  auto r_a2 = core::GetFileIndex(ha2.value->get());
  auto r_b = core::GetFileIndex(hb.value->get());
  ASSERT_WIN32_OK(r_a1);
  ASSERT_WIN32_OK(r_a2);
  ASSERT_WIN32_OK(r_b);

  EXPECT_NE(*r_a1.value, 0ULL);
  EXPECT_EQ(*r_a2.value, *r_a1.value);
  EXPECT_NE(*r_b.value, 0ULL);
  EXPECT_NE(*r_b.value, *r_a1.value);
}

// Spec: GetFileInformationByHandle returns the same FileIndex after rename.
TEST_F(InfoQueriesTest, FileIndexStableAcrossRename) {
  const std::wstring path_a = TestPath(L"idx_ren_a.dat");
  const std::wstring path_a_renamed = TestPath(L"idx_ren_a_renamed.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path_a, "alpha"));

  auto r_before = core::QueryPathFileIndex(path_a);
  ASSERT_WIN32_OK(r_before);
  ASSERT_WIN32_TRUE(::MoveFileExW(path_a.c_str(), path_a_renamed.c_str(), 0));
  auto r_after = core::QueryPathFileIndex(path_a_renamed);
  ASSERT_WIN32_OK(r_after);
  EXPECT_EQ(*r_after.value, *r_before.value);
}

// Spec: [MS-FSCC] 2.4.7/47 — FileBasicInformation and FileStandardInformation
// report accurate timestamps, attributes, sizes, link counts, and directory
// bit.
TEST_F(InfoQueriesTest, NtQueryFileBasicAndStandardInfo) {
  const std::wstring file_path = TestPath(L"basic_std.dat");
  const std::wstring dir_path = TestPath(L"basic_std_dir");
  const std::string payload(123, 'S');
  ASSERT_WIN32_OK(core::WriteFileContents(
      file_path, payload, FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_ARCHIVE));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir_path.c_str(), nullptr));

  {
    auto fh = core::CreateWin32File(
        file_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE, core::kShareAll,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(fh);

    auto basic = core::QueryBasicInfo(fh.value->get());
    ASSERT_NT_SUCCESS(basic.status);
    EXPECT_GT(basic.value->creation_time.QuadPart, 0LL);
    EXPECT_GT(basic.value->last_access_time.QuadPart, 0LL);
    EXPECT_GT(basic.value->last_write_time.QuadPart, 0LL);
    EXPECT_GT(basic.value->change_time.QuadPart, 0LL);
    EXPECT_EQ(
        MaskPolicyAttributes(basic.value->file_attributes),
        static_cast<DWORD>(FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_ARCHIVE));

    auto std_info = core::QueryStandardInfo(fh.value->get());
    ASSERT_NT_SUCCESS(std_info.status);
    EXPECT_EQ(std_info.value->end_of_file.QuadPart,
              static_cast<LONGLONG>(payload.size()));
    EXPECT_GE(std_info.value->allocation_size.QuadPart,
              std_info.value->end_of_file.QuadPart);
    EXPECT_EQ(std_info.value->number_of_links, 1u);
    EXPECT_EQ(std_info.value->delete_pending, FALSE);
    EXPECT_EQ(std_info.value->directory, FALSE);
  }

  {
    auto dh = OpenDirectoryForQuery(dir_path);
    ASSERT_WIN32_OK(dh);

    auto basic = core::QueryBasicInfo(dh.value->get());
    ASSERT_NT_SUCCESS(basic.status);
    EXPECT_GT(basic.value->creation_time.QuadPart, 0LL);
    EXPECT_GT(basic.value->last_access_time.QuadPart, 0LL);
    EXPECT_GT(basic.value->last_write_time.QuadPart, 0LL);
    EXPECT_GT(basic.value->change_time.QuadPart, 0LL);
    EXPECT_EQ(MaskPolicyAttributes(basic.value->file_attributes),
              static_cast<DWORD>(FILE_ATTRIBUTE_DIRECTORY));

    auto std_info = core::QueryStandardInfo(dh.value->get());
    ASSERT_NT_SUCCESS(std_info.status);
    EXPECT_EQ(std_info.value->end_of_file.QuadPart, 0LL);
    EXPECT_EQ(std_info.value->allocation_size.QuadPart, 0LL);
    EXPECT_EQ(std_info.value->number_of_links, 1u);
    EXPECT_EQ(std_info.value->delete_pending, FALSE);
    EXPECT_EQ(std_info.value->directory, TRUE);
  }
}

// Spec: [MS-FSCC] 2.4.2/27 -- FileInternalInformation matches Win32 FileIndex,
// and FileAllInformation overflows tiny buffers and fills Basic, Standard,
// Internal, EA, Position, and Name sub-structures (I/O-manager-prefilled
// Access, Mode, and Alignment are verified separately in
// NtQueryFileAllInfoAccessModeAlignment).
TEST_F(InfoQueriesTest, NtQueryFileInternalAndAllInfo) {
  const std::wstring file_path = TestPath(L"all_info.dat");
  const std::string payload(77, 'Q');
  ASSERT_WIN32_OK(core::WriteFileContents(file_path, payload));

  auto fh = core::CreateWin32File(file_path, GENERIC_READ, core::kShareAll,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(fh);

  // Advance file position to a non-zero offset before querying.
  char prefix_buf[5]{};
  DWORD prefix_read = 0;
  ASSERT_WIN32_TRUE(
      ::ReadFile(fh.value->get(), prefix_buf, 5, &prefix_read, nullptr));
  ASSERT_EQ(prefix_read, 5u);

  auto win32_idx = core::GetFileIndex(fh.value->get());
  ASSERT_WIN32_OK(win32_idx);

  auto internal = core::QueryInternalInfo(fh.value->get());
  ASSERT_NT_SUCCESS(internal.status);
  EXPECT_EQ(static_cast<uint64_t>(internal.value->index_number.QuadPart),
            *win32_idx.value);

  auto basic = core::QueryBasicInfo(fh.value->get());
  ASSERT_NT_SUCCESS(basic.status);
  auto std_info = core::QueryStandardInfo(fh.value->get());
  ASSERT_NT_SUCCESS(std_info.status);

  const auto &ntdll = core::Ntdll();
  ASSERT_NE(ntdll.NtQueryInformationFile, nullptr);

  // Undersized buffer triggers STATUS_BUFFER_OVERFLOW when name does not fit.
  nt::FileAllInfo tiny{};
  nt::IoStatusBlock tiny_iosb{};
  const NTSTATUS tiny_st = ntdll.NtQueryInformationFile(
      fh.value->get(), &tiny_iosb, &tiny, sizeof(tiny),
      nt::FileInfoClass::FileAllInformation);
  EXPECT_NT_STATUS(tiny_st, STATUS_BUFFER_OVERFLOW);

  // Full query with adequate buffer.
  std::vector<uint8_t> buf(4096, 0);
  nt::IoStatusBlock iosb{};
  const NTSTATUS st = ntdll.NtQueryInformationFile(
      fh.value->get(), &iosb, buf.data(), static_cast<ULONG>(buf.size()),
      nt::FileInfoClass::FileAllInformation);
  ASSERT_NT_SUCCESS(st);

  const auto *all = reinterpret_cast<const nt::FileAllInfo *>(buf.data());
  EXPECT_EQ(all->basic_information.creation_time.QuadPart,
            basic.value->creation_time.QuadPart);
  EXPECT_EQ(all->basic_information.last_access_time.QuadPart,
            basic.value->last_access_time.QuadPart);
  EXPECT_EQ(all->basic_information.last_write_time.QuadPart,
            basic.value->last_write_time.QuadPart);
  EXPECT_EQ(all->basic_information.change_time.QuadPart,
            basic.value->change_time.QuadPart);
  EXPECT_EQ(MaskPolicyAttributes(all->basic_information.file_attributes),
            MaskPolicyAttributes(basic.value->file_attributes));
  EXPECT_EQ(all->standard_information.end_of_file.QuadPart,
            static_cast<LONGLONG>(payload.size()));
  EXPECT_EQ(all->standard_information.allocation_size.QuadPart,
            std_info.value->allocation_size.QuadPart);
  EXPECT_EQ(all->standard_information.number_of_links, 1u);
  EXPECT_EQ(all->standard_information.delete_pending, FALSE);
  EXPECT_EQ(all->standard_information.directory, FALSE);
  EXPECT_EQ(all->internal_information.index_number.QuadPart,
            internal.value->index_number.QuadPart);
  EXPECT_EQ(all->ea_information.ea_size, 0u);
  EXPECT_EQ(all->position_information.current_byte_offset.QuadPart, 5LL);

  const size_t name_offset = offsetof(nt::FileAllInfo, name_information) +
                             offsetof(nt::FileNameInfo, file_name);
  ASSERT_GT(all->name_information.file_name_length, 0u);
  EXPECT_EQ(all->name_information.file_name_length % sizeof(wchar_t), 0u);
  ASSERT_LE(name_offset + all->name_information.file_name_length, buf.size());
  EXPECT_EQ(iosb.information,
            name_offset + all->name_information.file_name_length);

  EXPECT_EQ(tiny_iosb.information, sizeof(tiny));
  EXPECT_EQ(tiny.name_information.file_name_length,
            all->name_information.file_name_length);
  EXPECT_EQ(tiny.standard_information.end_of_file.QuadPart,
            static_cast<LONGLONG>(payload.size()));
  EXPECT_EQ(tiny.internal_information.index_number.QuadPart,
            internal.value->index_number.QuadPart);
  EXPECT_EQ(tiny.name_information.file_name[0],
            all->name_information.file_name[0]);

  const std::wstring name(
      all->name_information.file_name,
      all->name_information.file_name_length / sizeof(wchar_t));
  const std::wstring expected_suffix =
      L"\\" + TempDir().Basename() + L"\\all_info.dat";
  EXPECT_TRUE(core::EndsWithIgnoreCase(name, expected_suffix))
      << "FileAllInformation name '" << core::WideToUtf8(name)
      << "' does not end with '" << core::WideToUtf8(expected_suffix) << "'";
}

// Spec: [MS-FSCC] 2.4.1/2/3/31 -- FileAllInformation preserves the
// I/O-manager-prefilled AccessInformation, ModeInformation, and
// AlignmentInformation sub-structures matching standalone queries.
TEST_F(InfoQueriesTest, NtQueryFileAllInfoAccessModeAlignment) {
  const std::wstring file_path = TestPath(L"all_info_iomgr.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(file_path, "iomgr-fields"));

  auto fh = core::CreateWin32File(file_path, GENERIC_READ, core::kShareAll,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(fh);

  auto access = core::QueryFixedFileInfo<nt::FileAccessInfo>(
      fh.value->get(), nt::FileInfoClass::FileAccessInformation);
  auto mode = core::QueryFixedFileInfo<nt::FileModeInfo>(
      fh.value->get(), nt::FileInfoClass::FileModeInformation);
  auto align = core::QueryFixedFileInfo<nt::FileAlignmentInfo>(
      fh.value->get(), nt::FileInfoClass::FileAlignmentInformation);
  ASSERT_NT_SUCCESS(access.status);
  ASSERT_NT_SUCCESS(mode.status);
  ASSERT_NT_SUCCESS(align.status);

  const auto &ntdll = core::Ntdll();
  ASSERT_NE(ntdll.NtQueryInformationFile, nullptr);
  std::vector<uint8_t> buf(4096, 0);
  nt::IoStatusBlock iosb{};
  ASSERT_NT_SUCCESS(ntdll.NtQueryInformationFile(
      fh.value->get(), &iosb, buf.data(), static_cast<ULONG>(buf.size()),
      nt::FileInfoClass::FileAllInformation));

  const auto *all = reinterpret_cast<const nt::FileAllInfo *>(buf.data());
  EXPECT_EQ(all->access_information.access_flags, access.value->access_flags);
  EXPECT_NE(all->access_information.access_flags & FILE_READ_DATA, 0u);
  EXPECT_EQ(all->mode_information.mode, mode.value->mode);
  EXPECT_NE(all->mode_information.mode & nt::kFileSynchronousIoNonalert, 0u);
  EXPECT_EQ(all->alignment_information.alignment_requirement,
            align.value->alignment_requirement);
}

// Spec: [MS-FSCC] 2.4.32 -- FileNameInformation reflects the opened path.
TEST_F(InfoQueriesTest, NtQueryFileNameInfo) {
  const std::wstring sub = TestPath(L"SubDirName");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(sub.c_str(), nullptr));
  const std::wstring canonical_file = core::JoinPath(sub, L"MixedFile.txt");
  ASSERT_WIN32_OK(core::WriteFileContents(canonical_file, "name-query"));

  const std::wstring open_lower = TestPath(L"subdirname\\mixedfile.txt");
  auto fh = core::CreateWin32File(
      open_lower, FILE_READ_ATTRIBUTES | SYNCHRONIZE, core::kShareAll,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(fh);

  const std::wstring expected_suffix =
      L"\\" + TempDir().Basename() + L"\\SubDirName\\MixedFile.txt";
  auto name_res =
      core::QueryFileNameInfo(fh.value->get(), /*normalized=*/false);
  ASSERT_NT_SUCCESS(name_res.status);
  EXPECT_TRUE(core::EndsWithIgnoreCase(*name_res.value, expected_suffix))
      << "FileNameInformation '" << core::WideToUtf8(*name_res.value)
      << "' does not end with '" << core::WideToUtf8(expected_suffix) << "'";
}

// Spec: [MS-FSCC] 2.4.35 -- FileNormalizedNameInformation returns canonical
// casing for mixed-case paths (8.3 short-name expansion is tested separately in
// NtQueryFileNormalizedNameExpandsShortName).
TEST_F(InfoQueriesTest, NtQueryFileNormalizedNameInfo) {
  if (!IsLocalVolume() && Os().build < core::kBuildWin10_1809) {
    RecordSkipCategory("os_build");
    GTEST_SKIP() << "FileNormalizedNameInformation over SMB/UNC requires build "
                    "17763+";
  }

  const std::wstring sub = TestPath(L"SubDir");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(sub.c_str(), nullptr));
  const std::wstring canonical_file = core::JoinPath(sub, L"MixedFile.txt");
  ASSERT_WIN32_OK(core::WriteFileContents(canonical_file, "name-query"));

  const std::wstring open_lower = TestPath(L"subdir\\mixedfile.txt");
  auto fh = core::CreateWin32File(
      open_lower, FILE_READ_ATTRIBUTES | SYNCHRONIZE, core::kShareAll,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(fh);

  auto norm_res = core::QueryFileNameInfo(fh.value->get(), /*normalized=*/true);
  ASSERT_NT_SUCCESS(norm_res.status);
  EXPECT_TRUE(core::EndsWithExact(*norm_res.value, L"\\SubDir\\MixedFile.txt"))
      << "FileNormalizedNameInformation '" << core::WideToUtf8(*norm_res.value)
      << "' does not end with canonical '\\SubDir\\MixedFile.txt'";
}

// Spec: [MS-FSCC] 2.4.35 -- FileNormalizedNameInformation expands an 8.3 short
// name to the canonical long filename when 8.3 short names are enabled.
TEST_F(InfoQueriesTest, NtQueryFileNormalizedNameExpandsShortName) {
  REQUIRE_SHORT_NAMES_ENABLED();
  if (!IsLocalVolume() && Os().build < core::kBuildWin10_1809) {
    RecordSkipCategory("os_build");
    GTEST_SKIP() << "FileNormalizedNameInformation over SMB/UNC requires build "
                    "17763+";
  }

  const std::wstring sub = TestPath(L"SubDirShortNorm");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(sub.c_str(), nullptr));
  const std::wstring long_name = L"Normalized Long Filename Test.txt";
  const std::wstring long_path = core::JoinPath(sub, long_name);
  ASSERT_WIN32_OK(core::WriteFileContents(long_path, "short-norm"));

  WIN32_FIND_DATAW fd{};
  core::UniqueFindHandle find(::FindFirstFileW(long_path.c_str(), &fd));
  ASSERT_TRUE(find);
  ASSERT_NE(fd.cAlternateFileName[0], L'\0')
      << "ShortNamesEnabled() is true, expected non-empty 8.3 short name for '"
      << core::WideToUtf8(long_name) << "'";
  auto sh =
      core::CreateWin32File(core::JoinPath(sub, fd.cAlternateFileName),
                            FILE_READ_ATTRIBUTES | SYNCHRONIZE, core::kShareAll,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(sh);
  auto long_norm =
      core::QueryFileNameInfo(sh.value->get(), /*normalized=*/true);
  ASSERT_NT_SUCCESS(long_norm.status);
  EXPECT_TRUE(
      core::EndsWithExact(*long_norm.value, L"\\SubDirShortNorm\\" + long_name))
      << "Normalized name via 8.3 handle was '"
      << core::WideToUtf8(*long_norm.value) << "'";
}

// Spec: [MS-FSCC] 2.4.48 — FileStandardLinkInformation reports accessible and
// total link counts, delete-pending state, and directory flag on Win10 1809+.
TEST_F(InfoQueriesTest, NtQueryFileStandardLinkInfo) {
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1809);

  const std::wstring file_path = TestPath(L"std_link.dat");
  const std::wstring dir_path = TestPath(L"std_link_dir");
  ASSERT_WIN32_OK(core::WriteFileContents(file_path, "links"));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir_path.c_str(), nullptr));

  {
    auto fh = core::CreateWin32File(
        file_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE, core::kShareAll,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(fh);
    auto info = core::QueryStandardLinkInfo(fh.value->get());
    ASSERT_NT_SUCCESS(info.status);
    EXPECT_EQ(info.value->number_of_accessible_links, 1u);
    EXPECT_EQ(info.value->total_number_of_links, 1u);
    EXPECT_EQ(info.value->delete_pending, FALSE);
    EXPECT_EQ(info.value->directory, FALSE);
  }

  {
    auto dh = OpenDirectoryForQuery(dir_path);
    ASSERT_WIN32_OK(dh);
    auto info = core::QueryStandardLinkInfo(dh.value->get());
    ASSERT_NT_SUCCESS(info.status);
    EXPECT_EQ(info.value->number_of_accessible_links, 1u);
    EXPECT_EQ(info.value->total_number_of_links, 1u);
    EXPECT_EQ(info.value->delete_pending, FALSE);
    EXPECT_EQ(info.value->directory, TRUE);
  }
}

// Spec: [MS-FSCC] 2.4.48 FileStandardLinkInformation (Win10 1809+) --
// DeletePending reflects active FileDispositionInformation state across open
// handles and clears back to FALSE when delete disposition is cancelled.
TEST_F(InfoQueriesTest, NtQueryFileStandardLinkInfoDeletePending) {
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1809);

  const std::wstring file_path = TestPath(L"std_link_delete_pending.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(file_path, "std-link-pending"));

  auto h1 = core::CreateWin32File(
      file_path, DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE, core::kShareAll,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h1);

  auto h2 = core::CreateWin32File(file_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                  core::kShareAll, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h2);

  auto before = core::QueryStandardLinkInfo(h2.value->get());
  ASSERT_NT_SUCCESS(before.status);
  EXPECT_EQ(before.value->delete_pending, FALSE);

  ASSERT_NT_SUCCESS(
      core::SetDisposition(h1.value->get(), /*delete_file=*/true).status);
  auto pending = core::QueryStandardLinkInfo(h2.value->get());
  ASSERT_NT_SUCCESS(pending.status);
  EXPECT_EQ(pending.value->delete_pending, TRUE);

  ASSERT_NT_SUCCESS(
      core::SetDisposition(h1.value->get(), /*delete_file=*/false).status);
  auto cleared = core::QueryStandardLinkInfo(h2.value->get());
  ASSERT_NT_SUCCESS(cleared.status);
  EXPECT_EQ(cleared.value->delete_pending, FALSE);
}

// Spec: GetFinalPathNameByHandleW (VOLUME_NAME_DOS) returns normalized DOS
// paths tracking case renames and cross-directory moves (VOLUME_NAME_NONE is
// tested separately in GetFinalPathNameByHandleWVolumeNameNone).
TEST_F(InfoQueriesTest, GetFinalPathNameByHandleWFormats) {
  const std::wstring dir_a = TestPath(L"dir_a");
  const std::wstring dir_b = TestPath(L"dir_b");
  const std::wstring base = TempDir().Basename();
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir_a.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir_b.c_str(), nullptr));

  const std::wstring orig = core::JoinPath(dir_a, L"orig.txt");
  const std::wstring case_renamed = core::JoinPath(dir_a, L"Orig.TXT");
  const std::wstring moved = core::JoinPath(dir_b, L"Moved.TXT");
  ASSERT_WIN32_OK(core::WriteFileContents(orig, "final-path-data"));

  auto check_dos = [&](std::wstring_view path,
                       std::wstring_view expected_suffix) {
    auto fh = core::CreateWin32File(path, GENERIC_READ, core::kShareAll,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(fh);
    auto res = core::QueryFinalPath(fh.value->get(),
                                    VOLUME_NAME_DOS | FILE_NAME_NORMALIZED);
    ASSERT_WIN32_OK(res);
    EXPECT_EQ(res.value->rfind(L"\\\\?\\", 0), size_t{0})
        << "VOLUME_NAME_DOS path: " << core::WideToUtf8(*res.value);
    EXPECT_TRUE(core::EndsWithExact(*res.value, expected_suffix))
        << "VOLUME_NAME_DOS '" << core::WideToUtf8(*res.value)
        << "' expected suffix '" << core::WideToUtf8(expected_suffix) << "'";
  };

  ASSERT_NO_FATAL_FAILURE(check_dos(orig, L"\\" + base + L"\\dir_a\\orig.txt"));
  ASSERT_WIN32_TRUE(::MoveFileExW(orig.c_str(), case_renamed.c_str(), 0));
  ASSERT_NO_FATAL_FAILURE(
      check_dos(case_renamed, L"\\" + base + L"\\dir_a\\Orig.TXT"));
  ASSERT_WIN32_TRUE(::MoveFileExW(case_renamed.c_str(), moved.c_str(), 0));
  ASSERT_NO_FATAL_FAILURE(
      check_dos(moved, L"\\" + base + L"\\dir_b\\Moved.TXT"));
}

// Spec: GetFinalPathNameByHandleW (VOLUME_NAME_NONE) returns volume-relative
// normalized paths tracking case renames and cross-directory moves without
// requiring Mount Manager registration.
TEST_F(InfoQueriesTest, GetFinalPathNameByHandleWVolumeNameNone) {
  const std::wstring dir_a = TestPath(L"dir_none_a");
  const std::wstring dir_b = TestPath(L"dir_none_b");
  const std::wstring base = TempDir().Basename();
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir_a.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir_b.c_str(), nullptr));

  const std::wstring orig = core::JoinPath(dir_a, L"orig.txt");
  const std::wstring case_renamed = core::JoinPath(dir_a, L"Orig.TXT");
  const std::wstring moved = core::JoinPath(dir_b, L"Moved.TXT");
  ASSERT_WIN32_OK(core::WriteFileContents(orig, "final-path-data"));

  auto check_none = [&](std::wstring_view path,
                        std::wstring_view expected_suffix) {
    auto fh = core::CreateWin32File(path, GENERIC_READ, core::kShareAll,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(fh);
    auto res = core::QueryFinalPath(fh.value->get(),
                                    VOLUME_NAME_NONE | FILE_NAME_NORMALIZED);
    ASSERT_WIN32_OK(res);
    ASSERT_FALSE(res.value->empty());
    EXPECT_EQ((*res.value)[0], L'\\');
    EXPECT_NE(res.value->rfind(L"\\\\?\\", 0), size_t{0});
    EXPECT_TRUE(core::EndsWithExact(*res.value, expected_suffix))
        << "VOLUME_NAME_NONE '" << core::WideToUtf8(*res.value)
        << "' expected suffix '" << core::WideToUtf8(expected_suffix) << "'";
  };

  ASSERT_NO_FATAL_FAILURE(
      check_none(orig, L"\\" + base + L"\\dir_none_a\\orig.txt"));
  ASSERT_WIN32_TRUE(::MoveFileExW(orig.c_str(), case_renamed.c_str(), 0));
  ASSERT_NO_FATAL_FAILURE(
      check_none(case_renamed, L"\\" + base + L"\\dir_none_a\\Orig.TXT"));
  ASSERT_WIN32_TRUE(::MoveFileExW(case_renamed.c_str(), moved.c_str(), 0));
  ASSERT_NO_FATAL_FAILURE(
      check_none(moved, L"\\" + base + L"\\dir_none_b\\Moved.TXT"));
}

// Spec: OpenFileById (64-bit FileIdType) and NtCreateFile(FILE_OPEN_BY_FILE_ID)
// open the target file directly by 64-bit index with matching data and ID.
TEST_F(InfoQueriesTest, OpenFileByIdAndNtOpenByFileId) {
  REQUIRE_FS_CAPABILITY(FsCapability::kOpenByFileId);

  const std::wstring file_path = TestPath(L"by_id.dat");
  const std::string payload = "opened-by-file-id-payload";
  ASSERT_WIN32_OK(core::WriteFileContents(file_path, payload));

  auto fh = core::CreateWin32File(file_path, GENERIC_READ, core::kShareAll,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(fh);

  auto internal = core::QueryInternalInfo(fh.value->get());
  ASSERT_NT_SUCCESS(internal.status);
  auto expected_idx = core::GetFileIndex(fh.value->get());
  ASSERT_WIN32_OK(expected_idx);
  fh.value->reset();

  auto dir_h = OpenDirectoryForQuery(TempDir().ExtendedPath());
  ASSERT_WIN32_OK(dir_h);

  // 1. Win32 OpenFileById (64-bit FileIdType)
  {
    FILE_ID_DESCRIPTOR desc{};
    desc.dwSize = sizeof(desc);
    desc.Type = FileIdType;
    desc.FileId = internal.value->index_number;

    ::SetLastError(ERROR_SUCCESS);
    core::UniqueHandle h_by_id(::OpenFileById(
        dir_h.value->get(), &desc, GENERIC_READ, core::kShareAll, nullptr, 0));
    const DWORD open_err = ::GetLastError();
    ASSERT_TRUE(h_by_id) << "OpenFileById failed: "
                         << core::FormatWin32Error(open_err);

    auto rd = core::ReadAllBytes(h_by_id.get());
    ASSERT_WIN32_OK(rd);
    EXPECT_EQ(*rd.value, payload);

    auto idx = core::GetFileIndex(h_by_id.get());
    ASSERT_WIN32_OK(idx);
    EXPECT_EQ(*idx.value, *expected_idx.value);
  }

  // 2. NT NtCreateFile(FILE_OPEN_BY_FILE_ID) relative to directory handle
  {
    const auto &ntdll = core::Ntdll();
    ASSERT_NE(ntdll.NtCreateFile, nullptr);

    LONGLONG raw_id = internal.value->index_number.QuadPart;
    nt::UnicodeString id_us{};
    id_us.length = static_cast<USHORT>(sizeof(raw_id));
    id_us.maximum_length = static_cast<USHORT>(sizeof(raw_id));
    id_us.buffer = reinterpret_cast<PWSTR>(&raw_id);

    nt::ObjectAttributes oa =
        nt::MakeObjectAttributes(&id_us, /*attributes=*/0, dir_h.value->get());
    nt::IoStatusBlock iosb{};
    core::UniqueHandle h_nt;
    const NTSTATUS st = ntdll.NtCreateFile(
        h_nt.put(), FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE, &oa,
        &iosb, nullptr, 0, core::kShareAll, nt::kFileOpen,
        nt::kFileOpenByFileId | nt::kFileSynchronousIoNonalert, nullptr, 0);
    ASSERT_NT_SUCCESS(st);
    ASSERT_TRUE(h_nt);

    auto rd = core::ReadAllBytes(h_nt.get());
    ASSERT_WIN32_OK(rd);
    EXPECT_EQ(*rd.value, payload);

    auto idx = core::GetFileIndex(h_nt.get());
    ASSERT_WIN32_OK(idx);
    EXPECT_EQ(*idx.value, *expected_idx.value);
  }
}

// Spec: [MS-FSCC] 2.4.26 -- FileIdInformation returns a non-zero 128-bit FileId
// and volume serial that are unique per file and consistent across handles
// (rename stability is tested separately in FileId128BitStableAcrossRename).
TEST_F(InfoQueriesTest, FileId128BitInformation) {
  const std::wstring path_a = TestPath(L"id128_a.dat");
  const std::wstring path_b = TestPath(L"id128_b.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path_a, "128a"));
  ASSERT_WIN32_OK(core::WriteFileContents(path_b, "128b"));

  auto query_id128 = [&](HANDLE h) -> nt::FileIdInfo {
    auto info = core::QueryFixedFileInfo<nt::FileIdInfo>(
        h, nt::FileInfoClass::FileIdInformation);
    EXPECT_NT_SUCCESS(info.status);
    return info ? *info.value : nt::FileIdInfo{};
  };

  auto ha1 = core::CreateWin32File(path_a, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                   core::kShareAll, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL);
  auto ha2 = core::CreateWin32File(path_a, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                   core::kShareAll, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL);
  auto hb = core::CreateWin32File(path_b, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                  core::kShareAll, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(ha1);
  ASSERT_WIN32_OK(ha2);
  ASSERT_WIN32_OK(hb);

  const nt::FileIdInfo id_a1 = query_id128(ha1.value->get());
  const nt::FileIdInfo id_a2 = query_id128(ha2.value->get());
  const nt::FileIdInfo id_b = query_id128(hb.value->get());

  DWORD win32_serial = 0;
  ASSERT_WIN32_TRUE(::GetVolumeInformationByHandleW(ha1.value->get(), nullptr,
                                                    0, &win32_serial, nullptr,
                                                    nullptr, nullptr, 0));

  EXPECT_NE(id_a1.volume_serial_number, 0ULL);
  EXPECT_EQ(id_a1.volume_serial_number & 0xFFFFFFFFULL,
            static_cast<ULONGLONG>(win32_serial));
  EXPECT_EQ(id_a2.volume_serial_number, id_a1.volume_serial_number);
  EXPECT_EQ(id_b.volume_serial_number, id_a1.volume_serial_number);
  EXPECT_FALSE(helpers::AllBytesEqual(id_a1.file_id.identifier,
                                      sizeof(id_a1.file_id.identifier), 0));
  EXPECT_FALSE(helpers::AllBytesEqual(id_b.file_id.identifier,
                                      sizeof(id_b.file_id.identifier), 0));
  EXPECT_EQ(std::memcmp(id_a1.file_id.identifier, id_a2.file_id.identifier,
                        sizeof(nt::FileId128)),
            0);
  EXPECT_NE(std::memcmp(id_a1.file_id.identifier, id_b.file_id.identifier,
                        sizeof(nt::FileId128)),
            0);
}

// Spec: [MS-FSCC] 2.4.26 -- FileIdInformation volume serial and 128-bit FileId
// stay unchanged across rename.
TEST_F(InfoQueriesTest, FileId128BitStableAcrossRename) {
  const std::wstring path_a = TestPath(L"id128_ren_a.dat");
  const std::wstring path_a_renamed = TestPath(L"id128_ren_a_renamed.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(path_a, "128a"));

  nt::FileIdInfo id_before{};
  {
    auto ha = core::CreateWin32File(path_a, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                    core::kShareAll, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(ha);
    auto info = core::QueryFixedFileInfo<nt::FileIdInfo>(
        ha.value->get(), nt::FileInfoClass::FileIdInformation);
    ASSERT_NT_SUCCESS(info.status);
    id_before = *info.value;
  }

  ASSERT_WIN32_TRUE(::MoveFileExW(path_a.c_str(), path_a_renamed.c_str(), 0));
  auto ha_after = core::CreateWin32File(
      path_a_renamed, FILE_READ_ATTRIBUTES | SYNCHRONIZE, core::kShareAll,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(ha_after);
  auto info_after = core::QueryFixedFileInfo<nt::FileIdInfo>(
      ha_after.value->get(), nt::FileInfoClass::FileIdInformation);
  ASSERT_NT_SUCCESS(info_after.status);
  EXPECT_EQ(info_after.value->volume_serial_number,
            id_before.volume_serial_number);
  EXPECT_EQ(std::memcmp(info_after.value->file_id.identifier,
                        id_before.file_id.identifier, sizeof(nt::FileId128)),
            0);
}

// Spec: [MS-FSCC] 2.4.40 FilePositionInformation — tracks synchronous
// read/write offsets and honors explicit NtSetInformationFile seeks.
TEST_F(InfoQueriesTest, NtQueryAndSetFilePositionInformation) {
  const std::wstring file_path = TestPath(L"pos_info.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(file_path, "0123456789abcdef"));

  auto query_pos = [&](HANDLE h) -> LONGLONG {
    auto info = core::QueryFixedFileInfo<nt::FilePositionInfo>(
        h, nt::FileInfoClass::FilePositionInformation);
    EXPECT_NT_SUCCESS(info.status);
    return info ? info.value->current_byte_offset.QuadPart : -1LL;
  };

  auto fh = core::CreateWin32File(file_path, GENERIC_READ | GENERIC_WRITE,
                                  core::kShareAll, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(fh);
  EXPECT_EQ(query_pos(fh.value->get()), 0LL);

  char buf[8]{};
  DWORD read = 0;
  ASSERT_WIN32_TRUE(::ReadFile(fh.value->get(), buf, 5, &read, nullptr));
  EXPECT_EQ(read, 5u);
  EXPECT_EQ(std::string_view(buf, read), "01234");
  EXPECT_EQ(query_pos(fh.value->get()), 5LL);

  nt::FilePositionInfo set_pos{};
  set_pos.current_byte_offset.QuadPart = 10;
  ASSERT_NT_SUCCESS(
      core::SetFixedFileInfo(
          fh.value->get(), nt::FileInfoClass::FilePositionInformation, set_pos)
          .status);
  EXPECT_EQ(query_pos(fh.value->get()), 10LL);

  ASSERT_WIN32_TRUE(::ReadFile(fh.value->get(), buf, 4, &read, nullptr));
  EXPECT_EQ(read, 4u);
  EXPECT_EQ(std::string_view(buf, read), "abcd");
  EXPECT_EQ(query_pos(fh.value->get()), 14LL);

  DWORD written = 0;
  ASSERT_WIN32_TRUE(::WriteFile(fh.value->get(), "XY", 2, &written, nullptr));
  EXPECT_EQ(written, 2u);
  EXPECT_EQ(query_pos(fh.value->get()), 16LL);
}

// Spec: [MS-FSCC] 2.4.3/31 — FileModeInformation reflects synchronous,
// write-through, and no-buffering flags; AlignmentRequirement is a valid mask.
TEST_F(InfoQueriesTest, NtQueryFileModeAndAlignmentInformation) {
  const std::wstring file_path = TestPath(L"mode_align.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(file_path, "mode-alignment"));

  auto query_mode = [&](HANDLE h) -> ULONG {
    auto info = core::QueryFixedFileInfo<nt::FileModeInfo>(
        h, nt::FileInfoClass::FileModeInformation);
    EXPECT_NT_SUCCESS(info.status);
    return info ? info.value->mode : 0UL;
  };

  // Standard synchronous handle.
  {
    auto h = core::CreateWin32File(file_path, GENERIC_READ, core::kShareAll,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h);
    const ULONG mode = query_mode(h.value->get());
    EXPECT_NE(mode & nt::kFileSynchronousIoNonalert, 0u);
    EXPECT_EQ(mode & nt::kFileWriteThrough, 0u);
    EXPECT_EQ(mode & nt::kFileNoIntermediateBuffering, 0u);

    auto align_res = core::QueryFixedFileInfo<nt::FileAlignmentInfo>(
        h.value->get(), nt::FileInfoClass::FileAlignmentInformation);
    ASSERT_NT_SUCCESS(align_res.status);
    const ULONG req = align_res.value->alignment_requirement;
    EXPECT_NE(req, 0xFFFFFFFFUL)
        << "Invalid AlignmentRequirement mask: 0x" << std::hex << req;
    EXPECT_EQ(req & (req + 1u), 0u)
        << "Invalid AlignmentRequirement mask: 0x" << std::hex << req;
  }

  // Synchronous + WRITE_THROUGH + NO_BUFFERING.
  {
    auto h = core::CreateWin32File(
        file_path, GENERIC_READ, core::kShareAll, OPEN_EXISTING,
        FILE_FLAG_WRITE_THROUGH | FILE_FLAG_NO_BUFFERING);
    ASSERT_WIN32_OK(h);
    const ULONG mode = query_mode(h.value->get());
    EXPECT_NE(mode & nt::kFileSynchronousIoNonalert, 0u);
    EXPECT_NE(mode & nt::kFileWriteThrough, 0u);
    EXPECT_NE(mode & nt::kFileNoIntermediateBuffering, 0u);
  }

  // Overlapped/async handle clears synchronous mode flags.
  {
    auto h = core::CreateWin32File(file_path, GENERIC_READ, core::kShareAll,
                                   OPEN_EXISTING, FILE_FLAG_OVERLAPPED);
    ASSERT_WIN32_OK(h);
    const ULONG mode = query_mode(h.value->get());
    EXPECT_EQ(mode & nt::kFileSynchronousIoNonalert, 0u);
    EXPECT_EQ(mode & nt::kFileSynchronousIoAlert, 0u);
  }
}

// Spec: [MS-FSCC] 2.4.34 — FileNetworkOpenInformation, NtQueryAttributesFile,
// and NtQueryFullAttributesFile agree on attributes, sizes, and timestamps.
TEST_F(InfoQueriesTest, NtQueryNetworkOpenAndPathAttributesFastQueries) {
  const auto &ntdll = core::Ntdll();
  ASSERT_NE(ntdll.NtQueryAttributesFile, nullptr);
  ASSERT_NE(ntdll.NtQueryFullAttributesFile, nullptr);

  const std::wstring file_path = TestPath(L"fast_query.dat");
  const std::string payload(321, 'F');
  ASSERT_WIN32_OK(core::WriteFileContents(
      file_path, payload, FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_ARCHIVE));

  auto fh = core::CreateWin32File(file_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                  core::kShareAll, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(fh);

  auto bhfi = core::GetByHandleInfo(fh.value->get());
  ASSERT_WIN32_OK(bhfi);
  auto basic = core::QueryBasicInfo(fh.value->get());
  ASSERT_NT_SUCCESS(basic.status);
  auto std_info = core::QueryStandardInfo(fh.value->get());
  ASSERT_NT_SUCCESS(std_info.status);

  auto net_open_res = core::QueryFixedFileInfo<nt::FileNetworkOpenInfo>(
      fh.value->get(), nt::FileInfoClass::FileNetworkOpenInformation);
  ASSERT_NT_SUCCESS(net_open_res.status);
  const nt::FileNetworkOpenInfo &net_open = *net_open_res.value;
  fh.value->reset();

  EXPECT_EQ(net_open.end_of_file.QuadPart,
            static_cast<LONGLONG>(payload.size()));
  EXPECT_GE(std_info.value->allocation_size.QuadPart,
            static_cast<LONGLONG>(payload.size()));
  EXPECT_EQ(net_open.allocation_size.QuadPart,
            std_info.value->allocation_size.QuadPart);
  EXPECT_EQ(MaskPolicyAttributes(net_open.file_attributes),
            MaskPolicyAttributes(bhfi.value->dwFileAttributes));
  EXPECT_EQ(net_open.creation_time.QuadPart,
            basic.value->creation_time.QuadPart);
  EXPECT_EQ(net_open.last_access_time.QuadPart,
            basic.value->last_access_time.QuadPart);
  EXPECT_EQ(net_open.last_write_time.QuadPart,
            basic.value->last_write_time.QuadPart);
  EXPECT_EQ(net_open.change_time.QuadPart, basic.value->change_time.QuadPart);

  // Path-based NtQueryAttributesFile & NtQueryFullAttributesFile.
  std::wstring nt_path = TestNtPath(L"fast_query.dat");
  nt::UnicodeString us = nt::MakeUnicodeString(nt_path.data(), nt_path.size());
  nt::ObjectAttributes oa = nt::MakeObjectAttributes(&us);

  nt::FileBasicInfo attr_basic{};
  ASSERT_NT_SUCCESS(ntdll.NtQueryAttributesFile(&oa, &attr_basic));
  EXPECT_EQ(MaskPolicyAttributes(attr_basic.file_attributes),
            MaskPolicyAttributes(bhfi.value->dwFileAttributes));
  // OS-build threshold provenance: On Server 2016 (build 14393) and Server 2019
  // (build 17763), NTFS's NtQueryAttributesFile fast path populates
  // FileAttributes accurately while leaving timestamps zeroed (whereas
  // NtQueryFullAttributesFile below always returns full timestamps). Starting
  // on Server 2022 (build 20348) and Server 2025 / Windows 11 24H2 (build
  // 26100+), NTFS populates all four timestamps on NtQueryAttributesFile too,
  // so zeroed timestamps are a hard conformance failure on build >= 20348.
  if (Os().build >= core::kBuildServer2022 ||
      attr_basic.creation_time.QuadPart != 0) {
    EXPECT_EQ(attr_basic.creation_time.QuadPart,
              basic.value->creation_time.QuadPart);
  }
  if (Os().build >= core::kBuildServer2022 ||
      attr_basic.last_access_time.QuadPart != 0) {
    EXPECT_EQ(attr_basic.last_access_time.QuadPart,
              basic.value->last_access_time.QuadPart);
  }
  if (Os().build >= core::kBuildServer2022 ||
      attr_basic.last_write_time.QuadPart != 0) {
    EXPECT_EQ(attr_basic.last_write_time.QuadPart,
              basic.value->last_write_time.QuadPart);
  }
  if (Os().build >= core::kBuildServer2022 ||
      attr_basic.change_time.QuadPart != 0) {
    EXPECT_EQ(attr_basic.change_time.QuadPart,
              basic.value->change_time.QuadPart);
  }

  nt::FileNetworkOpenInfo full_net{};
  ASSERT_NT_SUCCESS(ntdll.NtQueryFullAttributesFile(&oa, &full_net));
  EXPECT_EQ(full_net.end_of_file.QuadPart,
            static_cast<LONGLONG>(payload.size()));
  EXPECT_EQ(full_net.allocation_size.QuadPart,
            net_open.allocation_size.QuadPart);
  EXPECT_EQ(MaskPolicyAttributes(full_net.file_attributes),
            MaskPolicyAttributes(bhfi.value->dwFileAttributes));
  EXPECT_EQ(full_net.creation_time.QuadPart, net_open.creation_time.QuadPart);
  EXPECT_EQ(full_net.last_access_time.QuadPart,
            net_open.last_access_time.QuadPart);
  EXPECT_EQ(full_net.last_write_time.QuadPart,
            net_open.last_write_time.QuadPart);
  EXPECT_EQ(full_net.change_time.QuadPart, net_open.change_time.QuadPart);

  // Non-existent path fails STATUS_OBJECT_NAME_NOT_FOUND.
  std::wstring missing_nt = TestNtPath(L"definitely_missing.dat");
  nt::UnicodeString missing_us =
      nt::MakeUnicodeString(missing_nt.data(), missing_nt.size());
  nt::ObjectAttributes missing_oa = nt::MakeObjectAttributes(&missing_us);
  nt::FileBasicInfo unused_basic{};
  EXPECT_NT_STATUS(ntdll.NtQueryAttributesFile(&missing_oa, &unused_basic),
                   STATUS_OBJECT_NAME_NOT_FOUND);
  nt::FileNetworkOpenInfo unused_full{};
  EXPECT_NT_STATUS(ntdll.NtQueryFullAttributesFile(&missing_oa, &unused_full),
                   STATUS_OBJECT_NAME_NOT_FOUND);
}

// Spec: [MS-FSCC] 2.4.6 FileAttributeTagInformation — returns ReparseTag==0
// and matching non-reparse attributes for regular files.
TEST_F(InfoQueriesTest, NtQueryFileAttributeTagRegularFile) {
  const std::wstring plain_path = TestPath(L"plain_tag.dat");
  ASSERT_WIN32_OK(
      core::WriteFileContents(plain_path, "no-reparse",
                              FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_ARCHIVE));

  auto fh = core::CreateWin32File(
      plain_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE, core::kShareAll,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(fh);

  auto basic = core::QueryBasicInfo(fh.value->get());
  ASSERT_NT_SUCCESS(basic.status);

  nt::FileAttributeTagInfo sentinel{};
  sentinel.file_attributes = 0xFFFFFFFFUL;
  sentinel.reparse_tag = 0xDEADBEEFUL;
  auto tag_res = core::QueryFixedFileInfo<nt::FileAttributeTagInfo>(
      fh.value->get(), nt::FileInfoClass::FileAttributeTagInformation,
      sentinel);
  ASSERT_NT_STATUS(tag_res.status, STATUS_SUCCESS);
  EXPECT_EQ(tag_res.information, sizeof(nt::FileAttributeTagInfo));
  EXPECT_EQ(MaskPolicyAttributes(tag_res.value->file_attributes),
            MaskPolicyAttributes(basic.value->file_attributes));
  EXPECT_EQ(tag_res.value->file_attributes & FILE_ATTRIBUTE_REPARSE_POINT, 0u);
  EXPECT_EQ(tag_res.value->reparse_tag, 0u);
}

// Spec: [MS-FSCC] 2.4.6 FileAttributeTagInformation — returns
// FILE_ATTRIBUTE_REPARSE_POINT and IO_REPARSE_TAG_MOUNT_POINT for junctions.
TEST_F(InfoQueriesTest, NtQueryFileAttributeTagJunctionReparsePoint) {
  REQUIRE_FS_CAPABILITY(FsCapability::kReparsePoints);
  REQUIRE_LOCAL_VOLUME();

  const std::wstring target_dir = TestPath(L"tag_target");
  const std::wstring junc_dir = TestPath(L"tag_junction");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(target_dir.c_str(), nullptr));
  auto jres = core::CreateDirectoryJunction(junc_dir, target_dir);
  ASSERT_WIN32_OK(jres);

  {
    auto jh = core::CreateWin32File(
        junc_dir, FILE_READ_ATTRIBUTES | SYNCHRONIZE, core::kShareAll,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT);
    ASSERT_WIN32_OK(jh);

    auto tag_res = core::QueryFixedFileInfo<nt::FileAttributeTagInfo>(
        jh.value->get(), nt::FileInfoClass::FileAttributeTagInformation);
    ASSERT_NT_SUCCESS(tag_res.status);
    EXPECT_NE(tag_res.value->file_attributes & FILE_ATTRIBUTE_REPARSE_POINT,
              0u);
    EXPECT_NE(tag_res.value->file_attributes & FILE_ATTRIBUTE_DIRECTORY, 0u);
    EXPECT_EQ(tag_res.value->reparse_tag,
              static_cast<ULONG>(IO_REPARSE_TAG_MOUNT_POINT));
  }

  ASSERT_WIN32_TRUE(::RemoveDirectoryW(junc_dir.c_str()));
}

// Spec: FileStatInformation (68) and FileStatLxInformation (70) agree with
// basic, standard, and internal file info and report effective access rights
// plus zeroed LX metadata on non-WSL NTFS files.
TEST_F(InfoQueriesTest, NtQueryFileStatAndStatLxInformation) {
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1809);

  const std::wstring file_path = TestPath(L"stat_info.dat");
  const std::string payload(256, 'T');
  ASSERT_WIN32_OK(core::WriteFileContents(
      file_path, payload, FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_ARCHIVE));

  // FileStatLxInformation reads Linux EA metadata and requires FILE_READ_EA in
  // addition to FILE_READ_ATTRIBUTES.
  auto fh = core::CreateWin32File(
      file_path, FILE_READ_ATTRIBUTES | FILE_READ_EA | SYNCHRONIZE,
      core::kShareAll, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(fh);

  auto basic = core::QueryBasicInfo(fh.value->get());
  auto std_info = core::QueryStandardInfo(fh.value->get());
  auto internal = core::QueryInternalInfo(fh.value->get());
  ASSERT_NT_SUCCESS(basic.status);
  ASSERT_NT_SUCCESS(std_info.status);
  ASSERT_NT_SUCCESS(internal.status);

  auto verify_stat_fields = [&](const auto &s) {
    EXPECT_EQ(s.file_id.QuadPart, internal.value->index_number.QuadPart);
    EXPECT_EQ(s.creation_time.QuadPart, basic.value->creation_time.QuadPart);
    EXPECT_EQ(s.last_access_time.QuadPart,
              basic.value->last_access_time.QuadPart);
    EXPECT_EQ(s.last_write_time.QuadPart,
              basic.value->last_write_time.QuadPart);
    EXPECT_EQ(s.change_time.QuadPart, basic.value->change_time.QuadPart);
    EXPECT_EQ(s.end_of_file.QuadPart, static_cast<LONGLONG>(payload.size()));
    EXPECT_EQ(s.allocation_size.QuadPart,
              std_info.value->allocation_size.QuadPart);
    EXPECT_EQ(MaskPolicyAttributes(s.file_attributes),
              MaskPolicyAttributes(basic.value->file_attributes));
    EXPECT_EQ(s.reparse_tag, 0u);
    EXPECT_EQ(s.number_of_links, 1u);
    EXPECT_NE(s.effective_access & FILE_READ_DATA, 0u);
  };

  // FileStatInformation (class 68); the two-argument QueryFixedFileInfo
  // overload poisons the full struct with 0xCC and checks exact sizeof(T).
  {
    auto stat_res = core::QueryFixedFileInfo<nt::FileStatInfo>(
        fh.value->get(), nt::FileInfoClass::FileStatInformation);
    ASSERT_NT_SUCCESS(stat_res.status);
    verify_stat_fields(*stat_res.value);
  }

  // FileStatLxInformation (class 70); same 0xCC full-struct poisoning and
  // exact sizeof(T) enforcement via the two-argument overload.
  {
    auto stat_lx_res = core::QueryFixedFileInfo<nt::FileStatLxInfo>(
        fh.value->get(), nt::FileInfoClass::FileStatLxInformation);
    ASSERT_NT_SUCCESS(stat_lx_res.status);
    const nt::FileStatLxInfo &stat_lx = *stat_lx_res.value;
    verify_stat_fields(stat_lx);
    EXPECT_EQ(stat_lx.lx_flags, 0u);
    EXPECT_EQ(stat_lx.lx_uid, 0u);
    EXPECT_EQ(stat_lx.lx_gid, 0u);
    EXPECT_EQ(stat_lx.lx_mode, 0u);
    EXPECT_EQ(stat_lx.lx_device_id_major, 0u);
    EXPECT_EQ(stat_lx.lx_device_id_minor, 0u);
  }
}

// Spec: FileStatInformation (68) and FileStatLxInformation (70) report
// EffectiveAccess bounded by the file's DACL on a freshly opened handle
// (omitting FILE_WRITE_DATA, FILE_APPEND_DATA, and DELETE under read-only ACL).
TEST_F(InfoQueriesTest, NtQueryFileStatEffectiveAccessReflectsRestrictiveDacl) {
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1809);
  REQUIRE_FS_CAPABILITY(FsCapability::kPersistentAcls);

  const std::wstring file_path = TestPath(L"stat_eff_dacl.dat");
  const std::wstring nt_path = TestNtPath(L"stat_eff_dacl.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(file_path, "acl-stat"));
  core::ScopedDaclRestore restore = core::ScopedDaclRestore::Arm(nt_path);
  ASSERT_TRUE(restore.armed());
  ASSERT_WIN32_OK(core::SetFileSddl(file_path, DACL_SECURITY_INFORMATION,
                                    L"D:P(A;;FR;;;WD)"));

  auto fh = core::CreateWin32File(
      file_path, FILE_READ_ATTRIBUTES | FILE_READ_EA | SYNCHRONIZE,
      core::kShareAll, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(fh);
  ExpectReadOnlyEffectiveAccess(fh.value->get());
}

// Spec: FileStatInformation (68) and FileStatLxInformation (70) reflect a
// downgraded DACL immediately even when queried through a handle opened before
// the DACL change with GENERIC_ALL.
TEST_F(InfoQueriesTest,
       NtQueryFileStatEffectiveAccessOpenHandleAfterDaclDowngrade) {
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1809);
  REQUIRE_FS_CAPABILITY(FsCapability::kPersistentAcls);

  const std::wstring file_path = TestPath(L"stat_eff_downgrade.dat");
  const std::wstring nt_path = TestNtPath(L"stat_eff_downgrade.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(file_path, "acl-downgrade"));
  core::ScopedDaclRestore restore = core::ScopedDaclRestore::Arm(nt_path);
  ASSERT_TRUE(restore.armed());

  auto h_open = core::CreateWin32File(file_path, GENERIC_ALL, core::kShareAll,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_open);
  ASSERT_WIN32_OK(core::SetFileSddl(file_path, DACL_SECURITY_INFORMATION,
                                    L"D:P(A;;FR;;;WD)"));
  ExpectReadOnlyEffectiveAccess(h_open.value->get());
}

// Spec: FileStatInformation (68) and FileStatLxInformation (70) report
// EffectiveAccess == 0 (not FILE_ALL_ACCESS) when a file owned by another
// principal denies all access to the caller.
TEST_F(InfoQueriesTest, NtQueryFileStatEffectiveAccessZeroOnNonOwnerDenyDacl) {
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1809);
  REQUIRE_FS_CAPABILITY(FsCapability::kPersistentAcls);
  REQUIRE_PRIVILEGE(SE_RESTORE_NAME);

  const std::wstring file_path = TestPath(L"stat_eff_zero.dat");
  const std::wstring nt_path = TestNtPath(L"stat_eff_zero.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(file_path, "acl-zero"));
  core::ScopedDaclRestore restore = core::ScopedDaclRestore::Arm(nt_path);
  ASSERT_TRUE(restore.armed());

  auto h_query = core::CreateWin32File(
      file_path, FILE_READ_ATTRIBUTES | FILE_READ_EA | SYNCHRONIZE,
      core::kShareAll, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_query);

  {
    core::ScopedPrivilege restore_priv(SE_RESTORE_NAME, /*enable=*/true);
    ASSERT_TRUE(restore_priv.active())
        << "Failed to enable SeRestorePrivilege: "
        << core::FormatWin32Error(restore_priv.error());
    ASSERT_WIN32_OK(core::SetFileSddl(
        file_path, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
        L"O:AND:P(D;;FA;;;WD)"));
  }

  auto stat_res = core::QueryFixedFileInfo<nt::FileStatInfo>(
      h_query.value->get(), nt::FileInfoClass::FileStatInformation);
  ASSERT_NT_SUCCESS(stat_res.status);
  EXPECT_EQ(stat_res.value->effective_access, ACCESS_MASK{0})
      << "ea=0x" << std::hex << stat_res.value->effective_access;

  auto stat_lx_res = core::QueryFixedFileInfo<nt::FileStatLxInfo>(
      h_query.value->get(), nt::FileInfoClass::FileStatLxInformation);
  ASSERT_NT_SUCCESS(stat_lx_res.status);
  EXPECT_EQ(stat_lx_res.value->effective_access, ACCESS_MASK{0})
      << "ea_lx=0x" << std::hex << stat_lx_res.value->effective_access;
}

// Spec: [MS-FSCC] 2.5.4/9/10 — FileFsVolumeInformation,
// FileFsDeviceInformation, and FileFsFullSizeInformation report valid volume
// data.
TEST_F(InfoQueriesTest, NtQueryVolumeFsVolumeDeviceAndFullSizeInfo) {
  const auto &ntdll = core::Ntdll();
  ASSERT_NE(ntdll.NtQueryVolumeInformationFile, nullptr);

  auto dir_h = OpenDirectoryForQuery(TempDir().ExtendedPath());
  ASSERT_WIN32_OK(dir_h);

  wchar_t win32_label[MAX_PATH + 1]{};
  DWORD win32_serial = 0;
  ASSERT_WIN32_TRUE(::GetVolumeInformationByHandleW(
      dir_h.value->get(), win32_label,
      static_cast<DWORD>(std::size(win32_label)), &win32_serial, nullptr,
      nullptr, nullptr, 0));

  // 1. FileFsVolumeInformation (class 1)
  {
    std::vector<uint8_t> buf(1024, 0);
    nt::IoStatusBlock iosb{};
    ASSERT_NT_SUCCESS(ntdll.NtQueryVolumeInformationFile(
        dir_h.value->get(), &iosb, buf.data(), static_cast<ULONG>(buf.size()),
        nt::FsInfoClass::FileFsVolumeInformation));
    constexpr size_t kLabelOffset =
        offsetof(nt::FileFsVolumeInfo, volume_label);
    ASSERT_GE(iosb.information, kLabelOffset);
    const auto *vol =
        reinterpret_cast<const nt::FileFsVolumeInfo *>(buf.data());
    EXPECT_EQ(vol->volume_serial_number, win32_serial);
    ASSERT_LE(static_cast<size_t>(vol->volume_label_length),
              buf.size() - kLabelOffset);
    EXPECT_EQ(vol->volume_label_length % sizeof(wchar_t), 0u);
    EXPECT_EQ(iosb.information, kLabelOffset + vol->volume_label_length);
    const std::wstring nt_label(vol->volume_label,
                                vol->volume_label_length / sizeof(wchar_t));
    EXPECT_EQ(nt_label, std::wstring(win32_label));
  }

  // 2. FileFsDeviceInformation (class 4)
  {
    auto dev_res = core::QueryFixedVolumeInfo<nt::FileFsDeviceInfo>(
        dir_h.value->get(), nt::FsInfoClass::FileFsDeviceInformation);
    ASSERT_NT_SUCCESS(dev_res.status);
    EXPECT_EQ(dev_res.information, sizeof(nt::FileFsDeviceInfo));
    const nt::FileFsDeviceInfo &dev = *dev_res.value;
    if (IsLocalVolume()) {
      EXPECT_EQ(dev.device_type, static_cast<ULONG>(FILE_DEVICE_DISK));
    } else {
      const bool valid_remote_type =
          dev.device_type == FILE_DEVICE_DISK ||
          dev.device_type == FILE_DEVICE_NETWORK_FILE_SYSTEM;
      EXPECT_TRUE(valid_remote_type)
          << "Unexpected remote FileFsDeviceInformation.DeviceType: 0x"
          << std::hex << dev.device_type;
    }
  }

  // 3. FileFsFullSizeInformation (class 7)
  {
    auto full_size_res = core::QueryFixedVolumeInfo<nt::FileFsFullSizeInfo>(
        dir_h.value->get(), nt::FsInfoClass::FileFsFullSizeInformation);
    ASSERT_NT_SUCCESS(full_size_res.status);
    const nt::FileFsFullSizeInfo &full_size = *full_size_res.value;
    EXPECT_GT(full_size.total_allocation_units.QuadPart, 0LL);
    EXPECT_GE(full_size.caller_available_allocation_units.QuadPart, 0LL);
    EXPECT_GE(full_size.actual_available_allocation_units.QuadPart, 0LL);
    EXPECT_LE(full_size.caller_available_allocation_units.QuadPart,
              full_size.actual_available_allocation_units.QuadPart);
    EXPECT_LE(full_size.actual_available_allocation_units.QuadPart,
              full_size.total_allocation_units.QuadPart);
    EXPECT_GE(full_size.bytes_per_sector, 512u);
    EXPECT_TRUE(IsPowerOfTwo(full_size.bytes_per_sector));
    EXPECT_GE(full_size.sectors_per_allocation_unit, 1u);
    EXPECT_TRUE(IsPowerOfTwo(full_size.sectors_per_allocation_unit));
  }
}

// Spec: [MS-FSA] "Server Requests a Query of File Information",
// FilePositionInformation — explicit-offset overlapped WriteFile and ReadFile
// I/O never advances CurrentByteOffset in FilePositionInformation.
TEST_F(InfoQueriesTest, OverlappedHandleFilePositionRemainsZero) {
  const std::wstring file_path = TestPath(L"ovl_pos_zero.dat");
  auto fh = core::CreateWin32File(file_path, GENERIC_READ | GENERIC_WRITE,
                                  core::kShareAll, CREATE_NEW,
                                  FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED);
  ASSERT_WIN32_OK(fh);

  ::SetLastError(ERROR_SUCCESS);
  core::UniqueHandle ev(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                       /*bInitialState=*/FALSE, nullptr));
  const DWORD event_err = ::GetLastError();
  ASSERT_TRUE(ev) << core::FormatWin32Error(event_err);

  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  std::string payload(64, '\0');
  for (size_t i = 0; i < payload.size(); ++i) {
    payload[i] = static_cast<char>('A' + (i % 26));
  }

  // 1. Async WriteFile of 64 bytes at Offset=0.
  {
    ASSERT_WIN32_TRUE(::ResetEvent(ev.get()));
    OVERLAPPED write_ov = MakeOffsetOverlapped(/*offset=*/0, ev.get());
    const BOOL ok =
        ::WriteFile(fh.value->get(), payload.data(),
                    static_cast<DWORD>(payload.size()), nullptr, &write_ov);
    auto written = helpers::CompleteOverlappedIo(fh.value->get(), &write_ov,
                                                 ev.get(), ok, timeout_ms);
    ASSERT_WIN32_OK(written);
    EXPECT_EQ(*written.value, static_cast<DWORD>(payload.size()));
  }

  // 2. Async ReadFile of 32 bytes at Offset=16.
  {
    ASSERT_WIN32_TRUE(::ResetEvent(ev.get()));
    std::string read_buf(32, '\0');
    OVERLAPPED read_ov = MakeOffsetOverlapped(/*offset=*/16, ev.get());
    const BOOL ok =
        ::ReadFile(fh.value->get(), read_buf.data(),
                   static_cast<DWORD>(read_buf.size()), nullptr, &read_ov);
    auto bytes_read = helpers::CompleteOverlappedIo(fh.value->get(), &read_ov,
                                                    ev.get(), ok, timeout_ms);
    ASSERT_WIN32_OK(bytes_read);
    EXPECT_EQ(*bytes_read.value, 32u);
    EXPECT_EQ(read_buf, payload.substr(16, 32));
  }

  // 3. FilePositionInformation must remain 0 on an overlapped handle.
  nt::FilePositionInfo sentinel{};
  sentinel.current_byte_offset.QuadPart = -1;
  auto pos_res = core::QueryFixedFileInfo<nt::FilePositionInfo>(
      fh.value->get(), nt::FileInfoClass::FilePositionInformation, sentinel);
  ASSERT_NT_STATUS(pos_res.status, STATUS_SUCCESS);
  EXPECT_EQ(pos_res.value->current_byte_offset.QuadPart, 0LL);
}

// Spec: [MS-FSCC] 2.5.1 — querying FileFsAttributeInformation into a truncated
// buffer returns STATUS_BUFFER_OVERFLOW with the copied prefix length.
TEST_F(InfoQueriesTest, FileFsAttributeInfoSmallBufferOverflow) {
  const auto &ntdll = core::Ntdll();
  ASSERT_NE(ntdll.NtQueryVolumeInformationFile, nullptr);

  auto dir_h = OpenDirectoryForQuery(TempDir().ExtendedPath());
  ASSERT_WIN32_OK(dir_h);

  std::vector<uint8_t> full_buf(1024, 0);
  nt::IoStatusBlock full_iosb{};
  ASSERT_NT_SUCCESS(ntdll.NtQueryVolumeInformationFile(
      dir_h.value->get(), &full_iosb, full_buf.data(),
      static_cast<ULONG>(full_buf.size()),
      nt::FsInfoClass::FileFsAttributeInformation));

  const auto *full_attr =
      reinterpret_cast<const nt::FileFsAttributeInfo *>(full_buf.data());
  const size_t full_max_bytes =
      full_buf.size() - offsetof(nt::FileFsAttributeInfo, file_system_name);
  ASSERT_GT(full_attr->file_system_name_length, 0u);
  ASSERT_LE(static_cast<size_t>(full_attr->file_system_name_length),
            full_max_bytes);
  const std::wstring full_name(
      full_attr->file_system_name,
      full_attr->file_system_name_length / sizeof(wchar_t));
  constexpr size_t kHeaderSize =
      offsetof(nt::FileFsAttributeInfo, file_system_name);
  static_assert(kHeaderSize == 12);
  static_assert(sizeof(nt::FileFsAttributeInfo) == 16);
  const size_t full_name_bytes = full_name.size() * sizeof(wchar_t);
  const size_t exact_size = kHeaderSize + full_name_bytes;
  ASSERT_GT(exact_size, sizeof(nt::FileFsAttributeInfo))
      << "FileSystemName must contain at least 3 characters to test truncation";

  // Check every even and odd truncated length from sizeof(struct) (16) up to
  // the exact-fit length (20 for "NTFS"). On STATUS_BUFFER_OVERFLOW, NTFS
  // copies all remaining bytes (including the low byte of a split UTF-16LE
  // code unit), writes the copied byte count into FileSystemNameLength, and
  // sets IoStatus.Information to the total bytes written.
  const size_t word_count =
      (exact_size + sizeof(uint64_t) - 1) / sizeof(uint64_t) + 1;
  const size_t total_bytes = word_count * sizeof(uint64_t);
  for (size_t req_size = sizeof(nt::FileFsAttributeInfo);
       req_size <= exact_size; ++req_size) {
    SCOPED_TRACE(req_size);
    std::vector<uint64_t> words(word_count, 0xCCCCCCCCCCCCCCCCULL);
    nt::IoStatusBlock small_iosb{};
    const NTSTATUS st = ntdll.NtQueryVolumeInformationFile(
        dir_h.value->get(), &small_iosb, words.data(),
        static_cast<ULONG>(req_size),
        nt::FsInfoClass::FileFsAttributeInformation);
    const NTSTATUS expected_status =
        (req_size == exact_size) ? STATUS_SUCCESS : STATUS_BUFFER_OVERFLOW;
    ASSERT_NT_STATUS(st, expected_status);

    const size_t expected_copy = req_size - kHeaderSize;
    const auto *small_attr =
        reinterpret_cast<const nt::FileFsAttributeInfo *>(words.data());
    EXPECT_EQ(small_attr->file_system_attributes,
              full_attr->file_system_attributes);
    EXPECT_EQ(small_attr->maximum_component_name_length,
              full_attr->maximum_component_name_length);
    EXPECT_EQ(small_attr->file_system_name_length,
              static_cast<ULONG>(expected_copy));
    EXPECT_EQ(small_iosb.information, req_size);
    const auto *raw = reinterpret_cast<const uint8_t *>(words.data());
    EXPECT_EQ(std::memcmp(raw + kHeaderSize, full_name.data(), expected_copy),
              0);
    for (size_t i = req_size; i < total_bytes; ++i) {
      EXPECT_EQ(raw[i], 0xCCu) << "offset=" << i;
    }
  }
}

// Spec: [MS-FSCC] 2.4.5 FileAlternateNameInformation — NtQueryInformationFile
// returns the 8.3 short name matching FindFirstFileW for long filenames, and
// STATUS_SUCCESS with the file's own name for names already in 8.3 form.
TEST_F(InfoQueriesTest, NtQueryFileAlternateNameInformation) {
  REQUIRE_SHORT_NAMES_ENABLED();

  const auto &ntdll = core::Ntdll();
  ASSERT_NE(ntdll.NtQueryInformationFile, nullptr);

  const std::wstring long_path = TestPath(L"AlternateNameQueryExample.txt");
  const std::wstring short_only_path = TestPath(L"ABC123.TXT");
  ASSERT_WIN32_OK(core::WriteFileContents(long_path, "alt-name-long"));
  ASSERT_WIN32_OK(core::WriteFileContents(short_only_path, "alt-name-83"));

  WIN32_FIND_DATAW fd{};
  ::SetLastError(ERROR_SUCCESS);
  core::UniqueFindHandle find(::FindFirstFileW(long_path.c_str(), &fd));
  const DWORD find_err = ::GetLastError();
  ASSERT_TRUE(find) << core::FormatWin32Error(find_err);
  ASSERT_NE(fd.cAlternateFileName[0], L'\0')
      << "Expected generated 8.3 alternate name for long filename";

  {
    auto fh = core::CreateWin32File(
        long_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE, core::kShareAll,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(fh);

    std::vector<uint8_t> buf(512, 0);
    nt::IoStatusBlock iosb{};
    const NTSTATUS st = ntdll.NtQueryInformationFile(
        fh.value->get(), &iosb, buf.data(), static_cast<ULONG>(buf.size()),
        nt::FileInfoClass::FileAlternateNameInformation);
    ASSERT_NT_STATUS(st, STATUS_SUCCESS);
    constexpr size_t kNameOffset = offsetof(nt::FileNameInfo, file_name);
    ASSERT_GE(static_cast<size_t>(iosb.information), kNameOffset);
    ASSERT_LE(static_cast<size_t>(iosb.information), buf.size());
    const auto *alt = reinterpret_cast<const nt::FileNameInfo *>(buf.data());
    ASSERT_GT(alt->file_name_length, 0u);
    ASSERT_EQ(alt->file_name_length % sizeof(wchar_t), size_t{0});
    ASSERT_EQ(static_cast<size_t>(iosb.information),
              kNameOffset + static_cast<size_t>(alt->file_name_length));
    const std::wstring alt_name(alt->file_name,
                                alt->file_name_length / sizeof(wchar_t));
    EXPECT_TRUE(core::EqualsIgnoreCase(alt_name, fd.cAlternateFileName))
        << "FileAlternateNameInformation '" << core::WideToUtf8(alt_name)
        << "' != FindFirstFileW cAlternateFileName '"
        << core::WideToUtf8(fd.cAlternateFileName) << "'";
  }

  // A file whose primary name is already valid 8.3 still returns
  // STATUS_SUCCESS on FileAlternateNameInformation with its own 8.3 name
  // when short names are enabled on NTFS.
  {
    auto sh = core::CreateWin32File(
        short_only_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE, core::kShareAll,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(sh);

    std::vector<uint8_t> buf(512, 0);
    nt::IoStatusBlock iosb{};
    const NTSTATUS st = ntdll.NtQueryInformationFile(
        sh.value->get(), &iosb, buf.data(), static_cast<ULONG>(buf.size()),
        nt::FileInfoClass::FileAlternateNameInformation);
    ASSERT_NT_STATUS(st, STATUS_SUCCESS);
    constexpr size_t kNameOffset = offsetof(nt::FileNameInfo, file_name);
    ASSERT_GE(static_cast<size_t>(iosb.information), kNameOffset);
    ASSERT_LE(static_cast<size_t>(iosb.information), buf.size());
    const auto *alt = reinterpret_cast<const nt::FileNameInfo *>(buf.data());
    ASSERT_GT(alt->file_name_length, 0u);
    ASSERT_EQ(alt->file_name_length % sizeof(wchar_t), size_t{0});
    ASSERT_EQ(static_cast<size_t>(iosb.information),
              kNameOffset + static_cast<size_t>(alt->file_name_length));
    const std::wstring alt_name(alt->file_name,
                                alt->file_name_length / sizeof(wchar_t));
    EXPECT_TRUE(core::EqualsIgnoreCase(alt_name, L"abc123.txt"))
        << "Expected 'abc123.txt', got '" << core::WideToUtf8(alt_name) << "'";
  }
}

// Spec: [MS-FSCC] 2.4.9 FileCompressionInformation — NtQueryInformationFile
// reports COMPRESSION_FORMAT_NONE initially and COMPRESSION_FORMAT_LZNT1 with
// CompressedFileSize < logical size after FSCTL_SET_COMPRESSION.
TEST_F(InfoQueriesTest, NtQueryFileCompressionInformation) {
  REQUIRE_FS_CAPABILITY(FsCapability::kFileCompression);

  constexpr size_t kLogicalSize = 256u * 1024u;
  const std::wstring file_path = TestPath(L"compression_info.dat");
  auto fh =
      core::CreateWin32File(file_path, GENERIC_READ | GENERIC_WRITE,
                            core::kShareAll, CREATE_NEW, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(fh);

  const std::string compressible(kLogicalSize, 'A');
  ASSERT_WIN32_OK(core::WriteAllBytes(fh.value->get(), compressible.data(),
                                      compressible.size()));
  ASSERT_WIN32_TRUE(::FlushFileBuffers(fh.value->get()));

  // Initially uncompressed.
  {
    auto before_res = core::QueryFixedFileInfo<nt::FileCompressionInfo>(
        fh.value->get(), nt::FileInfoClass::FileCompressionInformation);
    ASSERT_NT_SUCCESS(before_res.status);
    EXPECT_EQ(before_res.value->compression_format,
              static_cast<USHORT>(COMPRESSION_FORMAT_NONE));
    EXPECT_EQ(before_res.value->compressed_file_size.QuadPart,
              static_cast<LONGLONG>(kLogicalSize));
  }

  // Enable LZNT1 compression and verify FileCompressionInformation updates.
  auto set_comp =
      core::SetCompressionState(fh.value->get(), COMPRESSION_FORMAT_LZNT1);
  ASSERT_WIN32_OK(set_comp);
  ASSERT_WIN32_TRUE(::FlushFileBuffers(fh.value->get()));

  {
    auto after_res = core::QueryFixedFileInfo<nt::FileCompressionInfo>(
        fh.value->get(), nt::FileInfoClass::FileCompressionInformation);
    ASSERT_NT_SUCCESS(after_res.status);
    EXPECT_EQ(after_res.value->compression_format,
              static_cast<USHORT>(COMPRESSION_FORMAT_LZNT1));
    EXPECT_GT(after_res.value->compressed_file_size.QuadPart, 0LL);
    EXPECT_LT(after_res.value->compressed_file_size.QuadPart,
              static_cast<LONGLONG>(kLogicalSize));
    EXPECT_GT(after_res.value->compression_unit_shift, 0u);
  }

  // Disable compression and confirm format returns to COMPRESSION_FORMAT_NONE.
  auto clear_comp =
      core::SetCompressionState(fh.value->get(), COMPRESSION_FORMAT_NONE);
  ASSERT_WIN32_OK(clear_comp);
  {
    auto restored_res = core::QueryFixedFileInfo<nt::FileCompressionInfo>(
        fh.value->get(), nt::FileInfoClass::FileCompressionInformation);
    ASSERT_NT_STATUS(restored_res.status, STATUS_SUCCESS);
    EXPECT_EQ(restored_res.value->compression_format,
              static_cast<USHORT>(COMPRESSION_FORMAT_NONE));
    EXPECT_EQ(restored_res.value->compressed_file_size.QuadPart,
              static_cast<LONGLONG>(kLogicalSize));
    EXPECT_EQ(restored_res.value->compression_unit_shift, 0u);
  }
  fh.value->reset();
  EXPECT_TRUE(helpers::CheckFileContents(file_path, compressible));
}

// Spec: [MS-FSCC] 2.5.7 FileFsSectorSizeInformation —
// NtQueryVolumeInformationFile reports valid power-of-two logical and physical
// sector sizes consistent with FileFsSizeInformation.
TEST_F(InfoQueriesTest, NtQueryFileFsSectorSizeInformation) {
  auto dir_h = OpenDirectoryForQuery(TempDir().ExtendedPath());
  ASSERT_WIN32_OK(dir_h);

  auto fs_size_res = core::QueryFixedVolumeInfo<nt::FileFsSizeInfo>(
      dir_h.value->get(), nt::FsInfoClass::FileFsSizeInformation);
  ASSERT_NT_SUCCESS(fs_size_res.status);
  const nt::FileFsSizeInfo &fs_size = *fs_size_res.value;

  auto sec_res = core::QueryFixedVolumeInfo<nt::FileFsSectorSizeInfo>(
      dir_h.value->get(), nt::FsInfoClass::FileFsSectorSizeInformation);
  ASSERT_NT_SUCCESS(sec_res.status);
  const nt::FileFsSectorSizeInfo &sec = *sec_res.value;

  EXPECT_GE(sec.logical_bytes_per_sector, 512u);
  EXPECT_EQ(sec.logical_bytes_per_sector & (sec.logical_bytes_per_sector - 1u),
            0u)
      << "LogicalBytesPerSector is not a power of two: "
      << sec.logical_bytes_per_sector;
  EXPECT_EQ(sec.logical_bytes_per_sector, fs_size.bytes_per_sector);

  EXPECT_GE(sec.physical_bytes_per_sector_for_atomicity,
            sec.logical_bytes_per_sector);
  EXPECT_EQ(sec.physical_bytes_per_sector_for_atomicity &
                (sec.physical_bytes_per_sector_for_atomicity - 1u),
            0u);

  EXPECT_GE(sec.physical_bytes_per_sector_for_performance,
            sec.logical_bytes_per_sector);
  EXPECT_EQ(sec.physical_bytes_per_sector_for_performance &
                (sec.physical_bytes_per_sector_for_performance - 1u),
            0u);

  EXPECT_GE(sec.file_system_effective_physical_bytes_per_sector_for_atomicity,
            sec.logical_bytes_per_sector);
  EXPECT_TRUE(IsPowerOfTwo(
      sec.file_system_effective_physical_bytes_per_sector_for_atomicity))
      << "FileSystemEffectivePhysicalBytesPerSectorForAtomicity is not a "
         "power of two: "
      << sec.file_system_effective_physical_bytes_per_sector_for_atomicity;

  constexpr ULONG kOffsetUnknown = 0xFFFFFFFFUL;
  EXPECT_TRUE(sec.byte_offset_for_sector_alignment == kOffsetUnknown ||
              sec.byte_offset_for_sector_alignment <
                  sec.physical_bytes_per_sector_for_atomicity)
      << "Invalid ByteOffsetForSectorAlignment: "
      << sec.byte_offset_for_sector_alignment;
  EXPECT_TRUE(sec.byte_offset_for_partition_alignment == kOffsetUnknown ||
              sec.byte_offset_for_partition_alignment <
                  sec.physical_bytes_per_sector_for_performance)
      << "Invalid ByteOffsetForPartitionAlignment: "
      << sec.byte_offset_for_partition_alignment;
}

// Spec: [MS-FSCC] FileStandardInformation — DeletePending is TRUE while a
// delete disposition is set on the file through any handle and returns to
// FALSE once the disposition is cleared.
TEST_F(InfoQueriesTest, NtQueryFileStandardInfoDeletePendingTracksDisposition) {
  const std::wstring file_path = TestPath(L"delete_pending.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(file_path, "delete-pending"));

  auto fh = core::CreateWin32File(
      file_path, DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE, core::kShareAll,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(fh);
  auto h2 = core::CreateWin32File(file_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                  core::kShareAll, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h2);

  auto before = core::QueryStandardInfo(fh.value->get());
  ASSERT_NT_STATUS(before.status, STATUS_SUCCESS);
  EXPECT_EQ(before.value->delete_pending, FALSE);
  auto before2 = core::QueryStandardInfo(h2.value->get());
  ASSERT_NT_STATUS(before2.status, STATUS_SUCCESS);
  EXPECT_EQ(before2.value->delete_pending, FALSE);

  ASSERT_NT_STATUS(
      core::SetDisposition(fh.value->get(), /*delete_file=*/true).status,
      STATUS_SUCCESS);
  auto pending = core::QueryStandardInfo(fh.value->get());
  ASSERT_NT_STATUS(pending.status, STATUS_SUCCESS);
  EXPECT_EQ(pending.value->delete_pending, TRUE);
  auto pending2 = core::QueryStandardInfo(h2.value->get());
  ASSERT_NT_STATUS(pending2.status, STATUS_SUCCESS);
  EXPECT_EQ(pending2.value->delete_pending, TRUE);

  ASSERT_NT_STATUS(
      core::SetDisposition(fh.value->get(), /*delete_file=*/false).status,
      STATUS_SUCCESS);
  auto cleared = core::QueryStandardInfo(fh.value->get());
  ASSERT_NT_STATUS(cleared.status, STATUS_SUCCESS);
  EXPECT_EQ(cleared.value->delete_pending, FALSE);
  auto cleared2 = core::QueryStandardInfo(h2.value->get());
  ASSERT_NT_STATUS(cleared2.status, STATUS_SUCCESS);
  EXPECT_EQ(cleared2.value->delete_pending, FALSE);
}

// Spec: [MS-FSCC] FileFsControlInformation — NTFS returns a complete
// FILE_FS_CONTROL_INFORMATION (quota defaults and control flags) whose
// FileSystemControlFlags contain only defined FILE_VC_* bits.
TEST_F(InfoQueriesTest, NtQueryVolumeFsControlInformation) {
  REQUIRE_FS_CAPABILITY(FsCapability::kVolumeQuotas);
  REQUIRE_LOCAL_VOLUME();

  // FILE_LIST_DIRECTORY shares its bit with FILE_READ_DATA, which satisfies
  // the I/O manager's access requirement for querying this class.
  auto dir_h = core::CreateWin32File(
      TempDir().ExtendedPath(),
      FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE, core::kShareAll,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  ASSERT_WIN32_OK(dir_h);

  FileFsControlInfo sentinel{};
  sentinel.file_system_control_flags = 0xFFFFFFFFUL;
  auto control_res = core::QueryFixedVolumeInfo<FileFsControlInfo>(
      dir_h.value->get(), nt::FsInfoClass::FileFsControlInformation, sentinel);
  ASSERT_NT_SUCCESS(control_res.status);
  EXPECT_EQ(control_res.information, sizeof(FileFsControlInfo));
  EXPECT_EQ(control_res.value->file_system_control_flags & ~kFileVcValidMask,
            0u)
      << "Undefined FileSystemControlFlags bits: 0x" << std::hex
      << control_res.value->file_system_control_flags;
}

// Spec: FSCTL_READ_FILE_USN_DATA (NTFS change journal) returns a USN_RECORD_V2
// for any open file carrying its 64-bit file reference number, its parent
// directory's file reference number, and its final path component.
TEST_F(InfoQueriesTest, ReadFileUsnDataMatchesFileIdParentAndName) {
  REQUIRE_FS_CAPABILITY(FsCapability::kUsnJournal);
  REQUIRE_LOCAL_VOLUME();

  const std::wstring file_name = L"usn_record.dat";
  const std::wstring file_path = TestPath(file_name);
  ASSERT_WIN32_OK(core::WriteFileContents(file_path, "usn-data"));

  auto parent_idx =
      core::QueryPathFileIndex(TempDir().Path(), /*backup_semantics=*/true);
  ASSERT_WIN32_OK(parent_idx);

  auto fh = core::CreateWin32File(file_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                  core::kShareAll, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(fh);
  auto internal = core::QueryInternalInfo(fh.value->get());
  ASSERT_NT_SUCCESS(internal.status);

  // 8-byte aligned 1 KiB output buffer (a USN_RECORD_V2 with a short name
  // needs well under 128 bytes).
  std::vector<uint64_t> buf(128, 0ULL);
  const DWORD buf_bytes = static_cast<DWORD>(buf.size() * sizeof(uint64_t));
  DWORD returned = 0;
  ASSERT_WIN32_TRUE(::DeviceIoControl(fh.value->get(), FSCTL_READ_FILE_USN_DATA,
                                      nullptr, 0, buf.data(), buf_bytes,
                                      &returned, nullptr));
  ASSERT_GE(static_cast<size_t>(returned), offsetof(USN_RECORD, FileName));
  ASSERT_LE(returned, buf_bytes);

  const auto *rec = reinterpret_cast<const USN_RECORD *>(buf.data());
  ASSERT_EQ(rec->RecordLength, returned);
  EXPECT_EQ(rec->RecordLength % 8u, 0u);
  EXPECT_EQ(rec->MajorVersion, static_cast<WORD>(2));
  EXPECT_EQ(rec->MinorVersion, static_cast<WORD>(0));
  EXPECT_EQ(static_cast<uint64_t>(rec->FileReferenceNumber),
            static_cast<uint64_t>(internal.value->index_number.QuadPart));
  EXPECT_EQ(static_cast<uint64_t>(rec->ParentFileReferenceNumber),
            *parent_idx.value);
  EXPECT_EQ(rec->FileAttributes & FILE_ATTRIBUTE_DIRECTORY, 0u);
  EXPECT_NE(rec->FileAttributes & FILE_ATTRIBUTE_ARCHIVE, 0u);

  const size_t name_offset = static_cast<size_t>(rec->FileNameOffset);
  const size_t name_bytes = static_cast<size_t>(rec->FileNameLength);
  ASSERT_GE(name_offset, offsetof(USN_RECORD, FileName));
  ASSERT_EQ(name_bytes % sizeof(wchar_t), size_t{0});
  ASSERT_LE(name_offset + name_bytes, static_cast<size_t>(rec->RecordLength));
  ASSERT_LE(name_offset + name_bytes, static_cast<size_t>(returned));
  const std::wstring rec_name(
      reinterpret_cast<const wchar_t *>(
          reinterpret_cast<const uint8_t *>(buf.data()) + name_offset),
      name_bytes / sizeof(wchar_t));
  EXPECT_TRUE(core::EqualsIgnoreCase(rec_name, file_name))
      << "USN_RECORD FileName '" << core::WideToUtf8(rec_name) << "' != '"
      << core::WideToUtf8(file_name) << "'";
}

// Spec: [MS-FSCC] 2.5.5 / NtSetVolumeInformationFile (FileFsLabelInformation)
// accepts empty and MAXIMUM_VOLUME_LABEL_LENGTH (32 WCHAR) labels, while
// rejecting truncated headers (STATUS_INFO_LENGTH_MISMATCH), lengths exceeding
// the input buffer (STATUS_INVALID_PARAMETER), and overlong labels
// (STATUS_INVALID_VOLUME_LABEL). Odd byte lengths and embedded NULs are tested
// separately in FileFsLabelInfoOddLengthAndEmbeddedNul.
TEST_F(InfoQueriesTest, FileFsLabelInfoValidationAndRoundTrip) {
  REQUIRE_VOLUME_ROOT();
  REQUIRE_LOCAL_VOLUME();
  REQUIRE_ADMIN();
  const auto &ntdll = core::Ntdll();
  ASSERT_NE(ntdll.NtSetVolumeInformationFile, nullptr);
  ASSERT_NE(ntdll.NtQueryVolumeInformationFile, nullptr);

  auto root_h = OpenVolumeForLabelWrite(Root());
  ASSERT_WIN32_OK(root_h);

  auto original = QueryVolumeLabelString(root_h.value->get());
  ASSERT_NT_SUCCESS(original.status);
  ScopedVolumeLabelRestore restore(root_h.value->get(), *original.value);

  // Empty label (0 bytes).
  ASSERT_NT_STATUS(SetVolumeLabelString(root_h.value->get(), L""),
                   STATUS_SUCCESS);
  auto empty_q = QueryVolumeLabelString(root_h.value->get());
  ASSERT_NT_SUCCESS(empty_q.status);
  EXPECT_EQ(*empty_q.value, L"");

  // Maximum valid length (MAXIMUM_VOLUME_LABEL_LENGTH = 64 bytes / 32 WCHARs).
  const std::wstring max_label(nt::kMaximumVolumeLabelLength / sizeof(wchar_t),
                               L'L');
  ASSERT_NT_STATUS(SetVolumeLabelString(root_h.value->get(), max_label),
                   STATUS_SUCCESS);
  auto max_q = QueryVolumeLabelString(root_h.value->get());
  ASSERT_NT_SUCCESS(max_q.status);
  EXPECT_EQ(*max_q.value, max_label);

  auto expect_max_label_intact = [&](const char *stage) {
    auto cur = QueryVolumeLabelString(root_h.value->get());
    ASSERT_NT_SUCCESS(cur.status) << stage;
    EXPECT_EQ(*cur.value, max_label) << stage;
  };

  // Overlong label (33 WCHARs / 66 bytes).
  const std::wstring overlong_label(
      nt::kMaximumVolumeLabelLength / sizeof(wchar_t) + 1, L'X');
  EXPECT_NT_STATUS(SetVolumeLabelString(root_h.value->get(), overlong_label),
                   STATUS_INVALID_VOLUME_LABEL);
  expect_max_label_intact("after overlong label");

  // Declared VolumeLabelLength extending past the end of the input buffer.
  const wchar_t sample[] = L"ABCD";
  EXPECT_NT_STATUS(
      SetVolumeLabelRaw(root_h.value->get(), /*declared_length=*/16, sample, 4,
                        /*total_input_length=*/8),
      STATUS_INVALID_PARAMETER);
  expect_max_label_intact("after declared length past buffer");

  // Input buffers smaller than sizeof(FILE_FS_LABEL_INFORMATION) (both below
  // offsetof(..., volume_label) = 4 and between offsetof and sizeof = 8).
  for (const ULONG truncated_len : {ULONG{2}, ULONG{6}}) {
    EXPECT_NT_STATUS(
        SetVolumeLabelRaw(root_h.value->get(),
                          /*declared_length=*/0, nullptr, 0, truncated_len),
        STATUS_INFO_LENGTH_MISMATCH)
        << "truncated_len=" << truncated_len;
  }
  expect_max_label_intact("after truncated buffers");

  auto dir_h = OpenDirectoryForQuery(TempDir().ExtendedPath());
  ASSERT_WIN32_OK(dir_h);
  wchar_t win32_label[MAX_PATH + 1]{};
  ASSERT_WIN32_TRUE(::GetVolumeInformationByHandleW(
      dir_h.value->get(), win32_label,
      static_cast<DWORD>(std::size(win32_label)), nullptr, nullptr, nullptr,
      nullptr, 0));
  EXPECT_EQ(std::wstring(win32_label), max_label);
}

// Spec: [MS-FSCC] 2.5.5 / NtSetVolumeInformationFile (FileFsLabelInformation)
// rejects odd byte lengths with STATUS_INVALID_VOLUME_LABEL and accepts
// embedded NUL code units as counted UTF-16LE labels.
TEST_F(InfoQueriesTest, FileFsLabelInfoOddLengthAndEmbeddedNul) {
  REQUIRE_VOLUME_ROOT();
  REQUIRE_LOCAL_VOLUME();
  REQUIRE_ADMIN();
  const auto &ntdll = core::Ntdll();
  ASSERT_NE(ntdll.NtSetVolumeInformationFile, nullptr);
  ASSERT_NE(ntdll.NtQueryVolumeInformationFile, nullptr);

  auto root_h = OpenVolumeForLabelWrite(Root());
  ASSERT_WIN32_OK(root_h);

  auto original = QueryVolumeLabelString(root_h.value->get());
  ASSERT_NT_SUCCESS(original.status);
  ScopedVolumeLabelRestore restore(root_h.value->get(), *original.value);

  // Non-WCHAR-aligned (odd) byte length inside a sufficiently sized buffer.
  const wchar_t sample[] = L"ABCD";
  EXPECT_NT_STATUS(SetVolumeLabelRaw(root_h.value->get(), /*declared_length=*/3,
                                     sample, sizeof(sample),
                                     /*total_input_length=*/16),
                   STATUS_INVALID_VOLUME_LABEL);

  // Embedded NUL code unit within the counted VolumeLabelLength: NTFS stores
  // the volume label as a counted UTF-16LE attribute and round-trips it intact.
  const wchar_t embedded_nul[] = {L'A', L'\0', L'B'};
  const std::wstring expected_embedded(embedded_nul, std::size(embedded_nul));
  ASSERT_NT_STATUS(SetVolumeLabelString(root_h.value->get(), expected_embedded),
                   STATUS_SUCCESS);
  auto embedded_q = QueryVolumeLabelString(root_h.value->get());
  ASSERT_NT_SUCCESS(embedded_q.status);
  EXPECT_EQ(*embedded_q.value, expected_embedded);
}

// Spec: [MS-FSCC] 2.5.9 FileFsVolumeInformation -- a mounted NTFS volume
// reports a non-zero VolumeCreationTime timestamp.
TEST_F(InfoQueriesTest, FileFsVolumeInfoReportsNonZeroCreationTime) {
  const auto &ntdll = core::Ntdll();
  ASSERT_NE(ntdll.NtQueryVolumeInformationFile, nullptr);

  auto dir_h = OpenDirectoryForQuery(TempDir().ExtendedPath());
  ASSERT_WIN32_OK(dir_h);
  std::vector<uint8_t> buf(1024, 0);
  nt::IoStatusBlock iosb{};
  ASSERT_NT_SUCCESS(ntdll.NtQueryVolumeInformationFile(
      dir_h.value->get(), &iosb, buf.data(), static_cast<ULONG>(buf.size()),
      nt::FsInfoClass::FileFsVolumeInformation));
  ASSERT_GE(iosb.information, offsetof(nt::FileFsVolumeInfo, volume_label));
  const auto *vol = reinterpret_cast<const nt::FileFsVolumeInfo *>(buf.data());
  EXPECT_GT(vol->volume_creation_time.QuadPart, 0LL);
}

// Spec: [MS-FSCC] 2.5.9 FileFsVolumeInformation -- NTFS reports
// SupportsObjects = TRUE (object identifiers supported).
TEST_F(InfoQueriesTest, FileFsVolumeInfoSupportsObjects) {
  REQUIRE_FS_CAPABILITY(FsCapability::kObjectIds);
  const auto &ntdll = core::Ntdll();
  ASSERT_NE(ntdll.NtQueryVolumeInformationFile, nullptr);

  auto dir_h = OpenDirectoryForQuery(TempDir().ExtendedPath());
  ASSERT_WIN32_OK(dir_h);
  std::vector<uint8_t> buf(1024, 0);
  nt::IoStatusBlock iosb{};
  ASSERT_NT_SUCCESS(ntdll.NtQueryVolumeInformationFile(
      dir_h.value->get(), &iosb, buf.data(), static_cast<ULONG>(buf.size()),
      nt::FsInfoClass::FileFsVolumeInformation));
  ASSERT_GE(iosb.information, offsetof(nt::FileFsVolumeInfo, volume_label));
  const auto *vol = reinterpret_cast<const nt::FileFsVolumeInfo *>(buf.data());
  EXPECT_NE(vol->supports_objects, FALSE);
}

// Spec: [MS-FSCC] 2.5.10 FileFsDeviceInformation -- mounted local volumes set
// FILE_DEVICE_IS_MOUNTED (and omit FILE_REMOTE_DEVICE, while removable drives
// set FILE_REMOVABLE_MEDIA); remote volumes set FILE_REMOTE_DEVICE.
TEST_F(InfoQueriesTest, FileFsDeviceInfoCharacteristics) {
  constexpr ULONG kFileRemovableMedia = 0x00000001UL;
  constexpr ULONG kFileRemoteDevice = 0x00000010UL;
  constexpr ULONG kFileDeviceIsMounted = 0x00000020UL;

  auto dir_h = OpenDirectoryForQuery(TempDir().ExtendedPath());
  ASSERT_WIN32_OK(dir_h);
  auto dev_res = core::QueryFixedVolumeInfo<nt::FileFsDeviceInfo>(
      dir_h.value->get(), nt::FsInfoClass::FileFsDeviceInformation);
  ASSERT_NT_SUCCESS(dev_res.status);
  const ULONG chars = dev_res.value->characteristics;
  if (IsLocalVolume()) {
    EXPECT_NE(chars & kFileDeviceIsMounted, 0u)
        << "characteristics=0x" << std::hex << chars;
    EXPECT_EQ(chars & kFileRemoteDevice, 0u)
        << "characteristics=0x" << std::hex << chars;
    std::wstring root_dir = Root().win32_root;
    if (!root_dir.empty() && root_dir.back() != L'\\') {
      root_dir.push_back(L'\\');
    }
    if (::GetDriveTypeW(root_dir.c_str()) == DRIVE_REMOVABLE) {
      EXPECT_NE(chars & kFileRemovableMedia, 0u)
          << "characteristics=0x" << std::hex << chars;
    }
  } else {
    EXPECT_NE(chars & kFileRemoteDevice, 0u)
        << "characteristics=0x" << std::hex << chars;
  }
}

// Spec: WDK NtSetVolumeInformationFile (FileFsLabelInformation) -- changing
// the volume label requires a volume (DASD) handle; writable regular-file and
// directory handles are rejected without altering the label.
TEST_F(InfoQueriesTest, FileFsLabelInfoRejectsNonVolumeHandles) {
  REQUIRE_VOLUME_ROOT();
  REQUIRE_LOCAL_VOLUME();
  REQUIRE_ADMIN();
  const auto &ntdll = core::Ntdll();
  ASSERT_NE(ntdll.NtSetVolumeInformationFile, nullptr);
  ASSERT_NE(ntdll.NtQueryVolumeInformationFile, nullptr);

  auto root_h = OpenVolumeForLabelWrite(Root());
  ASSERT_WIN32_OK(root_h);
  auto original = QueryVolumeLabelString(root_h.value->get());
  ASSERT_NT_SUCCESS(original.status);
  ScopedVolumeLabelRestore restore(root_h.value->get(), *original.value);

  const std::wstring file_path = TestPath(L"label_nonvol.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(file_path, "data"));
  auto file_h = core::CreateWin32File(
      file_path, FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      core::kShareAll, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(file_h);
  EXPECT_NT_STATUS(SetVolumeLabelString(file_h.value->get(), L"BOGUS_LBL"),
                   STATUS_ACCESS_DENIED);

  const std::wstring dir_path = TestPath(L"label_nonvol_dir");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir_path.c_str(), nullptr));
  auto dir_h = core::CreateWin32File(
      dir_path, FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      core::kShareAll, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  ASSERT_WIN32_OK(dir_h);
  EXPECT_NT_STATUS(SetVolumeLabelString(dir_h.value->get(), L"BOGUS_LBL"),
                   STATUS_ACCESS_DENIED);

  auto after = QueryVolumeLabelString(root_h.value->get());
  ASSERT_NT_SUCCESS(after.status);
  EXPECT_EQ(*after.value, *original.value);
}

// Spec: [MS-FSCC] 2.5.9 / [MS-FSA] 2.1.5.13 / NtQueryVolumeInformationFile
// (FileFsVolumeInformation) returns STATUS_BUFFER_OVERFLOW, reports the full
// VolumeLabelLength, and fills the caller's remaining buffer bytes (preserving
// all complete leading UTF-16 code units) when the buffer is at least
// sizeof(FILE_FS_VOLUME_INFORMATION) bytes and holds only a proper prefix of
// VolumeLabel.
// Note: run on a fresh mount (before any FileFsLabelInformation write) as well
// as after a label write when exercising filesystems that separate default and
// overridden volume-label query paths.
TEST_F(InfoQueriesTest, FileFsVolumeInfoSmallBufferOverflow) {
  const auto &ntdll = core::Ntdll();
  ASSERT_NE(ntdll.NtQueryVolumeInformationFile, nullptr);

  auto dir_h = OpenDirectoryForQuery(TempDir().ExtendedPath());
  ASSERT_WIN32_OK(dir_h);

  core::UniqueHandle root_write_h;
  std::optional<ScopedVolumeLabelRestore> restore;
  auto full_label_res = QueryVolumeLabelString(dir_h.value->get());
  ASSERT_NT_SUCCESS(full_label_res.status);
  std::wstring full_label = *full_label_res.value;
  if (full_label.size() < 4) {
    if (!IsVolumeRoot() || !core::IsLocalKind(Root().kind)) {
      RecordSkipCategory("volume_root");
      GTEST_SKIP() << "Volume label has fewer than 4 characters and target is "
                      "not a local volume root.";
    }
    REQUIRE_ADMIN();
    auto rw = OpenVolumeForLabelWrite(Root());
    ASSERT_WIN32_OK(rw);
    root_write_h = std::move(*rw.value);
    restore.emplace(root_write_h.get(), full_label);
    full_label = L"FSTEST_VOL";
    ASSERT_NT_STATUS(SetVolumeLabelString(root_write_h.get(), full_label),
                     STATUS_SUCCESS);
  }

  constexpr size_t kHeaderSize = offsetof(nt::FileFsVolumeInfo, volume_label);
  static_assert(offsetof(nt::FileFsVolumeInfo, supports_objects) == 16);
  static_assert(kHeaderSize == 18);
  static_assert(sizeof(nt::FileFsVolumeInfo) == 24);
  const size_t full_label_bytes = full_label.size() * sizeof(wchar_t);
  const size_t exact_size = kHeaderSize + full_label_bytes;

  std::vector<size_t> req_sizes = {size_t{24}, size_t{25}};
  if (size_t{27} < exact_size) {
    req_sizes.push_back(size_t{27});
  }
  req_sizes.push_back(exact_size);

  const size_t word_count =
      (exact_size + sizeof(uint64_t) - 1) / sizeof(uint64_t) + 1;
  const size_t total_bytes = word_count * sizeof(uint64_t);
  for (const size_t req_size : req_sizes) {
    SCOPED_TRACE(req_size);
    std::vector<uint64_t> words(word_count, 0xCCCCCCCCCCCCCCCCULL);
    nt::IoStatusBlock iosb{};
    const NTSTATUS st = ntdll.NtQueryVolumeInformationFile(
        dir_h.value->get(), &iosb, words.data(), static_cast<ULONG>(req_size),
        nt::FsInfoClass::FileFsVolumeInformation);
    const NTSTATUS expected_status =
        (req_size == exact_size) ? STATUS_SUCCESS : STATUS_BUFFER_OVERFLOW;
    ASSERT_NT_STATUS(st, expected_status);
    EXPECT_EQ(iosb.information, req_size);
    const auto *small_info =
        reinterpret_cast<const nt::FileFsVolumeInfo *>(words.data());
    EXPECT_EQ(small_info->volume_label_length,
              static_cast<ULONG>(full_label_bytes));
    const auto *raw = reinterpret_cast<const uint8_t *>(words.data());
    // OS-build threshold provenance: byte 17 is the reserved alignment byte
    // between SupportsObjects (16) and VolumeLabel (18) ([MS-FSCC] 2.5.9). On
    // Windows Server 2016 (build 14393.693), NtQueryVolumeInformationFile on
    // real NTFS returned a non-zero value (0x2F) at lengths 24, 25, 27, and 32,
    // whereas Server 2019 (build 17763.3650), Windows 10 22H2 (build
    // 19045.6456), Server 2022 (build 20348), Server 2025 (build 26100), and
    // Windows 11 26H2 (build 26300.10253) all returned 0. Intermediate builds
    // 15063-17134 are untested, so enforce zero starting at kBuildWin10_1809.
    if (Os().build >= core::kBuildWin10_1809) {
      EXPECT_EQ(raw[17], 0u);
    }
    const size_t expected_copy = req_size - kHeaderSize;
    EXPECT_EQ(std::memcmp(raw + kHeaderSize, full_label.data(), expected_copy),
              0);
    for (size_t i = req_size; i < total_bytes; ++i) {
      EXPECT_EQ(raw[i], 0xCCu) << "offset=" << i;
    }
  }
}

void ForceLink_InfoQueries() {}

}  // namespace fstest
