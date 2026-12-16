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
#include "harness/dokan_headers.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace dokan_driver_test {
namespace {

constexpr size_t kHeaderBytes = offsetof(FILE_NOTIFY_INFORMATION, FileName);
constexpr size_t kAlign = alignof(FILE_NOTIFY_INFORMATION);

void AppendRawHeader(std::vector<uint8_t> *buf, DWORD next_offset, DWORD action,
                     DWORD name_len) {
  const size_t base = buf->size();
  buf->resize(base + kHeaderBytes, 0u);
  std::memcpy(
      buf->data() + base + offsetof(FILE_NOTIFY_INFORMATION, NextEntryOffset),
      &next_offset, sizeof(next_offset));
  std::memcpy(buf->data() + base + offsetof(FILE_NOTIFY_INFORMATION, Action),
              &action, sizeof(action));
  std::memcpy(
      buf->data() + base + offsetof(FILE_NOTIFY_INFORMATION, FileNameLength),
      &name_len, sizeof(name_len));
}

void AppendEntry(std::vector<uint8_t> *buf, DWORD next_offset, DWORD action,
                 std::wstring_view name) {
  const size_t name_bytes = name.size() * sizeof(wchar_t);
  AppendRawHeader(buf, next_offset, action, static_cast<DWORD>(name_bytes));
  if (name_bytes > 0) {
    const size_t name_pos = buf->size();
    buf->resize(name_pos + name_bytes, 0u);
    std::memcpy(buf->data() + name_pos, name.data(), name_bytes);
  }
}

void ExpectRejectedPreservesOutput(const char *label, const uint8_t *buf,
                                   DWORD bytes) {
  SCOPED_TRACE(label);
  std::vector<NotifyRecord> out = {{99u, L"keep"}};
  std::string error;
  EXPECT_FALSE(TryParseNotifyRecords(buf, bytes, &out, &error,
                                     EmptyNotifyBehavior::kAllow));
  EXPECT_FALSE(error.empty());
  ASSERT_EQ(out.size(), 1u);
  EXPECT_EQ(out[0].action, 99u);
  EXPECT_EQ(out[0].name, L"keep");
}

TEST(NotifyHelpersSuite, EmptyAndNullInputs) {
  const uint8_t dummy = 0;
  std::vector<NotifyRecord> out = {{7u, L"existing"}};
  std::string error = "untouched";

  EXPECT_TRUE(TryParseNotifyRecords(&dummy, 0u, &out, &error));
  EXPECT_TRUE(TryParseNotifyRecords(nullptr, 0u, &out, &error,
                                    EmptyNotifyBehavior::kAllow));
  EXPECT_EQ(error, "untouched");
  ASSERT_EQ(out.size(), 1u);
  EXPECT_EQ(out[0].action, 7u);
  EXPECT_EQ(out[0].name, L"existing");

  error.clear();
  EXPECT_FALSE(TryParseNotifyRecords(&dummy, 0u, &out, &error,
                                     EmptyNotifyBehavior::kReject));
  EXPECT_FALSE(error.empty());
  EXPECT_EQ(out.size(), 1u);

  error.clear();
  EXPECT_FALSE(TryParseNotifyRecords(nullptr, 0u, &out, &error,
                                     EmptyNotifyBehavior::kReject));
  EXPECT_FALSE(error.empty());
  EXPECT_EQ(out.size(), 1u);

  error.clear();
  EXPECT_FALSE(TryParseNotifyRecords(nullptr, static_cast<DWORD>(kHeaderBytes),
                                     &out, &error));
  EXPECT_FALSE(error.empty());
  EXPECT_EQ(out.size(), 1u);

  error.clear();
  EXPECT_FALSE(TryParseNotifyRecords(&dummy, 0u, nullptr, &error));
  EXPECT_FALSE(error.empty());

  std::vector<uint8_t> valid;
  AppendEntry(&valid, 0u, FILE_ACTION_ADDED, L"a");
  error.clear();
  EXPECT_FALSE(TryParseNotifyRecords(
      valid.data(), static_cast<DWORD>(valid.size()), nullptr, &error));
  EXPECT_FALSE(error.empty());

  EXPECT_FALSE(TryParseNotifyRecords(&dummy, 0u, &out, nullptr,
                                     EmptyNotifyBehavior::kReject));
  EXPECT_EQ(out.size(), 1u);
}

TEST(NotifyHelpersSuite, SingleMultipleUnalignedAndTrailingPadding) {
  for (size_t pad = 0; pad < kAlign; ++pad) {
    SCOPED_TRACE(pad);
    std::vector<uint8_t> buf;
    AppendEntry(&buf, 0u, FILE_ACTION_REMOVED, L"a");
    buf.resize(buf.size() + pad, 0xCCu);

    std::vector<NotifyRecord> out;
    std::string error;
    ASSERT_TRUE(TryParseNotifyRecords(
        buf.data(), static_cast<DWORD>(buf.size()), &out, &error))
        << error;
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].action, static_cast<DWORD>(FILE_ACTION_REMOVED));
    EXPECT_EQ(out[0].name, L"a");
  }

  std::vector<uint8_t> multi;
  AppendEntry(&multi, 16u, FILE_ACTION_RENAMED_OLD_NAME, L"a");
  multi.resize(16u, 0u);
  AppendEntry(&multi, 0u, FILE_ACTION_RENAMED_NEW_NAME, L"dir\\b.txt");

  for (size_t lead : {size_t{0}, size_t{1}, size_t{3}}) {
    SCOPED_TRACE(lead);
    std::vector<uint8_t> shifted(lead, 0xAAu);
    shifted.insert(shifted.end(), multi.begin(), multi.end());

    std::vector<NotifyRecord> out = {{42u, L"prior"}};
    std::string error;
    ASSERT_TRUE(TryParseNotifyRecords(shifted.data() + lead,
                                      static_cast<DWORD>(multi.size()), &out,
                                      &error, EmptyNotifyBehavior::kReject))
        << error;
    ASSERT_EQ(out.size(), 3u);
    EXPECT_EQ(out[0].action, 42u);
    EXPECT_EQ(out[0].name, L"prior");
    EXPECT_EQ(out[1].action, static_cast<DWORD>(FILE_ACTION_RENAMED_OLD_NAME));
    EXPECT_EQ(out[1].name, L"a");
    EXPECT_EQ(out[2].action, static_cast<DWORD>(FILE_ACTION_RENAMED_NEW_NAME));
    EXPECT_EQ(out[2].name, L"dir\\b.txt");
  }
}

TEST(NotifyHelpersSuite, RejectsMalformedRecordsWithoutMutatingOutput) {
  const std::vector<uint8_t> short_buf(kHeaderBytes - 1, 0u);
  ExpectRejectedPreservesOutput("header_1_byte", short_buf.data(), 1u);
  ExpectRejectedPreservesOutput("header_short", short_buf.data(),
                                static_cast<DWORD>(short_buf.size()));

  {
    std::vector<uint8_t> buf;
    AppendRawHeader(&buf, 0u, FILE_ACTION_ADDED, 0u);
    ExpectRejectedPreservesOutput("empty_name", buf.data(),
                                  static_cast<DWORD>(buf.size()));
  }
  {
    std::vector<uint8_t> buf;
    AppendRawHeader(&buf, 0u, FILE_ACTION_ADDED, 3u);
    buf.resize(buf.size() + 4u, 0u);
    ExpectRejectedPreservesOutput("odd_name_length", buf.data(),
                                  static_cast<DWORD>(buf.size()));
  }
  {
    std::vector<uint8_t> buf;
    AppendRawHeader(&buf, 0u, FILE_ACTION_ADDED, 4u);
    buf.resize(buf.size() + 2u, 0u);
    ExpectRejectedPreservesOutput("name_exceeds_buffer", buf.data(),
                                  static_cast<DWORD>(buf.size()));
  }
  {
    // Use an even near-max length (0xFFFFFFFE) so it bypasses the alignment
    // check and exercises name_bytes > remaining_name (and 32-bit wraparound).
    std::vector<uint8_t> buf;
    AppendRawHeader(&buf, 0u, FILE_ACTION_ADDED,
                    (std::numeric_limits<DWORD>::max)() - 1u);
    ExpectRejectedPreservesOutput("name_length_near_max_even_dword", buf.data(),
                                  static_cast<DWORD>(buf.size()));
  }
  {
    std::vector<uint8_t> buf;
    AppendEntry(&buf, 0u, FILE_ACTION_ADDED, L"a");
    buf.resize(buf.size() + kAlign, 0u);
    ExpectRejectedPreservesOutput("trailing_bytes_at_alignment", buf.data(),
                                  static_cast<DWORD>(buf.size()));
  }
  {
    std::vector<uint8_t> buf;
    AppendEntry(&buf, 14u, FILE_ACTION_ADDED, L"a");
    buf.resize(32u, 0u);
    ExpectRejectedPreservesOutput("unaligned_next_offset", buf.data(),
                                  static_cast<DWORD>(buf.size()));
  }
  {
    std::vector<uint8_t> buf;
    AppendEntry(&buf, 12u, FILE_ACTION_ADDED, L"a");
    buf.resize(32u, 0u);
    ExpectRejectedPreservesOutput("next_offset_smaller_than_entry", buf.data(),
                                  static_cast<DWORD>(buf.size()));
  }
  {
    std::vector<uint8_t> buf;
    AppendEntry(&buf, 32u, FILE_ACTION_ADDED, L"a");
    buf.resize(28u, 0u);
    ExpectRejectedPreservesOutput("next_offset_past_end", buf.data(),
                                  static_cast<DWORD>(buf.size()));
  }
  for (const DWORD wrapping_step : {DWORD{0xFFFFFFFCu}, DWORD{0xFFFFFFF0u}}) {
    // Place the wrapping NextEntryOffset at offset 16 so 16 + step wraps to 12
    // or 0 modulo 2^32, also verifying atomic rollback of the valid first item.
    std::vector<uint8_t> buf;
    AppendEntry(&buf, 16u, FILE_ACTION_ADDED, L"a");
    buf.resize(16u, 0u);
    AppendEntry(&buf, wrapping_step, FILE_ACTION_MODIFIED, L"b");
    ExpectRejectedPreservesOutput(wrapping_step == 0xFFFFFFF0u
                                      ? "next_offset_wraps_to_zero"
                                      : "next_offset_wraps_into_first_entry",
                                  buf.data(), static_cast<DWORD>(buf.size()));
  }
  {
    std::vector<uint8_t> buf;
    AppendEntry(&buf, 16u, FILE_ACTION_ADDED, L"a");
    buf.resize(16u, 0u);
    ExpectRejectedPreservesOutput("next_offset_exact_end", buf.data(),
                                  static_cast<DWORD>(buf.size()));
  }
  {
    std::vector<uint8_t> buf;
    AppendEntry(&buf, 16u, FILE_ACTION_ADDED, L"a");
    buf.resize(16u + kHeaderBytes - 1, 0u);
    ExpectRejectedPreservesOutput("truncated_second_header", buf.data(),
                                  static_cast<DWORD>(buf.size()));
  }
  {
    std::vector<uint8_t> buf;
    AppendEntry(&buf, 16u, FILE_ACTION_ADDED, L"ok");
    buf.resize(16u, 0u);
    AppendRawHeader(&buf, 0u, FILE_ACTION_MODIFIED, 0u);
    ExpectRejectedPreservesOutput("valid_first_malformed_second", buf.data(),
                                  static_cast<DWORD>(buf.size()));
  }
}

}  // namespace
}  // namespace dokan_driver_test
