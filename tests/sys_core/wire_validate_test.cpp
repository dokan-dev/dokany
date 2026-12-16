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

#include "wire_validate.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>

namespace {

TEST(WireValidateTest, ValidateReplyFrameBoundariesAlignmentAndOverflow) {
  constexpr uint32_t kMaxU32 = std::numeric_limits<uint32_t>::max();
  constexpr uint32_t kMinHdr = 128u;
  uint32_t advance = 77u;

  EXPECT_FALSE(DokanCoreValidateReplyFrame(136u, kMinHdr, 136u, nullptr));

  // Below min_header_size zeroes out_advance and fails.
  EXPECT_FALSE(DokanCoreValidateReplyFrame(0u, kMinHdr, 256u, &advance));
  EXPECT_EQ(advance, 0u);
  advance = 5u;
  EXPECT_FALSE(DokanCoreValidateReplyFrame(127u, kMinHdr, 256u, &advance));
  EXPECT_EQ(advance, 0u);

  // Exceeds remaining bytes.
  advance = 5u;
  EXPECT_FALSE(DokanCoreValidateReplyFrame(136u, kMinHdr, 135u, &advance));
  EXPECT_EQ(advance, 0u);

  // Exact trailing frame (aligned and unaligned) advances by struct_size.
  ASSERT_TRUE(DokanCoreValidateReplyFrame(128u, kMinHdr, 128u, &advance));
  EXPECT_EQ(advance, 128u);
  ASSERT_TRUE(DokanCoreValidateReplyFrame(131u, kMinHdr, 131u, &advance));
  EXPECT_EQ(advance, 131u);
  ASSERT_TRUE(DokanCoreValidateReplyFrame(136u, kMinHdr, 136u, &advance));
  EXPECT_EQ(advance, 136u);

  // Non-trailing frames round up to 8 bytes and must still fit in remaining.
  ASSERT_TRUE(DokanCoreValidateReplyFrame(129u, kMinHdr, 136u, &advance));
  EXPECT_EQ(advance, 136u);
  ASSERT_TRUE(DokanCoreValidateReplyFrame(136u, kMinHdr, 272u, &advance));
  EXPECT_EQ(advance, 136u);
  ASSERT_TRUE(DokanCoreValidateReplyFrame(137u, kMinHdr, 280u, &advance));
  EXPECT_EQ(advance, 144u);

  // Unaligned frame whose 8-byte rounding overflows remaining fails.
  advance = 9u;
  EXPECT_FALSE(DokanCoreValidateReplyFrame(131u, kMinHdr, 135u, &advance));
  EXPECT_EQ(advance, 0u);
  advance = 9u;
  EXPECT_FALSE(DokanCoreValidateReplyFrame(129u, kMinHdr, 130u, &advance));
  EXPECT_EQ(advance, 0u);

  // UINT32_MAX - 7u boundary (guard against +7 wraparound).
  ASSERT_TRUE(DokanCoreValidateReplyFrame(kMaxU32 - 7u, kMinHdr, kMaxU32 - 7u,
                                          &advance));
  EXPECT_EQ(advance, kMaxU32 - 7u);
  ASSERT_TRUE(
      DokanCoreValidateReplyFrame(kMaxU32 - 7u, kMinHdr, kMaxU32, &advance));
  EXPECT_EQ(advance, kMaxU32 - 7u);

  advance = 9u;
  EXPECT_FALSE(
      DokanCoreValidateReplyFrame(kMaxU32 - 6u, kMinHdr, kMaxU32, &advance));
  EXPECT_EQ(advance, 0u);
  advance = 9u;
  EXPECT_FALSE(
      DokanCoreValidateReplyFrame(kMaxU32, kMinHdr, kMaxU32, &advance));
  EXPECT_EQ(advance, 0u);
}

TEST(WireValidateTest, ValidateReplyPayloadBoundsAndExemptions) {
  constexpr uint32_t kMaxU32 = std::numeric_limits<uint32_t>::max();
  constexpr uint32_t kBufOff = 128u;

  // struct_size < buffer_offset always fails, even when not reading inline.
  EXPECT_FALSE(DokanCoreValidateReplyPayload(127u, kBufOff, 0u, true));
  EXPECT_FALSE(DokanCoreValidateReplyPayload(127u, kBufOff, 0u, false));
  EXPECT_FALSE(DokanCoreValidateReplyPayload(0u, kBufOff, 0u, false));

  // Header-only frame (struct_size == 128).
  EXPECT_TRUE(DokanCoreValidateReplyPayload(128u, kBufOff, 0u, true));
  EXPECT_FALSE(DokanCoreValidateReplyPayload(128u, kBufOff, 1u, true));

  // Default 136-byte frame holds up to 8 inline bytes.
  EXPECT_TRUE(DokanCoreValidateReplyPayload(136u, kBufOff, 8u, true));
  EXPECT_FALSE(DokanCoreValidateReplyPayload(136u, kBufOff, 9u, true));
  EXPECT_FALSE(DokanCoreValidateReplyPayload(136u, kBufOff, kMaxU32, true));
  EXPECT_FALSE(DokanCoreValidateReplyPayload(136u, kBufOff,
                                             kMaxU32 - kBufOff + 1u, true));

  // Exempt replies (e.g. write bytes written, QuerySecurity required size).
  EXPECT_TRUE(DokanCoreValidateReplyPayload(128u, kBufOff, kMaxU32, false));
  EXPECT_TRUE(DokanCoreValidateReplyPayload(136u, kBufOff, 65536u, false));
}

TEST(WireValidateTest, ValidateTrailingSliceBoundariesAndWraparound) {
  constexpr uint32_t kMaxU32 = std::numeric_limits<uint32_t>::max();
  constexpr uint32_t kHdr = 80u;

  // header_size > total_bytes fails even when slice is empty.
  EXPECT_FALSE(DokanCoreValidateTrailingSlice(kHdr, 79u, 0u, 0u, 1024u));
  EXPECT_FALSE(DokanCoreValidateTrailingSlice(kHdr, 0u, 0u, 0u, 0u));

  // Empty slice requires offset == 0.
  EXPECT_TRUE(DokanCoreValidateTrailingSlice(kHdr, kHdr, 0u, 0u, 0u));
  EXPECT_TRUE(DokanCoreValidateTrailingSlice(kHdr, 200u, 0u, 0u, 16u));
  EXPECT_FALSE(DokanCoreValidateTrailingSlice(kHdr, 200u, kHdr, 0u, 16u));
  EXPECT_FALSE(DokanCoreValidateTrailingSlice(kHdr, 200u, 1u, 0u, 16u));

  // Valid non-empty slices.
  EXPECT_TRUE(DokanCoreValidateTrailingSlice(kHdr, 88u, kHdr, 8u, 8u));
  EXPECT_TRUE(DokanCoreValidateTrailingSlice(kHdr, 200u, 100u, 100u, 100u));

  // Overlaps header, exceeds max_length, or extends past total_bytes.
  EXPECT_FALSE(DokanCoreValidateTrailingSlice(kHdr, 200u, kHdr - 1u, 4u, 64u));
  EXPECT_FALSE(DokanCoreValidateTrailingSlice(kHdr, 200u, kHdr, 17u, 16u));
  EXPECT_FALSE(DokanCoreValidateTrailingSlice(kHdr, 88u, kHdr, 9u, 64u));
  EXPECT_FALSE(DokanCoreValidateTrailingSlice(kHdr, 88u, 89u, 1u, 64u));
  EXPECT_FALSE(DokanCoreValidateTrailingSlice(kHdr, 88u, 88u, 1u, 64u));

  // Overflow / wraparound at UINT32_MAX.
  EXPECT_TRUE(
      DokanCoreValidateTrailingSlice(kHdr, kMaxU32, kMaxU32 - 8u, 8u, kMaxU32));
  EXPECT_FALSE(
      DokanCoreValidateTrailingSlice(kHdr, kMaxU32, kMaxU32 - 8u, 9u, kMaxU32));
  EXPECT_FALSE(
      DokanCoreValidateTrailingSlice(kHdr, 200u, kMaxU32 - 4u, 16u, kMaxU32));
}

TEST(WireValidateTest, CalcEventInfoLengthBoundariesAndWraparound) {
  constexpr uint32_t kMaxU32 = std::numeric_limits<uint32_t>::max();
  constexpr uint32_t kMinStruct = 136u;
  constexpr uint32_t kBufOff = 128u;
  uint32_t length = 99u;

  EXPECT_FALSE(DokanCoreCalcEventInfoLength(kMinStruct, kBufOff, 0u, nullptr));

  // Invalid layout (min_struct_size < buffer_offset) zeroes output and fails.
  EXPECT_FALSE(DokanCoreCalcEventInfoLength(127u, kBufOff, 0u, &length));
  EXPECT_EQ(length, 0u);

  // Valid sizes at and above the inline 8-byte tail.
  ASSERT_TRUE(DokanCoreCalcEventInfoLength(kBufOff, kBufOff, 0u, &length));
  EXPECT_EQ(length, kBufOff);
  ASSERT_TRUE(DokanCoreCalcEventInfoLength(kMinStruct, kBufOff, 0u, &length));
  EXPECT_EQ(length, kMinStruct);
  ASSERT_TRUE(DokanCoreCalcEventInfoLength(kMinStruct, kBufOff, 7u, &length));
  EXPECT_EQ(length, kMinStruct);
  ASSERT_TRUE(DokanCoreCalcEventInfoLength(kMinStruct, kBufOff, 8u, &length));
  EXPECT_EQ(length, kMinStruct);
  ASSERT_TRUE(DokanCoreCalcEventInfoLength(kMinStruct, kBufOff, 9u, &length));
  EXPECT_EQ(length, 137u);
  ASSERT_TRUE(
      DokanCoreCalcEventInfoLength(kMinStruct, kBufOff, 4096u, &length));
  EXPECT_EQ(length, kBufOff + 4096u);
  ASSERT_TRUE(
      DokanCoreCalcEventInfoLength(kMinStruct, kBufOff, 131072u, &length));
  EXPECT_EQ(length, kBufOff + 131072u);

  // Largest non-wrapping 32-bit payload size (0xFFFFFF7F).
  ASSERT_TRUE(
      DokanCoreCalcEventInfoLength(kMinStruct, kBufOff, 0xFFFFFF7Fu, &length));
  EXPECT_EQ(length, kMaxU32);

  // Wrapping values fail closed instead of clamping to kMinStruct.
  for (uint32_t wrapping : {0xFFFFFF80u, 0xFFFFFFD8u, kMaxU32}) {
    length = 77u;
    EXPECT_FALSE(
        DokanCoreCalcEventInfoLength(kMinStruct, kBufOff, wrapping, &length));
    EXPECT_EQ(length, 0u);
  }
}

}  // namespace
