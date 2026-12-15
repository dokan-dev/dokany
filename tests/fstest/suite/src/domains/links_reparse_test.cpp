// SPDX-License-Identifier: MIT

#include "assertions.h"
#include "domain_fixtures.h"
#include "domain_helpers.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/os_info.h"
#include "fstest/core/path.h"
#include "fstest/core/security.h"
#include "fstest/core/status.h"
#include "fstest/suite/register_suites.h"
#include "fstest/suite/test_fixture.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <ios>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fstest {
namespace {

core::Win32Result<std::vector<std::wstring>> EnumerateHardLinks(
    std::wstring_view file_path) {
  core::Win32Result<std::vector<std::wstring>> result{};
  std::wstring path_str(file_path);
  std::vector<wchar_t> buf(1024, L'\0');
  DWORD len = static_cast<DWORD>(buf.size());

  core::UniqueFindHandle find(
      ::FindFirstFileNameW(path_str.c_str(), 0, &len, buf.data()));
  if (!find) {
    DWORD err = ::GetLastError();
    if (err == ERROR_MORE_DATA && len > buf.size()) {
      buf.resize(static_cast<size_t>(len) + 1, L'\0');
      len = static_cast<DWORD>(buf.size());
      find.reset(::FindFirstFileNameW(path_str.c_str(), 0, &len, buf.data()));
      if (!find) {
        result.error = ::GetLastError();
        return result;
      }
    } else {
      result.error = err;
      return result;
    }
  }

  std::vector<std::wstring> links;
  links.emplace_back(buf.data());

  for (;;) {
    len = static_cast<DWORD>(buf.size());
    if (::FindNextFileNameW(find.get(), &len, buf.data()) != FALSE) {
      links.emplace_back(buf.data());
      continue;
    }
    const DWORD err = ::GetLastError();
    if (err == ERROR_MORE_DATA && len > buf.size()) {
      buf.resize(static_cast<size_t>(len) + 1, L'\0');
      continue;
    }
    if (err != ERROR_HANDLE_EOF) {
      result.error = err;
      return result;
    }
    break;
  }

  result.error = ERROR_SUCCESS;
  result.value = std::move(links);
  return result;
}

std::wstring ToLowerAscii(std::wstring_view s) {
  std::wstring out;
  out.reserve(s.size());
  for (wchar_t c : s) {
    if (c >= L'A' && c <= L'Z') {
      c = static_cast<wchar_t>(c - L'A' + L'a');
    }
    out.push_back(c);
  }
  return out;
}

::testing::AssertionResult ExtractTempRelativePaths(
    const std::vector<std::wstring> &raw_links, std::wstring_view temp_dir_path,
    std::wstring_view temp_basename, std::vector<std::wstring> *out) {
  out->clear();
  out->reserve(raw_links.size());

  std::wstring expected_prefix;
  auto h_temp = core::CreateWin32File(temp_dir_path, FILE_READ_ATTRIBUTES,
                                      core::kShareAll, OPEN_EXISTING,
                                      FILE_FLAG_BACKUP_SEMANTICS);
  if (h_temp) {
    auto fp = core::QueryFinalPath(h_temp.value->get(),
                                   VOLUME_NAME_NONE | FILE_NAME_NORMALIZED);
    if (fp && !fp.value->empty() && fp.value->front() == L'\\') {
      expected_prefix = *fp.value;
      while (expected_prefix.size() > 1 && expected_prefix.back() == L'\\') {
        expected_prefix.pop_back();
      }
      expected_prefix.push_back(L'\\');
    }
  }
  const std::wstring lower_prefix = ToLowerAscii(expected_prefix);
  const std::wstring fallback_needle =
      ToLowerAscii(L"\\" + std::wstring(temp_basename) + L"\\");

  for (const auto &raw : raw_links) {
    if (raw.empty() || raw.front() != L'\\' || raw.starts_with(L"\\\\") ||
        raw.find(L':') != std::wstring::npos) {
      return ::testing::AssertionFailure()
             << "FindFirstFileNameW returned non-volume-relative path '"
             << core::WideToUtf8(raw) << "'";
    }
    const std::wstring lower = ToLowerAscii(raw);
    if (!lower_prefix.empty()) {
      if (!lower.starts_with(lower_prefix)) {
        return ::testing::AssertionFailure()
               << "FindFirstFileNameW path '" << core::WideToUtf8(raw)
               << "' does not start with expected volume-relative prefix '"
               << core::WideToUtf8(expected_prefix) << "'";
      }
      out->push_back(raw.substr(expected_prefix.size()));
    } else {
      const size_t pos = lower.find(fallback_needle);
      if (pos == std::wstring::npos) {
        return ::testing::AssertionFailure()
               << "FindFirstFileNameW path '" << core::WideToUtf8(raw)
               << "' does not contain '" << core::WideToUtf8(fallback_needle)
               << "'";
      }
      out->push_back(raw.substr(pos + fallback_needle.size()));
    }
  }
  return ::testing::AssertionSuccess();
}

::testing::AssertionResult CheckLinkFileIndexAndCount(std::wstring_view path,
                                                      uint64_t expected_index,
                                                      DWORD expected_links) {
  auto info = core::QueryInfoByPath(path);
  if (!info) {
    return ::testing::AssertionFailure()
           << "QueryInfoByPath('" << core::WideToUtf8(path)
           << "') failed: " << core::FormatWin32Error(info.error);
  }
  const uint64_t actual_index = core::FileIndexOf(*info.value);
  if (actual_index != expected_index) {
    return ::testing::AssertionFailure()
           << "FileIndex mismatch for '" << core::WideToUtf8(path)
           << "': actual=" << actual_index << ", expected=" << expected_index;
  }
  if (info.value->nNumberOfLinks != expected_links) {
    return ::testing::AssertionFailure()
           << "NumberOfLinks mismatch for '" << core::WideToUtf8(path)
           << "': actual=" << info.value->nNumberOfLinks
           << ", expected=" << expected_links;
  }
  return ::testing::AssertionSuccess();
}

core::Win32Result<core::UniqueHandle> OpenReparsePointHandle(
    std::wstring_view path, DWORD desired_access, bool is_directory) {
  const DWORD flags = FILE_FLAG_OPEN_REPARSE_POINT |
                      (is_directory ? FILE_FLAG_BACKUP_SEMANTICS : DWORD{0});
  return core::CreateWin32File(path, desired_access, core::kShareAll,
                               OPEN_EXISTING, flags);
}

::testing::AssertionResult CheckReparsePointTag(std::wstring_view path,
                                                bool is_directory,
                                                ULONG expected_tag,
                                                uint64_t *out_index = nullptr) {
  auto h = OpenReparsePointHandle(path, FILE_READ_ATTRIBUTES, is_directory);
  if (!h) {
    return ::testing::AssertionFailure()
           << "OpenReparsePointHandle('" << core::WideToUtf8(path)
           << "') failed: " << core::FormatWin32Error(h.error);
  }
  auto info = core::GetByHandleInfo(h.value->get());
  if (!info) {
    return ::testing::AssertionFailure()
           << "GetByHandleInfo('" << core::WideToUtf8(path)
           << "') failed: " << core::FormatWin32Error(info.error);
  }
  if ((info.value->dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
    return ::testing::AssertionFailure()
           << "Expected FILE_ATTRIBUTE_REPARSE_POINT on '"
           << core::WideToUtf8(path) << "'";
  }
  if (out_index != nullptr) {
    *out_index = core::FileIndexOf(*info.value);
  }
  auto rp_data = core::GetReparsePointData(h.value->get());
  if (!rp_data) {
    return ::testing::AssertionFailure()
           << "GetReparsePointData('" << core::WideToUtf8(path)
           << "') failed: " << core::FormatWin32Error(rp_data.error);
  }
  const size_t header_size = (IsReparseTagMicrosoft(expected_tag) != 0)
                                 ? nt::kReparseDataBufferHeaderSize
                                 : nt::kReparseGuidDataBufferHeaderSize;
  if (rp_data.value->size() < header_size) {
    return ::testing::AssertionFailure()
           << "Reparse data too short for '" << core::WideToUtf8(path)
           << "': " << rp_data.value->size() << " bytes";
  }
  const auto *rdb =
      reinterpret_cast<const nt::ReparseDataBuffer *>(rp_data.value->data());
  if (rdb->reparse_tag != expected_tag) {
    return ::testing::AssertionFailure()
           << "Reparse tag mismatch for '" << core::WideToUtf8(path)
           << "': actual=0x" << std::hex << rdb->reparse_tag << ", expected=0x"
           << expected_tag;
  }
  const size_t expected_data_len = rp_data.value->size() - header_size;
  if (static_cast<size_t>(rdb->reparse_data_length) != expected_data_len) {
    return ::testing::AssertionFailure()
           << "ReparseDataLength mismatch for '" << core::WideToUtf8(path)
           << "': actual=" << rdb->reparse_data_length
           << ", expected=" << expected_data_len;
  }
  return ::testing::AssertionSuccess();
}

::testing::AssertionResult ExtractReparsePathField(
    const std::vector<uint8_t> &data, size_t path_buf_off, USHORT byte_offset,
    USHORT byte_length, const char *field_name, std::wstring *out) {
  if (byte_offset % sizeof(wchar_t) != 0 ||
      byte_length % sizeof(wchar_t) != 0) {
    return ::testing::AssertionFailure()
           << field_name
           << " offset/length not WCHAR-aligned (offset=" << byte_offset
           << ", length=" << byte_length << ")";
  }
  const size_t avail =
      (data.size() >= path_buf_off) ? (data.size() - path_buf_off) : size_t{0};
  const size_t start = static_cast<size_t>(byte_offset);
  const size_t len = static_cast<size_t>(byte_length);
  if (start > avail || len > avail - start) {
    return ::testing::AssertionFailure()
           << field_name << " overruns reparse buffer (offset=" << start
           << ", length=" << len << ", available=" << avail << ")";
  }
  out->assign(len / sizeof(wchar_t), L'\0');
  if (len > 0) {
    std::memcpy(out->data(), data.data() + path_buf_off + start, len);
  }
  return ::testing::AssertionSuccess();
}

void ExpectedAbsoluteReparseNames(std::wstring_view target,
                                  std::wstring *expected_sub,
                                  std::wstring *expected_print) {
  *expected_print = core::NormalizeWin32Path(target);
  *expected_sub =
      core::VerbatimToNtPath(core::ToExtendedWin32Path(*expected_print));
}

struct ReparsePathLayout {
  size_t path_buf_off;
  USHORT sub_off;
  USHORT sub_len;
  USHORT print_off;
  USHORT print_len;
};

::testing::AssertionResult CheckReparseHeader(
    const std::vector<uint8_t> &data, size_t min_size, ULONG expected_tag,
    const char *label, const nt::ReparseDataBuffer **out_rdb) {
  if (data.size() < min_size) {
    return ::testing::AssertionFailure()
           << label << " reparse buffer too short: " << data.size();
  }
  const auto *rdb =
      reinterpret_cast<const nt::ReparseDataBuffer *>(data.data());
  if (rdb->reparse_tag != expected_tag) {
    return ::testing::AssertionFailure()
           << label << " reparse tag mismatch: expected 0x" << std::hex
           << expected_tag << ", got 0x" << rdb->reparse_tag;
  }
  const size_t expected_len = data.size() - nt::kReparseDataBufferHeaderSize;
  if (static_cast<size_t>(rdb->reparse_data_length) != expected_len) {
    return ::testing::AssertionFailure()
           << label
           << " ReparseDataLength mismatch: actual=" << rdb->reparse_data_length
           << ", expected=" << expected_len;
  }
  *out_rdb = rdb;
  return ::testing::AssertionSuccess();
}

::testing::AssertionResult CheckReparsePathNames(
    const std::vector<uint8_t> &data, const ReparsePathLayout &layout,
    std::wstring_view expected_sub, std::wstring_view expected_print,
    const char *label) {
  std::wstring sub_name;
  if (auto r =
          ExtractReparsePathField(data, layout.path_buf_off, layout.sub_off,
                                  layout.sub_len, "SubstituteName", &sub_name);
      !r) {
    return r;
  }
  std::wstring print_name;
  if (auto r =
          ExtractReparsePathField(data, layout.path_buf_off, layout.print_off,
                                  layout.print_len, "PrintName", &print_name);
      !r) {
    return r;
  }
  if (sub_name != expected_sub) {
    return ::testing::AssertionFailure()
           << label << " SubstituteName mismatch: actual='"
           << core::WideToUtf8(sub_name) << "', expected='"
           << core::WideToUtf8(expected_sub) << "'";
  }
  if (print_name != expected_print) {
    return ::testing::AssertionFailure()
           << label << " PrintName mismatch: actual='"
           << core::WideToUtf8(print_name) << "', expected='"
           << core::WideToUtf8(expected_print) << "'";
  }
  return ::testing::AssertionSuccess();
}

::testing::AssertionResult CheckSymlinkReparseData(
    std::wstring_view path, bool is_directory, ULONG expected_flags,
    std::wstring_view expected_sub, std::wstring_view expected_print) {
  auto h = OpenReparsePointHandle(path, FILE_READ_ATTRIBUTES, is_directory);
  if (!h) {
    return ::testing::AssertionFailure()
           << "OpenReparsePointHandle('" << core::WideToUtf8(path)
           << "') failed: " << core::FormatWin32Error(h.error);
  }
  auto rp_data = core::GetReparsePointData(h.value->get());
  if (!rp_data) {
    return ::testing::AssertionFailure()
           << "GetReparsePointData('" << core::WideToUtf8(path)
           << "') failed: " << core::FormatWin32Error(rp_data.error);
  }
  using SymlinkReparse = decltype(nt::ReparseDataBuffer::symbolic_link);
  const size_t path_buf_off =
      nt::kReparseDataBufferHeaderSize + offsetof(SymlinkReparse, path_buffer);
  const nt::ReparseDataBuffer *rdb = nullptr;
  if (auto r =
          CheckReparseHeader(*rp_data.value, path_buf_off,
                             ULONG{IO_REPARSE_TAG_SYMLINK}, "Symlink", &rdb);
      !r) {
    return r;
  }
  if (rdb->symbolic_link.flags != expected_flags) {
    return ::testing::AssertionFailure()
           << "Symlink flags mismatch: actual=0x" << std::hex
           << rdb->symbolic_link.flags << ", expected=0x" << expected_flags;
  }
  const ReparsePathLayout layout{
      path_buf_off,
      rdb->symbolic_link.substitute_name_offset,
      rdb->symbolic_link.substitute_name_length,
      rdb->symbolic_link.print_name_offset,
      rdb->symbolic_link.print_name_length,
  };
  return CheckReparsePathNames(*rp_data.value, layout, expected_sub,
                               expected_print, "Symlink");
}

::testing::AssertionResult CheckMountPointReparseData(
    HANDLE h, std::wstring_view expected_sub,
    std::wstring_view expected_print) {
  auto rp_data = core::GetReparsePointData(h);
  if (!rp_data) {
    return ::testing::AssertionFailure()
           << "GetReparsePointData failed: "
           << core::FormatWin32Error(rp_data.error);
  }
  using MountPointReparse = decltype(nt::ReparseDataBuffer::mount_point);
  const size_t path_buf_off = nt::kReparseDataBufferHeaderSize +
                              offsetof(MountPointReparse, path_buffer);
  const nt::ReparseDataBuffer *rdb = nullptr;
  if (auto r = CheckReparseHeader(*rp_data.value, path_buf_off,
                                  ULONG{IO_REPARSE_TAG_MOUNT_POINT},
                                  "Mount-point", &rdb);
      !r) {
    return r;
  }
  const ReparsePathLayout layout{
      path_buf_off,
      rdb->mount_point.substitute_name_offset,
      rdb->mount_point.substitute_name_length,
      rdb->mount_point.print_name_offset,
      rdb->mount_point.print_name_length,
  };
  return CheckReparsePathNames(*rp_data.value, layout, expected_sub,
                               expected_print, "Mount-point");
}

::testing::AssertionResult CheckFinalPathEndsWith(HANDLE h,
                                                  std::wstring_view suffix) {
  auto final_path =
      core::QueryFinalPath(h, VOLUME_NAME_NONE | FILE_NAME_NORMALIZED);
  if (!final_path) {
    return ::testing::AssertionFailure()
           << "QueryFinalPath failed: "
           << core::FormatWin32Error(final_path.error);
  }
  if (!core::EndsWithIgnoreCase(*final_path.value, suffix)) {
    return ::testing::AssertionFailure()
           << "Final path '" << core::WideToUtf8(*final_path.value)
           << "' did not end with '" << core::WideToUtf8(suffix) << "'";
  }
  return ::testing::AssertionSuccess();
}

::testing::AssertionResult CheckPathFinalPathEndsWith(
    std::wstring_view path, std::wstring_view suffix) {
  auto h = core::CreateWin32File(path, GENERIC_READ, core::kShareAll,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  if (!h) {
    return ::testing::AssertionFailure()
           << "CreateWin32File('" << core::WideToUtf8(path)
           << "') failed: " << core::FormatWin32Error(h.error);
  }
  return CheckFinalPathEndsWith(h.value->get(), suffix);
}

core::Win32Result<void> SetCustomReparsePoint(HANDLE h, ULONG tag,
                                              const GUID &guid,
                                              const uint8_t *payload,
                                              size_t payload_size) {
  core::Win32Result<void> result{};
  std::vector<uint8_t> in_buf(
      nt::kReparseGuidDataBufferHeaderSize + payload_size, 0);
  auto *in_rdb = reinterpret_cast<nt::ReparseGuidDataBuffer *>(in_buf.data());
  in_rdb->reparse_tag = tag;
  in_rdb->reparse_data_length = static_cast<USHORT>(payload_size);
  in_rdb->reserved = 0;
  in_rdb->reparse_guid = guid;
  if (payload_size > 0) {
    std::memcpy(in_rdb->data_buffer, payload, payload_size);
  }
  DWORD bytes_returned = 0;
  if (::DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, in_buf.data(),
                        static_cast<DWORD>(in_buf.size()), nullptr, 0,
                        &bytes_returned, nullptr) == FALSE) {
    result.error = ::GetLastError();
    if (result.error == ERROR_SUCCESS) {
      result.error = ERROR_GEN_FAILURE;
    }
    return result;
  }
  result.error = ERROR_SUCCESS;
  return result;
}

::testing::AssertionResult CheckCustomReparsePoint(HANDLE h, ULONG expected_tag,
                                                   const GUID &expected_guid,
                                                   const uint8_t *expected_data,
                                                   size_t expected_size) {
  auto out_data = core::GetReparsePointData(h);
  if (!out_data) {
    return ::testing::AssertionFailure()
           << "GetReparsePointData failed: "
           << core::FormatWin32Error(out_data.error);
  }
  const size_t expected_total =
      nt::kReparseGuidDataBufferHeaderSize + expected_size;
  if (out_data.value->size() != expected_total) {
    return ::testing::AssertionFailure()
           << "Reparse buffer size mismatch: actual=" << out_data.value->size()
           << ", expected=" << expected_total;
  }
  const auto *out_rdb = reinterpret_cast<const nt::ReparseGuidDataBuffer *>(
      out_data.value->data());
  if (out_rdb->reparse_tag != expected_tag) {
    return ::testing::AssertionFailure()
           << "Custom reparse tag mismatch: actual=0x" << std::hex
           << out_rdb->reparse_tag << ", expected=0x" << expected_tag;
  }
  if (out_rdb->reparse_data_length != static_cast<USHORT>(expected_size)) {
    return ::testing::AssertionFailure()
           << "Custom reparse data_length mismatch: actual="
           << out_rdb->reparse_data_length << ", expected=" << expected_size;
  }
  if (std::memcmp(&out_rdb->reparse_guid, &expected_guid, sizeof(GUID)) != 0) {
    return ::testing::AssertionFailure() << "Custom reparse GUID mismatch";
  }
  if (expected_size > 0 &&
      std::memcmp(out_rdb->data_buffer, expected_data, expected_size) != 0) {
    return ::testing::AssertionFailure() << "Custom reparse payload mismatch";
  }
  return ::testing::AssertionSuccess();
}

struct FindReparseEntryInfo {
  DWORD attributes = 0;
  DWORD reserved0 = 0;
};

core::Win32Result<std::map<std::wstring, FindReparseEntryInfo>>
CollectFindEntryInfos(std::wstring_view dir_path) {
  core::Win32Result<std::map<std::wstring, FindReparseEntryInfo>> result{};
  const std::wstring pattern = core::JoinPath(dir_path, L"*");
  WIN32_FIND_DATAW fd{};
  ::SetLastError(ERROR_SUCCESS);
  core::UniqueFindHandle find(::FindFirstFileW(pattern.c_str(), &fd));
  if (!find.valid()) {
    const DWORD err = ::GetLastError();
    result.error = (err != ERROR_SUCCESS) ? err : ERROR_GEN_FAILURE;
    return result;
  }
  std::map<std::wstring, FindReparseEntryInfo> entries;
  do {
    const bool inserted =
        entries
            .emplace(std::wstring(fd.cFileName),
                     FindReparseEntryInfo{fd.dwFileAttributes, fd.dwReserved0})
            .second;
    if (!inserted) {
      result.error = ERROR_INVALID_DATA;
      return result;
    }
    ::SetLastError(ERROR_SUCCESS);
  } while (::FindNextFileW(find.get(), &fd) != FALSE);

  const DWORD err = ::GetLastError();
  if (err != ERROR_NO_MORE_FILES) {
    result.error = (err != ERROR_SUCCESS) ? err : ERROR_GEN_FAILURE;
    return result;
  }
  result.error = ERROR_SUCCESS;
  result.value = std::move(entries);
  return result;
}

::testing::AssertionResult CheckHardLinkEntries(
    HANDLE h,
    const std::vector<std::pair<uint64_t, std::wstring>> &expected_entries) {
  auto entries = core::QueryHardLinkEntries(h);
  if (entries.status != STATUS_SUCCESS || !entries.value.has_value()) {
    return ::testing::AssertionFailure()
           << "QueryHardLinkEntries failed: "
           << core::FormatNtStatus(entries.status);
  }
  std::vector<std::pair<uint64_t, std::wstring>> actual_sorted;
  actual_sorted.reserve(entries.value->size());
  for (const auto &[parent_id, name] : *entries.value) {
    actual_sorted.emplace_back(static_cast<uint64_t>(parent_id), name);
  }
  std::vector<std::pair<uint64_t, std::wstring>> expected_sorted =
      expected_entries;
  std::sort(actual_sorted.begin(), actual_sorted.end());
  std::sort(expected_sorted.begin(), expected_sorted.end());
  if (actual_sorted == expected_sorted) {
    return ::testing::AssertionSuccess();
  }
  auto format_pairs =
      [](const std::vector<std::pair<uint64_t, std::wstring>> &pairs) {
        std::ostringstream oss;
        oss << '[';
        for (size_t i = 0; i < pairs.size(); ++i) {
          if (i > 0) {
            oss << ", ";
          }
          oss << '(' << pairs[i].first << ", '"
              << core::WideToUtf8(pairs[i].second) << "')";
        }
        oss << ']';
        return oss.str();
      };
  return ::testing::AssertionFailure()
         << "HardLinkEntries mismatch: actual=" << format_pairs(actual_sorted)
         << ", expected=" << format_pairs(expected_sorted);
}

// NTFS allows at most 1024 names (the original plus 1023 additional hard
// links) per file.
constexpr DWORD kMaxLinksPerFile = 1024;

// Valid non-Microsoft application reparse tags: bit 31 (Microsoft) = 0,
// reserved bits 30 and 27..16 = 0, non-zero low 16 bits.
constexpr ULONG kAppTag1 = 0x00000A5AUL;
constexpr ULONG kAppTag2 = 0x00000A5BUL;

constexpr GUID kAppGuid1 = {0x4e746673UL,
                            0x4673U,
                            0x5465U,
                            {0x73, 0x74, 0x52, 0x65, 0x70, 0x61, 0x72, 0x01}};
constexpr GUID kAppGuid2 = {0x4e746673UL,
                            0x4673U,
                            0x5465U,
                            {0x73, 0x74, 0x52, 0x65, 0x70, 0x61, 0x72, 0x02}};

constexpr uint8_t kAppPayload1[12] = {0x01, 0x12, 0x23, 0x34, 0x45, 0x56,
                                      0x67, 0x78, 0x89, 0x9A, 0xAB, 0xBC};
constexpr uint8_t kAppPayload2[8] = {0xDE, 0xAD, 0xBE, 0xEF,
                                     0xCA, 0xFE, 0xBA, 0xBE};
constexpr uint8_t kAppPayload3[20] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                      0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE,
                                      0xFF, 0x10, 0x20, 0x30, 0x40, 0x50};

// Creates a new empty file at `path`, opens it with
// FILE_FLAG_OPEN_REPARSE_POINT for GENERIC_READ | GENERIC_WRITE, and stores
// the handle in `*out`.
::testing::AssertionResult CreateFileForReparse(std::wstring_view path,
                                                core::UniqueHandle *out) {
  auto created = helpers::CreateEmptyFileResult(path);
  if (!created) {
    return ::testing::AssertionFailure()
           << "CreateEmptyFileResult('" << core::WideToUtf8(path)
           << "') failed: " << core::FormatWin32Error(created.error);
  }
  auto h = OpenReparsePointHandle(path, GENERIC_READ | GENERIC_WRITE,
                                  /*is_directory=*/false);
  if (!h) {
    return ::testing::AssertionFailure()
           << "OpenReparsePointHandle('" << core::WideToUtf8(path)
           << "') failed: " << core::FormatWin32Error(h.error);
  }
  *out = std::move(*h.value);
  return ::testing::AssertionSuccess();
}

// Creates a new file at `path` carrying the custom (kAppTag1, kAppGuid1,
// kAppPayload1) reparse point and stores its open-reparse-point handle in
// `*out`.
::testing::AssertionResult CreateFileWithAppReparsePoint(
    std::wstring_view path, core::UniqueHandle *out) {
  auto created = CreateFileForReparse(path, out);
  if (!created) {
    return created;
  }
  auto set = SetCustomReparsePoint(out->get(), kAppTag1, kAppGuid1,
                                   kAppPayload1, sizeof(kAppPayload1));
  if (!set) {
    return ::testing::AssertionFailure()
           << "FSCTL_SET_REPARSE_POINT on '" << core::WideToUtf8(path)
           << "' failed: " << core::FormatWin32Error(set.error);
  }
  return ::testing::AssertionSuccess();
}

// Verifies that `h` carries no reparse point: FILE_ATTRIBUTE_REPARSE_POINT is
// clear and FSCTL_GET_REPARSE_POINT fails with ERROR_NOT_A_REPARSE_POINT.
::testing::AssertionResult CheckNoReparsePoint(HANDLE h) {
  auto info = core::GetByHandleInfo(h);
  if (!info) {
    return ::testing::AssertionFailure()
           << "GetByHandleInfo failed: " << core::FormatWin32Error(info.error);
  }
  if ((info.value->dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
    return ::testing::AssertionFailure()
           << "FILE_ATTRIBUTE_REPARSE_POINT is unexpectedly set";
  }
  auto data = core::GetReparsePointData(h);
  if (data) {
    return ::testing::AssertionFailure()
           << "FSCTL_GET_REPARSE_POINT unexpectedly succeeded ("
           << data.value->size() << " bytes)";
  }
  if (data.error != static_cast<DWORD>(ERROR_NOT_A_REPARSE_POINT)) {
    return ::testing::AssertionFailure()
           << "Expected ERROR_NOT_A_REPARSE_POINT from "
              "FSCTL_GET_REPARSE_POINT, got "
           << core::FormatWin32Error(data.error);
  }
  return ::testing::AssertionSuccess();
}

}  // namespace

// ---------------------------------------------------------------------------
// Domain 10: Links & Reparse Points
// ---------------------------------------------------------------------------

// Spec: [MS-FSA] 2.1.5.15.7 & Win32 Hard Links — hard links share a single
// FileIndex and data stream while incrementing NumberOfLinks across links.
TEST_F(LinksReparseTest, HardLinkCreateSharedDataAndFileIndex) {
  REQUIRE_FS_CAPABILITY(FsCapability::kHardLinks);

  const std::wstring link_a = TestPath(L"hl_a.dat");
  const std::wstring link_b = TestPath(L"hl_b.dat");
  const std::wstring link_c = TestPath(L"hl_c.dat");

  ASSERT_WIN32_OK(core::WriteFileContents(link_a, "initial-hl-data"));
  auto info_a = core::QueryInfoByPath(link_a);
  ASSERT_WIN32_OK(info_a);
  const uint64_t expected_index = core::FileIndexOf(*info_a.value);
  EXPECT_EQ(info_a.value->nNumberOfLinks, DWORD{1});

  ASSERT_WIN32_TRUE(::CreateHardLinkW(link_b.c_str(), link_a.c_str(), nullptr));
  EXPECT_TRUE(CheckLinkFileIndexAndCount(link_a, expected_index, DWORD{2}));
  EXPECT_TRUE(CheckLinkFileIndexAndCount(link_b, expected_index, DWORD{2}));

  ASSERT_WIN32_TRUE(::CreateHardLinkW(link_c.c_str(), link_a.c_str(), nullptr));
  EXPECT_TRUE(CheckLinkFileIndexAndCount(link_a, expected_index, DWORD{3}));
  EXPECT_TRUE(CheckLinkFileIndexAndCount(link_b, expected_index, DWORD{3}));
  EXPECT_TRUE(CheckLinkFileIndexAndCount(link_c, expected_index, DWORD{3}));

  // Writing and truncating via link B are immediately visible through a
  // concurrently open, already-primed handle on link A before closing link B,
  // as well as through fresh opens afterward.
  {
    auto h_a = core::CreateWin32File(link_a, GENERIC_READ, core::kShareAll,
                                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h_a);
    auto initial = core::ReadAllBytes(h_a.value->get());
    ASSERT_WIN32_OK(initial);
    ASSERT_EQ(*initial.value, "initial-hl-data");

    auto h_b = core::CreateWin32File(link_b, GENERIC_WRITE, core::kShareAll,
                                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h_b);
    const std::string updated = "written-through-link-b";
    ASSERT_WIN32_OK(
        core::WriteAllBytes(h_b.value->get(), updated.data(), updated.size()));
    ASSERT_WIN32_TRUE(::SetEndOfFile(h_b.value->get()));

    ASSERT_WIN32_TRUE(SeekBegin(h_a.value->get(), 0));
    auto seen_extended = core::ReadAllBytes(h_a.value->get());
    ASSERT_WIN32_OK(seen_extended);
    EXPECT_EQ(*seen_extended.value, updated);

    ASSERT_WIN32_TRUE(SeekBegin(h_b.value->get(), 5));
    ASSERT_WIN32_TRUE(::SetEndOfFile(h_b.value->get()));

    ASSERT_WIN32_TRUE(SeekBegin(h_a.value->get(), 0));
    auto seen_truncated = core::ReadAllBytes(h_a.value->get());
    ASSERT_WIN32_OK(seen_truncated);
    EXPECT_EQ(*seen_truncated.value, "writt");
  }

  EXPECT_TRUE(helpers::CheckFileContents(link_a, "writt"));
  EXPECT_TRUE(helpers::CheckFileContents(link_c, "writt"));
}

// Spec: [MS-FSA] 2.1.5.15.7 & 2.1.5.15.3 — hard links share attributes and
// timestamps; unlinking one decrements NumberOfLinks while others survive.
TEST_F(LinksReparseTest, HardLinkSharedMetadataAndUnlink) {
  REQUIRE_FS_CAPABILITY(FsCapability::kHardLinks);

  const std::wstring link_a = TestPath(L"hl_meta_a.dat");
  const std::wstring link_b = TestPath(L"hl_meta_b.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(link_a, "shared-meta-payload"));
  ASSERT_WIN32_TRUE(::CreateHardLinkW(link_b.c_str(), link_a.c_str(), nullptr));

  auto info_a = core::QueryInfoByPath(link_a);
  ASSERT_WIN32_OK(info_a);
  const uint64_t expected_index = core::FileIndexOf(*info_a.value);

  // Attribute changes on A immediately reflect on B.
  ASSERT_WIN32_TRUE(
      ::SetFileAttributesW(link_a.c_str(), FILE_ATTRIBUTE_HIDDEN));
  const DWORD attrs_b = ::GetFileAttributesW(link_b.c_str());
  ASSERT_NE(attrs_b, INVALID_FILE_ATTRIBUTES);
  EXPECT_NE(attrs_b & FILE_ATTRIBUTE_HIDDEN, DWORD{0});

  ASSERT_WIN32_TRUE(
      ::SetFileAttributesW(link_b.c_str(), FILE_ATTRIBUTE_NORMAL));
  const DWORD attrs_a = ::GetFileAttributesW(link_a.c_str());
  ASSERT_NE(attrs_a, INVALID_FILE_ATTRIBUTES);
  EXPECT_EQ(attrs_a & FILE_ATTRIBUTE_HIDDEN, DWORD{0});

  // Timestamp changes on A immediately reflect on B.
  FILETIME custom_write{};
  custom_write.dwHighDateTime = 0x01D80000UL;
  custom_write.dwLowDateTime = 0x12345678UL;
  {
    auto h_a =
        core::CreateWin32File(link_a, FILE_WRITE_ATTRIBUTES, core::kShareAll,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h_a);
    ASSERT_WIN32_TRUE(
        ::SetFileTime(h_a.value->get(), nullptr, nullptr, &custom_write));
  }
  auto info_b = core::QueryInfoByPath(link_b);
  ASSERT_WIN32_OK(info_b);
  EXPECT_EQ(core::FileTimeToU64(info_b.value->ftLastWriteTime),
            core::FileTimeToU64(custom_write));

  // Unlinking A decrements NumberOfLinks to 1 while B retains data & FileIndex.
  ASSERT_WIN32_TRUE(::DeleteFileW(link_a.c_str()));
  EXPECT_TRUE(helpers::CheckFileNotFound(link_a));

  EXPECT_TRUE(CheckLinkFileIndexAndCount(link_b, expected_index, DWORD{1}));
  EXPECT_TRUE(helpers::CheckFileContents(link_b, "shared-meta-payload"));
}

// Spec: [MS-FSA] 2.1.5.15.7 FileLinkInformation -- creating a hard link to
// a directory fails with STATUS_FILE_IS_A_DIRECTORY (ERROR_ACCESS_DENIED in
// Win32) without creating an entry.
TEST_F(LinksReparseTest, HardLinkOnDirectoryFailsAccessDenied) {
  REQUIRE_FS_CAPABILITY(FsCapability::kHardLinks);

  const std::wstring dir = TestPath(L"hl_target_dir");
  const std::wstring link = TestPath(L"hl_dir_link");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir.c_str(), nullptr));

  EXPECT_WIN32_ERROR(::CreateHardLinkW(link.c_str(), dir.c_str(), nullptr),
                     ERROR_ACCESS_DENIED);
  EXPECT_TRUE(helpers::CheckFileNotFound(link));

  auto dir_h = core::CreateWin32File(dir, FILE_WRITE_ATTRIBUTES | SYNCHRONIZE,
                                     core::kShareAll, OPEN_EXISTING,
                                     FILE_FLAG_BACKUP_SEMANTICS);
  ASSERT_WIN32_OK(dir_h);
  auto parent_h = core::CreateWin32File(
      TempDir().Path(), FILE_ADD_FILE | SYNCHRONIZE, core::kShareAll,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  ASSERT_WIN32_OK(parent_h);
  auto nt_link = core::SetLinkInfo(dir_h.value->get(), L"hl_dir_link",
                                   parent_h.value->get(),
                                   /*replace_if_exists=*/false);
  EXPECT_NT_STATUS(nt_link.status, STATUS_FILE_IS_A_DIRECTORY);
  EXPECT_TRUE(helpers::CheckFileNotFound(link));
}

// Spec: Win32 FindFirstFileNameW / FindNextFileNameW — hard-link
// enumeration returns all volume-relative link paths matching NumberOfLinks.
TEST_F(LinksReparseTest, HardLinkFileNameEnumeration) {
  REQUIRE_FS_CAPABILITY(FsCapability::kHardLinks);

  const std::wstring sub = TestPath(L"sub");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(sub.c_str(), nullptr));

  const std::wstring link_a = TestPath(L"enum_a.dat");
  const std::wstring link_b = TestPath(L"enum_b.dat");
  const std::wstring link_c = sub + L"\\enum_c.dat";

  ASSERT_WIN32_OK(core::WriteFileContents(link_a, "enum-links"));
  ASSERT_WIN32_TRUE(::CreateHardLinkW(link_b.c_str(), link_a.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateHardLinkW(link_c.c_str(), link_a.c_str(), nullptr));

  auto h = core::CreateWin32File(link_a, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                 core::kShareAll, OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h);
  auto std_info = core::QueryStandardInfo(h.value->get());
  ASSERT_NT_SUCCESS(std_info.status);
  ASSERT_TRUE(std_info.value.has_value());
  EXPECT_EQ(std_info.value->number_of_links, ULONG{3});

  auto links = EnumerateHardLinks(link_a);
  ASSERT_WIN32_OK(links);
  EXPECT_EQ(links.value->size(),
            static_cast<size_t>(std_info.value->number_of_links));

  std::vector<std::wstring> rel_links;
  ASSERT_TRUE(ExtractTempRelativePaths(*links.value, TempDir().Path(),
                                       TempDir().Basename(), &rel_links));
  EXPECT_MULTISET_EQ(rel_links,
                     (std::vector<std::wstring>{L"enum_a.dat", L"enum_b.dat",
                                                L"sub\\enum_c.dat"}));
}

// Spec: [MS-FSCC] 2.1.2.4 & Win32 Symbolic Links — normal opens follow file
// symlinks while FILE_FLAG_OPEN_REPARSE_POINT opens the reparse point.
TEST_F(LinksReparseTest, FileSymlinkFollowAndOpenReparsePoint) {
  REQUIRE_FS_CAPABILITY(FsCapability::kReparsePoints);
  REQUIRE_SYMLINK_CREATION();

  const std::wstring target = TestPath(L"sym_file_target.dat");
  const std::wstring link = TestPath(L"sym_file_link.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(target, "sym-target-bytes"));

  auto target_info = core::QueryInfoByPath(target);
  ASSERT_WIN32_OK(target_info);
  const uint64_t target_index = core::FileIndexOf(*target_info.value);

  auto created =
      core::CreateSymlink(link, target, /*is_directory=*/false, Os().build);
  ASSERT_WIN32_OK(created);

  // Normal open follows symlink to target.
  {
    auto followed = core::CreateWin32File(link, GENERIC_READ, core::kShareAll,
                                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(followed);
    auto followed_info = core::GetByHandleInfo(followed.value->get());
    ASSERT_WIN32_OK(followed_info);
    EXPECT_EQ(core::FileIndexOf(*followed_info.value), target_index);
    auto data = core::ReadAllBytes(followed.value->get());
    ASSERT_WIN32_OK(data);
    EXPECT_EQ(*data.value, "sym-target-bytes");
  }

  // Opening with FILE_FLAG_OPEN_REPARSE_POINT opens the link itself.
  uint64_t rp_index = 0;
  EXPECT_TRUE(CheckReparsePointTag(link, /*is_directory=*/false,
                                   IO_REPARSE_TAG_SYMLINK, &rp_index));
  EXPECT_NE(rp_index, target_index);
  std::wstring expected_sub;
  std::wstring expected_print;
  ExpectedAbsoluteReparseNames(target, &expected_sub, &expected_print);
  EXPECT_TRUE(CheckSymlinkReparseData(link, /*is_directory=*/false,
                                      /*expected_flags=*/0UL, expected_sub,
                                      expected_print));

  // Deleting symlink leaves target intact.
  ASSERT_WIN32_TRUE(::DeleteFileW(link.c_str()));
  EXPECT_TRUE(helpers::CheckFileNotFound(link));
  EXPECT_TRUE(helpers::CheckFileContents(target, "sym-target-bytes"));
}

// Spec: [MS-FSCC] 2.1.2.4 & Win32 Symbolic Links — directory symlinks
// traverse to target children and RemoveDirectoryW removes only the link.
TEST_F(LinksReparseTest, DirectorySymlinkFollowAndRemove) {
  REQUIRE_FS_CAPABILITY(FsCapability::kReparsePoints);
  REQUIRE_SYMLINK_CREATION();

  const std::wstring target_dir = TestPath(L"sym_target_dir");
  const std::wstring child = target_dir + L"\\child.dat";
  const std::wstring link_dir = TestPath(L"sym_link_dir");

  ASSERT_WIN32_TRUE(::CreateDirectoryW(target_dir.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(child, "inside-dir-symlink"));
  auto target_info =
      core::QueryInfoByPath(target_dir, /*backup_semantics=*/true);
  ASSERT_WIN32_OK(target_info);
  const uint64_t target_index = core::FileIndexOf(*target_info.value);

  auto created = core::CreateSymlink(link_dir, target_dir,
                                     /*is_directory=*/true, Os().build);
  ASSERT_WIN32_OK(created);

  const DWORD link_attrs = ::GetFileAttributesW(link_dir.c_str());
  ASSERT_NE(link_attrs, INVALID_FILE_ATTRIBUTES);
  EXPECT_NE(link_attrs & FILE_ATTRIBUTE_DIRECTORY, DWORD{0});
  EXPECT_NE(link_attrs & FILE_ATTRIBUTE_REPARSE_POINT, DWORD{0});

  uint64_t rp_index = 0;
  EXPECT_TRUE(CheckReparsePointTag(link_dir, /*is_directory=*/true,
                                   IO_REPARSE_TAG_SYMLINK, &rp_index));
  EXPECT_NE(rp_index, target_index);
  std::wstring expected_sub;
  std::wstring expected_print;
  ExpectedAbsoluteReparseNames(target_dir, &expected_sub, &expected_print);
  EXPECT_TRUE(CheckSymlinkReparseData(link_dir, /*is_directory=*/true,
                                      /*expected_flags=*/0UL, expected_sub,
                                      expected_print));

  EXPECT_TRUE(helpers::CheckFileContents(link_dir + L"\\child.dat",
                                         "inside-dir-symlink"));

  // RemoveDirectoryW removes the symlink only, leaving target dir and children.
  ASSERT_WIN32_TRUE(::RemoveDirectoryW(link_dir.c_str()));
  EXPECT_TRUE(helpers::CheckFileNotFound(link_dir));
  EXPECT_TRUE(helpers::CheckFileContents(child, "inside-dir-symlink"));
}

// Spec: [MS-FSCC] 2.1.2.4 Symbolic Link — relative symlinks record
// SYMLINK_FLAG_RELATIVE and resolve paths relative to the link directory.
TEST_F(LinksReparseTest, RelativeSymlinkResolution) {
  REQUIRE_FS_CAPABILITY(FsCapability::kReparsePoints);
  REQUIRE_SYMLINK_CREATION();

  const std::wstring target = TestPath(L"rel_target.dat");
  const std::wstring sub = TestPath(L"rel_sub");
  const std::wstring link = sub + L"\\rel_link.dat";

  ASSERT_WIN32_OK(core::WriteFileContents(target, "relative-symlink-payload"));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(sub.c_str(), nullptr));

  auto created = core::CreateSymlink(link, L"..\\rel_target.dat",
                                     /*is_directory=*/false, Os().build);
  ASSERT_WIN32_OK(created);

  // Verify the reparse buffer records kSymlinkFlagRelative and target strings.
  EXPECT_TRUE(CheckSymlinkReparseData(
      link, /*is_directory=*/false, nt::kSymlinkFlagRelative,
      L"..\\rel_target.dat", L"..\\rel_target.dat"));
  EXPECT_TRUE(CheckPathFinalPathEndsWith(
      link, L"\\" + TempDir().Basename() + L"\\rel_target.dat"));
  EXPECT_TRUE(helpers::CheckFileContents(link, "relative-symlink-payload"));

  // Relative directory symlink resolution.
  const std::wstring target_dir = TestPath(L"rel_target_dir");
  const std::wstring dir_child = target_dir + L"\\child.dat";
  const std::wstring dir_link = sub + L"\\rel_dir_link";
  ASSERT_WIN32_TRUE(::CreateDirectoryW(target_dir.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(dir_child, "relative-dir-payload"));
  ASSERT_WIN32_OK(core::CreateSymlink(dir_link, L"..\\rel_target_dir",
                                      /*is_directory=*/true, Os().build));
  EXPECT_TRUE(CheckSymlinkReparseData(
      dir_link, /*is_directory=*/true, nt::kSymlinkFlagRelative,
      L"..\\rel_target_dir", L"..\\rel_target_dir"));
  EXPECT_TRUE(helpers::CheckFileContents(dir_link + L"\\child.dat",
                                         "relative-dir-payload"));
  auto dir_followed =
      core::CreateWin32File(dir_link, FILE_READ_ATTRIBUTES, core::kShareAll,
                            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  ASSERT_WIN32_OK(dir_followed);
  EXPECT_TRUE(CheckFinalPathEndsWith(
      dir_followed.value->get(),
      L"\\" + TempDir().Basename() + L"\\rel_target_dir"));
}

// Spec: [MS-FSCC] 2.1.2.4 & Win32 Reparse Points — broken symlinks fail
// normal opens while FILE_FLAG_OPEN_REPARSE_POINT and DeleteFileW succeed.
TEST_F(LinksReparseTest, BrokenSymlinkOpenFailsAndOpenReparsePointSucceeds) {
  REQUIRE_FS_CAPABILITY(FsCapability::kReparsePoints);
  REQUIRE_SYMLINK_CREATION();

  const std::wstring target = TestPath(L"broken_target.dat");
  const std::wstring link = TestPath(L"broken_link.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(target, "soon-deleted"));

  auto created =
      core::CreateSymlink(link, target, /*is_directory=*/false, Os().build);
  ASSERT_WIN32_OK(created);

  ASSERT_WIN32_TRUE(::DeleteFileW(target.c_str()));

  // Normal open fails ERROR_FILE_NOT_FOUND.
  auto normal = core::CreateWin32File(link, GENERIC_READ, core::kShareAll,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(normal);
  EXPECT_WIN32_ERROR_CODE(normal.error, ERROR_FILE_NOT_FOUND);

  // FILE_FLAG_OPEN_REPARSE_POINT and FSCTL_GET_REPARSE_POINT still succeed.
  EXPECT_TRUE(CheckReparsePointTag(link, /*is_directory=*/false,
                                   IO_REPARSE_TAG_SYMLINK));

  // DeleteFileW removes the broken symlink cleanly.
  ASSERT_WIN32_TRUE(::DeleteFileW(link.c_str()));
  EXPECT_TRUE(helpers::CheckFileNotFound(link));
}

// Spec: [MS-FSCC] 2.1.2.5 Mount Point — directory junctions store
// IO_REPARSE_TAG_MOUNT_POINT, traverse to target, and remove independently.
TEST_F(LinksReparseTest, DirectoryJunctionCreateFollowAndRemove) {
  REQUIRE_FS_CAPABILITY(FsCapability::kReparsePoints);
  REQUIRE_LOCAL_VOLUME();

  const std::wstring target_dir = TestPath(L"junc_target");
  const std::wstring child = target_dir + L"\\child.dat";
  const std::wstring junction_dir = TestPath(L"junc_mount");

  ASSERT_WIN32_TRUE(::CreateDirectoryW(target_dir.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(child, "junction-payload"));

  auto created = core::CreateDirectoryJunction(junction_dir, target_dir);
  ASSERT_WIN32_OK(created);

  EXPECT_TRUE(CheckReparsePointTag(junction_dir, /*is_directory=*/true,
                                   IO_REPARSE_TAG_MOUNT_POINT));
  EXPECT_TRUE(helpers::CheckFileContents(junction_dir + L"\\child.dat",
                                         "junction-payload"));

  ASSERT_WIN32_TRUE(::RemoveDirectoryW(junction_dir.c_str()));
  EXPECT_TRUE(helpers::CheckFileNotFound(junction_dir));
  EXPECT_TRUE(helpers::CheckFileContents(child, "junction-payload"));
}

// Spec: [MS-FSA] 2.1.5.10 & [MS-FSCC] 2.3 — FSCTL_GET_REPARSE_POINT reads
// mount-point payloads and FSCTL_DELETE_REPARSE_POINT clears reparse state.
TEST_F(LinksReparseTest, GetAndDeleteReparsePointFsctl) {
  REQUIRE_FS_CAPABILITY(FsCapability::kReparsePoints);
  REQUIRE_LOCAL_VOLUME();

  const std::wstring target_dir = TestPath(L"fsctl_rp_target");
  const std::wstring junc_dir = TestPath(L"fsctl_rp_junc");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(target_dir.c_str(), nullptr));

  auto created = core::CreateDirectoryJunction(junc_dir, target_dir);
  ASSERT_WIN32_OK(created);

  const DWORD attrs_before = ::GetFileAttributesW(junc_dir.c_str());
  ASSERT_NE(attrs_before, INVALID_FILE_ATTRIBUTES);
  EXPECT_NE(attrs_before & FILE_ATTRIBUTE_REPARSE_POINT, DWORD{0});

  auto h = OpenReparsePointHandle(junc_dir, GENERIC_READ | GENERIC_WRITE,
                                  /*is_directory=*/true);
  ASSERT_WIN32_OK(h);

  // FSCTL_GET_REPARSE_POINT returns matching tag, length, substitute name, and
  // print name.
  std::wstring expected_sub;
  std::wstring expected_print;
  ExpectedAbsoluteReparseNames(target_dir, &expected_sub, &expected_print);
  EXPECT_TRUE(
      CheckMountPointReparseData(h.value->get(), expected_sub, expected_print));

  // FSCTL_DELETE_REPARSE_POINT clears FILE_ATTRIBUTE_REPARSE_POINT, leaving a
  // normal empty directory, and persists across close and reopen.
  auto del_res =
      core::DeleteReparsePoint(h.value->get(), IO_REPARSE_TAG_MOUNT_POINT);
  ASSERT_WIN32_OK(del_res);
  EXPECT_TRUE(CheckNoReparsePoint(h.value->get()));
  auto info_after = core::GetByHandleInfo(h.value->get());
  ASSERT_WIN32_OK(info_after);
  EXPECT_NE(info_after.value->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY,
            DWORD{0});

  h.value->reset();
  auto reopened = OpenReparsePointHandle(junc_dir, FILE_READ_ATTRIBUTES,
                                         /*is_directory=*/true);
  ASSERT_WIN32_OK(reopened);
  EXPECT_TRUE(CheckNoReparsePoint(reopened.value->get()));
  auto reopened_info = core::GetByHandleInfo(reopened.value->get());
  ASSERT_WIN32_OK(reopened_info);
  EXPECT_NE(reopened_info.value->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY,
            DWORD{0});
  reopened.value->reset();
  EXPECT_WIN32_TRUE(::RemoveDirectoryW(junc_dir.c_str()));
}

// Spec: Win32 FindFirstFileW / WIN32_FIND_DATAW — directory enumeration
// reports FILE_ATTRIBUTE_REPARSE_POINT and IO_REPARSE_TAG_MOUNT_POINT in
// dwReserved0 for directory junctions while plain directories omit the flag.
TEST_F(LinksReparseTest, FindFilesReportsReparseTagInReserved0) {
  REQUIRE_FS_CAPABILITY(FsCapability::kReparsePoints);
  REQUIRE_LOCAL_VOLUME();

  const std::wstring target_dir = TestPath(L"find_rp_target_dir");
  const std::wstring junc_dir = TestPath(L"find_rp_junc");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(target_dir.c_str(), nullptr));
  auto junc_res = core::CreateDirectoryJunction(junc_dir, target_dir);
  ASSERT_WIN32_OK(junc_res);

  auto entries = CollectFindEntryInfos(TempDir().Path());
  ASSERT_WIN32_OK(entries);

  const auto junc_it = entries.value->find(L"find_rp_junc");
  ASSERT_NE(junc_it, entries.value->end());
  EXPECT_NE(junc_it->second.attributes & FILE_ATTRIBUTE_REPARSE_POINT,
            DWORD{0});
  EXPECT_EQ(junc_it->second.reserved0, DWORD{IO_REPARSE_TAG_MOUNT_POINT});

  const auto dir_it = entries.value->find(L"find_rp_target_dir");
  ASSERT_NE(dir_it, entries.value->end());
  EXPECT_EQ(dir_it->second.attributes & FILE_ATTRIBUTE_REPARSE_POINT, DWORD{0});
}

// Spec: Win32 FindFirstFileW / WIN32_FIND_DATAW — directory enumeration
// reports FILE_ATTRIBUTE_REPARSE_POINT and IO_REPARSE_TAG_SYMLINK in
// dwReserved0 for both file and directory symbolic links.
TEST_F(LinksReparseTest, FindFilesReportsSymlinkReparseTagInReserved0) {
  REQUIRE_FS_CAPABILITY(FsCapability::kReparsePoints);
  REQUIRE_SYMLINK_CREATION();

  const std::wstring target_file = TestPath(L"find_sym_target.dat");
  const std::wstring target_dir = TestPath(L"find_sym_target_dir");
  const std::wstring sym_file = TestPath(L"find_sym_file.dat");
  const std::wstring sym_dir = TestPath(L"find_sym_dir");
  ASSERT_WIN32_OK(core::WriteFileContents(target_file, "sym"));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(target_dir.c_str(), nullptr));

  auto sym_file_res = core::CreateSymlink(sym_file, target_file,
                                          /*is_directory=*/false, Os().build);
  ASSERT_WIN32_OK(sym_file_res);
  auto sym_dir_res = core::CreateSymlink(sym_dir, target_dir,
                                         /*is_directory=*/true, Os().build);
  ASSERT_WIN32_OK(sym_dir_res);

  auto entries = CollectFindEntryInfos(TempDir().Path());
  ASSERT_WIN32_OK(entries);

  const auto file_it = entries.value->find(L"find_sym_file.dat");
  ASSERT_NE(file_it, entries.value->end());
  EXPECT_NE(file_it->second.attributes & FILE_ATTRIBUTE_REPARSE_POINT,
            DWORD{0});
  EXPECT_EQ(file_it->second.attributes & FILE_ATTRIBUTE_DIRECTORY, DWORD{0});
  EXPECT_EQ(file_it->second.reserved0, DWORD{IO_REPARSE_TAG_SYMLINK});

  const auto dir_it = entries.value->find(L"find_sym_dir");
  ASSERT_NE(dir_it, entries.value->end());
  EXPECT_NE(dir_it->second.attributes & FILE_ATTRIBUTE_REPARSE_POINT, DWORD{0});
  EXPECT_NE(dir_it->second.attributes & FILE_ATTRIBUTE_DIRECTORY, DWORD{0});
  EXPECT_EQ(dir_it->second.reserved0, DWORD{IO_REPARSE_TAG_SYMLINK});

  const auto plain_it = entries.value->find(L"find_sym_target.dat");
  ASSERT_NE(plain_it, entries.value->end());
  EXPECT_EQ(plain_it->second.attributes & FILE_ATTRIBUTE_REPARSE_POINT,
            DWORD{0});
}

// Spec: [MS-FSCC] 2.1.2.3 REPARSE_GUID_DATA_BUFFER — non-Microsoft custom
// GUID reparse tags round-trip byte-for-byte and fail unhandled opens.
TEST_F(LinksReparseTest, CustomApplicationReparseTagRoundTrip) {
  REQUIRE_FS_CAPABILITY(FsCapability::kReparsePoints);
  REQUIRE_LOCAL_VOLUME();

  // Valid non-Microsoft application reparse tag: bit 31 (Microsoft) = 0,
  // reserved bits 30 and 27..16 = 0, non-zero low 16 bits.
  constexpr ULONG kCustomTag = 0x00000A5AUL;
  EXPECT_FALSE(IsReparseTagMicrosoft(kCustomTag) != 0);

  constexpr GUID kCustomGuid = {
      0x4e746673UL,
      0x4673U,
      0x5465U,
      {0x73, 0x74, 0x52, 0x65, 0x70, 0x61, 0x72, 0x73}};
  constexpr uint8_t kPayload[16] = {0x10, 0x21, 0x32, 0x43, 0x54, 0x65,
                                    0x76, 0x87, 0x98, 0xA9, 0xBA, 0xCB,
                                    0xDC, 0xED, 0xFE, 0x0F};

  const std::wstring path = TestPath(L"custom_reparse.dat");
  ASSERT_WIN32_OK(helpers::CreateEmptyFileResult(path));

  auto h = OpenReparsePointHandle(path, GENERIC_READ | GENERIC_WRITE,
                                  /*is_directory=*/false);
  ASSERT_WIN32_OK(h);

  auto set_res = SetCustomReparsePoint(h.value->get(), kCustomTag, kCustomGuid,
                                       kPayload, sizeof(kPayload));
  ASSERT_WIN32_OK(set_res);

  auto info = core::GetByHandleInfo(h.value->get());
  ASSERT_WIN32_OK(info);
  EXPECT_NE(info.value->dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT,
            DWORD{0});

  // Read back on the same handle and after close/reopen to verify persistence.
  EXPECT_TRUE(CheckCustomReparsePoint(h.value->get(), kCustomTag, kCustomGuid,
                                      kPayload, sizeof(kPayload)));
  h.value->reset();
  h = OpenReparsePointHandle(path, GENERIC_READ | GENERIC_WRITE,
                             /*is_directory=*/false);
  ASSERT_WIN32_OK(h);
  EXPECT_TRUE(CheckCustomReparsePoint(h.value->get(), kCustomTag, kCustomGuid,
                                      kPayload, sizeof(kPayload)));

  // Opening without FILE_FLAG_OPEN_REPARSE_POINT fails because no filter
  // handles the custom tag.
  auto unhandled = core::CreateWin32File(path, GENERIC_READ, core::kShareAll,
                                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(unhandled);
  EXPECT_WIN32_ERROR_CODE(unhandled.error, ERROR_CANT_ACCESS_FILE);

  // Delete the custom reparse point and verify removal persists across reopen.
  auto del = core::DeleteReparsePoint(h.value->get(), kCustomTag, &kCustomGuid);
  ASSERT_WIN32_OK(del);
  EXPECT_TRUE(CheckNoReparsePoint(h.value->get()));
  h.value->reset();

  auto normal = core::CreateWin32File(path, GENERIC_READ, core::kShareAll,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(normal);
  EXPECT_TRUE(CheckNoReparsePoint(normal.value->get()));
}

// Spec: [MS-FSA] 2.1.5.15.7 & Win32 CreateHardLinkW — creating a hard link to
// a FILE_ATTRIBUTE_READONLY target succeeds and preserves shared attributes.
TEST_F(LinksReparseTest, HardLinkOnReadOnlyFile) {
  REQUIRE_FS_CAPABILITY(FsCapability::kHardLinks);

  const std::wstring link_a = TestPath(L"ro_hl_a.dat");
  const std::wstring link_b = TestPath(L"ro_hl_b.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(link_a, "readonly-hardlink"));
  ASSERT_WIN32_TRUE(
      ::SetFileAttributesW(link_a.c_str(), FILE_ATTRIBUTE_READONLY));

  // CreateHardLinkW succeeds even when the target file is READONLY.
  ASSERT_WIN32_TRUE(::CreateHardLinkW(link_b.c_str(), link_a.c_str(), nullptr));
  auto info_a = core::QueryInfoByPath(link_a);
  auto info_b = core::QueryInfoByPath(link_b);
  ASSERT_WIN32_OK(info_a);
  ASSERT_WIN32_OK(info_b);
  EXPECT_EQ(core::FileIndexOf(*info_a.value), core::FileIndexOf(*info_b.value));
  EXPECT_EQ(info_b.value->nNumberOfLinks, DWORD{2});
  EXPECT_NE(info_b.value->dwFileAttributes & FILE_ATTRIBUTE_READONLY, DWORD{0});

  ASSERT_WIN32_TRUE(
      ::SetFileAttributesW(link_a.c_str(), FILE_ATTRIBUTE_NORMAL));
}

// Spec: [MS-FSA] 2.1.5.15.7 & Win32 File Streams — all hard links to the same
// file share alternate data streams for reads, writes, and stream deletion.
TEST_F(LinksReparseTest, HardLinkSharesAlternateDataStreams) {
  REQUIRE_FS_CAPABILITY(FsCapability::kHardLinks);
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring link_a = TestPath(L"ads_hl_a.dat");
  const std::wstring link_b = TestPath(L"ads_hl_b.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(link_a, "ads-hardlink-base"));
  ASSERT_WIN32_TRUE(::CreateHardLinkW(link_b.c_str(), link_a.c_str(), nullptr));

  ASSERT_WIN32_OK(core::WriteFileContents(link_a + L":ads", "shared-ads-v1"));
  EXPECT_TRUE(helpers::CheckFileContents(link_b + L":ads", "shared-ads-v1"));

  ASSERT_WIN32_OK(core::WriteFileContents(link_b + L":ads", "shared-ads-v2"));
  EXPECT_TRUE(helpers::CheckFileContents(link_a + L":ads", "shared-ads-v2"));

  ASSERT_WIN32_TRUE(::DeleteFileW((link_a + L":ads").c_str()));
  auto gone_b = core::ReadFileContents(link_b + L":ads");
  EXPECT_FALSE(gone_b);
  EXPECT_WIN32_ERROR_CODE(gone_b.error, ERROR_FILE_NOT_FOUND);
}

// Spec: [MS-FSA] 2.1.5.15.7 & Win32 CreateHardLinkW — creating a hard link
// over an existing file fails ERROR_ALREADY_EXISTS and leaves it untouched.
TEST_F(LinksReparseTest, HardLinkOverExistingFileFailsAlreadyExists) {
  REQUIRE_FS_CAPABILITY(FsCapability::kHardLinks);

  const std::wstring src = TestPath(L"hl_src.dat");
  const std::wstring dst = TestPath(L"hl_existing_dst.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(src, "source-bytes"));
  ASSERT_WIN32_OK(core::WriteFileContents(dst, "existing-dst-bytes"));

  auto src_info = core::QueryInfoByPath(src);
  auto dst_info = core::QueryInfoByPath(dst);
  ASSERT_WIN32_OK(src_info);
  ASSERT_WIN32_OK(dst_info);
  const uint64_t src_index = core::FileIndexOf(*src_info.value);
  const uint64_t dst_index = core::FileIndexOf(*dst_info.value);
  EXPECT_NE(src_index, dst_index);

  EXPECT_WIN32_ERROR(::CreateHardLinkW(dst.c_str(), src.c_str(), nullptr),
                     ERROR_ALREADY_EXISTS);

  // Neither file was relinked: both keep their own FileIndex, a link count of
  // one, and their original contents.
  EXPECT_TRUE(CheckLinkFileIndexAndCount(src, src_index, DWORD{1}));
  EXPECT_TRUE(CheckLinkFileIndexAndCount(dst, dst_index, DWORD{1}));
  EXPECT_TRUE(helpers::CheckFileContents(dst, "existing-dst-bytes"));
}

// Spec: WDK FileLinkInformationEx — on Windows 10 1903+ a link request with
// FILE_LINK_REPLACE_IF_EXISTS | FILE_LINK_POSIX_SEMANTICS atomically replaces
// an existing target even while another handle holds that target open.
TEST_F(LinksReparseTest, LinkInfoExPosixReplacesOpenTarget) {
  REQUIRE_FS_CAPABILITY(FsCapability::kHardLinks);
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1903);

  const std::wstring src = TestPath(L"hl_src.dat");
  const std::wstring dst = TestPath(L"hl_existing_dst.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(src, "source-bytes"));
  ASSERT_WIN32_OK(core::WriteFileContents(dst, "existing-dst-bytes"));

  auto src_info = core::QueryInfoByPath(src);
  ASSERT_WIN32_OK(src_info);
  const uint64_t src_index = core::FileIndexOf(*src_info.value);

  auto h_old_dst = core::CreateWin32File(dst, GENERIC_READ, core::kShareAll,
                                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_old_dst);

  auto dir_h = core::CreateWin32File(
      TempDir().Path(), FILE_ADD_FILE | SYNCHRONIZE, core::kShareAll,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  ASSERT_WIN32_OK(dir_h);

  auto src_h = core::CreateWin32File(src, FILE_WRITE_ATTRIBUTES | SYNCHRONIZE,
                                     core::kShareAll, OPEN_EXISTING,
                                     FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(src_h);

  auto link_ex = core::SetLinkInfoEx(
      src_h.value->get(), L"hl_existing_dst.dat", dir_h.value->get(),
      nt::kFileLinkReplaceIfExists | nt::kFileLinkPosixSemantics);
  ASSERT_NT_SUCCESS(link_ex.status);

  // While h_old_dst stays open, dst now resolves to src (same FileIndex) and
  // both dst and src report 2 links, while h_old_dst is unlinked (0 links,
  // delete-pending) and continues reading the replaced file.
  EXPECT_TRUE(CheckLinkFileIndexAndCount(dst, src_index, DWORD{2}));
  EXPECT_TRUE(CheckLinkFileIndexAndCount(src, src_index, DWORD{2}));
  EXPECT_TRUE(helpers::CheckFileContents(dst, "source-bytes"));

  auto old_std = core::QueryStandardInfo(h_old_dst.value->get());
  ASSERT_NT_STATUS(old_std.status, STATUS_SUCCESS);
  ASSERT_TRUE(old_std.value.has_value());
  EXPECT_EQ(old_std.value->number_of_links, ULONG{0});
  EXPECT_NE(old_std.value->delete_pending, BOOLEAN{FALSE});

  auto old_data = core::ReadAllBytes(h_old_dst.value->get());
  ASSERT_WIN32_OK(old_data);
  EXPECT_EQ(*old_data.value, "existing-dst-bytes");

  // Closing h_old_dst leaves dst intact and still linked to src.
  h_old_dst.value->reset();
  EXPECT_TRUE(CheckLinkFileIndexAndCount(dst, src_index, DWORD{2}));
  EXPECT_TRUE(helpers::CheckFileContents(dst, "source-bytes"));
}

// Spec: Win32 CreateHardLinkW — NTFS allows at most 1023 additional hard links
// per file (1024 names in total); creating one more fails ERROR_TOO_MANY_LINKS
// without creating a directory entry.
TEST_F(LinksReparseTest, HardLinkCountLimitFailsTooManyLinks) {
  REQUIRE_FS_CAPABILITY(FsCapability::kHardLinks);

  const std::wstring dir = TestPath(L"many_links");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir.c_str(), nullptr));
  const std::wstring base = dir + L"\\link_0.dat";
  ASSERT_WIN32_OK(core::WriteFileContents(base, "link-limit"));

  auto base_info = core::QueryInfoByPath(base);
  ASSERT_WIN32_OK(base_info);
  const uint64_t base_index = core::FileIndexOf(*base_info.value);

  for (DWORD i = 1; i < kMaxLinksPerFile; ++i) {
    const std::wstring link = dir + L"\\link_" + std::to_wstring(i) + L".dat";
    ASSERT_WIN32_TRUE(::CreateHardLinkW(link.c_str(), base.c_str(), nullptr))
        << "while creating additional hard link #" << i;
  }
  EXPECT_TRUE(CheckLinkFileIndexAndCount(base, base_index, kMaxLinksPerFile));

  const std::wstring overflow = dir + L"\\link_overflow.dat";
  EXPECT_WIN32_ERROR(::CreateHardLinkW(overflow.c_str(), base.c_str(), nullptr),
                     ERROR_TOO_MANY_LINKS);
  EXPECT_TRUE(helpers::CheckFileNotFound(overflow));
  EXPECT_TRUE(CheckLinkFileIndexAndCount(base, base_index, kMaxLinksPerFile));
}

// Spec: [MS-FSA] 2.1.5.15.12 & 2.1.5.15.7 — renaming one hard link updates
// only that directory entry while preserving FileIndex and sibling links.
TEST_F(LinksReparseTest, HardLinkRenameOneLinkPreservesOtherLinks) {
  REQUIRE_FS_CAPABILITY(FsCapability::kHardLinks);

  const std::wstring link_a = TestPath(L"hl_ren_a.dat");
  const std::wstring link_b = TestPath(L"hl_ren_b.dat");
  const std::wstring link_a2 = TestPath(L"hl_ren_a_moved.dat");

  ASSERT_WIN32_OK(core::WriteFileContents(link_a, "rename-one-link"));
  ASSERT_WIN32_TRUE(::CreateHardLinkW(link_b.c_str(), link_a.c_str(), nullptr));
  auto orig_info = core::QueryInfoByPath(link_a);
  ASSERT_WIN32_OK(orig_info);
  const uint64_t expected_index = core::FileIndexOf(*orig_info.value);

  ASSERT_WIN32_TRUE(::MoveFileExW(link_a.c_str(), link_a2.c_str(), 0));
  EXPECT_TRUE(helpers::CheckFileNotFound(link_a));

  EXPECT_TRUE(CheckLinkFileIndexAndCount(link_a2, expected_index, DWORD{2}));
  EXPECT_TRUE(CheckLinkFileIndexAndCount(link_b, expected_index, DWORD{2}));

  auto links = EnumerateHardLinks(link_b);
  ASSERT_WIN32_OK(links);
  std::vector<std::wstring> rel_links;
  ASSERT_TRUE(ExtractTempRelativePaths(*links.value, TempDir().Path(),
                                       TempDir().Basename(), &rel_links));
  EXPECT_MULTISET_EQ(rel_links, (std::vector<std::wstring>{
                                    L"hl_ren_a_moved.dat", L"hl_ren_b.dat"}));
}

// Spec: Win32 Symbolic Links — cyclic symbolic links fail normal opens with
// ERROR_CANT_RESOLVE_FILENAME while open-reparse-point and delete succeed.
TEST_F(LinksReparseTest, SymlinkLoopDetectedAsCantResolveFilename) {
  REQUIRE_FS_CAPABILITY(FsCapability::kReparsePoints);
  REQUIRE_SYMLINK_CREATION();

  const std::wstring link_a = TestPath(L"loop_a.dat");
  const std::wstring link_b = TestPath(L"loop_b.dat");

  ASSERT_WIN32_OK(core::CreateSymlink(link_a, L"loop_b.dat",
                                      /*is_directory=*/false, Os().build));
  ASSERT_WIN32_OK(core::CreateSymlink(link_b, L"loop_a.dat",
                                      /*is_directory=*/false, Os().build));

  // Following the loop fails with ERROR_CANT_RESOLVE_FILENAME.
  auto followed = core::CreateWin32File(link_a, GENERIC_READ, core::kShareAll,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(followed);
  EXPECT_WIN32_ERROR_CODE(followed.error, ERROR_CANT_RESOLVE_FILENAME);

  // Opening with FILE_FLAG_OPEN_REPARSE_POINT and DeleteFileW both succeed.
  EXPECT_TRUE(CheckReparsePointTag(link_a, /*is_directory=*/false,
                                   IO_REPARSE_TAG_SYMLINK));

  EXPECT_WIN32_TRUE(::DeleteFileW(link_a.c_str()));
  EXPECT_WIN32_TRUE(::DeleteFileW(link_b.c_str()));
}

// Spec: [MS-FSA] 2.1.5.15.12 & Win32 Symbolic Links — moving a symlink
// moves the link itself and symlink attributes stay independent of target.
TEST_F(LinksReparseTest,
       RenameSymlinkRenamesLinkNotTargetAndIndependentMetadata) {
  REQUIRE_FS_CAPABILITY(FsCapability::kReparsePoints);
  REQUIRE_SYMLINK_CREATION();

  const std::wstring target = TestPath(L"sym_ren_target.dat");
  const std::wstring link1 = TestPath(L"sym_ren_1.dat");
  const std::wstring link2 = TestPath(L"sym_ren_2.dat");

  ASSERT_WIN32_OK(core::WriteFileContents(target, "target-stays-put"));
  auto target_info = core::QueryInfoByPath(target);
  ASSERT_WIN32_OK(target_info);
  const uint64_t target_index = core::FileIndexOf(*target_info.value);

  ASSERT_WIN32_OK(core::CreateSymlink(link1, L"sym_ren_target.dat",
                                      /*is_directory=*/false, Os().build));

  // MoveFileExW moves the symlink itself without moving or renaming the target.
  ASSERT_WIN32_TRUE(::MoveFileExW(link1.c_str(), link2.c_str(), 0));
  EXPECT_TRUE(helpers::CheckFileNotFound(link1));
  EXPECT_TRUE(CheckLinkFileIndexAndCount(target, target_index, DWORD{1}));

  // Symlink metadata (e.g. FILE_ATTRIBUTE_HIDDEN) is independent of target.
  {
    auto rp_h = OpenReparsePointHandle(
        link2, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
        /*is_directory=*/false);
    ASSERT_WIN32_OK(rp_h);
    auto rp_info = core::GetByHandleInfo(rp_h.value->get());
    ASSERT_WIN32_OK(rp_info);
    EXPECT_NE(rp_info.value->dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT,
              DWORD{0});
    EXPECT_NE(core::FileIndexOf(*rp_info.value), target_index);

    nt::FileBasicInfo basic{};
    basic.file_attributes =
        rp_info.value->dwFileAttributes | FILE_ATTRIBUTE_HIDDEN;
    ASSERT_NT_SUCCESS(core::SetBasicInfo(rp_h.value->get(), basic).status);

    const DWORD link2_attrs = ::GetFileAttributesW(link2.c_str());
    const DWORD target_attrs = ::GetFileAttributesW(target.c_str());
    ASSERT_NE(link2_attrs, INVALID_FILE_ATTRIBUTES);
    ASSERT_NE(target_attrs, INVALID_FILE_ATTRIBUTES);
    EXPECT_NE(link2_attrs & FILE_ATTRIBUTE_HIDDEN, DWORD{0});
    EXPECT_EQ(target_attrs & FILE_ATTRIBUTE_HIDDEN, DWORD{0});

    // Clear HIDDEN on link2 (FILE_ATTRIBUTE_NORMAL never passes 0, which
    // FileBasicInformation treats as "no attribute change") while retaining
    // FILE_ATTRIBUTE_REPARSE_POINT.
    basic.file_attributes = FILE_ATTRIBUTE_NORMAL;
    ASSERT_NT_STATUS(core::SetBasicInfo(rp_h.value->get(), basic).status,
                     STATUS_SUCCESS);

    const DWORD cleared_attrs = ::GetFileAttributesW(link2.c_str());
    ASSERT_NE(cleared_attrs, INVALID_FILE_ATTRIBUTES);
    EXPECT_EQ(cleared_attrs & FILE_ATTRIBUTE_HIDDEN, DWORD{0});
    EXPECT_NE(cleared_attrs & FILE_ATTRIBUTE_REPARSE_POINT, DWORD{0});
  }

  // Opening link2 normally follows to target and GetFinalPathNameByHandleW
  // resolves to the target path.
  auto followed = core::CreateWin32File(link2, GENERIC_READ, core::kShareAll,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(followed);
  auto data = core::ReadAllBytes(followed.value->get());
  ASSERT_WIN32_OK(data);
  EXPECT_EQ(*data.value, "target-stays-put");

  const std::wstring expected_suffix =
      L"\\" + TempDir().Basename() + L"\\sym_ren_target.dat";
  EXPECT_TRUE(CheckFinalPathEndsWith(followed.value->get(), expected_suffix));
}

// Spec: [MS-FSCC] 2.1.2.5 & Win32 RemoveDirectoryW — removing a directory
// junction succeeds even when its target directory contains nested files.
TEST_F(LinksReparseTest, RemoveJunctionPointingToNonEmptyDirectorySucceeds) {
  REQUIRE_FS_CAPABILITY(FsCapability::kReparsePoints);
  REQUIRE_LOCAL_VOLUME();

  const std::wstring target_dir = TestPath(L"junc_nonempty_target");
  const std::wstring nested_dir = target_dir + L"\\nested";
  const std::wstring file1 = target_dir + L"\\file1.dat";
  const std::wstring file2 = target_dir + L"\\file2.dat";
  const std::wstring deep = nested_dir + L"\\deep.dat";
  const std::wstring junction_dir = TestPath(L"junc_nonempty_link");

  ASSERT_WIN32_TRUE(::CreateDirectoryW(target_dir.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(nested_dir.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(file1, "payload-one"));
  ASSERT_WIN32_OK(core::WriteFileContents(file2, "payload-two"));
  ASSERT_WIN32_OK(core::WriteFileContents(deep, "payload-three"));

  auto created = core::CreateDirectoryJunction(junction_dir, target_dir);
  ASSERT_WIN32_OK(created);

  // Confirm junction resolves into nested content.
  EXPECT_TRUE(helpers::CheckFileContents(junction_dir + L"\\nested\\deep.dat",
                                         "payload-three"));

  // RemoveDirectoryW on the junction succeeds even though target is non-empty.
  ASSERT_WIN32_TRUE(::RemoveDirectoryW(junction_dir.c_str()));
  EXPECT_TRUE(helpers::CheckFileNotFound(junction_dir));

  // All target files and nested directory remain completely intact.
  EXPECT_TRUE(helpers::CheckFileContents(file1, "payload-one"));
  EXPECT_TRUE(helpers::CheckFileContents(file2, "payload-two"));
  EXPECT_TRUE(helpers::CheckFileContents(deep, "payload-three"));
}

// Spec: [MS-FSA] 2.1.5.10 FSCTL_SET_REPARSE_POINT — setting a mount-point
// junction on a non-empty directory fails ERROR_DIR_NOT_EMPTY until emptied.
TEST_F(LinksReparseTest, JunctionOnNonEmptyDirectoryFailsNotEmpty) {
  REQUIRE_FS_CAPABILITY(FsCapability::kReparsePoints);
  REQUIRE_LOCAL_VOLUME();

  const std::wstring target_dir = TestPath(L"junc_nonempty_src_target");
  const std::wstring non_empty_mount = TestPath(L"junc_nonempty_mount");
  const std::wstring blocker = non_empty_mount + L"\\blocker.dat";

  ASSERT_WIN32_TRUE(::CreateDirectoryW(target_dir.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(non_empty_mount.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(blocker, "blocker-payload"));

  // Setting an IO_REPARSE_TAG_MOUNT_POINT reparse point on a non-empty
  // directory must fail with ERROR_DIR_NOT_EMPTY.
  auto res = core::CreateDirectoryJunction(non_empty_mount, target_dir);
  EXPECT_FALSE(res);
  EXPECT_WIN32_ERROR_CODE(res.error, ERROR_DIR_NOT_EMPTY);

  const DWORD attrs = ::GetFileAttributesW(non_empty_mount.c_str());
  ASSERT_NE(attrs, INVALID_FILE_ATTRIBUTES);
  EXPECT_EQ(attrs & FILE_ATTRIBUTE_REPARSE_POINT, DWORD{0});
  EXPECT_TRUE(helpers::CheckFileContents(blocker, "blocker-payload"));

  // Once the directory is emptied, the same junction creation succeeds.
  ASSERT_WIN32_TRUE(::DeleteFileW(blocker.c_str()));
  auto created = core::CreateDirectoryJunction(non_empty_mount, target_dir);
  ASSERT_WIN32_OK(created);
  EXPECT_WIN32_TRUE(::RemoveDirectoryW(non_empty_mount.c_str()));
}

// Spec: [MS-FSA] 2.1.5.10 FSCTL_GET_REPARSE_POINT — sub-header buffers fail
// ERROR_INSUFFICIENT_BUFFER; header-sized buffers fail ERROR_MORE_DATA.
TEST_F(LinksReparseTest, GetReparsePointSmallBufferFailsMoreData) {
  REQUIRE_FS_CAPABILITY(FsCapability::kReparsePoints);
  REQUIRE_LOCAL_VOLUME();

  const std::wstring target_dir = TestPath(L"small_buf_target");
  const std::wstring small_buf_junc = TestPath(L"small_buf_junc");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(target_dir.c_str(), nullptr));

  auto created = core::CreateDirectoryJunction(small_buf_junc, target_dir);
  ASSERT_WIN32_OK(created);

  {
    auto h = OpenReparsePointHandle(small_buf_junc, FILE_READ_ATTRIBUTES,
                                    /*is_directory=*/true);
    ASSERT_WIN32_OK(h);

    // Buffer smaller than REPARSE_GUID_DATA_BUFFER_HEADER_SIZE (24 bytes) fails
    // with ERROR_INSUFFICIENT_BUFFER (STATUS_BUFFER_TOO_SMALL).
    alignas(8) uint8_t tiny_buf[16]{};
    DWORD bytes_returned = 0;
    EXPECT_WIN32_ERROR(
        ::DeviceIoControl(h.value->get(), FSCTL_GET_REPARSE_POINT, nullptr, 0,
                          tiny_buf, static_cast<DWORD>(sizeof(tiny_buf)),
                          &bytes_returned, nullptr),
        ERROR_INSUFFICIENT_BUFFER);

    // Buffer >= 24 bytes (holds header) but smaller than the full mount-point
    // payload fails with ERROR_MORE_DATA (STATUS_BUFFER_OVERFLOW) and populates
    // the reparse header.
    alignas(8) uint8_t header_buf[32]{};
    bytes_returned = 0;
    EXPECT_WIN32_ERROR(
        ::DeviceIoControl(h.value->get(), FSCTL_GET_REPARSE_POINT, nullptr, 0,
                          header_buf, static_cast<DWORD>(sizeof(header_buf)),
                          &bytes_returned, nullptr),
        ERROR_MORE_DATA);
    ASSERT_GE(bytes_returned, DWORD{nt::kReparseDataBufferHeaderSize});
    ASSERT_LE(bytes_returned, static_cast<DWORD>(sizeof(header_buf)));
    const auto *partial_rdb =
        reinterpret_cast<const nt::ReparseDataBuffer *>(header_buf);
    EXPECT_EQ(partial_rdb->reparse_tag, ULONG{IO_REPARSE_TAG_MOUNT_POINT});

    // Confirm the full query succeeds, exceeds the 32-byte probe buffer, and
    // matches the truncated header length and returned prefix byte-for-byte.
    auto full_data = core::GetReparsePointData(h.value->get());
    ASSERT_WIN32_OK(full_data);
    ASSERT_GT(full_data.value->size(), sizeof(header_buf));
    const auto *rdb = reinterpret_cast<const nt::ReparseDataBuffer *>(
        full_data.value->data());
    EXPECT_EQ(rdb->reparse_tag, ULONG{IO_REPARSE_TAG_MOUNT_POINT});
    EXPECT_EQ(static_cast<size_t>(rdb->reparse_data_length),
              full_data.value->size() - nt::kReparseDataBufferHeaderSize);
    EXPECT_EQ(partial_rdb->reparse_data_length, rdb->reparse_data_length);
    EXPECT_EQ(std::memcmp(header_buf, full_data.value->data(), bytes_returned),
              0);
  }

  EXPECT_WIN32_TRUE(::RemoveDirectoryW(small_buf_junc.c_str()));
}

// Spec: [MS-FSCC] 2.1.2.4 & Win32 File Streams — opening and creating
// alternate data streams through a file symlink targets the symlink target.
TEST_F(LinksReparseTest, FileSymlinkToAlternateDataStream) {
  REQUIRE_FS_CAPABILITY(FsCapability::kReparsePoints);
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);
  REQUIRE_SYMLINK_CREATION();

  const std::wstring target = TestPath(L"sym_ads_target.dat");
  const std::wstring link = TestPath(L"sym_ads_link.dat");

  ASSERT_WIN32_OK(core::WriteFileContents(target, "base-data"));
  ASSERT_WIN32_OK(
      core::WriteFileContents(target + L":ads1", "stream-via-symlink"));

  auto created =
      core::CreateSymlink(link, target, /*is_directory=*/false, Os().build);
  ASSERT_WIN32_OK(created);

  // Reading an alternate data stream through the file symlink resolves to the
  // target's stream.
  EXPECT_TRUE(
      helpers::CheckFileContents(link + L":ads1", "stream-via-symlink"));

  // Creating and writing a new alternate data stream through the symlink
  // materializes on the target file without disturbing the base stream.
  auto write_ads2 =
      core::WriteFileContents(link + L":ads2", "written-via-symlink");
  ASSERT_WIN32_OK(write_ads2);

  EXPECT_TRUE(
      helpers::CheckFileContents(target + L":ads2", "written-via-symlink"));
  EXPECT_TRUE(helpers::CheckFileContents(link, "base-data"));
}

// Spec: [MS-FSCC] 2.4.17 FileHardLinkInformation — querying hard-link
// entries lists every link's parent FileIndex and leaf name across dirs.
TEST_F(LinksReparseTest, FileHardLinkInformationListsAllLinks) {
  REQUIRE_FS_CAPABILITY(FsCapability::kHardLinks);

  const std::wstring sub = TestPath(L"sub");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(sub.c_str(), nullptr));

  auto root_dir_id =
      core::QueryPathFileIndex(TempDir().Path(), /*backup_semantics=*/true);
  auto sub_dir_id = core::QueryPathFileIndex(sub, /*backup_semantics=*/true);
  ASSERT_WIN32_OK(root_dir_id);
  ASSERT_WIN32_OK(sub_dir_id);
  ASSERT_NE(*root_dir_id.value, *sub_dir_id.value);

  const std::wstring link_a = TestPath(L"hl_info_a.dat");
  const std::wstring link_b = TestPath(L"hl_info_b.dat");
  const std::wstring link_c = sub + L"\\hl_info_c.dat";
  const std::wstring link_d = sub + L"\\hl_info_a.dat";

  ASSERT_WIN32_OK(core::WriteFileContents(link_a, "hardlink-info-payload"));
  ASSERT_WIN32_TRUE(::CreateHardLinkW(link_b.c_str(), link_a.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateHardLinkW(link_c.c_str(), link_a.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateHardLinkW(link_d.c_str(), link_a.c_str(), nullptr));

  auto h = core::CreateWin32File(link_a, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                 core::kShareAll, OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h);

  EXPECT_TRUE(CheckHardLinkEntries(h.value->get(),
                                   {{*root_dir_id.value, L"hl_info_a.dat"},
                                    {*root_dir_id.value, L"hl_info_b.dat"},
                                    {*sub_dir_id.value, L"hl_info_c.dat"},
                                    {*sub_dir_id.value, L"hl_info_a.dat"}}));

  // Deleting one hard link immediately reduces FileHardLinkInformation to 3.
  ASSERT_WIN32_TRUE(::DeleteFileW(link_b.c_str()));

  EXPECT_TRUE(CheckHardLinkEntries(h.value->get(),
                                   {{*root_dir_id.value, L"hl_info_a.dat"},
                                    {*sub_dir_id.value, L"hl_info_c.dat"},
                                    {*sub_dir_id.value, L"hl_info_a.dat"}}));
}

// Spec: [MS-FSCC] 2.1.2.5 Mount Point & Win32 GetFinalPathNameByHandleW —
// traversing an intermediate directory junction reads, writes, creates files
// under the target tree, and resolves final paths to the target directory.
TEST_F(LinksReparseTest, JunctionIntermediateComponentTraversal) {
  REQUIRE_FS_CAPABILITY(FsCapability::kReparsePoints);
  REQUIRE_LOCAL_VOLUME();

  const std::wstring target_root = TestPath(L"junc_inter_target");
  const std::wstring target_sub = target_root + L"\\sub";
  const std::wstring target_file = target_sub + L"\\nested.dat";
  const std::wstring junc_root = TestPath(L"junc_inter_link");

  ASSERT_WIN32_TRUE(::CreateDirectoryW(target_root.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(target_sub.c_str(), nullptr));
  ASSERT_WIN32_OK(
      core::WriteFileContents(target_file, "initial-junction-nested"));

  auto created = core::CreateDirectoryJunction(junc_root, target_root);
  ASSERT_WIN32_OK(created);

  const std::wstring via_junc_file = junc_root + L"\\sub\\nested.dat";
  const std::wstring via_junc_created = junc_root + L"\\sub\\created.dat";
  const std::wstring target_created = target_sub + L"\\created.dat";

  EXPECT_TRUE(
      helpers::CheckFileContents(via_junc_file, "initial-junction-nested"));

  // Writing and creating through the intermediate junction updates target_sub.
  ASSERT_WIN32_OK(
      core::WriteFileContents(via_junc_file, "updated-through-junction"));
  EXPECT_TRUE(
      helpers::CheckFileContents(target_file, "updated-through-junction"));

  ASSERT_WIN32_OK(
      core::WriteFileContents(via_junc_created, "created-through-junction"));
  EXPECT_TRUE(
      helpers::CheckFileContents(target_created, "created-through-junction"));

  const std::wstring expected_suffix =
      L"\\" + TempDir().Basename() + L"\\junc_inter_target\\sub\\nested.dat";
  EXPECT_TRUE(CheckPathFinalPathEndsWith(via_junc_file, expected_suffix));

  ASSERT_WIN32_TRUE(::RemoveDirectoryW(junc_root.c_str()));
  EXPECT_TRUE(helpers::CheckFileNotFound(junc_root));
  EXPECT_TRUE(
      helpers::CheckFileContents(target_created, "created-through-junction"));
}

// Spec: [MS-FSCC] 2.1.2.4 / Win32 Symbolic Links -- chained file and directory
// symlinks resolve transitively for reads, writes, creation, and final-path
// queries (mixed symlink-to-junction traversal is tested separately in
// ChainedSymlinkToJunctionIntermediateTraversal).
TEST_F(LinksReparseTest, ChainedSymlinksAndIntermediateComponentTraversal) {
  REQUIRE_FS_CAPABILITY(FsCapability::kReparsePoints);
  REQUIRE_SYMLINK_CREATION();

  // Part 1: Chained file symlinks sym_a -> sym_b -> chain_target.dat.
  const std::wstring target_file = TestPath(L"chain_target.dat");
  const std::wstring sym_b = TestPath(L"chain_sym_b.dat");
  const std::wstring sym_a = TestPath(L"chain_sym_a.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(target_file, "chained-file-v1"));

  auto target_info = core::QueryInfoByPath(target_file);
  ASSERT_WIN32_OK(target_info);
  const uint64_t target_index = core::FileIndexOf(*target_info.value);

  auto res_b = core::CreateSymlink(sym_b, target_file, /*is_directory=*/false,
                                   Os().build);
  ASSERT_WIN32_OK(res_b);
  auto res_a =
      core::CreateSymlink(sym_a, sym_b, /*is_directory=*/false, Os().build);
  ASSERT_WIN32_OK(res_a);

  EXPECT_TRUE(helpers::CheckFileContents(sym_a, "chained-file-v1"));
  {
    auto followed = core::CreateWin32File(sym_a, GENERIC_READ, core::kShareAll,
                                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(followed);
    auto followed_info = core::GetByHandleInfo(followed.value->get());
    ASSERT_WIN32_OK(followed_info);
    EXPECT_EQ(core::FileIndexOf(*followed_info.value), target_index);
    const std::wstring expected_file_suffix =
        L"\\" + TempDir().Basename() + L"\\chain_target.dat";
    EXPECT_TRUE(
        CheckFinalPathEndsWith(followed.value->get(), expected_file_suffix));
  }

  ASSERT_WIN32_OK(core::WriteFileContents(sym_a, "chained-file-v2"));
  EXPECT_TRUE(helpers::CheckFileContents(sym_b, "chained-file-v2"));
  EXPECT_TRUE(helpers::CheckFileContents(target_file, "chained-file-v2"));

  // Part 2: Chained directory symlinks sym_dir_a -> sym_dir_b -> real_dir\sub.
  const std::wstring real_dir = TestPath(L"chain_real_dir");
  const std::wstring real_sub = real_dir + L"\\sub";
  const std::wstring real_leaf = real_sub + L"\\leaf.dat";
  const std::wstring sym_dir_b = TestPath(L"chain_sym_dir_b");
  const std::wstring sym_dir_a = TestPath(L"chain_sym_dir_a");

  ASSERT_WIN32_TRUE(::CreateDirectoryW(real_dir.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(real_sub.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(real_leaf, "chained-dir-v1"));

  auto dir_b_res = core::CreateSymlink(sym_dir_b, real_dir,
                                       /*is_directory=*/true, Os().build);
  ASSERT_WIN32_OK(dir_b_res);
  auto dir_a_res = core::CreateSymlink(sym_dir_a, sym_dir_b,
                                       /*is_directory=*/true, Os().build);
  ASSERT_WIN32_OK(dir_a_res);

  const std::wstring via_chain_leaf = sym_dir_a + L"\\sub\\leaf.dat";
  EXPECT_TRUE(helpers::CheckFileContents(via_chain_leaf, "chained-dir-v1"));
  ASSERT_WIN32_OK(core::WriteFileContents(via_chain_leaf, "chained-dir-v2"));
  EXPECT_TRUE(helpers::CheckFileContents(real_leaf, "chained-dir-v2"));

  ASSERT_WIN32_OK(core::WriteFileContents(sym_dir_a + L"\\sub\\sibling.dat",
                                          "created-via-chained-sym"));
  EXPECT_TRUE(helpers::CheckFileContents(real_sub + L"\\sibling.dat",
                                         "created-via-chained-sym"));

  const std::wstring expected_leaf_suffix =
      L"\\" + TempDir().Basename() + L"\\chain_real_dir\\sub\\leaf.dat";
  EXPECT_TRUE(CheckPathFinalPathEndsWith(via_chain_leaf, expected_leaf_suffix));
}

// Spec: [MS-FSCC] 2.1.2.4 & 2.1.2.5 / Win32 Symbolic Links -- mixed
// symlink-to-junction intermediate path components resolve transitively on
// local volumes for reads and final-path queries.
TEST_F(LinksReparseTest, ChainedSymlinkToJunctionIntermediateTraversal) {
  REQUIRE_FS_CAPABILITY(FsCapability::kReparsePoints);
  REQUIRE_SYMLINK_CREATION();
  REQUIRE_LOCAL_VOLUME();

  const std::wstring real_dir = TestPath(L"chain_junc_real_dir");
  const std::wstring real_sub = real_dir + L"\\sub";
  const std::wstring real_leaf = real_sub + L"\\leaf.dat";
  const std::wstring junc_dir = TestPath(L"chain_junc_dir");
  const std::wstring sym_to_junc = TestPath(L"chain_sym_to_junc");

  ASSERT_WIN32_TRUE(::CreateDirectoryW(real_dir.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(real_sub.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(real_leaf, "mixed-chain-data"));

  auto junc_res = core::CreateDirectoryJunction(junc_dir, real_dir);
  ASSERT_WIN32_OK(junc_res);
  auto sym_junc_res = core::CreateSymlink(sym_to_junc, junc_dir,
                                          /*is_directory=*/true, Os().build);
  ASSERT_WIN32_OK(sym_junc_res);

  const std::wstring via_mixed_leaf = sym_to_junc + L"\\sub\\leaf.dat";
  const std::wstring expected_leaf_suffix =
      L"\\" + TempDir().Basename() + L"\\chain_junc_real_dir\\sub\\leaf.dat";
  EXPECT_TRUE(helpers::CheckFileContents(via_mixed_leaf, "mixed-chain-data"));
  EXPECT_TRUE(CheckPathFinalPathEndsWith(via_mixed_leaf, expected_leaf_suffix));
}

// Spec: [MS-FSA] FSCTL_DELETE_REPARSE_POINT — deleting a reparse point with a
// reparse tag that differs from the stored tag fails
// STATUS_IO_REPARSE_TAG_MISMATCH (ERROR_REPARSE_TAG_MISMATCH) and leaves the
// stored reparse point intact.
TEST_F(LinksReparseTest, DeleteReparsePointWithMismatchedTagFails) {
  REQUIRE_FS_CAPABILITY(FsCapability::kReparsePoints);
  REQUIRE_LOCAL_VOLUME();

  core::UniqueHandle h;
  ASSERT_TRUE(
      CreateFileWithAppReparsePoint(TestPath(L"del_tag_mismatch.dat"), &h));

  auto del_diff_tag = core::DeleteReparsePoint(h.get(), kAppTag2, &kAppGuid1);
  EXPECT_FALSE(del_diff_tag);
  EXPECT_WIN32_ERROR_CODE(del_diff_tag.error, ERROR_REPARSE_TAG_MISMATCH);

  EXPECT_TRUE(CheckCustomReparsePoint(h.get(), kAppTag1, kAppGuid1,
                                      kAppPayload1, sizeof(kAppPayload1)));
}

// Spec: [MS-FSA] FSCTL_DELETE_REPARSE_POINT — deleting a non-Microsoft reparse
// point with the stored tag but a different GUID fails
// STATUS_REPARSE_ATTRIBUTE_CONFLICT (ERROR_REPARSE_ATTRIBUTE_CONFLICT) and
// leaves the stored reparse point intact.
TEST_F(LinksReparseTest, DeleteReparsePointWithMismatchedGuidFails) {
  REQUIRE_FS_CAPABILITY(FsCapability::kReparsePoints);
  REQUIRE_LOCAL_VOLUME();

  core::UniqueHandle h;
  ASSERT_TRUE(
      CreateFileWithAppReparsePoint(TestPath(L"del_guid_mismatch.dat"), &h));

  auto del_diff_guid = core::DeleteReparsePoint(h.get(), kAppTag1, &kAppGuid2);
  EXPECT_FALSE(del_diff_guid);
  EXPECT_WIN32_ERROR_CODE(del_diff_guid.error,
                          ERROR_REPARSE_ATTRIBUTE_CONFLICT);

  EXPECT_TRUE(CheckCustomReparsePoint(h.get(), kAppTag1, kAppGuid1,
                                      kAppPayload1, sizeof(kAppPayload1)));
}

// Spec: [MS-FSA] FSCTL_SET_REPARSE_POINT — overwriting an existing reparse
// point with a different reparse tag fails STATUS_IO_REPARSE_TAG_MISMATCH
// (ERROR_REPARSE_TAG_MISMATCH) and leaves the stored reparse point intact.
//
// Windows 10 1809 / Server 2019 (build 17763+) enforces existing (tag, GUID)
// matching on FSCTL_SET_REPARSE_POINT overwrites; Windows Server 2016
// (build 14393) ntfs.sys allowed replacing a custom non-Microsoft reparse
// point in place with a different tag or GUID.
TEST_F(LinksReparseTest, SetReparsePointWithMismatchedTagFails) {
  REQUIRE_FS_CAPABILITY(FsCapability::kReparsePoints);
  REQUIRE_LOCAL_VOLUME();
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1809);

  core::UniqueHandle h;
  ASSERT_TRUE(
      CreateFileWithAppReparsePoint(TestPath(L"set_tag_mismatch.dat"), &h));

  auto set_diff_tag = SetCustomReparsePoint(h.get(), kAppTag2, kAppGuid1,
                                            kAppPayload2, sizeof(kAppPayload2));
  EXPECT_FALSE(set_diff_tag);
  EXPECT_WIN32_ERROR_CODE(set_diff_tag.error, ERROR_REPARSE_TAG_MISMATCH);

  EXPECT_TRUE(CheckCustomReparsePoint(h.get(), kAppTag1, kAppGuid1,
                                      kAppPayload1, sizeof(kAppPayload1)));
}

// Spec: [MS-FSA] FSCTL_SET_REPARSE_POINT — overwriting an existing
// non-Microsoft reparse point with the stored tag but a different GUID fails
// STATUS_REPARSE_ATTRIBUTE_CONFLICT (ERROR_REPARSE_ATTRIBUTE_CONFLICT) and
// leaves the stored reparse point intact. Enforced from Windows 10 1809 /
// Server 2019 (see SetReparsePointWithMismatchedTagFails).
TEST_F(LinksReparseTest, SetReparsePointWithMismatchedGuidFails) {
  REQUIRE_FS_CAPABILITY(FsCapability::kReparsePoints);
  REQUIRE_LOCAL_VOLUME();
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1809);

  core::UniqueHandle h;
  ASSERT_TRUE(
      CreateFileWithAppReparsePoint(TestPath(L"set_guid_mismatch.dat"), &h));

  auto set_diff_guid = SetCustomReparsePoint(
      h.get(), kAppTag1, kAppGuid2, kAppPayload2, sizeof(kAppPayload2));
  EXPECT_FALSE(set_diff_guid);
  EXPECT_WIN32_ERROR_CODE(set_diff_guid.error,
                          ERROR_REPARSE_ATTRIBUTE_CONFLICT);

  EXPECT_TRUE(CheckCustomReparsePoint(h.get(), kAppTag1, kAppGuid1,
                                      kAppPayload1, sizeof(kAppPayload1)));
}

// Spec: [MS-FSA] FSCTL_SET_REPARSE_POINT & FSCTL_DELETE_REPARSE_POINT — a
// request carrying the stored (tag, GUID) replaces the reparse payload in
// place, and a matching delete removes the reparse point.
TEST_F(LinksReparseTest, ReparsePointMatchingTagAndGuidUpdatesAndDeletes) {
  REQUIRE_FS_CAPABILITY(FsCapability::kReparsePoints);
  REQUIRE_LOCAL_VOLUME();

  core::UniqueHandle h;
  ASSERT_TRUE(
      CreateFileWithAppReparsePoint(TestPath(L"match_reparse.dat"), &h));

  // Shrink payload (12 -> 8 bytes), grow payload (8 -> 20 bytes), update to
  // 0 bytes, and finally delete.
  auto set_shrink = SetCustomReparsePoint(h.get(), kAppTag1, kAppGuid1,
                                          kAppPayload2, sizeof(kAppPayload2));
  ASSERT_WIN32_OK(set_shrink);
  EXPECT_TRUE(CheckCustomReparsePoint(h.get(), kAppTag1, kAppGuid1,
                                      kAppPayload2, sizeof(kAppPayload2)));

  auto set_grow = SetCustomReparsePoint(h.get(), kAppTag1, kAppGuid1,
                                        kAppPayload3, sizeof(kAppPayload3));
  ASSERT_WIN32_OK(set_grow);
  EXPECT_TRUE(CheckCustomReparsePoint(h.get(), kAppTag1, kAppGuid1,
                                      kAppPayload3, sizeof(kAppPayload3)));

  auto set_empty =
      SetCustomReparsePoint(h.get(), kAppTag1, kAppGuid1, nullptr, 0);
  ASSERT_WIN32_OK(set_empty);
  EXPECT_TRUE(
      CheckCustomReparsePoint(h.get(), kAppTag1, kAppGuid1, nullptr, 0));

  auto del_match = core::DeleteReparsePoint(h.get(), kAppTag1, &kAppGuid1);
  ASSERT_WIN32_OK(del_match);
  EXPECT_TRUE(CheckNoReparsePoint(h.get()));
}

// Spec: Win32 CreateSymbolicLinkW — without
// SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE, creating a symbolic link from
// a security context that lacks SeCreateSymbolicLinkPrivilege fails
// ERROR_PRIVILEGE_NOT_HELD and leaves no directory entry behind. The flag is
// deliberately omitted so Windows Developer Mode cannot waive the privilege.
// The check runs above the file system, so the outcome is expected to be the
// same on every file system that could otherwise store the link.
TEST_F(LinksReparseTest, SymlinkCreateWithoutPrivilegeFailsPrivilegeNotHeld) {
  REQUIRE_FS_CAPABILITY(FsCapability::kReparsePoints);

  const std::wstring target = TestPath(L"nopriv_target.dat");
  const std::wstring link = TestPath(L"nopriv_link.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(target, "nopriv-target"));

  auto token = core::CreateTokenWithoutPrivilege(SE_CREATE_SYMBOLIC_LINK_NAME);
  ASSERT_WIN32_OK(token);

  bool created = false;
  DWORD create_error = ERROR_SUCCESS;
  {
    core::ScopedImpersonation imp(token.value->get());
    ASSERT_TRUE(imp) << core::FormatWin32Error(imp.error());
    ::SetLastError(ERROR_SUCCESS);
    created = ::CreateSymbolicLinkW(link.c_str(), target.c_str(),
                                    nt::kSymbolicLinkFlagFile) != 0;
    create_error = ::GetLastError();
  }

  EXPECT_FALSE(created);
  EXPECT_WIN32_ERROR_CODE(create_error, ERROR_PRIVILEGE_NOT_HELD);
  EXPECT_TRUE(helpers::CheckFileNotFound(link));
  EXPECT_TRUE(helpers::CheckFileContents(target, "nopriv-target"));
}

// Spec: Win32 Symbolic Links — a file symbolic link (created without
// SYMBOLIC_LINK_FLAG_DIRECTORY) whose target is a directory is itself a
// non-directory reparse point; a data open through it resolves to the
// directory and fails ERROR_ACCESS_DENIED (STATUS_FILE_IS_A_DIRECTORY).
TEST_F(LinksReparseTest, FileSymlinkToDirectoryFailsDataOpen) {
  REQUIRE_FS_CAPABILITY(FsCapability::kReparsePoints);
  REQUIRE_SYMLINK_CREATION();

  const std::wstring target_dir = TestPath(L"mismatch_target_dir");
  const std::wstring link = TestPath(L"mismatch_file_link");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(target_dir.c_str(), nullptr));

  auto created =
      core::CreateSymlink(link, target_dir, /*is_directory=*/false, Os().build);
  ASSERT_WIN32_OK(created);

  auto link_attrs = core::QueryWin32Attributes(link);
  ASSERT_WIN32_OK(link_attrs);
  EXPECT_NE(*link_attrs.value & FILE_ATTRIBUTE_REPARSE_POINT, DWORD{0});
  EXPECT_EQ(*link_attrs.value & FILE_ATTRIBUTE_DIRECTORY, DWORD{0});

  auto opened = core::CreateWin32File(link, GENERIC_READ, core::kShareAll,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  EXPECT_FALSE(opened);
  EXPECT_WIN32_ERROR_CODE(opened.error, ERROR_ACCESS_DENIED);

  auto nt_opened = core::NtCreateFilePath(
      TestNtPath(L"mismatch_file_link"), FILE_READ_DATA | SYNCHRONIZE, 0,
      core::kShareAll, nt::kFileOpen, nt::kFileNonDirectoryFile);
  EXPECT_NT_STATUS(nt_opened.status, STATUS_FILE_IS_A_DIRECTORY);
  nt_opened.value.reset();

  // The link is a file: DeleteFileW removes it and leaves the target directory.
  ASSERT_WIN32_TRUE(::DeleteFileW(link.c_str()));
  EXPECT_TRUE(helpers::CheckFileNotFound(link));
  auto target_attrs = core::QueryWin32Attributes(target_dir);
  ASSERT_WIN32_OK(target_attrs);
  EXPECT_NE(*target_attrs.value & FILE_ATTRIBUTE_DIRECTORY, DWORD{0});
}

// Spec: Win32 Symbolic Links — a directory symbolic link (created with
// SYMBOLIC_LINK_FLAG_DIRECTORY) whose target is a file is itself a directory
// reparse point; a directory open (FILE_DIRECTORY_FILE) through it resolves to
// the file and fails STATUS_NOT_A_DIRECTORY.
TEST_F(LinksReparseTest, DirectorySymlinkToFileFailsDirectoryOpen) {
  REQUIRE_FS_CAPABILITY(FsCapability::kReparsePoints);
  REQUIRE_SYMLINK_CREATION();

  const std::wstring target = TestPath(L"mismatch_target.dat");
  const std::wstring link = TestPath(L"mismatch_dir_link");
  ASSERT_WIN32_OK(core::WriteFileContents(target, "mismatch-target"));

  auto created =
      core::CreateSymlink(link, target, /*is_directory=*/true, Os().build);
  ASSERT_WIN32_OK(created);

  auto link_attrs = core::QueryWin32Attributes(link);
  ASSERT_WIN32_OK(link_attrs);
  EXPECT_NE(*link_attrs.value & FILE_ATTRIBUTE_REPARSE_POINT, DWORD{0});
  EXPECT_NE(*link_attrs.value & FILE_ATTRIBUTE_DIRECTORY, DWORD{0});

  auto opened = core::NtCreateFilePath(
      TestNtPath(L"mismatch_dir_link"), FILE_READ_ATTRIBUTES | SYNCHRONIZE, 0,
      core::kShareAll, nt::kFileOpen, nt::kFileDirectoryFile);
  EXPECT_NT_STATUS(opened.status, STATUS_NOT_A_DIRECTORY);

  // The link is a directory: RemoveDirectoryW removes it and leaves the target.
  opened.value.reset();
  ASSERT_WIN32_TRUE(::RemoveDirectoryW(link.c_str()));
  EXPECT_TRUE(helpers::CheckFileNotFound(link));
  EXPECT_TRUE(helpers::CheckFileContents(target, "mismatch-target"));
}

// Spec: [MS-FSCC] & FSCTL_SET_REPARSE_POINT — a reparse buffer of exactly
// 16 KiB (MAXIMUM_REPARSE_DATA_BUFFER_SIZE = 16384 bytes including the
// REPARSE_GUID_DATA_BUFFER header) is accepted and round-trips byte-for-byte.
TEST_F(LinksReparseTest, ReparseDataAtMaximumSizeRoundTrips) {
  REQUIRE_FS_CAPABILITY(FsCapability::kReparsePoints);
  REQUIRE_LOCAL_VOLUME();

  const size_t max_payload =
      static_cast<size_t>(MAXIMUM_REPARSE_DATA_BUFFER_SIZE) -
      nt::kReparseGuidDataBufferHeaderSize;
  std::vector<uint8_t> payload(max_payload, 0);
  for (size_t i = 0; i < payload.size(); ++i) {
    payload[i] = static_cast<uint8_t>((i * 31u + 7u) & 0xFFu);
  }

  const std::wstring path = TestPath(L"max_reparse.dat");
  core::UniqueHandle h;
  ASSERT_TRUE(CreateFileForReparse(path, &h));

  auto set = SetCustomReparsePoint(h.get(), kAppTag1, kAppGuid1, payload.data(),
                                   payload.size());
  ASSERT_WIN32_OK(set);
  EXPECT_TRUE(CheckCustomReparsePoint(h.get(), kAppTag1, kAppGuid1,
                                      payload.data(), payload.size()));

  // Confirm the 16 KiB payload persists across close and reopen, and that
  // deleting it also persists across close and reopen.
  h.reset();
  auto reopened = OpenReparsePointHandle(path, GENERIC_READ | GENERIC_WRITE,
                                         /*is_directory=*/false);
  ASSERT_WIN32_OK(reopened);
  EXPECT_TRUE(CheckCustomReparsePoint(reopened.value->get(), kAppTag1,
                                      kAppGuid1, payload.data(),
                                      payload.size()));
  ASSERT_WIN32_OK(
      core::DeleteReparsePoint(reopened.value->get(), kAppTag1, &kAppGuid1));
  EXPECT_TRUE(CheckNoReparsePoint(reopened.value->get()));
  reopened.value->reset();

  auto after_del = OpenReparsePointHandle(path, FILE_READ_ATTRIBUTES,
                                          /*is_directory=*/false);
  ASSERT_WIN32_OK(after_del);
  EXPECT_TRUE(CheckNoReparsePoint(after_del.value->get()));
}

// Spec: [MS-FSCC] & FSCTL_SET_REPARSE_POINT — a reparse buffer one byte
// larger than MAXIMUM_REPARSE_DATA_BUFFER_SIZE (16 KiB) is rejected with
// ERROR_INVALID_REPARSE_DATA (STATUS_IO_REPARSE_DATA_INVALID) without setting a
// reparse point.
TEST_F(LinksReparseTest, ReparseDataOverMaximumSizeFailsInvalidReparseData) {
  REQUIRE_FS_CAPABILITY(FsCapability::kReparsePoints);
  REQUIRE_LOCAL_VOLUME();

  const size_t oversize_payload =
      static_cast<size_t>(MAXIMUM_REPARSE_DATA_BUFFER_SIZE) -
      nt::kReparseGuidDataBufferHeaderSize + 1;
  const std::vector<uint8_t> payload(oversize_payload, 0x5A);

  core::UniqueHandle h;
  ASSERT_TRUE(CreateFileForReparse(TestPath(L"oversize_reparse.dat"), &h));

  auto set = SetCustomReparsePoint(h.get(), kAppTag1, kAppGuid1, payload.data(),
                                   payload.size());
  EXPECT_FALSE(set);
  EXPECT_WIN32_ERROR_CODE(set.error, ERROR_INVALID_REPARSE_DATA);
  EXPECT_TRUE(CheckNoReparsePoint(h.get()));
}

void ForceLink_LinksReparse() {}

}  // namespace fstest
