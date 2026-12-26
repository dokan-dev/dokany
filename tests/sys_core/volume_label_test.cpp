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

}  // namespace
