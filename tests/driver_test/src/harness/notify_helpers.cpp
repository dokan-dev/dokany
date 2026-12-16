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

#include "harness/notify_helpers.h"

#include <cstddef>
#include <cstring>
#include <iterator>
#include <utility>

namespace dokan_driver_test {
namespace {

static_assert(alignof(FILE_NOTIFY_INFORMATION) == 4);
static_assert(offsetof(FILE_NOTIFY_INFORMATION, FileName) == 12);
static_assert(sizeof(WCHAR) == sizeof(wchar_t));
static_assert(sizeof(DWORD) <= sizeof(size_t));

bool SetError(std::string *error_out, std::string msg) {
  if (error_out != nullptr) {
    *error_out = std::move(msg);
  }
  return false;
}

}  // namespace

bool TryParseNotifyRecords(const uint8_t *buf, DWORD bytes,
                           std::vector<NotifyRecord> *out,
                           std::string *error_out,
                           EmptyNotifyBehavior empty_behavior) {
  if (out == nullptr) {
    return SetError(error_out, "FILE_NOTIFY_INFORMATION output vector is null");
  }
  if (bytes == 0) {
    if (empty_behavior == EmptyNotifyBehavior::kReject) {
      return SetError(error_out, "FILE_NOTIFY_INFORMATION buffer is empty");
    }
    return true;
  }
  if (buf == nullptr) {
    return SetError(error_out, "Null FILE_NOTIFY_INFORMATION buffer with " +
                                   std::to_string(bytes) + " bytes");
  }

  constexpr size_t kHeaderBytes = offsetof(FILE_NOTIFY_INFORMATION, FileName);
  constexpr size_t kAlign = alignof(FILE_NOTIFY_INFORMATION);
  const size_t total = static_cast<size_t>(bytes);
  size_t offset = 0;
  std::vector<NotifyRecord> parsed;

  while (total - offset >= kHeaderBytes) {
    const uint8_t *base = buf + offset;
    DWORD next_offset = 0;
    DWORD action = 0;
    DWORD name_len = 0;
    std::memcpy(&next_offset,
                base + offsetof(FILE_NOTIFY_INFORMATION, NextEntryOffset),
                sizeof(next_offset));
    std::memcpy(&action, base + offsetof(FILE_NOTIFY_INFORMATION, Action),
                sizeof(action));
    std::memcpy(&name_len,
                base + offsetof(FILE_NOTIFY_INFORMATION, FileNameLength),
                sizeof(name_len));

    const size_t remaining = total - offset;
    const size_t remaining_name = remaining - kHeaderBytes;
    const size_t name_bytes = static_cast<size_t>(name_len);
    if (name_bytes == 0 || (name_bytes % sizeof(wchar_t)) != 0 ||
        name_bytes > remaining_name) {
      return SetError(
          error_out, "FILE_NOTIFY_INFORMATION.FileNameLength " +
                         std::to_string(name_len) + " invalid at offset " +
                         std::to_string(offset) +
                         " (remaining=" + std::to_string(remaining_name) + ")");
    }

    NotifyRecord rec;
    rec.action = action;
    rec.name.assign(name_bytes / sizeof(wchar_t), L'\0');
    std::memcpy(rec.name.data(), base + kHeaderBytes, name_bytes);
    parsed.push_back(std::move(rec));

    const size_t min_entry = kHeaderBytes + name_bytes;
    if (next_offset == 0) {
      const size_t trailing = remaining - min_entry;
      if (trailing >= kAlign) {
        return SetError(error_out,
                        "FILE_NOTIFY_INFORMATION has " +
                            std::to_string(trailing) +
                            " unparsed trailing bytes after final entry");
      }
      out->insert(out->end(), std::make_move_iterator(parsed.begin()),
                  std::make_move_iterator(parsed.end()));
      return true;
    }

    const size_t step = static_cast<size_t>(next_offset);
    if ((step % kAlign) != 0 || step < min_entry || step > remaining) {
      return SetError(error_out,
                      "FILE_NOTIFY_INFORMATION.NextEntryOffset " +
                          std::to_string(next_offset) + " invalid at offset " +
                          std::to_string(offset) +
                          " (min=" + std::to_string(min_entry) +
                          ", remaining=" + std::to_string(remaining) + ")");
    }
    offset += step;
  }

  return SetError(error_out,
                  "Truncated FILE_NOTIFY_INFORMATION header at offset " +
                      std::to_string(offset) + " of " + std::to_string(total) +
                      " bytes");
}

}  // namespace dokan_driver_test
