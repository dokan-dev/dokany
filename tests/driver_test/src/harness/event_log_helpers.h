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
FOR A PARTICULAR PURPOSE. See the GNU General Public License for more
details.

You should have received a copy of the GNU Lesser General Public License along
with this program. If not, see <http://www.gnu.org/licenses/>.
*/

#pragma once

#include "harness/dokan_headers.h"

#include <functional>
#include <string_view>

namespace dokan_driver_test {

using SystemEventLogStringCallback =
    std::function<void(const EVENTLOGRECORD &record, std::wstring_view text)>;

// Reads the newest RecordNumber currently present in the Windows System event
// log (0 if empty). Writes the Win32 error code to *error_out on failure.
bool QueryLatestSystemEventRecord(DWORD *record_out, DWORD *error_out);

// Scans Windows System event log records backwards until reaching a record with
// RecordNumber <= after_record (or EOF), invoking on_string for each insertion
// string in every newer record. When source_filter is non-empty, only records
// whose SourceName matches source_filter (case-insensitive ordinal) are
// visited. Writes the Win32 error code to *error_out on failure.
bool ScanSystemEventLogStringsAfter(
    DWORD after_record, const SystemEventLogStringCallback &on_string,
    DWORD *error_out, std::wstring_view source_filter = {});

}  // namespace dokan_driver_test
