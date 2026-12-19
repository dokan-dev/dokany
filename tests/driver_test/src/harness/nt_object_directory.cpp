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

#include "harness/nt_object_directory.h"

#include "harness/subprocess_helpers.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/status.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace dokan_driver_test {
namespace {

constexpr ACCESS_MASK kDirectoryQuery = 0x0001u;
constexpr ACCESS_MASK kSymbolicLinkQuery = 0x0001u;
constexpr size_t kInitialQueryBufferBytes = 64u * 1024u;
constexpr size_t kMaxQueryBufferBytes = 4u * 1024u * 1024u;
constexpr size_t kInitialSymlinkTargetChars = 1024u;
constexpr ULONG kMaxUnicodeByteLength = 65534u;

struct ObjectDirectoryInformation {
  fstest::nt::UnicodeString name;
  fstest::nt::UnicodeString type_name;
};
static_assert(sizeof(ObjectDirectoryInformation) ==
              2u * sizeof(fstest::nt::UnicodeString));

using FnNtOpenDirectoryObject =
    NTSTATUS(NTAPI *)(PHANDLE directory_handle, ACCESS_MASK desired_access,
                      fstest::nt::ObjectAttributes *object_attributes);
using FnNtQueryDirectoryObject = NTSTATUS(NTAPI *)(HANDLE directory_handle,
                                                   PVOID buffer, ULONG length,
                                                   BOOLEAN return_single_entry,
                                                   BOOLEAN restart_scan,
                                                   PULONG context,
                                                   PULONG return_length);
using FnNtOpenSymbolicLinkObject =
    NTSTATUS(NTAPI *)(PHANDLE link_handle, ACCESS_MASK desired_access,
                      fstest::nt::ObjectAttributes *object_attributes);
using FnNtQuerySymbolicLinkObject = NTSTATUS(NTAPI *)(
    HANDLE link_handle, fstest::nt::UnicodeString *link_target,
    PULONG returned_length);

struct NtDirectoryApi {
  FnNtOpenDirectoryObject open_directory = nullptr;
  FnNtQueryDirectoryObject query_directory = nullptr;
  FnNtOpenSymbolicLinkObject open_symlink = nullptr;
  FnNtQuerySymbolicLinkObject query_symlink = nullptr;
};

template <typename Fn>
Fn ResolveNtdllProc(HMODULE ntdll, const char *name) noexcept {
  const FARPROC proc = ::GetProcAddress(ntdll, name);
  if (proc == nullptr) {
    return nullptr;
  }
  Fn fn = nullptr;
  static_assert(sizeof(fn) == sizeof(FARPROC));
  std::memcpy(&fn, &proc, sizeof(fn));
  return fn;
}

const NtDirectoryApi &GetNtDirectoryApi() noexcept {
  static const NtDirectoryApi api = []() {
    NtDirectoryApi resolved{};
    HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
    if (ntdll == nullptr) {
      return resolved;
    }
    resolved.open_directory = ResolveNtdllProc<FnNtOpenDirectoryObject>(
        ntdll, "NtOpenDirectoryObject");
    resolved.query_directory = ResolveNtdllProc<FnNtQueryDirectoryObject>(
        ntdll, "NtQueryDirectoryObject");
    resolved.open_symlink = ResolveNtdllProc<FnNtOpenSymbolicLinkObject>(
        ntdll, "NtOpenSymbolicLinkObject");
    resolved.query_symlink = ResolveNtdllProc<FnNtQuerySymbolicLinkObject>(
        ntdll, "NtQuerySymbolicLinkObject");
    return resolved;
  }();
  return api;
}

bool ExtractBoundedUnicodeString(const fstest::nt::UnicodeString &ustr,
                                 const uint8_t *buf_begin,
                                 const uint8_t *buf_end,
                                 std::wstring_view *out) noexcept {
  if (ustr.buffer == nullptr || ustr.length == 0 ||
      (ustr.length % sizeof(wchar_t)) != 0) {
    return false;
  }
  const auto addr = reinterpret_cast<uintptr_t>(ustr.buffer);
  const auto begin = reinterpret_cast<uintptr_t>(buf_begin);
  const auto end = reinterpret_cast<uintptr_t>(buf_end);
  if (addr < begin || addr > end ||
      static_cast<size_t>(end - addr) < static_cast<size_t>(ustr.length)) {
    return false;
  }
  *out = std::wstring_view(ustr.buffer, ustr.length / sizeof(wchar_t));
  return true;
}

bool TryQuerySymbolicLinkTarget(const NtDirectoryApi &api, HANDLE dir_handle,
                                std::wstring_view link_name,
                                std::wstring *target_out) {
  target_out->clear();
  if (api.open_symlink == nullptr || api.query_symlink == nullptr ||
      link_name.empty() ||
      link_name.size() > fstest::nt::kMaxUnicodeStringChars) {
    return false;
  }

  std::wstring name_copy(link_name);
  fstest::nt::UnicodeString ustr =
      fstest::nt::MakeUnicodeString(name_copy.data(), name_copy.size());
  fstest::nt::ObjectAttributes attrs = fstest::nt::MakeObjectAttributes(
      &ustr, fstest::nt::kObjCaseInsensitive, dir_handle);
  HANDLE raw_link = nullptr;
  const NTSTATUS open_st =
      api.open_symlink(&raw_link, kSymbolicLinkQuery, &attrs);
  if (!fstest::nt::NtSuccess(open_st) || raw_link == nullptr) {
    return false;
  }
  fstest::core::UniqueHandle link_handle(raw_link);

  std::vector<wchar_t> target_buf(kInitialSymlinkTargetChars, L'\0');
  for (int attempt = 0; attempt < 2; ++attempt) {
    const ULONG byte_cap =
        static_cast<ULONG>(target_buf.size() * sizeof(wchar_t));
    fstest::nt::UnicodeString target{};
    target.length = 0;
    target.maximum_length = static_cast<USHORT>(byte_cap);
    target.buffer = target_buf.data();
    ULONG needed = 0;
    const NTSTATUS st = api.query_symlink(link_handle.get(), &target, &needed);
    if (fstest::nt::NtSuccess(st)) {
      if (target.length >= sizeof(wchar_t) &&
          (target.length % sizeof(wchar_t)) == 0 &&
          target.length <= target.maximum_length) {
        target_out->assign(target.buffer, target.length / sizeof(wchar_t));
        return true;
      }
      return false;
    }
    if (st == STATUS_BUFFER_TOO_SMALL && needed > byte_cap &&
        needed <= kMaxUnicodeByteLength) {
      const size_t chars_needed =
          (static_cast<size_t>(needed) + sizeof(wchar_t) - 1u) /
          sizeof(wchar_t);
      target_buf.assign(chars_needed, L'\0');
      continue;
    }
    return false;
  }
  return false;
}

std::wstring FormatDirectoryEntry(const NtDirectoryApi &api, HANDLE dir_handle,
                                  std::wstring_view entry_name,
                                  std::wstring_view type_name) {
  if (!fstest::core::EqualsIgnoreCase(type_name, L"SymbolicLink")) {
    return std::wstring(entry_name);
  }
  std::wstring target;
  if (!TryQuerySymbolicLinkTarget(api, dir_handle, entry_name, &target) ||
      target.empty()) {
    return std::wstring(entry_name);
  }
  std::wstring formatted;
  formatted.reserve(entry_name.size() + 4u + target.size());
  formatted.append(entry_name);
  formatted.append(L" -> ");
  formatted.append(target);
  return formatted;
}

void AppendDirectoryBatchEntries(const NtDirectoryApi &api, HANDLE dir_handle,
                                 const uint8_t *buf_begin, size_t valid_bytes,
                                 std::vector<std::wstring> *entries_out) {
  const uint8_t *buf_end = buf_begin + valid_bytes;
  for (size_t offset = 0;
       offset + sizeof(ObjectDirectoryInformation) <= valid_bytes;
       offset += sizeof(ObjectDirectoryInformation)) {
    ObjectDirectoryInformation info{};
    std::memcpy(&info, buf_begin + offset, sizeof(info));
    if (info.name.buffer == nullptr && info.type_name.buffer == nullptr) {
      break;
    }
    std::wstring_view entry_name;
    if (!ExtractBoundedUnicodeString(info.name, buf_begin, buf_end,
                                     &entry_name)) {
      continue;
    }
    std::wstring_view type_name;
    static_cast<void>(ExtractBoundedUnicodeString(info.type_name, buf_begin,
                                                  buf_end, &type_name));
    entries_out->push_back(
        FormatDirectoryEntry(api, dir_handle, entry_name, type_name));
  }
}

bool OpenNtDirectoryObject(const NtDirectoryApi &api,
                           std::wstring_view directory_path,
                           fstest::core::UniqueHandle *handle_out,
                           std::string *error_out) {
  handle_out->reset();
  if (directory_path.empty() ||
      directory_path.size() > fstest::nt::kMaxUnicodeStringChars) {
    *error_out = "Directory path must be non-empty and fit in UNICODE_STRING.";
    return false;
  }
  if (api.open_directory == nullptr || api.query_directory == nullptr) {
    *error_out =
        "NtOpenDirectoryObject/NtQueryDirectoryObject unavailable in ntdll.dll";
    return false;
  }
  std::wstring path_copy(directory_path);
  fstest::nt::UnicodeString ustr =
      fstest::nt::MakeUnicodeString(path_copy.data(), path_copy.size());
  fstest::nt::ObjectAttributes attrs =
      fstest::nt::MakeObjectAttributes(&ustr, fstest::nt::kObjCaseInsensitive);
  HANDLE raw_dir = nullptr;
  const NTSTATUS open_st =
      api.open_directory(&raw_dir, kDirectoryQuery, &attrs);
  if (!fstest::nt::NtSuccess(open_st) || raw_dir == nullptr) {
    *error_out = "NtOpenDirectoryObject('" +
                 fstest::core::WideToUtf8(directory_path) +
                 "') failed: " + fstest::core::FormatNtStatus(open_st);
    return false;
  }
  handle_out->reset(raw_dir);
  return true;
}

bool TryGrowDirectoryQueryBuffer(std::wstring_view directory_path,
                                 ULONG ret_len, std::vector<uint8_t> *query_buf,
                                 int *resize_attempts, std::string *error_out) {
  const size_t current = query_buf->size();
  const size_t next_size =
      (ret_len > current) ? static_cast<size_t>(ret_len) : (current * 2u);
  if (*resize_attempts >= 8 || next_size <= current ||
      next_size > kMaxQueryBufferBytes) {
    *error_out =
        "NtQueryDirectoryObject('" + fstest::core::WideToUtf8(directory_path) +
        "') buffer exceeded limit (" + std::to_string(next_size) + " bytes)";
    return false;
  }
  query_buf->assign(next_size, 0);
  ++(*resize_attempts);
  return true;
}

int RunListNtDirHelper(const std::vector<std::wstring> &args) {
  std::wstring dir_path;
  if (!GetHelperArgValue(args, L"dir", &dir_path) || dir_path.empty()) {
    std::fprintf(stderr, "Usage: --helper=list-nt-dir --dir=<nt_path>\n");
    return 2;
  }
  std::vector<std::wstring> entries;
  std::string error;
  if (!ListNtObjectDirectory(dir_path, &entries, &error)) {
    std::fprintf(stderr, "%s\n", error.c_str());
    return 1;
  }
  for (const std::wstring &entry : entries) {
    std::string utf8 = fstest::core::WideToUtf8(entry);
    if (utf8.empty()) {
      continue;
    }
    for (char &ch : utf8) {
      if (ch == '\r' || ch == '\n') {
        ch = '?';
      }
    }
    std::fwrite(utf8.data(), 1u, utf8.size(), stdout);
    std::fputc('\n', stdout);
  }
  std::fflush(stdout);
  if (std::ferror(stdout) != 0) {
    std::fprintf(stderr, "Failed writing directory entries to stdout.\n");
    return 1;
  }
  return 0;
}

const ScopedHelperRegistration kRegisterListNtDir(L"list-nt-dir",
                                                  RunListNtDirHelper);

}  // namespace

bool ListNtObjectDirectory(std::wstring_view directory_path,
                           std::vector<std::wstring> *entries_out,
                           std::string *error_out) {
  entries_out->clear();
  error_out->clear();
  const NtDirectoryApi &api = GetNtDirectoryApi();
  fstest::core::UniqueHandle dir_handle;
  if (!OpenNtDirectoryObject(api, directory_path, &dir_handle, error_out)) {
    return false;
  }

  std::vector<uint8_t> query_buf(kInitialQueryBufferBytes, 0);
  ULONG context = 0;
  BOOLEAN restart = TRUE;
  int resize_attempts = 0;
  for (;;) {
    ULONG ret_len = 0;
    const NTSTATUS st = api.query_directory(
        dir_handle.get(), query_buf.data(),
        static_cast<ULONG>(query_buf.size()), /*return_single_entry=*/FALSE,
        restart, &context, &ret_len);
    if (st == STATUS_BUFFER_TOO_SMALL) {
      if (!TryGrowDirectoryQueryBuffer(directory_path, ret_len, &query_buf,
                                       &resize_attempts, error_out)) {
        return false;
      }
      continue;
    }
    if (st == STATUS_NO_MORE_ENTRIES) {
      break;
    }
    if (st != STATUS_SUCCESS && st != STATUS_MORE_ENTRIES) {
      *error_out = "NtQueryDirectoryObject('" +
                   fstest::core::WideToUtf8(directory_path) +
                   "') failed: " + fstest::core::FormatNtStatus(st);
      return false;
    }

    restart = FALSE;
    const size_t returned_bytes = static_cast<size_t>(ret_len);
    if (returned_bytes > query_buf.size()) {
      *error_out = "NtQueryDirectoryObject('" +
                   fstest::core::WideToUtf8(directory_path) +
                   "') returned invalid length " +
                   std::to_string(returned_bytes) + " > " +
                   std::to_string(query_buf.size());
      return false;
    }
    if (returned_bytes == 0u) {
      if (st == STATUS_MORE_ENTRIES) {
        *error_out = "NtQueryDirectoryObject('" +
                     fstest::core::WideToUtf8(directory_path) +
                     "') returned STATUS_MORE_ENTRIES with 0 bytes";
        return false;
      }
      break;
    }
    AppendDirectoryBatchEntries(api, dir_handle.get(), query_buf.data(),
                                returned_bytes, entries_out);
    if (st == STATUS_SUCCESS) {
      break;
    }
  }
  return true;
}

}  // namespace dokan_driver_test
