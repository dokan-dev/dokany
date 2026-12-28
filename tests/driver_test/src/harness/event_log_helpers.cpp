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

#include "harness/event_log_helpers.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace dokan_driver_test {
namespace {

struct ScopedEventLog {
  HANDLE handle = nullptr;
  explicit ScopedEventLog(HANDLE h) noexcept : handle(h) {}
  ~ScopedEventLog() {
    if (handle != nullptr) {
      ::CloseEventLog(handle);
    }
  }
  ScopedEventLog(const ScopedEventLog &) = delete;
  ScopedEventLog &operator=(const ScopedEventLog &) = delete;
};

bool ReadEventLogChunk(HANDLE log, std::vector<uint8_t> *buf,
                       DWORD *bytes_read_out, bool *eof_out) {
  *bytes_read_out = 0;
  *eof_out = false;
  constexpr DWORD kFlags = EVENTLOG_BACKWARDS_READ | EVENTLOG_SEQUENTIAL_READ;
  DWORD min_needed = 0;
  if (::ReadEventLogW(log, kFlags, 0, buf->data(),
                      static_cast<DWORD>(buf->size()), bytes_read_out,
                      &min_needed) != FALSE) {
    return true;
  }
  const DWORD err = ::GetLastError();
  if (err == ERROR_HANDLE_EOF) {
    *eof_out = true;
    return true;
  }
  if (err != ERROR_INSUFFICIENT_BUFFER || min_needed == 0u) {
    return false;
  }
  buf->resize(min_needed);
  if (::ReadEventLogW(log, kFlags, 0, buf->data(),
                      static_cast<DWORD>(buf->size()), bytes_read_out,
                      &min_needed) != FALSE) {
    return true;
  }
  if (::GetLastError() == ERROR_HANDLE_EOF) {
    *eof_out = true;
    return true;
  }
  return false;
}

bool RecordMatchesSource(const uint8_t *rec_bytes, const EVENTLOGRECORD &rec,
                         std::wstring_view source_filter) {
  if (source_filter.empty()) {
    return true;
  }
  // Event Log source names are registry subkey names (at most 255 WCHARs).
  constexpr size_t kMaxSourceChars = 255u;
  size_t limit = rec.Length;
  if (rec.StringOffset >= sizeof(EVENTLOGRECORD) &&
      rec.StringOffset <= rec.Length) {
    limit = rec.StringOffset;
  }
  const size_t avail_chars = (limit - sizeof(EVENTLOGRECORD)) / sizeof(wchar_t);
  if (source_filter.size() > kMaxSourceChars ||
      source_filter.size() >= avail_chars) {
    return false;
  }
  std::array<wchar_t, kMaxSourceChars + 1u> buf{};
  const size_t copy_chars = source_filter.size() + 1u;
  std::memcpy(buf.data(), rec_bytes + sizeof(EVENTLOGRECORD),
              copy_chars * sizeof(wchar_t));
  if (buf[source_filter.size()] != L'\0' ||
      std::wstring_view(buf.data(), source_filter.size()).find(L'\0') !=
          std::wstring_view::npos) {
    return false;
  }
  const int len = static_cast<int>(source_filter.size());
  return ::CompareStringOrdinal(buf.data(), len, source_filter.data(), len,
                                /*bIgnoreCase=*/TRUE) == CSTR_EQUAL;
}

void VisitEventLogRecordStrings(const uint8_t *rec_bytes,
                                const EVENTLOGRECORD &rec,
                                const SystemEventLogStringCallback &on_string) {
  if (rec.NumStrings == 0 || rec.StringOffset < sizeof(EVENTLOGRECORD) ||
      rec.StringOffset >= rec.Length) {
    return;
  }
  const size_t avail_bytes = rec.Length - rec.StringOffset;
  const size_t avail_chars = avail_bytes / sizeof(wchar_t);
  if (avail_chars == 0u) {
    return;
  }
  std::wstring slab(avail_chars, L'\0');
  std::memcpy(slab.data(), rec_bytes + rec.StringOffset,
              avail_chars * sizeof(wchar_t));
  size_t pos = 0;
  for (WORD i = 0; i < rec.NumStrings && pos < slab.size(); ++i) {
    const size_t nul = slab.find(L'\0', pos);
    const size_t end = (nul == std::wstring::npos) ? slab.size() : nul;
    on_string(rec, std::wstring_view(slab.data() + pos, end - pos));
    pos = (nul == std::wstring::npos) ? slab.size() : (nul + 1u);
  }
}

}  // namespace

bool QueryLatestSystemEventRecord(DWORD *record_out, DWORD *error_out) {
  *record_out = 0;
  *error_out = ERROR_SUCCESS;
  ScopedEventLog log(::OpenEventLogW(nullptr, L"System"));
  if (log.handle == nullptr) {
    *error_out = ::GetLastError();
    return false;
  }
  std::vector<uint8_t> buf(64u * 1024u, 0u);
  DWORD bytes_read = 0;
  bool eof = false;
  if (!ReadEventLogChunk(log.handle, &buf, &bytes_read, &eof)) {
    *error_out = ::GetLastError();
    return false;
  }
  if (!eof && bytes_read >= sizeof(EVENTLOGRECORD)) {
    EVENTLOGRECORD rec{};
    std::memcpy(&rec, buf.data(), sizeof(rec));
    *record_out = rec.RecordNumber;
  }
  return true;
}

bool ScanSystemEventLogStringsAfter(
    DWORD after_record, const SystemEventLogStringCallback &on_string,
    DWORD *error_out, std::wstring_view source_filter) {
  *error_out = ERROR_SUCCESS;
  ScopedEventLog log(::OpenEventLogW(nullptr, L"System"));
  if (log.handle == nullptr) {
    *error_out = ::GetLastError();
    return false;
  }
  std::vector<uint8_t> buf(64u * 1024u, 0u);
  for (;;) {
    DWORD bytes_read = 0;
    bool eof = false;
    if (!ReadEventLogChunk(log.handle, &buf, &bytes_read, &eof)) {
      *error_out = ::GetLastError();
      return false;
    }
    if (eof || bytes_read == 0u) {
      return true;
    }
    size_t offset = 0;
    while (offset + sizeof(EVENTLOGRECORD) <= bytes_read) {
      EVENTLOGRECORD rec{};
      std::memcpy(&rec, buf.data() + offset, sizeof(rec));
      if (rec.Length < sizeof(EVENTLOGRECORD) ||
          rec.Length > bytes_read - offset) {
        *error_out = ERROR_INVALID_DATA;
        return false;
      }
      if (rec.RecordNumber <= after_record) {
        return true;
      }
      if (RecordMatchesSource(buf.data() + offset, rec, source_filter)) {
        VisitEventLogRecordStrings(buf.data() + offset, rec, on_string);
      }
      offset += rec.Length;
    }
  }
}

}  // namespace dokan_driver_test
