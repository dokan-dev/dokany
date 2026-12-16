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

#pragma once

#include "harness/dokan_headers.h"

#include <cstdint>
#include <string>
#include <vector>

namespace dokan_driver_test {

// Single decoded FILE_NOTIFY_INFORMATION entry.
struct NotifyRecord {
  DWORD action = 0;
  std::wstring name;
};

// Controls how TryParseNotifyRecords treats a zero-byte buffer.
enum class EmptyNotifyBehavior {
  kAllow,
  kReject,
};

// Parses a ReadDirectoryChangesW FILE_NOTIFY_INFORMATION buffer.
// Appends decoded records to *out only on success. On failure, leaves *out
// unchanged and writes a diagnostic to *error_out when non-null.
bool TryParseNotifyRecords(
    const uint8_t *buf, DWORD bytes, std::vector<NotifyRecord> *out,
    std::string *error_out,
    EmptyNotifyBehavior empty_behavior = EmptyNotifyBehavior::kAllow);

}  // namespace dokan_driver_test
