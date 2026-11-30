/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2020 - 2026 Google, Inc.

  http://dokan-dev.github.io

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
*/

#include "memfs_helper.h"

#include <array>
#include <cstring>
#include <cwctype>

namespace memfs {
namespace {

using pfn_rtl_upcase_unicode_char = WCHAR(WINAPI*)(WCHAR);

WCHAR WINAPI fallback_upcase_unicode_char(WCHAR source_char) {
  return static_cast<WCHAR>(std::towupper(source_char));
}

BOOL CALLBACK init_upcase_unicode_char_fn(PINIT_ONCE /*init_once*/,
                                          PVOID parameter, PVOID* /*context*/) {
  auto* out_fn = static_cast<pfn_rtl_upcase_unicode_char*>(parameter);
  HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
  if (ntdll != nullptr) {
    FARPROC proc = GetProcAddress(ntdll, "RtlUpcaseUnicodeChar");
    if (proc != nullptr) {
      std::memcpy(out_fn, &proc, sizeof(*out_fn));
    }
  }
  return TRUE;
}

// Resolve RtlUpcaseUnicodeChar dynamically from ntdll.dll so memfs avoids
// linking ntdll.lib while matching the OS 1:1 UTF-16 $UpCase table per
// [MS-FSA] 2.1.4.4.
pfn_rtl_upcase_unicode_char get_upcase_unicode_char_fn() {
  static INIT_ONCE init_once = INIT_ONCE_STATIC_INIT;
  static pfn_rtl_upcase_unicode_char upcase_fn = fallback_upcase_unicode_char;

  static_cast<void>(InitOnceExecuteOnce(&init_once, init_upcase_unicode_char_fn,
                                        &upcase_fn, nullptr));
  return upcase_fn;
}

bool is_path_separator(WCHAR ch) { return ch == L'\\'; }

bool is_invalid_filename_char(WCHAR ch) {
  if (ch < 0x20) {
    return true;
  }
  switch (ch) {
    case L'<':
    case L'>':
    case L'"':
    case L'|':
    case L'?':
    case L'*':
    case L':':
    case L'/':
    case L'\\':
      return true;
    default:
      return false;
  }
}

bool is_valid_filename_component(std::wstring_view component) {
  if (component.empty() || component.size() > kMaxComponentLength) {
    return false;
  }
  if (component == L"." || component == L"..") {
    return false;
  }
  for (WCHAR ch : component) {
    if (is_invalid_filename_char(ch)) {
      return false;
    }
  }
  return true;
}

bool is_internal_ntfs_attribute_type(std::wstring_view upper_type) {
  static constexpr std::array<std::wstring_view, 16> kInternalTypes = {
      L"$STANDARD_INFORMATION",
      L"$ATTRIBUTE_LIST",
      L"$FILE_NAME",
      L"$OBJECT_ID",
      L"$SECURITY_DESCRIPTOR",
      L"$VOLUME_NAME",
      L"$VOLUME_INFORMATION",
      L"$INDEX_ROOT",
      L"$BITMAP",
      L"$REPARSE_POINT",
      L"$EA_INFORMATION",
      L"$EA",
      L"$PROPERTY_SET",
      L"$LOGGED_UTILITY_STREAM",
      L"$TXF_DATA",
      L"$EFS",
  };
  for (std::wstring_view known : kInternalTypes) {
    if (upper_type == known) {
      return true;
    }
  }
  return false;
}

bool is_valid_stream_name(std::wstring_view name) {
  if (name.size() > kMaxStreamNameLength) {
    return false;
  }
  // Per [MS-FSCC] 2.1.5.3, stream names may include control characters
  // (0x01..0x1F) such as OLE ":\x05SummaryInformation", but never NUL, '/',
  // '\\', or ':'.
  for (WCHAR ch : name) {
    if (ch == L'\0' || ch == L'/' || ch == L'\\' || ch == L':') {
      return false;
    }
  }
  return true;
}

std::vector<std::wstring_view> split_path_segments(std::wstring_view raw_path) {
  std::vector<std::wstring_view> segments;
  size_t pos = 0;
  while (pos < raw_path.size()) {
    while (pos < raw_path.size() && is_path_separator(raw_path[pos])) {
      ++pos;
    }
    if (pos >= raw_path.size()) {
      break;
    }
    size_t end = pos;
    while (end < raw_path.size() && !is_path_separator(raw_path[end])) {
      ++end;
    }
    segments.push_back(raw_path.substr(pos, end - pos));
    pos = end;
  }
  return segments;
}

}  // namespace

std::wstring upcase_string(std::wstring_view text) {
  const pfn_rtl_upcase_unicode_char upcase_fn = get_upcase_unicode_char_fn();
  std::wstring result;
  result.reserve(text.size());
  for (WCHAR ch : text) {
    result.push_back(upcase_fn(ch));
  }
  return result;
}

NTSTATUS parse_stream_spec(std::wstring_view spec_after_colon,
                           stream_kind* kind_out,
                           std::wstring* stream_name_out) {
  if (kind_out == nullptr || stream_name_out == nullptr ||
      spec_after_colon.empty()) {
    return STATUS_OBJECT_NAME_INVALID;
  }

  const size_t second_colon = spec_after_colon.find(L':');
  if (second_colon == std::wstring_view::npos) {
    // Shorthand ":<stream_name>" implies :$DATA and requires a non-empty name.
    if (!is_valid_stream_name(spec_after_colon)) {
      return STATUS_OBJECT_NAME_INVALID;
    }
    *kind_out = stream_kind::kNamedData;
    *stream_name_out = std::wstring(spec_after_colon);
    return STATUS_SUCCESS;
  }

  if (spec_after_colon.find(L':', second_colon + 1) !=
      std::wstring_view::npos) {
    return STATUS_OBJECT_NAME_INVALID;
  }

  const std::wstring_view name = spec_after_colon.substr(0, second_colon);
  const std::wstring_view type = spec_after_colon.substr(second_colon + 1);
  if (type.empty() || !is_valid_stream_name(name)) {
    return STATUS_OBJECT_NAME_INVALID;
  }

  const std::wstring upper_type = upcase_string(type);
  if (upper_type == L"$DATA") {
    if (name.empty()) {
      *kind_out = stream_kind::kDefaultData;
      stream_name_out->clear();
    } else {
      *kind_out = stream_kind::kNamedData;
      *stream_name_out = std::wstring(name);
    }
    return STATUS_SUCCESS;
  }

  if (upper_type == L"$INDEX_ALLOCATION") {
    if (name.empty() || upcase_string(name) == L"$I30") {
      *kind_out = stream_kind::kDirectoryIndex;
      stream_name_out->clear();
      return STATUS_SUCCESS;
    }
    return STATUS_OBJECT_NAME_INVALID;
  }

  if (is_internal_ntfs_attribute_type(upper_type)) {
    return STATUS_ACCESS_DENIED;
  }
  return STATUS_OBJECT_NAME_INVALID;
}

NTSTATUS parse_path(std::wstring_view raw_path, parsed_path* out) {
  if (out == nullptr || raw_path.empty()) {
    return STATUS_OBJECT_NAME_INVALID;
  }
  *out = parsed_path{};

  const std::vector<std::wstring_view> segments = split_path_segments(raw_path);
  if (segments.empty()) {
    return STATUS_SUCCESS;
  }

  out->components.reserve(segments.size());
  for (size_t i = 0; i + 1 < segments.size(); ++i) {
    if (!is_valid_filename_component(segments[i])) {
      return STATUS_OBJECT_NAME_INVALID;
    }
    out->components.emplace_back(segments[i]);
  }

  const std::wstring_view final_segment = segments.back();
  const size_t colon_pos = final_segment.find(L':');
  if (colon_pos == std::wstring_view::npos) {
    if (!is_valid_filename_component(final_segment)) {
      return STATUS_OBJECT_NAME_INVALID;
    }
    out->components.emplace_back(final_segment);
    return STATUS_SUCCESS;
  }

  const std::wstring_view base_name = final_segment.substr(0, colon_pos);
  if (base_name.empty()) {
    // Only the volume root ("\\:stream" / "\\::$INDEX_ALLOCATION") may omit a
    // base component before ':'.
    if (!out->components.empty()) {
      return STATUS_OBJECT_NAME_INVALID;
    }
  } else {
    if (!is_valid_filename_component(base_name)) {
      return STATUS_OBJECT_NAME_INVALID;
    }
    out->components.emplace_back(base_name);
  }

  out->explicit_stream_syntax = true;
  return parse_stream_spec(final_segment.substr(colon_pos + 1), &out->kind,
                           &out->stream_name);
}

}  // namespace memfs
