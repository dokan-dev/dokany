/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2019 Adrien J. <liryna.stark@gmail.com>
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

#ifndef MEMFS_HELPER_H_
#define MEMFS_HELPER_H_

#include <dokan/dokan.h>

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace memfs {

inline constexpr size_t kMaxComponentLength = 255;
inline constexpr size_t kMaxStreamNameLength = 255;
inline constexpr std::wstring_view kDataStreamSuffix = L":$DATA";

enum class stream_kind {
  kDefaultData,
  kNamedData,
  kDirectoryIndex,
};

struct parsed_path {
  std::vector<std::wstring> components;
  stream_kind kind = stream_kind::kDefaultData;
  bool explicit_stream_syntax = false;
  std::wstring stream_name;

  bool is_root() const { return components.empty(); }
};

// 1:1 per-UTF-16-code-unit uppercase folding matching the OS $UpCase table.
std::wstring upcase_string(std::wstring_view text);

// Parses the stream portion following the first ':' in an NT path or
// stream-only rename target (e.g. "$DATA", "alt", "alt:$DATA",
// ":$INDEX_ALLOCATION", "$I30:$INDEX_ALLOCATION").
NTSTATUS parse_stream_spec(std::wstring_view spec_after_colon,
                           stream_kind* kind_out,
                           std::wstring* stream_name_out);

// Parses a volume-relative NT path into validated path components and optional
// stream specification.
NTSTATUS parse_path(std::wstring_view raw_path, parsed_path* out);

}  // namespace memfs

#endif  // MEMFS_HELPER_H_
