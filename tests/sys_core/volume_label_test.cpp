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
FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

You should have received a copy of the GNU Lesser General Public License along
with this program. If not, see <http://www.gnu.org/licenses/>.
*/

#include "volume_label.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>

namespace {

constexpr std::array<uint16_t, 6> kDokanLabel = {'D', 'O', 'K', 'A', 'N', 0u};
constexpr size_t kDokanLabelBytes = kDokanLabel.size() * sizeof(uint16_t);
constexpr uint16_t kSentinel = 0xBEEFu;

TEST(VolumeLabelTest, CopiesExactFitBuffer) {
  std::array<uint16_t, 6> out{};
  out.fill(kSentinel);
  size_t bytes_written = 99u;

  EXPECT_TRUE(DokanCoreCopyVolumeLabel(kDokanLabel.data(), kDokanLabelBytes,
                                       out.data(), kDokanLabelBytes,
                                       &bytes_written));
  EXPECT_EQ(bytes_written, kDokanLabelBytes);
  EXPECT_EQ(out, kDokanLabel);
}

TEST(VolumeLabelTest, CopiesIntoLargerBufferWithoutTouchingTail) {
  std::array<uint16_t, 10> out{};
  out.fill(kSentinel);
  size_t bytes_written = 0u;

  EXPECT_TRUE(
      DokanCoreCopyVolumeLabel(kDokanLabel.data(), kDokanLabelBytes, out.data(),
                               out.size() * sizeof(uint16_t), &bytes_written));
  EXPECT_EQ(bytes_written, kDokanLabelBytes);
  for (size_t i = 0; i < kDokanLabel.size(); ++i) {
    EXPECT_EQ(out[i], kDokanLabel[i]);
  }
  for (size_t i = kDokanLabel.size(); i < out.size(); ++i) {
    EXPECT_EQ(out[i], kSentinel);
  }
}

TEST(VolumeLabelTest, CopiesNulOnlyAndNonAsciiUtf16Labels) {
  const std::array<uint16_t, 1> nul_only = {0u};
  std::array<uint16_t, 2> small_out = {kSentinel, kSentinel};
  size_t bytes_written = 99u;
  EXPECT_TRUE(DokanCoreCopyVolumeLabel(nul_only.data(), sizeof(uint16_t),
                                       small_out.data(), sizeof(uint16_t),
                                       &bytes_written));
  EXPECT_EQ(bytes_written, sizeof(uint16_t));
  EXPECT_EQ(small_out[0], 0u);
  EXPECT_EQ(small_out[1], kSentinel);

  const std::array<uint16_t, 5> utf16_label = {'V', 0x00E9u, 0x3042u, 0x0031u,
                                               0u};
  const size_t utf16_bytes = utf16_label.size() * sizeof(uint16_t);
  std::array<uint16_t, 5> utf16_out{};
  utf16_out.fill(kSentinel);
  EXPECT_TRUE(DokanCoreCopyVolumeLabel(utf16_label.data(), utf16_bytes,
                                       utf16_out.data(), utf16_bytes,
                                       &bytes_written));
  EXPECT_EQ(bytes_written, utf16_bytes);
  EXPECT_EQ(utf16_out, utf16_label);
}

TEST(VolumeLabelTest, RejectsShortZeroAndNullOutputBuffer) {
  std::array<uint16_t, 6> out{};
  out.fill(kSentinel);
  size_t bytes_written = 42u;

  EXPECT_FALSE(DokanCoreCopyVolumeLabel(kDokanLabel.data(), kDokanLabelBytes,
                                        out.data(), kDokanLabelBytes - 1u,
                                        &bytes_written));
  EXPECT_EQ(bytes_written, 0u);
  EXPECT_EQ(out[0], kSentinel);

  bytes_written = 42u;
  EXPECT_FALSE(DokanCoreCopyVolumeLabel(kDokanLabel.data(), kDokanLabelBytes,
                                        out.data(), 0u, &bytes_written));
  EXPECT_EQ(bytes_written, 0u);

  bytes_written = 42u;
  EXPECT_FALSE(DokanCoreCopyVolumeLabel(kDokanLabel.data(), kDokanLabelBytes,
                                        nullptr, kDokanLabelBytes,
                                        &bytes_written));
  EXPECT_EQ(bytes_written, 0u);
}

TEST(VolumeLabelTest, RejectsInvalidLabelAndNullBytesWritten) {
  std::array<uint16_t, 6> out{};
  out.fill(kSentinel);
  size_t bytes_written = 42u;

  EXPECT_FALSE(DokanCoreCopyVolumeLabel(nullptr, kDokanLabelBytes, out.data(),
                                        kDokanLabelBytes, &bytes_written));
  EXPECT_EQ(bytes_written, 0u);

  bytes_written = 42u;
  EXPECT_FALSE(DokanCoreCopyVolumeLabel(kDokanLabel.data(), 0u, out.data(),
                                        kDokanLabelBytes, &bytes_written));
  EXPECT_EQ(bytes_written, 0u);

  bytes_written = 42u;
  EXPECT_FALSE(DokanCoreCopyVolumeLabel(kDokanLabel.data(), 1u, out.data(),
                                        kDokanLabelBytes, &bytes_written));
  EXPECT_EQ(bytes_written, 0u);

  bytes_written = 42u;
  EXPECT_FALSE(DokanCoreCopyVolumeLabel(kDokanLabel.data(),
                                        kDokanLabelBytes - 1u, out.data(),
                                        kDokanLabelBytes, &bytes_written));
  EXPECT_EQ(bytes_written, 0u);

  const std::array<uint16_t, 5> missing_nul = {'D', 'O', 'K', 'A', 'N'};
  bytes_written = 42u;
  EXPECT_FALSE(DokanCoreCopyVolumeLabel(
      missing_nul.data(), missing_nul.size() * sizeof(uint16_t), out.data(),
      kDokanLabelBytes, &bytes_written));
  EXPECT_EQ(bytes_written, 0u);

  EXPECT_FALSE(DokanCoreCopyVolumeLabel(kDokanLabel.data(), kDokanLabelBytes,
                                        out.data(), kDokanLabelBytes, nullptr));
  EXPECT_EQ(out[0], kSentinel);
}

struct PlanCase {
  uint32_t buffer_len;
  DOKAN_CORE_FS_VAR_STRING_STATUS status;
  uint32_t copy_bytes;
  uint32_t declared_length;
  uint32_t information;
};

void ExpectPlan(uint32_t min_struct_size, uint32_t name_offset,
                uint32_t name_bytes, bool report_full_length_on_overflow,
                bool allow_odd_partial_copy, const PlanCase &expected) {
  DOKAN_CORE_FS_VAR_STRING_PLAN plan = {99u, 98u, 97u};
  const DOKAN_CORE_FS_VAR_STRING_STATUS status = DokanCorePlanFsVarStringOutput(
      expected.buffer_len, min_struct_size, name_offset, name_bytes,
      report_full_length_on_overflow, allow_odd_partial_copy, &plan);
  EXPECT_EQ(status, expected.status);
  EXPECT_EQ(plan.copy_bytes, expected.copy_bytes);
  EXPECT_EQ(plan.declared_length, expected.declared_length);
  EXPECT_EQ(plan.information, expected.information);
}

TEST(VolumeLabelTest, PlanFsVarStringVolumeInfoExactAndOverflow) {
  constexpr uint32_t kMinSize = 24u;
  constexpr uint32_t kNameOffset = 18u;
  constexpr uint32_t kNameBytes = 10u;
  constexpr std::array<PlanCase, 11> kCases = {{
      {0u, DokanCoreFsVarStringTooSmall, 0u, 0u, 0u},
      {18u, DokanCoreFsVarStringTooSmall, 0u, 0u, 0u},
      {23u, DokanCoreFsVarStringTooSmall, 0u, 0u, 0u},
      {24u, DokanCoreFsVarStringOverflow, 6u, 10u, 24u},
      {25u, DokanCoreFsVarStringOverflow, 7u, 10u, 25u},
      {26u, DokanCoreFsVarStringOverflow, 8u, 10u, 26u},
      {27u, DokanCoreFsVarStringOverflow, 9u, 10u, 27u},
      {28u, DokanCoreFsVarStringOk, 10u, 10u, 28u},
      {31u, DokanCoreFsVarStringOk, 10u, 10u, 28u},
      {32u, DokanCoreFsVarStringOk, 10u, 10u, 28u},
      {UINT32_MAX, DokanCoreFsVarStringOk, 10u, 10u, 28u},
  }};
  for (const PlanCase &tc : kCases) {
    SCOPED_TRACE(tc.buffer_len);
    ExpectPlan(kMinSize, kNameOffset, kNameBytes,
               /*report_full_length_on_overflow=*/true,
               /*allow_odd_partial_copy=*/true, tc);
  }

  // Labels shorter than the trailing inline padding still report
  // name_offset + name_bytes rather than min_struct_size.
  ExpectPlan(kMinSize, kNameOffset, 0u, true, true,
             {24u, DokanCoreFsVarStringOk, 0u, 0u, 18u});
  ExpectPlan(kMinSize, kNameOffset, 2u, true, true,
             {24u, DokanCoreFsVarStringOk, 2u, 2u, 20u});
  ExpectPlan(kMinSize, kNameOffset, 6u, true, true,
             {24u, DokanCoreFsVarStringOk, 6u, 6u, 24u});

  // Full declared length combined with even-masked partial copy.
  ExpectPlan(kMinSize, kNameOffset, kNameBytes,
             /*report_full_length_on_overflow=*/true,
             /*allow_odd_partial_copy=*/false,
             {25u, DokanCoreFsVarStringOverflow, 6u, 10u, 24u});
}

TEST(VolumeLabelTest, PlanFsVarStringAttrInfoExactAndOverflow) {
  constexpr uint32_t kMinSize = 16u;
  constexpr uint32_t kNameOffset = 12u;
  constexpr uint32_t kNameBytes = 8u;
  constexpr std::array<PlanCase, 10> kEvenMaskedCases = {{
      {0u, DokanCoreFsVarStringTooSmall, 0u, 0u, 0u},
      {12u, DokanCoreFsVarStringTooSmall, 0u, 0u, 0u},
      {15u, DokanCoreFsVarStringTooSmall, 0u, 0u, 0u},
      {16u, DokanCoreFsVarStringOverflow, 4u, 4u, 16u},
      {17u, DokanCoreFsVarStringOverflow, 4u, 4u, 16u},
      {18u, DokanCoreFsVarStringOverflow, 6u, 6u, 18u},
      {19u, DokanCoreFsVarStringOverflow, 6u, 6u, 18u},
      {20u, DokanCoreFsVarStringOk, 8u, 8u, 20u},
      {21u, DokanCoreFsVarStringOk, 8u, 8u, 20u},
      {22u, DokanCoreFsVarStringOk, 8u, 8u, 20u},
  }};
  for (const PlanCase &tc : kEvenMaskedCases) {
    SCOPED_TRACE(tc.buffer_len);
    ExpectPlan(kMinSize, kNameOffset, kNameBytes,
               /*report_full_length_on_overflow=*/false,
               /*allow_odd_partial_copy=*/false, tc);
  }

  constexpr std::array<PlanCase, 10> kOddAllowedCases = {{
      {0u, DokanCoreFsVarStringTooSmall, 0u, 0u, 0u},
      {12u, DokanCoreFsVarStringTooSmall, 0u, 0u, 0u},
      {15u, DokanCoreFsVarStringTooSmall, 0u, 0u, 0u},
      {16u, DokanCoreFsVarStringOverflow, 4u, 4u, 16u},
      {17u, DokanCoreFsVarStringOverflow, 5u, 5u, 17u},
      {18u, DokanCoreFsVarStringOverflow, 6u, 6u, 18u},
      {19u, DokanCoreFsVarStringOverflow, 7u, 7u, 19u},
      {20u, DokanCoreFsVarStringOk, 8u, 8u, 20u},
      {21u, DokanCoreFsVarStringOk, 8u, 8u, 20u},
      {22u, DokanCoreFsVarStringOk, 8u, 8u, 20u},
  }};
  for (const PlanCase &tc : kOddAllowedCases) {
    SCOPED_TRACE(tc.buffer_len);
    ExpectPlan(kMinSize, kNameOffset, kNameBytes,
               /*report_full_length_on_overflow=*/false,
               /*allow_odd_partial_copy=*/true, tc);
  }
}

TEST(VolumeLabelTest, PlanFsVarStringInvalidInputs) {
  EXPECT_EQ(
      DokanCorePlanFsVarStringOutput(28u, 24u, 18u, 10u, true, true, nullptr),
      DokanCoreFsVarStringInvalid);

  // Odd UTF-16 byte lengths are rejected (even when buffer_len is too small).
  ExpectPlan(24u, 18u, 1u, true, true,
             {28u, DokanCoreFsVarStringInvalid, 0u, 0u, 0u});
  ExpectPlan(24u, 18u, 9u, false, false,
             {28u, DokanCoreFsVarStringInvalid, 0u, 0u, 0u});
  ExpectPlan(24u, 18u, UINT32_MAX, true, true,
             {0u, DokanCoreFsVarStringInvalid, 0u, 0u, 0u});

  // name_offset must not exceed min_struct_size; equality is allowed.
  ExpectPlan(18u, 19u, 4u, true, true,
             {64u, DokanCoreFsVarStringInvalid, 0u, 0u, 0u});
  ExpectPlan(24u, 25u, 0u, true, true,
             {64u, DokanCoreFsVarStringInvalid, 0u, 0u, 0u});
  ExpectPlan(0u, UINT32_MAX, 0u, true, true,
             {UINT32_MAX, DokanCoreFsVarStringInvalid, 0u, 0u, 0u});
  ExpectPlan(18u, 18u, 4u, true, true,
             {18u, DokanCoreFsVarStringOverflow, 0u, 4u, 18u});
  ExpectPlan(18u, 18u, 0u, true, true,
             {18u, DokanCoreFsVarStringOk, 0u, 0u, 18u});

  // UINT32_MAX addition overflow and exact non-overflowing even boundaries.
  constexpr uint32_t kOverflowEven = UINT32_MAX - 17u;  // 0xFFFFFFEEu
  constexpr uint32_t kMaxEven = UINT32_MAX - 19u;       // 0xFFFFFFECu
  ExpectPlan(24u, 18u, kOverflowEven, true, true,
             {UINT32_MAX, DokanCoreFsVarStringInvalid, 0u, 0u, 0u});
  ExpectPlan(24u, 18u, kMaxEven, true, true,
             {24u, DokanCoreFsVarStringOverflow, 6u, kMaxEven, 24u});
  ExpectPlan(24u, 18u, kMaxEven, true, true,
             {UINT32_MAX, DokanCoreFsVarStringOk, kMaxEven, kMaxEven,
              UINT32_MAX - 1u});
  ExpectPlan(
      24u, 19u, kMaxEven, true, true,
      {UINT32_MAX, DokanCoreFsVarStringOk, kMaxEven, kMaxEven, UINT32_MAX});
  ExpectPlan(24u, 19u, kOverflowEven, true, true,
             {UINT32_MAX, DokanCoreFsVarStringInvalid, 0u, 0u, 0u});
  ExpectPlan(UINT32_MAX, UINT32_MAX, 2u, true, true,
             {UINT32_MAX, DokanCoreFsVarStringInvalid, 0u, 0u, 0u});
  ExpectPlan(UINT32_MAX, UINT32_MAX, 0u, true, true,
             {UINT32_MAX, DokanCoreFsVarStringOk, 0u, 0u, UINT32_MAX});
}

struct VolReplyCase {
  bool is_success;
  bool is_buffer_overflow;
  uint32_t caller_buffer_len;
  uint32_t written_len;
  bool has_name_len;
  uint32_t name_len;
  DOKAN_CORE_VOL_REPLY_STATUS expected;
};

void ExpectVolReply(DOKAN_CORE_VOL_REPLY_KIND kind, uint32_t min_struct_size,
                    uint32_t min_header_bytes, bool allow_odd_attr_overflow,
                    const VolReplyCase &tc) {
  EXPECT_EQ(
      DokanCoreValidateQueryVolumeReply(
          kind, tc.is_success, tc.is_buffer_overflow, tc.caller_buffer_len,
          tc.written_len, min_struct_size, min_header_bytes, tc.has_name_len,
          tc.name_len, allow_odd_attr_overflow),
      tc.expected);
}

TEST(VolumeLabelTest, ValidateQueryVolumeReplyFixedClasses) {
  constexpr std::array<uint32_t, 2> kFixedSizes = {24u, 32u};
  for (const uint32_t min_size : kFixedSizes) {
    SCOPED_TRACE(min_size);
    const std::array<VolReplyCase, 15> cases = {{
        // Exact-size success replies within exact or larger caller buffers.
        {true, false, min_size, min_size, false, 0u, DokanCoreVolReplyOk},
        {true, false, min_size + 16u, min_size, false, 0u, DokanCoreVolReplyOk},
        {true, false, 128u, min_size, false, 0u, DokanCoreVolReplyOk},
        // Short or oversized success replies are rejected, even when
        // written_len fits inside caller_buffer_len.
        {true, false, min_size + 1u, min_size + 1u, false, 0u,
         DokanCoreVolReplyInvalid},
        {true, false, min_size + 16u, min_size + 1u, false, 0u,
         DokanCoreVolReplyInvalid},
        {true, false, min_size + 16u, min_size + 4u, false, 0u,
         DokanCoreVolReplyInvalid},
        {true, false, 128u, 128u, false, 0u, DokanCoreVolReplyInvalid},
        {true, false, min_size, 0u, false, 0u, DokanCoreVolReplyInvalid},
        {true, false, min_size, min_size - 1u, false, 0u,
         DokanCoreVolReplyInvalid},
        {true, false, min_size - 1u, min_size - 1u, false, 0u,
         DokanCoreVolReplyInvalid},
        {true, false, min_size, min_size + 1u, false, 0u,
         DokanCoreVolReplyInvalid},
        // Short-buffer kernel-caller overflow with zero bytes written.
        {false, true, 0u, 0u, false, 0u, DokanCoreVolReplyNoOutput},
        {false, true, min_size - 1u, 0u, false, 0u, DokanCoreVolReplyNoOutput},
        // Overflow rejected when caller fits min_size or writes any payload.
        {false, true, min_size, 0u, false, 0u, DokanCoreVolReplyInvalid},
        {false, true, min_size - 1u, 1u, false, 0u, DokanCoreVolReplyInvalid},
    }};
    for (size_t i = 0; i < cases.size(); ++i) {
      SCOPED_TRACE(i);
      ExpectVolReply(DokanCoreVolReplyFixed, min_size, min_size, false,
                     cases[i]);
    }
    // Overflow with a full fixed-size payload is also rejected.
    ExpectVolReply(
        DokanCoreVolReplyFixed, min_size, min_size, false,
        {false, true, min_size, min_size, false, 0u, DokanCoreVolReplyInvalid});
    // Callers may also pass min_header_bytes == 0 for fixed classes.
    ExpectVolReply(
        DokanCoreVolReplyFixed, min_size, 0u, false,
        {true, false, min_size, min_size, false, 0u, DokanCoreVolReplyOk});
  }
}

TEST(VolumeLabelTest, ValidateQueryVolumeReplyVolumeInfo) {
  constexpr uint32_t kMinSize = 24u;
  constexpr uint32_t kMinHeader = 18u;
  // Overflow VolumeLabelLength is capped at UINT16_MAX - 1 (65534, maximum
  // even UNICODE_STRING.Length) and UINT32_MAX - min_struct_size.
  constexpr uint32_t kMaxLabelBytes = static_cast<uint32_t>(UINT16_MAX) - 1u;
  constexpr uint32_t kOddAboveMax = static_cast<uint32_t>(UINT16_MAX);
  constexpr uint32_t kEvenAboveMax = static_cast<uint32_t>(UINT16_MAX) + 1u;
  constexpr uint32_t kStructWrapEven = UINT32_MAX - 19u;
  constexpr uint32_t kHeaderWrapOdd = UINT32_MAX - 18u;
  constexpr uint32_t kHeaderWrapEven = UINT32_MAX - 17u;

  constexpr std::array<VolReplyCase, 24> kCases = {{
      // Short replies (< 18) and missing name_len rejected on success/overflow.
      {true, false, 64u, 0u, false, 0u, DokanCoreVolReplyInvalid},
      {true, false, 64u, 17u, false, 0u, DokanCoreVolReplyInvalid},
      {true, false, 64u, 17u, true, 0u, DokanCoreVolReplyInvalid},
      {false, true, 64u, 17u, false, 0u, DokanCoreVolReplyInvalid},
      {true, false, 64u, 18u, false, 0u, DokanCoreVolReplyInvalid},
      {false, true, 64u, 18u, false, 0u, DokanCoreVolReplyInvalid},
      // written_len > caller_buffer_len rejected.
      {true, false, 24u, 25u, true, 6u, DokanCoreVolReplyInvalid},
      {false, true, 24u, 25u, true, 10u, DokanCoreVolReplyInvalid},
      // Short-buffer kernel-caller overflow with zero bytes written.
      {false, true, 0u, 0u, false, 0u, DokanCoreVolReplyNoOutput},
      {false, true, 23u, 0u, false, 0u, DokanCoreVolReplyNoOutput},
      {false, true, 24u, 0u, false, 0u, DokanCoreVolReplyInvalid},
      // Valid success replies (including empty label at 18 B and 18..23 B
      // direct kernel-mode caller buffer).
      {true, false, 24u, 18u, true, 0u, DokanCoreVolReplyOk},
      {true, false, 20u, 18u, true, 0u, DokanCoreVolReplyOk},
      {true, false, 28u, 28u, true, 10u, DokanCoreVolReplyOk},
      // Success rejects name_len > written_len - 18 and odd name_len.
      {true, false, 64u, 24u, true, 8u, DokanCoreVolReplyInvalid},
      {true, false, 25u, 25u, true, 7u, DokanCoreVolReplyInvalid},
      // Overflow permits full even label length (and odd written_len) up to
      // UINT16_MAX - 1 (65534), including MAX_PATH * 2 (520), rejecting odd
      // lengths, values above 65534, and 32-bit wrap values.
      {false, true, 25u, 25u, true, 10u, DokanCoreVolReplyOk},
      {false, true, 24u, 24u, true, 520u, DokanCoreVolReplyOk},
      {false, true, 24u, 24u, true, kMaxLabelBytes, DokanCoreVolReplyOk},
      {false, true, 24u, 24u, true, kOddAboveMax, DokanCoreVolReplyInvalid},
      {false, true, 24u, 24u, true, kEvenAboveMax, DokanCoreVolReplyInvalid},
      {false, true, 24u, 24u, true, kStructWrapEven, DokanCoreVolReplyInvalid},
      {false, true, 24u, 24u, true, kHeaderWrapOdd, DokanCoreVolReplyInvalid},
      {false, true, 24u, 24u, true, kHeaderWrapEven, DokanCoreVolReplyInvalid},
  }};
  for (size_t i = 0; i < kCases.size(); ++i) {
    SCOPED_TRACE(i);
    ExpectVolReply(DokanCoreVolReplyVolumeInfo, kMinSize, kMinHeader, true,
                   kCases[i]);
  }

  // Small odd name_len on overflow is rejected even when
  // allow_odd_attr_overflow is true.
  ExpectVolReply(DokanCoreVolReplyVolumeInfo, kMinSize, kMinHeader, true,
                 {false, true, 25u, 25u, true, 9u, DokanCoreVolReplyInvalid});
  // Exact UINT32_MAX - min_struct_size boundary when tighter than UINT16_MAX.
  ExpectVolReply(DokanCoreVolReplyVolumeInfo, UINT32_MAX - 10u, kMinHeader,
                 true, {false, true, 24u, 24u, true, 10u, DokanCoreVolReplyOk});
  ExpectVolReply(DokanCoreVolReplyVolumeInfo, UINT32_MAX - 10u, kMinHeader,
                 true,
                 {false, true, 24u, 24u, true, 12u, DokanCoreVolReplyInvalid});
}

TEST(VolumeLabelTest, ValidateQueryVolumeReplyAttributeInfo) {
  constexpr uint32_t kMinSize = 16u;
  constexpr uint32_t kMinHeader = 12u;

  constexpr std::array<VolReplyCase, 13> kCommonCases = {{
      // Short (< 12), missing name_len, and written > caller rejected.
      {true, false, 64u, 11u, false, 0u, DokanCoreVolReplyInvalid},
      {false, true, 64u, 11u, false, 0u, DokanCoreVolReplyInvalid},
      {true, false, 64u, 12u, false, 0u, DokanCoreVolReplyInvalid},
      {false, true, 16u, 17u, true, 4u, DokanCoreVolReplyInvalid},
      // Short-buffer kernel-caller overflow with zero bytes written.
      {false, true, 0u, 0u, false, 0u, DokanCoreVolReplyNoOutput},
      {false, true, 15u, 0u, false, 0u, DokanCoreVolReplyNoOutput},
      {false, true, 16u, 0u, false, 0u, DokanCoreVolReplyInvalid},
      // Valid success and even overflow replies.
      {true, false, 16u, 12u, true, 0u, DokanCoreVolReplyOk},
      {true, false, 20u, 20u, true, 8u, DokanCoreVolReplyOk},
      {false, true, 16u, 16u, true, 4u, DokanCoreVolReplyOk},
      // name_len > written_len - 12 rejected on both success and overflow.
      {true, false, 64u, 16u, true, 6u, DokanCoreVolReplyInvalid},
      {false, true, 17u, 17u, true, 8u, DokanCoreVolReplyInvalid},
      // Odd name_len on success is always rejected.
      {true, false, 17u, 17u, true, 5u, DokanCoreVolReplyInvalid},
  }};
  for (const bool allow_odd : {false, true}) {
    SCOPED_TRACE(allow_odd);
    for (size_t i = 0; i < kCommonCases.size(); ++i) {
      SCOPED_TRACE(i);
      ExpectVolReply(DokanCoreVolReplyAttributeInfo, kMinSize, kMinHeader,
                     allow_odd, kCommonCases[i]);
    }
  }

  // Odd name_len on overflow is gated by allow_odd_attr_overflow.
  ExpectVolReply(DokanCoreVolReplyAttributeInfo, kMinSize, kMinHeader,
                 /*allow_odd_attr_overflow=*/true,
                 {false, true, 17u, 17u, true, 5u, DokanCoreVolReplyOk});
  ExpectVolReply(DokanCoreVolReplyAttributeInfo, kMinSize, kMinHeader,
                 /*allow_odd_attr_overflow=*/false,
                 {false, true, 17u, 17u, true, 5u, DokanCoreVolReplyInvalid});
  ExpectVolReply(DokanCoreVolReplyAttributeInfo, kMinSize, kMinHeader,
                 /*allow_odd_attr_overflow=*/true,
                 {false, true, 19u, 19u, true, 7u, DokanCoreVolReplyOk});
  ExpectVolReply(DokanCoreVolReplyAttributeInfo, kMinSize, kMinHeader,
                 /*allow_odd_attr_overflow=*/false,
                 {false, true, 19u, 19u, true, 7u, DokanCoreVolReplyInvalid});
}

TEST(VolumeLabelTest, ValidateQueryVolumeReplyNonOutputStatuses) {
  // Both NT_ERROR and non-overflow NT_WARNING map to is_success=false and
  // is_buffer_overflow=false, yielding NoOutput even when written_len is
  // non-zero or exceeds caller_buffer_len.
  ExpectVolReply(DokanCoreVolReplyFixed, 24u, 24u, false,
                 {false, false, 64u, 0u, false, 0u, DokanCoreVolReplyNoOutput});
  ExpectVolReply(
      DokanCoreVolReplyFixed, 32u, 32u, false,
      {false, false, 32u, 32u, false, 0u, DokanCoreVolReplyNoOutput});
  ExpectVolReply(
      DokanCoreVolReplyVolumeInfo, 24u, 18u, true,
      {false, false, 24u, 100u, true, 999u, DokanCoreVolReplyNoOutput});
  ExpectVolReply(DokanCoreVolReplyAttributeInfo, 16u, 12u, true,
                 {false, false, 0u, 0u, false, 0u, DokanCoreVolReplyNoOutput});

  // Invalid helper arguments: contradictory status flags, inverted header/min
  // sizes, and unknown reply kind.
  ExpectVolReply(DokanCoreVolReplyFixed, 24u, 24u, false,
                 {true, true, 24u, 24u, false, 0u, DokanCoreVolReplyInvalid});
  ExpectVolReply(DokanCoreVolReplyVolumeInfo, 18u, 19u, true,
                 {false, false, 64u, 0u, false, 0u, DokanCoreVolReplyInvalid});
  // Use 3 (inside the 2-bit representable range [0, 3] of this unscoped enum
  // without a fixed underlying type) to stay UB-free under -fsanitize=enum.
  ExpectVolReply(static_cast<DOKAN_CORE_VOL_REPLY_KIND>(3), 24u, 18u, true,
                 {false, false, 64u, 0u, false, 0u, DokanCoreVolReplyInvalid});
}

}  // namespace
