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

#include <algorithm>
#include <cstdint>
#include <limits>
#include <vector>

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

TEST(WireValidateTest, ValidateReplyPayloadStrictInlineBounds) {
  constexpr uint32_t kMaxU32 = std::numeric_limits<uint32_t>::max();
  constexpr uint32_t kBufOff = 128u;

  // struct_size < buffer_offset always fails.
  EXPECT_FALSE(DokanCoreValidateReplyPayload(127u, kBufOff, 0u));
  EXPECT_FALSE(DokanCoreValidateReplyPayload(0u, kBufOff, 0u));
  EXPECT_FALSE(DokanCoreValidateReplyPayload(0u, kBufOff, kMaxU32));

  // Header-only frame (struct_size == 128) allows zero inline bytes only.
  EXPECT_TRUE(DokanCoreValidateReplyPayload(128u, kBufOff, 0u));
  EXPECT_FALSE(DokanCoreValidateReplyPayload(128u, kBufOff, 1u));
  EXPECT_FALSE(DokanCoreValidateReplyPayload(128u, kBufOff, kMaxU32));

  // Default 136-byte frame holds up to 8 inline bytes; no per-IRP exemptions.
  EXPECT_TRUE(DokanCoreValidateReplyPayload(136u, kBufOff, 0u));
  EXPECT_TRUE(DokanCoreValidateReplyPayload(136u, kBufOff, 8u));
  EXPECT_FALSE(DokanCoreValidateReplyPayload(136u, kBufOff, 9u));
  EXPECT_FALSE(DokanCoreValidateReplyPayload(136u, kBufOff, 65536u));
  EXPECT_FALSE(DokanCoreValidateReplyPayload(136u, kBufOff, kMaxU32));
  EXPECT_FALSE(
      DokanCoreValidateReplyPayload(136u, kBufOff, kMaxU32 - kBufOff + 1u));

  // Upper-bound uint32_t frame sizes without overflow.
  EXPECT_TRUE(
      DokanCoreValidateReplyPayload(kMaxU32, kBufOff, kMaxU32 - kBufOff));
  EXPECT_FALSE(
      DokanCoreValidateReplyPayload(kMaxU32, kBufOff, kMaxU32 - kBufOff + 1u));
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

void WriteLeU16(uint8_t *dst, uint16_t value) {
  dst[0] = static_cast<uint8_t>(value & 0xffu);
  dst[1] = static_cast<uint8_t>((value >> 8u) & 0xffu);
}

void WriteLeU32(uint8_t *dst, uint32_t value) {
  dst[0] = static_cast<uint8_t>(value & 0xffu);
  dst[1] = static_cast<uint8_t>((value >> 8u) & 0xffu);
  dst[2] = static_cast<uint8_t>((value >> 16u) & 0xffu);
  dst[3] = static_cast<uint8_t>((value >> 24u) & 0xffu);
}

TEST(WireValidateTest, CalcMountPointReparseSizeBoundariesAndOverflow) {
  constexpr uint32_t kMaxU32 = std::numeric_limits<uint32_t>::max();
  constexpr uint32_t kPathBufOff = 16u;
  constexpr uint32_t kHeaderSize = 8u;
  constexpr uint32_t kMaxReparse = 16384u;

  uint32_t total = 1u;
  uint16_t data_len = 2u;
  uint16_t subst_bytes = 3u;
  uint16_t print_off = 4u;

  // Null output pointers fail closed and zero non-null outputs.
  EXPECT_FALSE(DokanCoreCalcMountPointReparseSize(
      10u, kPathBufOff, kHeaderSize, kMaxReparse, nullptr, &data_len,
      &subst_bytes, &print_off));
  EXPECT_EQ(data_len, 0u);
  EXPECT_EQ(subst_bytes, 0u);
  EXPECT_EQ(print_off, 0u);

  // Invalid layout parameters fail closed.
  EXPECT_FALSE(DokanCoreCalcMountPointReparseSize(
      10u, 4u, kHeaderSize, kMaxReparse, &total, &data_len, &subst_bytes,
      &print_off));
  EXPECT_FALSE(DokanCoreCalcMountPointReparseSize(
      10u, kPathBufOff, kHeaderSize, kPathBufOff - 1u, &total, &data_len,
      &subst_bytes, &print_off));

  // Zero and odd target lengths fail closed.
  for (uint32_t bad_target : {0u, 1u, 3u}) {
    total = 9u;
    EXPECT_FALSE(DokanCoreCalcMountPointReparseSize(
        bad_target, kPathBufOff, kHeaderSize, kMaxReparse, &total, &data_len,
        &subst_bytes, &print_off));
    EXPECT_EQ(total, 0u);
  }

  // Minimum valid 2-byte UTF-16 target.
  ASSERT_TRUE(DokanCoreCalcMountPointReparseSize(2u, kPathBufOff, kHeaderSize,
                                                 kMaxReparse, &total, &data_len,
                                                 &subst_bytes, &print_off));
  EXPECT_EQ(total, 24u);
  EXPECT_EQ(data_len, 16u);
  EXPECT_EQ(subst_bytes, 4u);
  EXPECT_EQ(print_off, 6u);

  // Exact maximum fit for 16384-byte NTFS reparse buffer: 16 + (16362 + 6).
  ASSERT_TRUE(DokanCoreCalcMountPointReparseSize(
      16362u, kPathBufOff, kHeaderSize, kMaxReparse, &total, &data_len,
      &subst_bytes, &print_off));
  EXPECT_EQ(total, kMaxReparse);
  EXPECT_EQ(data_len, 16376u);
  EXPECT_EQ(subst_bytes, 16364u);
  EXPECT_EQ(print_off, 16366u);

  // Exceeding MAXIMUM_REPARSE_DATA_BUFFER_SIZE by 2 bytes (16364) fails.
  total = 9u;
  EXPECT_FALSE(DokanCoreCalcMountPointReparseSize(
      16364u, kPathBufOff, kHeaderSize, kMaxReparse, &total, &data_len,
      &subst_bytes, &print_off));
  EXPECT_EQ(total, 0u);

  // 16-bit PrintNameOffset / SubstituteNameLength / ReparseDataLength overflow
  // guards even when max_reparse_bytes is raised above 64 KiB.
  for (uint32_t overflow_target : {65522u, 65530u, 65532u, 65534u, 65535u,
                                   kMaxU32 - 4u, kMaxU32 - 2u, kMaxU32}) {
    total = 9u;
    data_len = 8u;
    subst_bytes = 7u;
    print_off = 6u;
    EXPECT_FALSE(DokanCoreCalcMountPointReparseSize(
        overflow_target, kPathBufOff, kHeaderSize, 131072u, &total, &data_len,
        &subst_bytes, &print_off));
    EXPECT_EQ(total, 0u);
    EXPECT_EQ(data_len, 0u);
    EXPECT_EQ(subst_bytes, 0u);
    EXPECT_EQ(print_off, 0u);
  }
}

TEST(WireValidateTest, ParseMountPointReparseTargetValidation) {
  constexpr uint32_t kPathBufOff = 16u;
  constexpr uint32_t kHeaderSize = 8u;
  constexpr uint32_t kMountTag = 0xA0000003u;

  uint32_t subst_off = 99u;
  uint32_t subst_bytes = 88u;

  // Null arguments fail closed.
  EXPECT_FALSE(DokanCoreParseMountPointReparseTarget(nullptr, 32u, kPathBufOff,
                                                     kHeaderSize, kMountTag,
                                                     &subst_off, &subst_bytes));
  EXPECT_EQ(subst_off, 0u);
  EXPECT_EQ(subst_bytes, 0u);

  // Valid buffer with SubstituteName at offset 4 inside PathBuffer.
  std::vector<uint8_t> buf(48u, 0u);
  WriteLeU32(buf.data(), kMountTag);
  WriteLeU16(buf.data() + 4u, 32u);   // ReparseDataLength: 8 + 32 = 40 <= 48.
  WriteLeU16(buf.data() + 8u, 4u);    // SubstituteNameOffset
  WriteLeU16(buf.data() + 10u, 12u);  // SubstituteNameLength
  ASSERT_TRUE(DokanCoreParseMountPointReparseTarget(
      buf.data(), static_cast<uint32_t>(buf.size()), kPathBufOff, kHeaderSize,
      kMountTag, &subst_off, &subst_bytes));
  EXPECT_EQ(subst_off, kPathBufOff + 4u);
  EXPECT_EQ(subst_bytes, 12u);

  // Wrong reparse tag fails.
  std::vector<uint8_t> bad = buf;
  WriteLeU32(bad.data(), 0xA000000Cu);  // IO_REPARSE_TAG_SYMLINK
  EXPECT_FALSE(DokanCoreParseMountPointReparseTarget(
      bad.data(), static_cast<uint32_t>(bad.size()), kPathBufOff, kHeaderSize,
      kMountTag, &subst_off, &subst_bytes));
  EXPECT_EQ(subst_off, 0u);
  EXPECT_EQ(subst_bytes, 0u);

  // Truncated buffer shorter than path_buffer_offset fails.
  EXPECT_FALSE(DokanCoreParseMountPointReparseTarget(
      buf.data(), kPathBufOff - 1u, kPathBufOff, kHeaderSize, kMountTag,
      &subst_off, &subst_bytes));

  // ReparseDataLength exceeding buf_bytes fails.
  bad = buf;
  WriteLeU16(bad.data() + 4u, 41u);  // 8 + 41 = 49 > 48.
  EXPECT_FALSE(DokanCoreParseMountPointReparseTarget(
      bad.data(), static_cast<uint32_t>(bad.size()), kPathBufOff, kHeaderSize,
      kMountTag, &subst_off, &subst_bytes));

  // ReparseDataLength smaller than MountPointReparseBuffer fixed header fails.
  bad = buf;
  WriteLeU16(bad.data() + 4u, 6u);  // 8 + 6 = 14 < 16.
  EXPECT_FALSE(DokanCoreParseMountPointReparseTarget(
      bad.data(), static_cast<uint32_t>(bad.size()), kPathBufOff, kHeaderSize,
      kMountTag, &subst_off, &subst_bytes));

  // Zero SubstituteNameLength fails.
  bad = buf;
  WriteLeU16(bad.data() + 10u, 0u);
  EXPECT_FALSE(DokanCoreParseMountPointReparseTarget(
      bad.data(), static_cast<uint32_t>(bad.size()), kPathBufOff, kHeaderSize,
      kMountTag, &subst_off, &subst_bytes));

  // Odd SubstituteNameOffset or SubstituteNameLength fails.
  bad = buf;
  WriteLeU16(bad.data() + 8u, 3u);
  EXPECT_FALSE(DokanCoreParseMountPointReparseTarget(
      bad.data(), static_cast<uint32_t>(bad.size()), kPathBufOff, kHeaderSize,
      kMountTag, &subst_off, &subst_bytes));

  bad = buf;
  WriteLeU16(bad.data() + 10u, 11u);
  EXPECT_FALSE(DokanCoreParseMountPointReparseTarget(
      bad.data(), static_cast<uint32_t>(bad.size()), kPathBufOff, kHeaderSize,
      kMountTag, &subst_off, &subst_bytes));

  // Wrapping 16-bit SubstituteNameOffset + SubstituteNameLength (65534 + 4)
  // fails cleanly.
  bad = buf;
  WriteLeU16(bad.data() + 8u, 65534u);
  WriteLeU16(bad.data() + 10u, 4u);
  EXPECT_FALSE(DokanCoreParseMountPointReparseTarget(
      bad.data(), static_cast<uint32_t>(bad.size()), kPathBufOff, kHeaderSize,
      kMountTag, &subst_off, &subst_bytes));
}

TEST(WireValidateTest, ValidateMountDevNameBoundariesAndAlignment) {
  constexpr uint32_t kMaxU32 = std::numeric_limits<uint32_t>::max();
  constexpr uint16_t kMaxU16 = std::numeric_limits<uint16_t>::max();
  constexpr uint32_t kNameOff = 2u;

  // Buffer shorter than name_offset fails even for zero-length names.
  EXPECT_FALSE(DokanCoreValidateMountDevName(0u, kNameOff, 0u));
  EXPECT_FALSE(DokanCoreValidateMountDevName(1u, kNameOff, 0u));

  // Zero-length name succeeds once buffer_len >= name_offset.
  EXPECT_TRUE(DokanCoreValidateMountDevName(kNameOff, kNameOff, 0u));
  EXPECT_TRUE(DokanCoreValidateMountDevName(64u, kNameOff, 0u));

  // Odd UTF-16 byte lengths are always rejected, even when buffer is large.
  EXPECT_FALSE(DokanCoreValidateMountDevName(64u, kNameOff, 1u));
  EXPECT_FALSE(DokanCoreValidateMountDevName(64u, kNameOff, 3u));
  EXPECT_FALSE(DokanCoreValidateMountDevName(kMaxU32, kNameOff, kMaxU16));

  // Exact fit and overflow by 1 or 2 bytes.
  EXPECT_TRUE(DokanCoreValidateMountDevName(4u, kNameOff, 2u));
  EXPECT_FALSE(DokanCoreValidateMountDevName(3u, kNameOff, 2u));
  EXPECT_TRUE(DokanCoreValidateMountDevName(kNameOff + 28u, kNameOff, 28u));
  EXPECT_FALSE(DokanCoreValidateMountDevName(kNameOff + 27u, kNameOff, 28u));

  // Largest even uint16_t (65534) at exact fit and 1 byte short.
  EXPECT_TRUE(
      DokanCoreValidateMountDevName(kNameOff + 65534u, kNameOff, 65534u));
  EXPECT_FALSE(
      DokanCoreValidateMountDevName(kNameOff + 65533u, kNameOff, 65534u));

  // High buffer_len and name_offset near UINT32_MAX without wraparound.
  EXPECT_TRUE(DokanCoreValidateMountDevName(kMaxU32, kMaxU32, 0u));
  EXPECT_FALSE(DokanCoreValidateMountDevName(kMaxU32, kMaxU32, 2u));
  EXPECT_TRUE(DokanCoreValidateMountDevName(kMaxU32, kMaxU32 - 2u, 2u));
  EXPECT_FALSE(DokanCoreValidateMountDevName(kMaxU32 - 1u, kMaxU32, 0u));
}

TEST(WireValidateTest, ValidateQueryPathRequestBoundaries) {
  constexpr uint32_t kMaxU32 = std::numeric_limits<uint32_t>::max();
  constexpr uint32_t kMaxU16 = std::numeric_limits<uint16_t>::max();
  constexpr uint32_t kMaxEvenU16 = kMaxU16 - 1u;  // 65534
  // FIELD_OFFSET(QUERY_PATH_REQUEST, FilePathName) on 64-bit (sizeof is 24).
  constexpr uint32_t kPathOff = 16u;

  // Buffer shorter than path_offset fails even for zero-length paths.
  EXPECT_FALSE(DokanCoreValidateQueryPathRequest(0u, kPathOff, 0u));
  EXPECT_FALSE(DokanCoreValidateQueryPathRequest(15u, kPathOff, 0u));

  // Header-only and 1-3 UTF-16 code unit buffers (16-22 bytes, below sizeof 24)
  // as well as 24-byte and padded buffers.
  EXPECT_TRUE(DokanCoreValidateQueryPathRequest(16u, kPathOff, 0u));
  EXPECT_FALSE(DokanCoreValidateQueryPathRequest(16u, kPathOff, 2u));
  EXPECT_TRUE(DokanCoreValidateQueryPathRequest(17u, kPathOff, 0u));
  EXPECT_FALSE(DokanCoreValidateQueryPathRequest(17u, kPathOff, 2u));
  EXPECT_TRUE(DokanCoreValidateQueryPathRequest(18u, kPathOff, 2u));
  EXPECT_FALSE(DokanCoreValidateQueryPathRequest(18u, kPathOff, 4u));
  EXPECT_TRUE(DokanCoreValidateQueryPathRequest(20u, kPathOff, 4u));
  EXPECT_TRUE(DokanCoreValidateQueryPathRequest(22u, kPathOff, 6u));
  EXPECT_FALSE(DokanCoreValidateQueryPathRequest(22u, kPathOff, 8u));
  EXPECT_TRUE(DokanCoreValidateQueryPathRequest(24u, kPathOff, 8u));
  EXPECT_FALSE(DokanCoreValidateQueryPathRequest(24u, kPathOff, 10u));
  EXPECT_TRUE(DokanCoreValidateQueryPathRequest(64u, kPathOff, 8u));

  // Odd UTF-16 byte lengths are always rejected, even when the buffer fits.
  for (uint32_t odd_len : {1u, 3u, 5u, kMaxEvenU16 - 1u}) {
    SCOPED_TRACE(odd_len);
    EXPECT_FALSE(DokanCoreValidateQueryPathRequest(kMaxU32, kPathOff, odd_len));
  }

  // Largest even 16-bit length (65534) succeeds when it fits and fails 1 byte
  // short.
  EXPECT_TRUE(DokanCoreValidateQueryPathRequest(kPathOff + kMaxEvenU16,
                                                kPathOff, kMaxEvenU16));
  EXPECT_TRUE(
      DokanCoreValidateQueryPathRequest(kMaxU32, kPathOff, kMaxEvenU16));
  EXPECT_FALSE(DokanCoreValidateQueryPathRequest(kPathOff + kMaxEvenU16 - 1u,
                                                 kPathOff, kMaxEvenU16));

  // Lengths above 65534 fail without truncating to uint16_t or overflowing
  // uint32_t (including 65536/65538, whose low 16 bits are 0/2).
  for (uint32_t bad_len : {kMaxU16, 65536u, 65538u, kMaxU32 - kPathOff + 1u,
                           kMaxU32 - 1u, kMaxU32}) {
    SCOPED_TRACE(bad_len);
    EXPECT_FALSE(DokanCoreValidateQueryPathRequest(24u, kPathOff, bad_len));
    EXPECT_FALSE(DokanCoreValidateQueryPathRequest(kMaxU32, kPathOff, bad_len));
  }

  // High buffer_len and path_offset near UINT32_MAX without wraparound.
  EXPECT_TRUE(DokanCoreValidateQueryPathRequest(kMaxU32, kMaxU32, 0u));
  EXPECT_FALSE(DokanCoreValidateQueryPathRequest(kMaxU32, kMaxU32, 2u));
  EXPECT_TRUE(DokanCoreValidateQueryPathRequest(kMaxU32, kMaxU32 - 2u, 2u));
  EXPECT_FALSE(DokanCoreValidateQueryPathRequest(kMaxU32 - 1u, kMaxU32, 0u));
}

TEST(WireValidateTest, ValidateCountedUtf16LEAlignmentEmptyAndEmbeddedNul) {
  // Empty input reads zero bytes (even with NULL pointer) and obeys
  // allow_empty.
  EXPECT_TRUE(DokanCoreValidateCountedUtf16LE(nullptr, 0u, true));
  EXPECT_FALSE(DokanCoreValidateCountedUtf16LE(nullptr, 0u, false));
  const uint8_t dummy[2] = {0x41u, 0x00u};
  EXPECT_TRUE(DokanCoreValidateCountedUtf16LE(dummy, 0u, true));
  EXPECT_FALSE(DokanCoreValidateCountedUtf16LE(dummy, 0u, false));

  // NULL pointer with non-zero length fails closed.
  EXPECT_FALSE(DokanCoreValidateCountedUtf16LE(nullptr, 2u, true));
  EXPECT_FALSE(DokanCoreValidateCountedUtf16LE(nullptr, 1u, true));

  // Odd byte lengths always fail, even with valid UTF-16LE bytes.
  const uint8_t valid_ascii_le[] = {
      'M', 0x00u, ':', 0x00u, '\\', 0x00u, 'x', 0x00u,
  };
  for (uint32_t odd_len : {1u, 3u, 5u, 7u}) {
    EXPECT_FALSE(
        DokanCoreValidateCountedUtf16LE(valid_ascii_le, odd_len, true));
    EXPECT_FALSE(
        DokanCoreValidateCountedUtf16LE(valid_ascii_le, odd_len, false));
  }

  // Valid UTF-16LE including high-byte-only 0x00 (ASCII) and low-byte-only
  // 0x00 (e.g. U+0100).
  const uint8_t mixed_le[] = {0x41u, 0x00u, 0x00u, 0x01u, 0xFFu, 0xFEu};
  EXPECT_TRUE(
      DokanCoreValidateCountedUtf16LE(mixed_le, sizeof(mixed_le), false));

  // Unaligned base pointer (offset by 1 byte) scans safely without UB.
  std::vector<uint8_t> unaligned(1u + sizeof(valid_ascii_le), 0xAAu);
  for (size_t i = 0u; i < sizeof(valid_ascii_le); ++i) {
    unaligned[1u + i] = valid_ascii_le[i];
  }
  EXPECT_TRUE(DokanCoreValidateCountedUtf16LE(
      unaligned.data() + 1u, static_cast<uint32_t>(sizeof(valid_ascii_le)),
      false));

  // Embedded NUL at start, middle, and end fails closed (including unaligned).
  const uint8_t nul_start[] = {0x00u, 0x00u, 'M', 0x00u};
  const uint8_t nul_mid[] = {'M', 0x00u, 0x00u, 0x00u, ':', 0x00u};
  const uint8_t nul_end[] = {'M', 0x00u, ':', 0x00u, 0x00u, 0x00u};
  EXPECT_FALSE(
      DokanCoreValidateCountedUtf16LE(nul_start, sizeof(nul_start), true));
  EXPECT_FALSE(DokanCoreValidateCountedUtf16LE(nul_mid, sizeof(nul_mid), true));
  EXPECT_FALSE(DokanCoreValidateCountedUtf16LE(nul_end, sizeof(nul_end), true));

  unaligned[1u + 2u] = 0x00u;
  unaligned[1u + 3u] = 0x00u;
  EXPECT_FALSE(DokanCoreValidateCountedUtf16LE(
      unaligned.data() + 1u, static_cast<uint32_t>(sizeof(valid_ascii_le)),
      true));
}

TEST(WireValidateTest, StepReplyBatchPolicyFramingAndSerialOrder) {
  constexpr uint32_t kMaxU32 = std::numeric_limits<uint32_t>::max();
  constexpr uint64_t kMaxU64 = std::numeric_limits<uint64_t>::max();
  constexpr uint64_t kAboveU32 = static_cast<uint64_t>(kMaxU32) + 1ULL;
  constexpr uint32_t kMinHdr = 128u;
  uint32_t next_offset = 77u;

  // Invalid arguments write `offset` to out_next_offset when non-NULL.
  EXPECT_EQ(DokanCoreStepReplyBatch(256u, 0u, kMinHdr, 128u, 1u, 0u, true,
                                    false, nullptr),
            DokanCoreReplyStepInvalidArg);
  EXPECT_EQ(DokanCoreStepReplyBatch(256u, 16u, 0u, 128u, 1u, 0u, true, false,
                                    &next_offset),
            DokanCoreReplyStepInvalidArg);
  EXPECT_EQ(next_offset, 16u);

  struct Case {
    const char *name;
    uint32_t buffer_len;
    uint32_t offset;
    uint32_t struct_size;
    uint64_t serial;
    uint64_t last_serial;
    bool allow_batching;
    bool allow_zero_sentinel;
    DOKAN_CORE_REPLY_STEP_STATUS expected_status;
    uint32_t expected_next;
  };
  constexpr Case kCases[] = {
      // Offset at/past buffer end or remaining < min_header_size -> Truncated.
      {"offset_eq_len", 128u, 128u, 128u, 1u, 0u, true, false,
       DokanCoreReplyStepTruncated, 128u},
      {"offset_gt_len", 128u, 136u, 128u, 1u, 0u, true, false,
       DokanCoreReplyStepTruncated, 136u},
      {"remaining_lt_min_hdr", 200u, 128u, 128u, 1u, 0u, true, false,
       DokanCoreReplyStepTruncated, 128u},
      // Invalid struct_size (below min_header_size, past remaining, or +7
      // rounding overflow).
      {"struct_below_min_hdr", 256u, 0u, 127u, 1u, 0u, true, false,
       DokanCoreReplyStepInvalidSize, 0u},
      {"struct_gt_remaining", 256u, 128u, 129u, 1u, 0u, true, false,
       DokanCoreReplyStepInvalidSize, 128u},
      {"struct_rounding_overflows_remaining", 135u, 0u, 131u, 1u, 0u, true,
       false, DokanCoreReplyStepInvalidSize, 0u},
      {"struct_near_u32_max_wrap", kMaxU32, 0u, kMaxU32 - 6u, 1u, 0u, true,
       false, DokanCoreReplyStepInvalidSize, 0u},
      // Exact-fit final frame (aligned and unaligned), batching off or on.
      {"exact_final_aligned_no_batch", 136u, 0u, 136u, 1u, 0u, false, false,
       DokanCoreReplyStepOk, 136u},
      {"exact_final_unaligned_no_batch", 131u, 0u, 131u, 1u, 0u, false, false,
       DokanCoreReplyStepOk, 131u},
      {"padded_single_frame_no_batch", 136u, 0u, 129u, 1u, 0u, false, false,
       DokanCoreReplyStepOk, 136u},
      // Batching disabled rejects any remaining bytes after advance.
      {"batch_disabled_with_second_frame", 272u, 0u, 136u, 1u, 0u, false, false,
       DokanCoreReplyStepBatchDisabled, 0u},
      {"batch_disabled_with_trailing_fragment", 140u, 0u, 128u, 1u, 0u, false,
       false, DokanCoreReplyStepBatchDisabled, 0u},
      // Batching enabled rejects trailing fragments < min_header_size.
      {"batch_trailing_fragment_lt_min_hdr", 255u, 0u, 128u, 1u, 0u, true,
       false, DokanCoreReplyStepTruncated, 0u},
      {"batch_unaligned_frame_trailing_fragment", 263u, 0u, 129u, 1u, 0u, true,
       false, DokanCoreReplyStepTruncated, 0u},
      // Batching enabled accepts 8-byte-rounded non-final frame when tail >=
      // min_header_size.
      {"batch_aligned_non_final", 256u, 0u, 128u, 1u, 0u, true, false,
       DokanCoreReplyStepOk, 128u},
      {"batch_unaligned_rounded_non_final", 264u, 0u, 129u, 1u, 0u, true, false,
       DokanCoreReplyStepOk, 136u},
      // High offset near UINT32_MAX without offset+advance wraparound.
      {"high_offset_exact_final", kMaxU32, kMaxU32 - 128u, 128u, 5u, 4u, true,
       false, DokanCoreReplyStepOk, kMaxU32},
      // Serial rules: zero disallowed unless sentinel; strictly increasing
      // 64-bit serials required (equal and decreasing rejected, including
      // across the 32-bit boundary and near UINT64_MAX).
      {"serial_zero_disallowed", 136u, 0u, 136u, 0u, 0u, false, false,
       DokanCoreReplyStepInvalidSerial, 0u},
      {"serial_zero_sentinel_exact", 136u, 0u, 136u, 0u, 0u, false, true,
       DokanCoreReplyStepOk, 136u},
      {"serial_zero_sentinel_unaligned_exact", 131u, 0u, 131u, 0u, 0u, false,
       true, DokanCoreReplyStepOk, 131u},
      {"serial_zero_sentinel_rejects_padding", 136u, 0u, 129u, 0u, 0u, true,
       true, DokanCoreReplyStepInvalidSerial, 0u},
      {"serial_zero_sentinel_rejects_second_frame", 272u, 0u, 136u, 0u, 0u,
       true, true, DokanCoreReplyStepInvalidSerial, 0u},
      {"serial_zero_sentinel_rejects_nonzero_offset", 272u, 136u, 136u, 0u, 1u,
       true, true, DokanCoreReplyStepInvalidSerial, 136u},
      {"serial_equal_rejected", 272u, 136u, 136u, 7u, 7u, true, false,
       DokanCoreReplyStepInvalidSerial, 136u},
      {"serial_decreasing_rejected", 272u, 136u, 136u, 6u, 7u, true, false,
       DokanCoreReplyStepInvalidSerial, 136u},
      {"serial_crosses_u32_max", 272u, 136u, 136u, kAboveU32, kMaxU32, true,
       false, DokanCoreReplyStepOk, 272u},
      {"serial_above_u32_low_zero_not_sentinel", 136u, 0u, 136u, kAboveU32, 0u,
       false, false, DokanCoreReplyStepOk, 136u},
      {"serial_above_u32_same_low32_increasing", 272u, 136u, 136u,
       kAboveU32 + 5ULL, 5ULL, true, false, DokanCoreReplyStepOk, 272u},
      {"serial_above_u32_equal_rejected", 272u, 136u, 136u, kAboveU32 + 5ULL,
       kAboveU32 + 5ULL, true, false, DokanCoreReplyStepInvalidSerial, 136u},
      {"serial_above_u32_decreasing_high_rejected", 272u, 136u, 136u,
       kAboveU32 + 9ULL, (2ULL << 32) + 1ULL, true, false,
       DokanCoreReplyStepInvalidSerial, 136u},
      {"serial_u64_max_accepted", 272u, 136u, 136u, kMaxU64, kMaxU64 - 1ULL,
       true, false, DokanCoreReplyStepOk, 272u},
      {"serial_u64_max_duplicate_rejected", 272u, 136u, 136u, kMaxU64, kMaxU64,
       true, false, DokanCoreReplyStepInvalidSerial, 136u},
  };

  for (const auto &tc : kCases) {
    SCOPED_TRACE(tc.name);
    next_offset = 0xDEADBEEFu;
    EXPECT_EQ(DokanCoreStepReplyBatch(tc.buffer_len, tc.offset, kMinHdr,
                                      tc.struct_size, tc.serial, tc.last_serial,
                                      tc.allow_batching, tc.allow_zero_sentinel,
                                      &next_offset),
              tc.expected_status);
    EXPECT_EQ(next_offset, tc.expected_next);
  }

  // Multi-frame walk: 3 frames (unaligned 129 -> 136, aligned 136 -> 272,
  // unaligned exact final 131 -> 403) with strictly increasing 64-bit serials
  // crossing UINT32_MAX.
  constexpr uint32_t kTotalLen = 136u + 136u + 131u;
  uint32_t offset = 0u;
  uint64_t last_serial = 0u;
  const uint32_t sizes[] = {129u, 136u, 131u};
  const uint64_t serials[] = {kMaxU32, kAboveU32, kMaxU64};
  for (size_t i = 0; i < 3; ++i) {
    ASSERT_EQ(DokanCoreStepReplyBatch(kTotalLen, offset, kMinHdr, sizes[i],
                                      serials[i], last_serial, true, false,
                                      &next_offset),
              DokanCoreReplyStepOk);
    EXPECT_GT(next_offset, offset);
    offset = next_offset;
    last_serial = serials[i];
  }
  EXPECT_EQ(offset, kTotalLen);
}

TEST(WireValidateTest, ValidateEventInfoReservedFlagsAndZeroFields) {
  static_assert(DOKAN_CORE_EVENT_INFO_RESERVED_COUNT == 6u);
  static_assert(DOKAN_CORE_EVENT_INFO_NONBLOCKING == 1u);
  static_assert(DOKAN_CORE_EVENT_INFO_CREATE_REPLY == 2u);
  static_assert(DOKAN_CORE_EVENT_INFO_NO_PULL == 4u);
  static_assert(DOKAN_CORE_EVENT_INFO_VALID_FLAGS == 7u);
  constexpr uint64_t kZeroReserved[DOKAN_CORE_EVENT_INFO_RESERVED_COUNT] = {};
  constexpr uint32_t kMaxU32 = std::numeric_limits<uint32_t>::max();
  constexpr uint32_t kNb = DOKAN_CORE_EVENT_INFO_NONBLOCKING;
  constexpr uint32_t kCreate = DOKAN_CORE_EVENT_INFO_CREATE_REPLY;
  constexpr uint32_t kNoPull = DOKAN_CORE_EVENT_INFO_NO_PULL;
  constexpr uint32_t kAll = DOKAN_CORE_EVENT_INFO_VALID_FLAGS;

  EXPECT_FALSE(DokanCoreValidateEventInfoReserved(0u, 0u, 0u, 0u, 0u, nullptr));
  EXPECT_TRUE(
      DokanCoreValidateEventInfoReserved(0u, 0u, 0u, 0u, 0u, kZeroReserved));
  EXPECT_TRUE(
      DokanCoreValidateEventInfoReserved(0u, kNb, 0u, 0u, 0u, kZeroReserved));
  EXPECT_TRUE(
      DokanCoreValidateEventInfoReserved(kNb, kNb, 0u, 0u, 0u, kZeroReserved));

  // Frame 0 (valid_flags == VALID_FLAGS): allow each individual flag and
  // CREATE_REPLY paired with either NONBLOCKING or NO_PULL, but reject
  // NONBLOCKING | NO_PULL (with or without CREATE_REPLY) and unknown bits.
  for (const uint32_t ok :
       {0u, kNb, kCreate, kNoPull, kNb | kCreate, kNoPull | kCreate}) {
    SCOPED_TRACE(ok);
    EXPECT_TRUE(DokanCoreValidateEventInfoReserved(ok, kAll, 0u, 0u, 0u,
                                                   kZeroReserved));
  }
  for (const uint32_t bad :
       {kNb | kNoPull, kNb | kCreate | kNoPull, 8u, 0x80000000u, kMaxU32}) {
    SCOPED_TRACE(bad);
    EXPECT_FALSE(DokanCoreValidateEventInfoReserved(bad, kAll, 0u, 0u, 0u,
                                                    kZeroReserved));
  }

  // Trailing frames >= 1 (valid_flags == CREATE_REPLY): allow 0 and
  // CREATE_REPLY only; reject NONBLOCKING and NO_PULL.
  EXPECT_TRUE(DokanCoreValidateEventInfoReserved(0u, kCreate, 0u, 0u, 0u,
                                                 kZeroReserved));
  EXPECT_TRUE(DokanCoreValidateEventInfoReserved(kCreate, kCreate, 0u, 0u, 0u,
                                                 kZeroReserved));
  for (const uint32_t bad :
       {kNb, kNoPull, kNb | kCreate, kNoPull | kCreate, kNb | kNoPull, 8u}) {
    SCOPED_TRACE(bad);
    EXPECT_FALSE(DokanCoreValidateEventInfoReserved(bad, kCreate, 0u, 0u, 0u,
                                                    kZeroReserved));
  }

  // Single-frame control FSCTLs 0x806/0x80B/0x80C (valid_flags == 0) and
  // unknown/disallowed flag bits.
  for (const uint32_t bad : {kNb, kCreate, kNoPull, kAll, 8u}) {
    SCOPED_TRACE(bad);
    EXPECT_FALSE(
        DokanCoreValidateEventInfoReserved(bad, 0u, 0u, 0u, 0u, kZeroReserved));
  }
  EXPECT_FALSE(DokanCoreValidateEventInfoReserved(kCreate, kNb, 0u, 0u, 0u,
                                                  kZeroReserved));
  EXPECT_FALSE(DokanCoreValidateEventInfoReserved(kNb | kCreate, kNb, 0u, 0u,
                                                  0u, kZeroReserved));
  EXPECT_FALSE(DokanCoreValidateEventInfoReserved(0x80000000u, kNb, 0u, 0u, 0u,
                                                  kZeroReserved));
  EXPECT_FALSE(DokanCoreValidateEventInfoReserved(kMaxU32, kNb, 0u, 0u, 0u,
                                                  kZeroReserved));

  // Non-zero Reserved0, MetadataOffset, and MetadataBytes fail.
  for (const uint32_t bad : {1u, 128u, 0x80000000u, kMaxU32}) {
    SCOPED_TRACE(bad);
    EXPECT_FALSE(
        DokanCoreValidateEventInfoReserved(0u, 1u, bad, 0u, 0u, kZeroReserved));
    EXPECT_FALSE(
        DokanCoreValidateEventInfoReserved(0u, 1u, 0u, bad, 0u, kZeroReserved));
    EXPECT_FALSE(
        DokanCoreValidateEventInfoReserved(0u, 1u, 0u, 0u, bad, kZeroReserved));
  }

  // Every slot of Reserved[0..5] rejects both low-bit and high-bit values.
  for (uint32_t i = 0u; i < DOKAN_CORE_EVENT_INFO_RESERVED_COUNT; ++i) {
    for (const uint64_t bad : {1ULL, 1ULL << 32, 1ULL << 63}) {
      SCOPED_TRACE(i);
      uint64_t reserved[DOKAN_CORE_EVENT_INFO_RESERVED_COUNT] = {};
      reserved[i] = bad;
      EXPECT_FALSE(
          DokanCoreValidateEventInfoReserved(0u, 1u, 0u, 0u, 0u, reserved));
    }
  }
}

TEST(WireValidateTest, AlignEventContextLengthRoundingAndOverflow) {
  constexpr uint32_t kHdr = 128u;
  constexpr uint32_t kOverhead = 200u;
  constexpr uint32_t kMaxU32 = std::numeric_limits<uint32_t>::max();
  uint32_t aligned = 0xDEADBEEFu;

  // Reject NULL output and zero min_header_size.
  EXPECT_FALSE(
      DokanCoreAlignEventContextLength(kHdr, kHdr, kOverhead, nullptr));
  EXPECT_FALSE(DokanCoreAlignEventContextLength(kHdr, 0u, kOverhead, &aligned));
  EXPECT_EQ(aligned, 0u);

  // Reject lengths smaller than the fixed header.
  EXPECT_FALSE(
      DokanCoreAlignEventContextLength(kHdr - 1u, kHdr, kOverhead, &aligned));
  EXPECT_EQ(aligned, 0u);

  // Exact multiples of 8 stay unchanged; residues 1..7 round up to next 8.
  EXPECT_TRUE(
      DokanCoreAlignEventContextLength(kHdr, kHdr, kOverhead, &aligned));
  EXPECT_EQ(aligned, kHdr);
  for (uint32_t rem = 1u; rem <= 7u; ++rem) {
    EXPECT_TRUE(DokanCoreAlignEventContextLength(kHdr + rem, kHdr, kOverhead,
                                                 &aligned));
    EXPECT_EQ(aligned, kHdr + 8u);
  }

  // Inline max boundary: 32767 rounds to 32768 without crossing 32768.
  EXPECT_TRUE(
      DokanCoreAlignEventContextLength(32767u, kHdr, kOverhead, &aligned));
  EXPECT_EQ(aligned, 32768u);
  EXPECT_TRUE(
      DokanCoreAlignEventContextLength(32769u, kHdr, kOverhead, &aligned));
  EXPECT_EQ(aligned, 32776u);

  // Overflow guards: round-up wrap and driver-overhead wrap.
  EXPECT_FALSE(DokanCoreAlignEventContextLength(kMaxU32 - 6u, kHdr, kOverhead,
                                                &aligned));
  EXPECT_EQ(aligned, 0u);
  EXPECT_FALSE(DokanCoreAlignEventContextLength(kMaxU32 - kOverhead + 1u, kHdr,
                                                kOverhead, &aligned));
  EXPECT_EQ(aligned, 0u);

  // Largest aligned value fitting below UINT32_MAX - kOverhead succeeds.
  const uint32_t max_aligned = (kMaxU32 - kOverhead) & ~7u;
  EXPECT_TRUE(
      DokanCoreAlignEventContextLength(max_aligned, kHdr, kOverhead, &aligned));
  EXPECT_EQ(aligned, max_aligned);
  EXPECT_FALSE(DokanCoreAlignEventContextLength(max_aligned + 1u, kHdr,
                                                kOverhead, &aligned));
  EXPECT_EQ(aligned, 0u);
}

TEST(WireValidateTest, StepEventContextBatchValidationAndWalk) {
  constexpr uint32_t kHdr = 128u;
  size_t advance = 0xDEADBEEFu;

  // Invalid arguments.
  EXPECT_FALSE(DokanCoreStepEventContextBatch(kHdr, kHdr, kHdr, nullptr));
  EXPECT_FALSE(DokanCoreStepEventContextBatch(kHdr, kHdr, 0u, &advance));
  EXPECT_EQ(advance, 0u);

  // Truncated tail (< header).
  EXPECT_FALSE(DokanCoreStepEventContextBatch(kHdr - 1u, kHdr, kHdr, &advance));
  EXPECT_EQ(advance, 0u);

  // Frame smaller than header or larger than remaining.
  EXPECT_FALSE(DokanCoreStepEventContextBatch(512u, 0u, kHdr, &advance));
  EXPECT_FALSE(DokanCoreStepEventContextBatch(512u, kHdr - 8u, kHdr, &advance));
  EXPECT_FALSE(DokanCoreStepEventContextBatch(kHdr, kHdr + 8u, kHdr, &advance));
  EXPECT_EQ(advance, 0u);

  // Unaligned frame lengths (residues 1..7) are rejected.
  for (uint32_t rem = 1u; rem <= 7u; ++rem) {
    EXPECT_FALSE(
        DokanCoreStepEventContextBatch(512u, kHdr + rem, kHdr, &advance));
    EXPECT_EQ(advance, 0u);
  }

  // Multi-frame exact walk of 3 aligned frames (136 + 144 + 128 = 408).
  const uint32_t frames[] = {kHdr + 8u, kHdr + 16u, kHdr};
  size_t remaining = frames[0] + frames[1] + frames[2];
  for (uint32_t frame_len : frames) {
    ASSERT_TRUE(
        DokanCoreStepEventContextBatch(remaining, frame_len, kHdr, &advance));
    EXPECT_EQ(advance, frame_len);
    remaining -= advance;
  }
  EXPECT_EQ(remaining, 0u);
}

uint32_t LegacyPointerAlign(uint32_t size, uint32_t align) {
  const uint32_t rem = size & (align - 1u);
  return rem > 0u ? (size + (align - rem)) : size;
}

struct CreatePlanCase {
  uint32_t sd_len;
  uint32_t obj_name_len;
  uint32_t obj_type_len;
  uint32_t file_name_len;
};

void VerifyPlanCreateEventCase(uint32_t base, uint32_t align,
                               const CreatePlanCase &tc) {
  constexpr uint32_t kHdr = 4u;
  constexpr uint32_t kStruct = 6u;
  constexpr uint32_t kMaxFrame = 32768u;
  DOKAN_CORE_CREATE_EVENT_LAYOUT layout{};
  ASSERT_TRUE(DokanCorePlanCreateEvent(base, kHdr, kStruct, align, tc.sd_len,
                                       tc.obj_name_len, tc.obj_type_len,
                                       tc.file_name_len, kMaxFrame, &layout));

  const uint32_t exp_base = LegacyPointerAlign(base, align);
  const uint32_t exp_sd =
      tc.sd_len > 0u ? LegacyPointerAlign(tc.sd_len, align) : 0u;
  const uint32_t exp_name_slot =
      tc.obj_name_len > 0u
          ? LegacyPointerAlign(kStruct + tc.obj_name_len + 2u, align)
          : 0u;
  const uint32_t exp_type_slot =
      tc.obj_type_len > 0u
          ? LegacyPointerAlign(kStruct + tc.obj_type_len + 2u, align)
          : 0u;
  const uint32_t exp_file_span =
      tc.file_name_len > 0u ? (tc.file_name_len + 2u) : 0u;
  const uint32_t exp_raw =
      exp_base + exp_sd + exp_name_slot + exp_type_slot + exp_file_span;
  const uint32_t exp_aligned = (exp_raw + 7u) & ~7u;

  EXPECT_EQ(layout.aligned_base_size, exp_base);
  EXPECT_EQ(layout.sd_slot_size, exp_sd);
  EXPECT_EQ(layout.obj_name_slot_size, exp_name_slot);
  EXPECT_EQ(layout.obj_type_slot_size, exp_type_slot);
  EXPECT_EQ(layout.sd_offset, exp_sd > 0u ? exp_base : 0u);
  EXPECT_EQ(layout.obj_name_offset,
            exp_name_slot > 0u ? (exp_base + exp_sd) : 0u);
  EXPECT_EQ(layout.obj_type_offset,
            exp_type_slot > 0u ? (exp_base + exp_sd + exp_name_slot) : 0u);
  EXPECT_EQ(layout.file_name_offset,
            tc.file_name_len > 0u
                ? (exp_base + exp_sd + exp_name_slot + exp_type_slot)
                : 0u);
  EXPECT_EQ(layout.obj_name_max_len,
            exp_name_slot > 0u ? (exp_name_slot - kHdr) : 0u);
  EXPECT_EQ(layout.obj_type_max_len,
            exp_type_slot > 0u ? (exp_type_slot - kHdr) : 0u);
  EXPECT_EQ(layout.raw_event_length, exp_raw);
  EXPECT_EQ(layout.aligned_event_length, exp_aligned);

  if (tc.obj_name_len > 0u) {
    EXPECT_GE(layout.obj_name_offset, base);
    EXPECT_EQ(layout.obj_name_offset % align, 0u);
    EXPECT_GE(layout.obj_name_max_len, tc.obj_name_len + 2u);
  }
  if (tc.obj_type_len > 0u) {
    EXPECT_GE(layout.obj_type_offset, base);
    EXPECT_EQ(layout.obj_type_offset % align, 0u);
    EXPECT_GE(layout.obj_type_max_len, tc.obj_type_len + 2u);
  }
  // Every present slice is valid via DokanCoreValidateTrailingSlice and
  // pairwise disjoint (including ObjectName/ObjectType MaximumLength and
  // FileName's trailing NUL).
  const uint32_t offs[4] = {layout.sd_offset, layout.obj_name_offset,
                            layout.obj_type_offset, layout.file_name_offset};
  const uint32_t lens[4] = {tc.sd_len, layout.obj_name_slot_size,
                            layout.obj_type_slot_size, exp_file_span};
  for (size_t i = 0; i < 4u; ++i) {
    EXPECT_TRUE(DokanCoreValidateTrailingSlice(
        base, layout.aligned_event_length, offs[i], lens[i],
        layout.aligned_event_length));
    for (size_t j = i + 1u; j < 4u; ++j) {
      EXPECT_FALSE(DokanCoreSlicesOverlap(offs[i], lens[i], offs[j], lens[j]));
    }
  }
}

TEST(WireValidateTest, PlanCreateEventLayoutMaximumLengthAndOverflow) {
  constexpr uint32_t kBase = 128u;
  constexpr uint32_t kHdr = 4u;
  constexpr uint32_t kStruct = 6u;
  constexpr uint32_t kMaxFrame = 32768u;
  constexpr uint32_t kMaxU32 = std::numeric_limits<uint32_t>::max();

  DOKAN_CORE_CREATE_EVENT_LAYOUT layout{};

  // Invalid output pointer, alignment, or header geometry fails closed.
  EXPECT_FALSE(DokanCorePlanCreateEvent(kBase, kHdr, kStruct, 8u, 0u, 0u, 0u,
                                        2u, kMaxFrame, nullptr));
  for (uint32_t bad_align : {0u, 2u, 16u}) {
    layout.raw_event_length = 99u;
    EXPECT_FALSE(DokanCorePlanCreateEvent(kBase, kHdr, kStruct, bad_align, 0u,
                                          0u, 0u, 2u, kMaxFrame, &layout));
    EXPECT_EQ(layout.raw_event_length, 0u);
  }
  EXPECT_FALSE(DokanCorePlanCreateEvent(0u, kHdr, kStruct, 8u, 0u, 0u, 0u, 2u,
                                        kMaxFrame, &layout));
  EXPECT_FALSE(DokanCorePlanCreateEvent(kMaxU32 - 2u, kHdr, kStruct, 8u, 0u, 0u,
                                        0u, 0u, kMaxU32, &layout));
  EXPECT_FALSE(DokanCorePlanCreateEvent(kBase, 0u, kStruct, 8u, 0u, 0u, 0u, 2u,
                                        kMaxFrame, &layout));
  EXPECT_FALSE(DokanCorePlanCreateEvent(kBase, kMaxU32 - 1u, kMaxU32, 8u, 0u,
                                        0u, 0u, 2u, kMaxFrame, &layout));
  EXPECT_FALSE(DokanCorePlanCreateEvent(kBase, kHdr, kHdr + 1u, 8u, 0u, 0u, 0u,
                                        2u, kMaxFrame, &layout));

  // Odd UTF-16 byte lengths fail closed.
  EXPECT_FALSE(DokanCorePlanCreateEvent(kBase, kHdr, kStruct, 8u, 0u, 1u, 0u,
                                        2u, kMaxFrame, &layout));
  EXPECT_FALSE(DokanCorePlanCreateEvent(kBase, kHdr, kStruct, 8u, 0u, 0u, 3u,
                                        2u, kMaxFrame, &layout));
  EXPECT_FALSE(DokanCorePlanCreateEvent(kBase, kHdr, kStruct, 8u, 0u, 0u, 0u,
                                        5u, kMaxFrame, &layout));

  // EVENT_CONTEXT-relative offsets (>= aligned_base_size, 0 iff absent) across
  // 4-byte and 8-byte slot alignment and both v3.0 (128) and extended (132/136)
  // base header sizes; MaximumLength == slot_size - 4 when present.
  constexpr CreatePlanCase kCases[] = {
      {0u, 0u, 0u, 0u},     {0u, 0u, 0u, 2u},     {0u, 2u, 0u, 10u},
      {0u, 0u, 8u, 14u},    {20u, 10u, 14u, 24u}, {21u, 6u, 12u, 4096u},
      {128u, 32u, 16u, 0u}, {24u, 0u, 0u, 0u},
  };
  for (uint32_t base : {128u, 132u, 136u}) {
    for (uint32_t align : {4u, 8u}) {
      for (const CreatePlanCase &tc : kCases) {
        ASSERT_NO_FATAL_FAILURE(VerifyPlanCreateEventCase(base, align, tc));
      }
    }
  }

  // Exact EVENT_CONTEXT_MAX_SIZE boundary (no SD/ObjectName/ObjectType):
  // 128 + (32638 + 2) = 32768.
  ASSERT_TRUE(DokanCorePlanCreateEvent(kBase, kHdr, kStruct, 8u, 0u, 0u, 0u,
                                       32638u, kMaxFrame, &layout));
  EXPECT_EQ(layout.file_name_offset, kBase);
  EXPECT_EQ(layout.raw_event_length, kMaxFrame);
  EXPECT_EQ(layout.aligned_event_length, kMaxFrame);

  // Exceeding EVENT_CONTEXT_MAX_SIZE by 2 bytes fails closed and zeroes output.
  EXPECT_FALSE(DokanCorePlanCreateEvent(kBase, kHdr, kStruct, 8u, 0u, 0u, 0u,
                                        32640u, kMaxFrame, &layout));
  EXPECT_EQ(layout.aligned_event_length, 0u);

  // Exact boundary with non-empty ObjectName (2 -> slot 16) and ObjectType
  // (8 -> slot 16): 128 + 16 + 16 + (32606 + 2) = 32768.
  ASSERT_TRUE(DokanCorePlanCreateEvent(kBase, kHdr, kStruct, 8u, 0u, 2u, 8u,
                                       32606u, kMaxFrame, &layout));
  EXPECT_EQ(layout.obj_name_offset, 128u);
  EXPECT_EQ(layout.obj_type_offset, 144u);
  EXPECT_EQ(layout.file_name_offset, 160u);
  EXPECT_EQ(layout.aligned_event_length, kMaxFrame);
  EXPECT_FALSE(DokanCorePlanCreateEvent(kBase, kHdr, kStruct, 8u, 0u, 2u, 8u,
                                        32608u, kMaxFrame, &layout));
  EXPECT_EQ(layout.aligned_event_length, 0u);

  // Oversize ObjectName / ObjectTypeName near UINT16_MAX (with raised
  // max_frame_size so only the 16-bit MaximumLength guard is tested).
  constexpr uint32_t kBigFrame = 262144u;
  for (uint32_t align : {4u, 8u}) {
    // 65528 -> raw slot 65536 -> aligned 65536 -> max_len 65532 (fits u16).
    ASSERT_TRUE(DokanCorePlanCreateEvent(kBase, kHdr, kStruct, align, 0u,
                                         65528u, 0u, 2u, kBigFrame, &layout));
    EXPECT_EQ(layout.obj_name_slot_size, 65536u);
    EXPECT_EQ(layout.obj_name_max_len, 65532u);
    EXPECT_EQ(layout.obj_type_offset, 0u);

    // 65530 -> raw slot 65538 -> aligned 65540/65544 -> max_len >= 65536.
    for (uint32_t too_big : {65530u, 65532u, 65534u, kMaxU32 - 2u}) {
      EXPECT_FALSE(DokanCorePlanCreateEvent(kBase, kHdr, kStruct, align, 0u,
                                            too_big, 0u, 2u, kBigFrame,
                                            &layout));
      EXPECT_EQ(layout.obj_name_max_len, 0u);
      EXPECT_FALSE(DokanCorePlanCreateEvent(kBase, kHdr, kStruct, align, 0u, 0u,
                                            too_big, 2u, kBigFrame, &layout));
      EXPECT_EQ(layout.obj_type_max_len, 0u);
    }
  }

  // 32-bit sum overflow guard on sd_len and file_name_len.
  EXPECT_FALSE(DokanCorePlanCreateEvent(kBase, kHdr, kStruct, 8u, kMaxU32 - 4u,
                                        0u, 0u, 2u, kMaxU32, &layout));
  EXPECT_FALSE(DokanCorePlanCreateEvent(kBase, kHdr, kStruct, 8u, 0u, 0u, 0u,
                                        kMaxU32 - 1u, kMaxU32, &layout));
}

void FillUtf16Ascii(uint8_t *dst, uint32_t byte_len, uint8_t ch = 'a') {
  for (uint32_t i = 0u; i + 1u < byte_len; i += 2u) {
    dst[i] = ch;
    dst[i + 1u] = 0x00u;
  }
  if ((byte_len & 1u) != 0u) {
    dst[byte_len - 1u] = ch;
  }
}

std::vector<uint8_t> EncodeUtf16LE(const std::vector<uint16_t> &units) {
  std::vector<uint8_t> out(units.size() * 2u, 0u);
  for (size_t i = 0u; i < units.size(); ++i) {
    WriteLeU16(out.data() + i * 2u, units[i]);
  }
  return out;
}

void WriteDirEntryHeader(uint8_t *entry, uint32_t next_entry_offset,
                         uint32_t name_length_offset,
                         uint32_t file_name_length) {
  WriteLeU32(entry, next_entry_offset);
  WriteLeU32(entry + name_length_offset, file_name_length);
}

void WriteDirEntryWithName(uint8_t *entry, uint32_t next_entry_offset,
                           uint32_t name_length_offset, uint32_t name_offset,
                           const std::vector<uint16_t> &units) {
  const uint32_t name_bytes = static_cast<uint32_t>(units.size() * 2u);
  WriteDirEntryHeader(entry, next_entry_offset, name_length_offset, name_bytes);
  for (size_t i = 0u; i < units.size(); ++i) {
    WriteLeU16(entry + name_offset + i * 2u, units[i]);
  }
}

TEST(WireValidateTest, ValidateEntryNameUtf16LEBoundsSeparatorsAndUnicode) {
  constexpr uint32_t kMaxU32 = std::numeric_limits<uint32_t>::max();
  const uint8_t valid_ascii[] = {'a', 0x00u, 'b', 0x00u, 'c', 0x00u};

  // Empty slices read zero bytes and return true (callers enforce non-empty).
  EXPECT_TRUE(DokanCoreValidateEntryNameUtf16LE(nullptr, 0u, false));
  EXPECT_TRUE(DokanCoreValidateEntryNameUtf16LE(nullptr, 0u, true));
  EXPECT_TRUE(DokanCoreValidateEntryNameUtf16LE(valid_ascii, 0u, false));
  EXPECT_TRUE(DokanCoreValidateEntryNameUtf16LE(valid_ascii, 0u, true));

  // NULL with non-zero length fails closed without dereferencing.
  for (uint32_t len : {1u, 2u, 4u, 65534u, kMaxU32 - 1u, kMaxU32}) {
    SCOPED_TRACE(len);
    EXPECT_FALSE(DokanCoreValidateEntryNameUtf16LE(nullptr, len, false));
    EXPECT_FALSE(DokanCoreValidateEntryNameUtf16LE(nullptr, len, true));
  }

  // Odd byte lengths fail closed without masking or reading past the buffer.
  for (uint32_t odd_len : {1u, 3u, 5u, 65535u, kMaxU32}) {
    SCOPED_TRACE(odd_len);
    EXPECT_FALSE(
        DokanCoreValidateEntryNameUtf16LE(valid_ascii, odd_len, false));
    EXPECT_FALSE(DokanCoreValidateEntryNameUtf16LE(valid_ascii, odd_len, true));
  }

  // '.' and '..' (and other dot-containing names) remain valid.
  const std::vector<std::vector<uint16_t>> kDotNames = {
      {'.'},
      {'.', '.'},
      {'.', '.', '.'},
      {'.', 'h', 'i', 'd'},
      {'a', '.', '.', 'b'},
  };
  for (const auto &units : kDotNames) {
    const auto bytes = EncodeUtf16LE(units);
    const auto len = static_cast<uint32_t>(bytes.size());
    EXPECT_TRUE(DokanCoreValidateEntryNameUtf16LE(bytes.data(), len, false));
    EXPECT_TRUE(DokanCoreValidateEntryNameUtf16LE(bytes.data(), len, true));
  }

  // U+0000, '\' (0x005C), and '/' (0x002F) are always rejected at start,
  // middle, and end; ':' (0x003A) is rejected iff allow_colon is false.
  const uint16_t kForbidden[] = {0x0000u, 0x005Cu, 0x002Fu, 0x003Au};
  for (uint16_t bad : kForbidden) {
    SCOPED_TRACE(bad);
    const bool ok_with_colon = (bad == 0x003Au);
    const std::vector<std::vector<uint16_t>> placements = {
        {bad},
        {bad, 'a', 'b'},
        {'a', bad, 'b'},
        {'a', 'b', bad},
    };
    for (const auto &units : placements) {
      const auto bytes = EncodeUtf16LE(units);
      const auto len = static_cast<uint32_t>(bytes.size());
      EXPECT_FALSE(DokanCoreValidateEntryNameUtf16LE(bytes.data(), len, false));
      EXPECT_EQ(DokanCoreValidateEntryNameUtf16LE(bytes.data(), len, true),
                ok_with_colon);
    }
  }

  // Stream-style names containing colons require allow_colon == true.
  const auto default_stream =
      EncodeUtf16LE({':', ':', '$', 'D', 'A', 'T', 'A'});
  EXPECT_FALSE(DokanCoreValidateEntryNameUtf16LE(
      default_stream.data(), static_cast<uint32_t>(default_stream.size()),
      false));
  EXPECT_TRUE(DokanCoreValidateEntryNameUtf16LE(
      default_stream.data(), static_cast<uint32_t>(default_stream.size()),
      true));

  // BMP code units and surrogate pairs whose individual low or high bytes match
  // 0x00, 0x5C, 0x2F, or 0x3A are accepted.
  const auto unicode_ok = EncodeUtf16LE({
      0x00E9u,
      0x0100u,
      0x5C00u,
      0x015Cu,
      0x4E5Cu,
      0x2F00u,
      0x012Fu,
      0x3A00u,
      0x013Au,
      0x3042u,
      0xFFFFu,
      0xD83Du,
      0xDE00u,
      0xD85Cu,
      0xDC2Fu,
      0xD83Au,
      0xDC00u,
  });
  EXPECT_TRUE(DokanCoreValidateEntryNameUtf16LE(
      unicode_ok.data(), static_cast<uint32_t>(unicode_ok.size()), false));
  EXPECT_TRUE(DokanCoreValidateEntryNameUtf16LE(
      unicode_ok.data(), static_cast<uint32_t>(unicode_ok.size()), true));

  // Unaligned base pointers (1..7 byte shifts) remain UBSan-clean.
  for (size_t shift = 1u; shift <= 7u; ++shift) {
    SCOPED_TRACE(shift);
    std::vector<uint8_t> raw(shift + unicode_ok.size(), 0x00u);
    std::copy(unicode_ok.begin(), unicode_ok.end(), raw.begin() + shift);
    EXPECT_TRUE(DokanCoreValidateEntryNameUtf16LE(
        raw.data() + shift, static_cast<uint32_t>(unicode_ok.size()), false));
    WriteLeU16(raw.data() + shift + 4u, 0x005Cu);
    EXPECT_FALSE(DokanCoreValidateEntryNameUtf16LE(
        raw.data() + shift, static_cast<uint32_t>(unicode_ok.size()), true));
    WriteLeU16(raw.data() + shift + 4u, 0x003Au);
    EXPECT_FALSE(DokanCoreValidateEntryNameUtf16LE(
        raw.data() + shift, static_cast<uint32_t>(unicode_ok.size()), false));
    EXPECT_TRUE(DokanCoreValidateEntryNameUtf16LE(
        raw.data() + shift, static_cast<uint32_t>(unicode_ok.size()), true));
  }
}

TEST(WireValidateTest, ValidateDirEntryChainRejectsInvalidGeometryAndEmpty) {
  constexpr uint32_t kMaxU32 = std::numeric_limits<uint32_t>::max();
  constexpr uint32_t kNameLenOff = 60u;
  constexpr uint32_t kNameOff = 94u;
  std::vector<uint8_t> buf(128u, 0u);
  WriteDirEntryHeader(buf.data(), 0u, kNameLenOff, 4u);
  FillUtf16Ascii(buf.data() + kNameOff, 4u);

  // NULL and empty / shorter-than-header buffers fail closed.
  EXPECT_FALSE(DokanCoreValidateDirEntryChain(nullptr, 0u, kNameLenOff,
                                              kNameOff, 8u, false, false));
  EXPECT_FALSE(DokanCoreValidateDirEntryChain(nullptr, 128u, kNameLenOff,
                                              kNameOff, 8u, false, false));
  EXPECT_FALSE(DokanCoreValidateDirEntryChain(nullptr, 128u, kNameLenOff,
                                              kNameOff, 8u, true, false));
  EXPECT_FALSE(DokanCoreValidateDirEntryChain(buf.data(), 0u, kNameLenOff,
                                              kNameOff, 8u, false, false));
  EXPECT_FALSE(DokanCoreValidateDirEntryChain(buf.data(), 0u, kNameLenOff,
                                              kNameOff, 8u, true, false));
  EXPECT_FALSE(DokanCoreValidateDirEntryChain(
      buf.data(), kNameOff - 1u, kNameLenOff, kNameOff, 8u, false, false));
  EXPECT_FALSE(DokanCoreValidateDirEntryChain(
      buf.data(), kNameOff - 1u, kNameLenOff, kNameOff, 8u, true, false));

  // Zero and non-power-of-two alignments fail closed.
  for (uint32_t bad_align :
       {0u, 3u, 5u, 6u, 7u, 12u, 24u, 0x80000001u, kMaxU32}) {
    SCOPED_TRACE(bad_align);
    EXPECT_FALSE(DokanCoreValidateDirEntryChain(
        buf.data(), 128u, kNameLenOff, kNameOff, bad_align, false, false));
  }
  for (uint32_t good_align : {1u, 2u, 4u, 8u, 16u, 0x80000000u}) {
    SCOPED_TRACE(good_align);
    EXPECT_TRUE(DokanCoreValidateDirEntryChain(
        buf.data(), 128u, kNameLenOff, kNameOff, good_align, false, false));
  }

  // name_length_offset overlapping NextEntryOffset [0, 4) or extending past
  // name_offset (including 32-bit wraparound near UINT32_MAX) fails closed.
  for (uint32_t bad_len_off : {0u, 1u, 2u, 3u, kNameOff - 3u, kNameOff - 1u,
                               kNameOff, kMaxU32 - 3u, kMaxU32 - 1u, kMaxU32}) {
    SCOPED_TRACE(bad_len_off);
    EXPECT_FALSE(DokanCoreValidateDirEntryChain(buf.data(), 128u, bad_len_off,
                                                kNameOff, 8u, false, false));
  }
  for (uint32_t bad_name_off : {0u, 4u, 7u}) {
    SCOPED_TRACE(bad_name_off);
    EXPECT_FALSE(DokanCoreValidateDirEntryChain(
        buf.data(), 128u, 4u, bad_name_off, 4u, false, false));
  }

  // Minimum valid geometry: NextEntryOffset [0, 4), FileNameLength [4, 8).
  // Zero FileNameLength is rejected; header-only 8-byte buffer passes only as a
  // truncated single entry with non-zero even FileNameLength.
  WriteDirEntryHeader(buf.data(), 0u, 4u, 0u);
  EXPECT_FALSE(
      DokanCoreValidateDirEntryChain(buf.data(), 8u, 4u, 8u, 4u, false, false));
  EXPECT_FALSE(
      DokanCoreValidateDirEntryChain(buf.data(), 8u, 4u, 8u, 4u, true, false));
  WriteDirEntryHeader(buf.data(), 0u, 4u, 2u);
  FillUtf16Ascii(buf.data() + 8u, 2u);
  EXPECT_TRUE(
      DokanCoreValidateDirEntryChain(buf.data(), 8u, 4u, 8u, 4u, true, false));
  EXPECT_TRUE(DokanCoreValidateDirEntryChain(buf.data(), 10u, 4u, 8u, 4u, false,
                                             false));
  EXPECT_FALSE(
      DokanCoreValidateDirEntryChain(buf.data(), 9u, 4u, 8u, 4u, false, false));
}

TEST(WireValidateTest, ValidateDirEntryChainSingleEntryAndNameLengthBounds) {
  constexpr uint32_t kMaxU32 = std::numeric_limits<uint32_t>::max();
  constexpr uint32_t kNameLenOff = 60u;
  constexpr uint32_t kNameOff = 94u;
  std::vector<uint8_t> buf(160u, 0u);
  FillUtf16Ascii(buf.data() + kNameOff, 160u - kNameOff);

  // Zero-length FileNameLength is rejected (even with spare buffer space or
  // allow_truncated_single_entry); exact-fit and trailing-slack entries pass.
  WriteDirEntryHeader(buf.data(), 0u, kNameLenOff, 0u);
  EXPECT_FALSE(DokanCoreValidateDirEntryChain(buf.data(), kNameOff, kNameLenOff,
                                              kNameOff, 8u, false, false));
  EXPECT_FALSE(DokanCoreValidateDirEntryChain(buf.data(), 160u, kNameLenOff,
                                              kNameOff, 8u, false, false));
  EXPECT_FALSE(DokanCoreValidateDirEntryChain(buf.data(), 160u, kNameLenOff,
                                              kNameOff, 8u, true, false));
  WriteDirEntryHeader(buf.data(), 0u, kNameLenOff, 14u);
  EXPECT_TRUE(DokanCoreValidateDirEntryChain(
      buf.data(), kNameOff + 14u, kNameLenOff, kNameOff, 8u, false, false));
  EXPECT_TRUE(DokanCoreValidateDirEntryChain(
      buf.data(), kNameOff + 21u, kNameLenOff, kNameOff, 8u, false, false));

  // Oversized FileNameLength (including 1 byte short on odd tail and huge
  // values) is rejected when allow_truncated_single_entry is false.
  EXPECT_FALSE(DokanCoreValidateDirEntryChain(
      buf.data(), kNameOff + 13u, kNameLenOff, kNameOff, 8u, false, false));
  EXPECT_FALSE(DokanCoreValidateDirEntryChain(
      buf.data(), kNameOff + 12u, kNameLenOff, kNameOff, 8u, false, false));
  for (uint32_t too_long : {68u, 65534u, kMaxU32 - 1u}) {
    SCOPED_TRACE(too_long);
    WriteDirEntryHeader(buf.data(), 0u, kNameLenOff, too_long);
    EXPECT_FALSE(DokanCoreValidateDirEntryChain(buf.data(), 160u, kNameLenOff,
                                                kNameOff, 8u, false, false));
  }

  // Odd UTF-16 byte lengths are always rejected.
  for (uint32_t odd_len : {1u, 3u, 15u, 65535u, kMaxU32}) {
    SCOPED_TRACE(odd_len);
    WriteDirEntryHeader(buf.data(), 0u, kNameLenOff, odd_len);
    EXPECT_FALSE(DokanCoreValidateDirEntryChain(buf.data(), 160u, kNameLenOff,
                                                kNameOff, 8u, false, false));
  }

  // Maximum even 16-bit UNICODE_STRING.Length (65534) passes when it fits;
  // 65536 fails even when the buffer is large enough to hold it.
  constexpr uint32_t kNamesLenOff = 8u;
  constexpr uint32_t kNamesOff = 12u;
  std::vector<uint8_t> big(kNamesOff + 65536u, 0u);
  FillUtf16Ascii(big.data() + kNamesOff, 65536u);
  WriteDirEntryHeader(big.data(), 0u, kNamesLenOff, 65534u);
  EXPECT_TRUE(DokanCoreValidateDirEntryChain(big.data(), kNamesOff + 65534u,
                                             kNamesLenOff, kNamesOff, 4u, false,
                                             false));
  WriteDirEntryHeader(big.data(), 0u, kNamesLenOff, 65536u);
  EXPECT_FALSE(DokanCoreValidateDirEntryChain(big.data(), kNamesOff + 65536u,
                                              kNamesLenOff, kNamesOff, 4u,
                                              false, false));
}

TEST(WireValidateTest, ValidateDirEntryChainMultiEntryAndMalformedOffsets) {
  constexpr uint32_t kMaxU32 = std::numeric_limits<uint32_t>::max();
  // FILE_BOTH_DIR_INFORMATION geometry: FileNameLength=60, FileName=94,
  // align=8.
  constexpr uint32_t kNameLenOff = 60u;
  constexpr uint32_t kNameOff = 94u;
  // 3-entry chain: [0, 104) name=10, [104, 216) name=14, [216, 316) name=6.
  constexpr uint32_t kOff1 = 104u;
  constexpr uint32_t kOff2 = 112u;
  constexpr uint32_t kTotal = kOff1 + kOff2 + kNameOff + 6u;
  std::vector<uint8_t> valid(kTotal, 0u);
  WriteDirEntryHeader(valid.data(), kOff1, kNameLenOff, 10u);
  FillUtf16Ascii(valid.data() + kNameOff, 10u);
  WriteDirEntryHeader(valid.data() + kOff1, kOff2, kNameLenOff, 14u);
  FillUtf16Ascii(valid.data() + kOff1 + kNameOff, 14u);
  WriteDirEntryHeader(valid.data() + kOff1 + kOff2, 0u, kNameLenOff, 6u);
  FillUtf16Ascii(valid.data() + kOff1 + kOff2 + kNameOff, 6u);
  EXPECT_TRUE(DokanCoreValidateDirEntryChain(valid.data(), kTotal, kNameLenOff,
                                             kNameOff, 8u, false, false));

  // Unaligned NextEntryOffset residues 1..7 rejected on entry 0 and entry 1.
  for (uint32_t rem = 1u; rem <= 7u; ++rem) {
    SCOPED_TRACE(rem);
    std::vector<uint8_t> bad = valid;
    WriteDirEntryHeader(bad.data(), kOff1 + rem, kNameLenOff, 10u);
    WriteDirEntryHeader(bad.data() + kOff1 + rem, 0u, kNameLenOff, 2u);
    FillUtf16Ascii(bad.data() + kOff1 + rem + kNameOff, 2u);
    EXPECT_FALSE(DokanCoreValidateDirEntryChain(bad.data(), kTotal, kNameLenOff,
                                                kNameOff, 8u, false, false));

    bad = valid;
    bad.resize(kTotal + 8u, 0u);
    WriteDirEntryHeader(bad.data() + kOff1, kOff2 + rem, kNameLenOff, 14u);
    WriteDirEntryHeader(bad.data() + kOff1 + kOff2 + rem, 0u, kNameLenOff, 2u);
    FillUtf16Ascii(bad.data() + kOff1 + kOff2 + rem + kNameOff, 2u);
    EXPECT_FALSE(DokanCoreValidateDirEntryChain(
        bad.data(), kTotal + 8u, kNameLenOff, kNameOff, 8u, false, false));
  }

  // NextEntryOffset < name_offset (even if aligned), overlapping
  // FileNameLength, exact-end (0 remaining), trailing slack < name_offset,
  // past-end, and 32-bit wraparound back to 0 (loop attempt from entry 1).
  for (uint32_t small_next : {8u, 64u, 88u}) {
    SCOPED_TRACE(small_next);
    std::vector<uint8_t> bad = valid;
    WriteDirEntryHeader(bad.data(), small_next, kNameLenOff, 2u);
    EXPECT_FALSE(DokanCoreValidateDirEntryChain(bad.data(), kTotal, kNameLenOff,
                                                kNameOff, 8u, false, false));
  }

  // Entry 0 FileNameLength fits in the whole buffer but crosses into entry 1.
  {
    std::vector<uint8_t> bad = valid;
    WriteDirEntryHeader(bad.data(), kOff1, kNameLenOff, 12u);  // 94 + 12 > 104.
    EXPECT_FALSE(DokanCoreValidateDirEntryChain(bad.data(), kTotal, kNameLenOff,
                                                kNameOff, 8u, false, false));
  }

  // NextEntryOffset leaves 0 bytes or name_offset - 1 bytes for the next entry,
  // or points past the end of the buffer.
  EXPECT_FALSE(DokanCoreValidateDirEntryChain(
      valid.data(), kOff1 + kOff2, kNameLenOff, kNameOff, 8u, false, false));
  EXPECT_FALSE(DokanCoreValidateDirEntryChain(
      valid.data(), kOff1 + kOff2 + kNameOff - 1u, kNameLenOff, kNameOff, 8u,
      false, false));
  for (uint32_t huge_next : {320u, 0xFFFFFFF8u, kMaxU32}) {
    SCOPED_TRACE(huge_next);
    std::vector<uint8_t> bad = valid;
    WriteDirEntryHeader(bad.data(), huge_next, kNameLenOff, 4u);
    EXPECT_FALSE(DokanCoreValidateDirEntryChain(bad.data(), kTotal, kNameLenOff,
                                                kNameOff, 8u, false, false));
  }

  // From entry 1 (pos = 104, 8-byte aligned), wrap_to_zero = 2^32 - 104 is also
  // 8-byte aligned and would loop back to pos = 0 under unchecked addition.
  {
    std::vector<uint8_t> bad = valid;
    const uint32_t wrap_to_zero = 0u - kOff1;
    WriteDirEntryHeader(bad.data() + kOff1, wrap_to_zero, kNameLenOff, 4u);
    EXPECT_FALSE(DokanCoreValidateDirEntryChain(bad.data(), kTotal, kNameLenOff,
                                                kNameOff, 8u, false, false));
  }

  // Malformed final entry (zero, odd, or oversized FileNameLength) is caught.
  {
    std::vector<uint8_t> bad = valid;
    WriteDirEntryHeader(bad.data() + kOff1 + kOff2, 0u, kNameLenOff, 0u);
    EXPECT_FALSE(DokanCoreValidateDirEntryChain(bad.data(), kTotal, kNameLenOff,
                                                kNameOff, 8u, false, false));
    WriteDirEntryHeader(bad.data() + kOff1 + kOff2, 0u, kNameLenOff, 5u);
    EXPECT_FALSE(DokanCoreValidateDirEntryChain(bad.data(), kTotal, kNameLenOff,
                                                kNameOff, 8u, false, false));
    WriteDirEntryHeader(bad.data() + kOff1 + kOff2, 0u, kNameLenOff, 8u);
    EXPECT_FALSE(DokanCoreValidateDirEntryChain(bad.data(), kTotal, kNameLenOff,
                                                kNameOff, 8u, false, false));
  }

  // Verify 2-entry chains across all 8 WDK directory info class geometries,
  // including 4-byte-aligned (non-8-byte-aligned) FILE_NAMES_INFORMATION.
  struct ClassGeom {
    uint32_t name_len_off;
    uint32_t name_off;
    uint32_t align;
  };
  constexpr ClassGeom kClasses[] = {
      {60u, 64u, 8u},   // FILE_DIRECTORY_INFORMATION
      {60u, 68u, 8u},   // FILE_FULL_DIR_INFORMATION
      {60u, 94u, 8u},   // FILE_BOTH_DIR_INFORMATION
      {8u, 12u, 4u},    // FILE_NAMES_INFORMATION
      {60u, 104u, 8u},  // FILE_ID_BOTH_DIR_INFORMATION
      {60u, 80u, 8u},   // FILE_ID_FULL_DIR_INFORMATION
      {60u, 88u, 8u},   // FILE_ID_EXTD_DIR_INFORMATION
      {60u, 114u, 8u},  // FILE_ID_EXTD_BOTH_DIR_INFORMATION
  };
  for (const ClassGeom &g : kClasses) {
    SCOPED_TRACE(g.name_off);
    const uint32_t stride =
        (g.name_off + 6u + (g.align - 1u)) & ~(g.align - 1u);
    const uint32_t total = stride + g.name_off + 4u;
    std::vector<uint8_t> chain(total, 0u);
    WriteDirEntryHeader(chain.data(), stride, g.name_len_off, 6u);
    FillUtf16Ascii(chain.data() + g.name_off, 6u);
    WriteDirEntryHeader(chain.data() + stride, 0u, g.name_len_off, 4u);
    FillUtf16Ascii(chain.data() + stride + g.name_off, 4u);
    EXPECT_TRUE(DokanCoreValidateDirEntryChain(chain.data(), total,
                                               g.name_len_off, g.name_off,
                                               g.align, false, false));
  }
  // FILE_NAMES_INFORMATION stride 20 (4-byte aligned, not 8-byte aligned) is
  // accepted with align=4 and rejected with align=8; stride 18 fails align=4.
  {
    std::vector<uint8_t> names(40u, 0u);
    WriteDirEntryHeader(names.data(), 20u, 8u, 6u);
    FillUtf16Ascii(names.data() + 12u, 6u);
    WriteDirEntryHeader(names.data() + 20u, 0u, 8u, 4u);
    FillUtf16Ascii(names.data() + 20u + 12u, 4u);
    EXPECT_TRUE(DokanCoreValidateDirEntryChain(names.data(), 36u, 8u, 12u, 4u,
                                               false, false));
    EXPECT_FALSE(DokanCoreValidateDirEntryChain(names.data(), 36u, 8u, 12u, 8u,
                                                false, false));
    WriteDirEntryHeader(names.data(), 18u, 8u, 6u);
    WriteDirEntryHeader(names.data() + 18u, 0u, 8u, 4u);
    FillUtf16Ascii(names.data() + 18u + 12u, 4u);
    EXPECT_FALSE(DokanCoreValidateDirEntryChain(names.data(), 34u, 8u, 12u, 4u,
                                                false, false));
    // Aligned NextEntryOffset == name_offset (12) cannot hold a non-empty name
    // (would alias FileName[0] onto the next entry's NextEntryOffset).
    WriteDirEntryHeader(names.data(), 12u, 8u, 0u);
    WriteDirEntryHeader(names.data() + 12u, 0u, 8u, 4u);
    FillUtf16Ascii(names.data() + 12u + 12u, 4u);
    EXPECT_FALSE(DokanCoreValidateDirEntryChain(names.data(), 28u, 8u, 12u, 4u,
                                                false, false));
    WriteDirEntryHeader(names.data(), 12u, 8u, 2u);
    EXPECT_FALSE(DokanCoreValidateDirEntryChain(names.data(), 28u, 8u, 12u, 4u,
                                                false, false));
  }
}

TEST(WireValidateTest,
     ValidateDirEntryChainTruncatedSingleEntryAndMisalignedPointer) {
  constexpr uint32_t kNameLenOff = 60u;
  constexpr uint32_t kNameOff = 94u;
  std::vector<uint8_t> buf(256u, 0u);

  // Truncated single entry (STATUS_BUFFER_OVERFLOW): header-only (0), even (8),
  // and odd (1, 9, matching NTFS [MS-FSA] 2.1.5.6.3) available name tails pass
  // when allow_truncated_single_entry is true, and fail when false.
  WriteDirEntryHeader(buf.data(), 0u, kNameLenOff, 40u);
  FillUtf16Ascii(buf.data() + kNameOff, 40u);
  for (uint32_t avail : {0u, 1u, 8u, 9u, 39u}) {
    SCOPED_TRACE(avail);
    EXPECT_TRUE(DokanCoreValidateDirEntryChain(
        buf.data(), kNameOff + avail, kNameLenOff, kNameOff, 8u, true, false));
    EXPECT_FALSE(DokanCoreValidateDirEntryChain(
        buf.data(), kNameOff + avail, kNameLenOff, kNameOff, 8u, false, false));
  }
  // Exact-fit and shorter-than-available single entries (with zero-filled
  // trailing slack past FileNameLength) also pass.
  EXPECT_TRUE(DokanCoreValidateDirEntryChain(
      buf.data(), kNameOff + 40u, kNameLenOff, kNameOff, 8u, true, false));
  EXPECT_TRUE(DokanCoreValidateDirEntryChain(
      buf.data(), kNameOff + 48u, kNameLenOff, kNameOff, 8u, true, false));

  // Truncated single entry still enforces non-zero, even FileNameLength <=
  // 65534.
  WriteDirEntryHeader(buf.data(), 0u, kNameLenOff, 65534u);
  EXPECT_TRUE(DokanCoreValidateDirEntryChain(
      buf.data(), kNameOff + 8u, kNameLenOff, kNameOff, 8u, true, false));
  for (uint32_t bad_len : {0u, 41u, 65535u, 65536u, 0xFFFFFFFEu, 0xFFFFFFFFu}) {
    SCOPED_TRACE(bad_len);
    WriteDirEntryHeader(buf.data(), 0u, kNameLenOff, bad_len);
    EXPECT_FALSE(DokanCoreValidateDirEntryChain(
        buf.data(), kNameOff + 8u, kNameLenOff, kNameOff, 8u, true, false));
  }

  // Multi-entry chains are rejected when allow_truncated_single_entry is true,
  // even when every entry is otherwise valid and aligned.
  WriteDirEntryHeader(buf.data(), 104u, kNameLenOff, 8u);
  FillUtf16Ascii(buf.data() + kNameOff, 8u);
  WriteDirEntryHeader(buf.data() + 104u, 0u, kNameLenOff, 4u);
  FillUtf16Ascii(buf.data() + 104u + kNameOff, 4u);
  EXPECT_TRUE(DokanCoreValidateDirEntryChain(buf.data(), 104u + kNameOff + 4u,
                                             kNameLenOff, kNameOff, 8u, false,
                                             false));
  EXPECT_FALSE(DokanCoreValidateDirEntryChain(buf.data(), 104u + kNameOff + 4u,
                                              kNameLenOff, kNameOff, 8u, true,
                                              false));
  WriteDirEntryHeader(buf.data() + 104u, 0u, kNameLenOff, 40u);
  EXPECT_FALSE(DokanCoreValidateDirEntryChain(buf.data(), 104u + kNameOff + 4u,
                                              kNameLenOff, kNameOff, 8u, true,
                                              false));

  // Misaligned base pointers (1..7 byte shifts) stay UBSan-clean.
  constexpr uint32_t kChainBytes = 104u + kNameOff + 6u;
  for (size_t shift = 1u; shift <= 7u; ++shift) {
    SCOPED_TRACE(shift);
    std::vector<uint8_t> raw(shift + kChainBytes, 0xCCu);
    uint8_t *p = raw.data() + shift;
    WriteDirEntryHeader(p, 104u, kNameLenOff, 10u);
    FillUtf16Ascii(p + kNameOff, 10u);
    WriteDirEntryHeader(p + 104u, 0u, kNameLenOff, 6u);
    FillUtf16Ascii(p + 104u + kNameOff, 6u);
    EXPECT_TRUE(DokanCoreValidateDirEntryChain(p, kChainBytes, kNameLenOff,
                                               kNameOff, 8u, false, false));
    WriteDirEntryHeader(p + 104u, 0u, kNameLenOff, 8u);
    EXPECT_FALSE(DokanCoreValidateDirEntryChain(p, kChainBytes, kNameLenOff,
                                                kNameOff, 8u, false, false));
  }
}

TEST(WireValidateTest, ValidateDirEntryChainNameContentAndTruncatedOddTail) {
  constexpr uint32_t kNameLenOff = 60u;
  constexpr uint32_t kNameOff = 94u;
  constexpr uint32_t kStride = 104u;
  constexpr uint32_t kTotal = kStride * 2u + kNameOff + 6u + 4u;

  // '.' and '..' plus a normal entry with zero-filled inter-entry and trailing
  // padding bytes are accepted (padding is outside FileNameLength).
  std::vector<uint8_t> base(kTotal, 0u);
  WriteDirEntryWithName(base.data(), kStride, kNameLenOff, kNameOff, {'.'});
  WriteDirEntryWithName(base.data() + kStride, kStride, kNameLenOff, kNameOff,
                        {'.', '.'});
  WriteDirEntryWithName(base.data() + kStride * 2u, 0u, kNameLenOff, kNameOff,
                        {'a', 'b', 'c'});
  EXPECT_TRUE(DokanCoreValidateDirEntryChain(base.data(), kTotal, kNameLenOff,
                                             kNameOff, 8u, false, false));

  // Forbidden code units are rejected in the first, middle, and final entries.
  const uint16_t kForbidden[] = {0x0000u, 0x005Cu, 0x002Fu, 0x003Au};
  const uint32_t kEntryOffsets[] = {0u, kStride, kStride * 2u};
  for (uint32_t entry_off : kEntryOffsets) {
    for (uint16_t bad : kForbidden) {
      SCOPED_TRACE(entry_off);
      SCOPED_TRACE(bad);
      std::vector<uint8_t> buf = base;
      const uint32_t next = (entry_off == kStride * 2u) ? 0u : kStride;
      WriteDirEntryWithName(buf.data() + entry_off, next, kNameLenOff, kNameOff,
                            {'x', bad, 'y'});
      EXPECT_FALSE(DokanCoreValidateDirEntryChain(
          buf.data(), kTotal, kNameLenOff, kNameOff, 8u, false, false));
      EXPECT_EQ(DokanCoreValidateDirEntryChain(buf.data(), kTotal, kNameLenOff,
                                               kNameOff, 8u, false, true),
                bad == 0x003Au);
    }
  }

  // FILE_STREAM_INFORMATION geometry (StreamNameLength@4, StreamName@24,
  // align=8): colons are permitted only when allow_colon is true; NUL, '\',
  // and '/' remain rejected.
  {
    constexpr uint32_t kStreamStride = 40u;  // 24 + 14 ("::$DATA") = 38 -> 40.
    constexpr uint32_t kStreamTotal = kStreamStride + 24u + 20u;
    std::vector<uint8_t> streams(kStreamTotal, 0u);
    WriteDirEntryWithName(streams.data(), kStreamStride, 4u, 24u,
                          {':', ':', '$', 'D', 'A', 'T', 'A'});
    WriteDirEntryWithName(streams.data() + kStreamStride, 0u, 4u, 24u,
                          {':', 'a', 'd', 's', ':', '$', 'D', 'A', 'T', 'A'});
    EXPECT_TRUE(DokanCoreValidateDirEntryChain(streams.data(), kStreamTotal, 4u,
                                               24u, 8u, false, true));
    EXPECT_FALSE(DokanCoreValidateDirEntryChain(streams.data(), kStreamTotal,
                                                4u, 24u, 8u, false, false));
    for (uint16_t bad :
         {uint16_t{0x0000u}, uint16_t{0x005Cu}, uint16_t{0x002Fu}}) {
      std::vector<uint8_t> bad_stream = streams;
      WriteLeU16(bad_stream.data() + kStreamStride + 24u + 2u, bad);
      EXPECT_FALSE(DokanCoreValidateDirEntryChain(
          bad_stream.data(), kStreamTotal, 4u, 24u, 8u, false, true));
    }
  }

  // Truncated single entry with exact-sized allocations (so ASan catches any
  // read past buf_bytes): header-only (0) and 1-byte odd tails pass even when
  // the lone trailing low byte equals 0x00/0x5C/0x2F/0x3A (e.g., U+0100 or
  // U+4E5C), while complete code units in [0, avail & ~1u) are validated.
  {
    std::vector<uint8_t> hdr_only(kNameOff, 0u);
    WriteDirEntryHeader(hdr_only.data(), 0u, kNameLenOff, 20u);
    EXPECT_TRUE(DokanCoreValidateDirEntryChain(
        hdr_only.data(), kNameOff, kNameLenOff, kNameOff, 8u, true, false));
  }
  const uint8_t kTrailingLowBytes[] = {0x00u, 0x5Cu, 0x2Fu, 0x3Au, 'z'};
  for (uint8_t tail : kTrailingLowBytes) {
    SCOPED_TRACE(static_cast<unsigned>(tail));
    std::vector<uint8_t> one_byte(kNameOff + 1u, 0u);
    WriteDirEntryHeader(one_byte.data(), 0u, kNameLenOff, 20u);
    one_byte[kNameOff] = tail;
    EXPECT_TRUE(DokanCoreValidateDirEntryChain(one_byte.data(), kNameOff + 1u,
                                               kNameLenOff, kNameOff, 8u, true,
                                               false));

    std::vector<uint8_t> five_bytes(kNameOff + 5u, 0u);
    WriteDirEntryHeader(five_bytes.data(), 0u, kNameLenOff, 20u);
    WriteLeU16(five_bytes.data() + kNameOff, 'a');
    WriteLeU16(five_bytes.data() + kNameOff + 2u, 'b');
    five_bytes[kNameOff + 4u] = tail;
    EXPECT_TRUE(DokanCoreValidateDirEntryChain(five_bytes.data(), kNameOff + 5u,
                                               kNameLenOff, kNameOff, 8u, true,
                                               false));
  }
  for (uint16_t bad : kForbidden) {
    SCOPED_TRACE(bad);
    for (size_t shift : {size_t{0u}, size_t{1u}, size_t{3u}}) {
      std::vector<uint8_t> raw(shift + kNameOff + 5u, 0u);
      uint8_t *p = raw.data() + shift;
      WriteDirEntryHeader(p, 0u, kNameLenOff, 20u);
      WriteLeU16(p + kNameOff, 'a');
      WriteLeU16(p + kNameOff + 2u, bad);
      p[kNameOff + 4u] = 'c';
      EXPECT_FALSE(DokanCoreValidateDirEntryChain(p, kNameOff + 5u, kNameLenOff,
                                                  kNameOff, 8u, true, false));
      EXPECT_EQ(DokanCoreValidateDirEntryChain(p, kNameOff + 5u, kNameLenOff,
                                               kNameOff, 8u, true, true),
                bad == 0x003Au);
      // Even 4-byte truncated tail also catches the forbidden second unit.
      EXPECT_FALSE(DokanCoreValidateDirEntryChain(p, kNameOff + 4u, kNameLenOff,
                                                  kNameOff, 8u, true, false));
    }
  }
  // When allow_truncated_single_entry is true and file_name_length is smaller
  // than avail_name_bytes, forbidden bytes strictly past file_name_length are
  // ignored (only min(file_name_length, avail_name_bytes) & ~1u is scanned).
  {
    std::vector<uint8_t> slack(kNameOff + 10u, 0u);
    WriteDirEntryWithName(slack.data(), 0u, kNameLenOff, kNameOff, {'o', 'k'});
    WriteLeU16(slack.data() + kNameOff + 4u, 0x005Cu);
    EXPECT_TRUE(DokanCoreValidateDirEntryChain(
        slack.data(), kNameOff + 10u, kNameLenOff, kNameOff, 8u, true, false));
  }
}

TEST(WireValidateTest, SlicesOverlapBoundariesAndOverflow) {
  constexpr uint32_t kMaxU32 = std::numeric_limits<uint32_t>::max();

  // Empty slices never overlap, including at identical or extreme offsets.
  EXPECT_FALSE(DokanCoreSlicesOverlap(0u, 0u, 0u, 0u));
  EXPECT_FALSE(DokanCoreSlicesOverlap(96u, 0u, 96u, 16u));
  EXPECT_FALSE(DokanCoreSlicesOverlap(96u, 16u, 100u, 0u));
  EXPECT_FALSE(DokanCoreSlicesOverlap(kMaxU32, 0u, kMaxU32, 1u));

  // Adjacent and disjoint half-open slices do not overlap (both orders).
  EXPECT_FALSE(DokanCoreSlicesOverlap(96u, 8u, 104u, 8u));
  EXPECT_FALSE(DokanCoreSlicesOverlap(104u, 8u, 96u, 8u));
  EXPECT_FALSE(DokanCoreSlicesOverlap(96u, 4u, 120u, 4u));
  EXPECT_FALSE(DokanCoreSlicesOverlap(120u, 4u, 96u, 4u));

  // Identical, single-byte, partial, and nested overlaps (both orders).
  EXPECT_TRUE(DokanCoreSlicesOverlap(96u, 8u, 96u, 8u));
  EXPECT_TRUE(DokanCoreSlicesOverlap(96u, 8u, 103u, 8u));
  EXPECT_TRUE(DokanCoreSlicesOverlap(103u, 8u, 96u, 8u));
  EXPECT_TRUE(DokanCoreSlicesOverlap(96u, 32u, 104u, 4u));
  EXPECT_TRUE(DokanCoreSlicesOverlap(104u, 4u, 96u, 32u));

  // Overflow-free arithmetic near UINT32_MAX (no offset + length wraparound).
  EXPECT_FALSE(DokanCoreSlicesOverlap(kMaxU32 - 8u, 4u, kMaxU32 - 4u, 4u));
  EXPECT_TRUE(DokanCoreSlicesOverlap(kMaxU32 - 8u, 5u, kMaxU32 - 4u, 4u));
  EXPECT_TRUE(DokanCoreSlicesOverlap(kMaxU32 - 4u, 4u, kMaxU32 - 8u, 5u));
  EXPECT_TRUE(DokanCoreSlicesOverlap(kMaxU32 - 2u, 16u, kMaxU32, 1u));
  EXPECT_TRUE(DokanCoreSlicesOverlap(kMaxU32, 1u, kMaxU32 - 2u, 16u));
  EXPECT_FALSE(DokanCoreSlicesOverlap(0u, 4u, kMaxU32 - 2u, 16u));
  EXPECT_FALSE(DokanCoreSlicesOverlap(kMaxU32 - 2u, 16u, 0u, 4u));
}

DOKAN_CORE_EVENT_START_PARAMS MakeDefaultEventStartParams() {
  DOKAN_CORE_EVENT_START_PARAMS params{};
  params.struct_size = 96u;
  params.v3_0_size = 96u;
  params.known_size = 96u;
  params.valid_std_flags = (1ULL << 14u) - 1ULL;  // bits 0..13
  params.supported_features = 0x3ULL;
  return params;
}

TEST(WireValidateTest, ValidateEventStartHeaderFramingTailAndAlignment) {
  std::vector<uint8_t> raw(128u, 0u);
  const DOKAN_CORE_EVENT_START_PARAMS base = MakeDefaultEventStartParams();
  DOKAN_CORE_EVENT_START_CHECK check{};

  // NULL arguments fail closed and zero non-NULL out.
  check.copy_size = 77u;
  check.active_features = 0x3ULL;
  EXPECT_EQ(DokanCoreValidateEventStartHeader(nullptr, 128u, &base, &check),
            DokanCoreEventStartInvalidArg);
  EXPECT_EQ(check.copy_size, 0u);
  EXPECT_EQ(check.active_features, 0ULL);
  check.copy_size = 77u;
  EXPECT_EQ(
      DokanCoreValidateEventStartHeader(raw.data(), 128u, nullptr, &check),
      DokanCoreEventStartInvalidArg);
  EXPECT_EQ(check.copy_size, 0u);
  EXPECT_EQ(DokanCoreValidateEventStartHeader(raw.data(), 128u, &base, nullptr),
            DokanCoreEventStartInvalidArg);

  // Invalid v3_0_size / known_size geometry.
  struct BadGeom {
    uint32_t v3_0_size;
    uint32_t known_size;
  };
  for (const BadGeom &g : {BadGeom{0u, 96u}, BadGeom{92u, 96u},
                           BadGeom{96u, 88u}, BadGeom{96u, 100u}}) {
    DOKAN_CORE_EVENT_START_PARAMS p = base;
    p.v3_0_size = g.v3_0_size;
    p.known_size = g.known_size;
    EXPECT_EQ(DokanCoreValidateEventStartHeader(raw.data(), 128u, &p, &check),
              DokanCoreEventStartInvalidArg);
    EXPECT_EQ(check.copy_size, 0u);
  }

  // in_len < v3_0_size, struct_size < v3_0_size, struct_size > in_len, and
  // unaligned struct_size values 97..103.
  EXPECT_EQ(DokanCoreValidateEventStartHeader(raw.data(), 95u, &base, &check),
            DokanCoreEventStartInvalidStructSize);
  for (uint32_t bad_size : {0u, 80u, 88u, 95u, 97u, 98u, 99u, 100u, 101u, 102u,
                            103u, 136u, std::numeric_limits<uint32_t>::max()}) {
    SCOPED_TRACE(bad_size);
    DOKAN_CORE_EVENT_START_PARAMS p = base;
    p.struct_size = bad_size;
    check.copy_size = 55u;
    EXPECT_EQ(DokanCoreValidateEventStartHeader(raw.data(), 128u, &p, &check),
              DokanCoreEventStartInvalidStructSize);
    EXPECT_EQ(check.copy_size, 0u);
  }

  // Exact 96-byte header succeeds and ignores non-zero gap bytes in [96, 128).
  std::fill(raw.begin() + 96, raw.end(), static_cast<uint8_t>(0xEEu));
  EXPECT_EQ(DokanCoreValidateEventStartHeader(raw.data(), 128u, &base, &check),
            DokanCoreEventStartOk);
  EXPECT_EQ(check.copy_size, 96u);
  EXPECT_FALSE(check.has_nonzero_tail);

  // Future driver (known_size = 112) accepting an older 96-byte 3.0 caller
  // copies only 96 bytes and does not scan [96, 112) as an unknown tail.
  {
    DOKAN_CORE_EVENT_START_PARAMS p = base;
    p.known_size = 112u;
    p.struct_size = 96u;
    EXPECT_EQ(DokanCoreValidateEventStartHeader(raw.data(), 128u, &p, &check),
              DokanCoreEventStartOk);
    EXPECT_EQ(check.copy_size, 96u);
    EXPECT_FALSE(check.has_nonzero_tail);
  }

  // Extended 104-byte header: all-zero [96, 104) succeeds with non-zero gap in
  // [104, 128); any non-zero byte in [96, 104) reports NonZeroTail.
  std::fill(raw.begin() + 96, raw.begin() + 104, static_cast<uint8_t>(0u));
  DOKAN_CORE_EVENT_START_PARAMS ext = base;
  ext.struct_size = 104u;
  ext.requested_features = 0x3ULL;
  EXPECT_EQ(DokanCoreValidateEventStartHeader(raw.data(), 128u, &ext, &check),
            DokanCoreEventStartOk);
  EXPECT_EQ(check.copy_size, 96u);
  EXPECT_FALSE(check.has_nonzero_tail);
  EXPECT_EQ(check.active_features, 0x3ULL);

  for (size_t idx : {size_t{96u}, size_t{100u}, size_t{103u}}) {
    SCOPED_TRACE(idx);
    raw[idx] = 0x01u;
    EXPECT_EQ(DokanCoreValidateEventStartHeader(raw.data(), 128u, &ext, &check),
              DokanCoreEventStartNonZeroTail);
    EXPECT_EQ(check.copy_size, 96u);
    EXPECT_TRUE(check.has_nonzero_tail);
    EXPECT_EQ(check.active_features, 0ULL);
    raw[idx] = 0u;
  }
}

TEST(WireValidateTest, ValidateEventStartHeaderFlagsFeaturesAndPrivateMask) {
  std::vector<uint8_t> raw(104u, 0u);
  const DOKAN_CORE_EVENT_START_PARAMS base = MakeDefaultEventStartParams();
  DOKAN_CORE_EVENT_START_CHECK check{};

  // All standard flag bits 0..13 are accepted; bits 14, 20, and 55 fail.
  {
    DOKAN_CORE_EVENT_START_PARAMS p = base;
    p.flags = (1ULL << 14u) - 1ULL;
    EXPECT_EQ(DokanCoreValidateEventStartHeader(raw.data(), 104u, &p, &check),
              DokanCoreEventStartOk);
    EXPECT_EQ(check.std_flags, p.flags);
    EXPECT_FALSE(check.has_unknown_flags);
  }
  for (uint32_t bit : {14u, 20u, 55u}) {
    SCOPED_TRACE(bit);
    DOKAN_CORE_EVENT_START_PARAMS p = base;
    p.flags = 1ULL << bit;
    p.requested_features = 0x1ULL;
    EXPECT_EQ(DokanCoreValidateEventStartHeader(raw.data(), 104u, &p, &check),
              DokanCoreEventStartUnknownFlags);
    EXPECT_TRUE(check.has_unknown_flags);
    EXPECT_EQ(check.active_features, 0ULL);
  }

  // RequiredFeatures must be a subset of RequestedFeatures and of supported.
  {
    DOKAN_CORE_EVENT_START_PARAMS p = base;
    p.requested_features = 0x1ULL;
    p.required_features = 0x3ULL;
    EXPECT_EQ(DokanCoreValidateEventStartHeader(raw.data(), 104u, &p, &check),
              DokanCoreEventStartRequiredNotRequested);
    EXPECT_TRUE(check.required_not_requested);
    EXPECT_FALSE(check.has_unsupported_feature);
    EXPECT_EQ(check.active_features, 0ULL);
  }
  {
    DOKAN_CORE_EVENT_START_PARAMS p = base;
    p.requested_features = 0x1ULL | (1ULL << 2u);
    p.required_features = 1ULL << 2u;
    EXPECT_EQ(DokanCoreValidateEventStartHeader(raw.data(), 104u, &p, &check),
              DokanCoreEventStartUnsupportedFeature);
    EXPECT_FALSE(check.required_not_requested);
    EXPECT_TRUE(check.has_unsupported_feature);
    EXPECT_EQ(check.active_features, 0ULL);
  }

  // Optional unsupported RequestedFeatures are ignored on {1,1} and {0,0}.
  {
    DOKAN_CORE_EVENT_START_PARAMS p = base;
    p.requested_features = 0x3ULL | (1ULL << 2u) | (1ULL << 55u);
    p.required_features = 0x1ULL;
    EXPECT_EQ(DokanCoreValidateEventStartHeader(raw.data(), 104u, &p, &check),
              DokanCoreEventStartOk);
    EXPECT_EQ(check.active_features, 0x3ULL);

    p.supported_features = 0ULL;
    p.required_features = 0ULL;
    EXPECT_EQ(DokanCoreValidateEventStartHeader(raw.data(), 104u, &p, &check),
              DokanCoreEventStartOk);
    EXPECT_EQ(check.active_features, 0ULL);

    p.required_features = 0x1ULL;
    EXPECT_EQ(DokanCoreValidateEventStartHeader(raw.data(), 104u, &p, &check),
              DokanCoreEventStartUnsupportedFeature);
    EXPECT_TRUE(check.has_unsupported_feature);
    EXPECT_EQ(check.active_features, 0ULL);
  }

  // Private bits 56..63 are masked off before every check (including
  // required = 1ULL << 63 with requested = 0) and never leak into std_* or
  // active_features even if set in valid_std_flags or supported_features.
  for (uint32_t bit = 56u; bit <= 63u; ++bit) {
    SCOPED_TRACE(bit);
    const uint64_t priv = 1ULL << bit;
    DOKAN_CORE_EVENT_START_PARAMS p = base;
    p.flags = 0x1ULL | priv;
    p.valid_std_flags |= DOKAN_CORE_PRIVATE_MASK;
    p.requested_features = 0x2ULL | priv;
    p.required_features = 0x2ULL | priv;
    p.supported_features = 0x3ULL | DOKAN_CORE_PRIVATE_MASK;
    EXPECT_EQ(DokanCoreValidateEventStartHeader(raw.data(), 104u, &p, &check),
              DokanCoreEventStartOk);
    EXPECT_EQ(check.std_flags, 0x1ULL);
    EXPECT_EQ(check.std_requested_features, 0x2ULL);
    EXPECT_EQ(check.std_required_features, 0x2ULL);
    EXPECT_EQ(check.active_features, 0x2ULL);
  }
  {
    DOKAN_CORE_EVENT_START_PARAMS p = base;
    p.flags = DOKAN_CORE_PRIVATE_MASK;
    p.requested_features = 0ULL;
    p.required_features = 1ULL << 63u;
    EXPECT_EQ(DokanCoreValidateEventStartHeader(raw.data(), 104u, &p, &check),
              DokanCoreEventStartOk);
    EXPECT_EQ(check.std_flags, 0ULL);
    EXPECT_EQ(check.std_requested_features, 0ULL);
    EXPECT_EQ(check.std_required_features, 0ULL);
    EXPECT_EQ(check.active_features, 0ULL);
  }

  // Multi-error precedence: all mismatch booleans are populated while the
  // return value follows NonZeroTail -> UnknownFlags -> RequiredNotRequested
  // -> UnsupportedFeature.
  raw[96] = 0xFFu;
  DOKAN_CORE_EVENT_START_PARAMS multi = base;
  multi.struct_size = 104u;
  multi.flags = 1ULL << 20u;
  multi.requested_features = 0x1ULL;
  multi.required_features = 1ULL << 4u;
  EXPECT_EQ(DokanCoreValidateEventStartHeader(raw.data(), 104u, &multi, &check),
            DokanCoreEventStartNonZeroTail);
  EXPECT_TRUE(check.has_nonzero_tail);
  EXPECT_TRUE(check.has_unknown_flags);
  EXPECT_TRUE(check.required_not_requested);
  EXPECT_TRUE(check.has_unsupported_feature);
  EXPECT_EQ(check.active_features, 0ULL);

  raw[96] = 0u;
  EXPECT_EQ(DokanCoreValidateEventStartHeader(raw.data(), 104u, &multi, &check),
            DokanCoreEventStartUnknownFlags);
  multi.flags = 0ULL;
  EXPECT_EQ(DokanCoreValidateEventStartHeader(raw.data(), 104u, &multi, &check),
            DokanCoreEventStartRequiredNotRequested);
  multi.requested_features |= (1ULL << 4u);
  EXPECT_EQ(DokanCoreValidateEventStartHeader(raw.data(), 104u, &multi, &check),
            DokanCoreEventStartUnsupportedFeature);
  EXPECT_EQ(check.active_features, 0ULL);
}

TEST(WireValidateTest, ResolveMountGeometryDefaultsBoundsAndErrors) {
  constexpr uint32_t kMaxAlloc = 32u * 1024u * 1024u;
  constexpr uint32_t kMaxU32 = std::numeric_limits<uint32_t>::max();
  uint32_t out_sector = 99u;
  uint32_t out_alloc = 77u;

  // NULL outputs fail closed and zero any non-NULL sibling output.
  EXPECT_FALSE(DokanCoreResolveMountGeometry(0u, 0u, nullptr, nullptr));
  EXPECT_FALSE(DokanCoreResolveMountGeometry(0u, 0u, nullptr, &out_alloc));
  EXPECT_EQ(out_alloc, 0u);
  EXPECT_FALSE(DokanCoreResolveMountGeometry(0u, 0u, &out_sector, nullptr));
  EXPECT_EQ(out_sector, 0u);

  // Explicit default-resolution and boundary pairs.
  struct ValidCase {
    uint32_t in_sector;
    uint32_t in_alloc;
    uint32_t want_sector;
    uint32_t want_alloc;
  };
  const ValidCase valid_cases[] = {
      {0u, 0u, 512u, 512u},
      {4096u, 0u, 4096u, 4096u},
      {0u, 4096u, 512u, 4096u},
      {0u, kMaxAlloc, 512u, kMaxAlloc},
      {512u, 512u, 512u, 512u},
      {32768u, 0u, 32768u, 32768u},
      {32768u, 32768u, 32768u, 32768u},
      {32768u, kMaxAlloc, 32768u, kMaxAlloc},
  };
  for (const ValidCase &tc : valid_cases) {
    SCOPED_TRACE(tc.in_sector);
    SCOPED_TRACE(tc.in_alloc);
    out_sector = 0u;
    out_alloc = 0u;
    EXPECT_TRUE(DokanCoreResolveMountGeometry(tc.in_sector, tc.in_alloc,
                                              &out_sector, &out_alloc));
    EXPECT_EQ(out_sector, tc.want_sector);
    EXPECT_EQ(out_alloc, tc.want_alloc);
  }

  // Every valid power-of-two sector and allocation-unit combination with
  // alloc >= sector succeeds.
  for (uint32_t sector = DOKAN_CORE_MIN_SECTOR_SIZE;
       sector <= DOKAN_CORE_MAX_SECTOR_SIZE; sector <<= 1u) {
    for (uint32_t alloc = sector; alloc <= DOKAN_CORE_MAX_ALLOCATION_UNIT_SIZE;
         alloc <<= 1u) {
      EXPECT_TRUE(DokanCoreResolveMountGeometry(sector, alloc, &out_sector,
                                                &out_alloc));
      EXPECT_EQ(out_sector, sector);
      EXPECT_EQ(out_alloc, alloc);
    }
  }

  // Invalid sector sizes, invalid allocation-unit sizes, and alloc < sector
  // fail closed and zero both outputs.
  struct InvalidCase {
    uint32_t in_sector;
    uint32_t in_alloc;
  };
  const InvalidCase invalid_cases[] = {
      {1u, 0u},
      {256u, 0u},
      {256u, 512u},
      {511u, 0u},
      {513u, 0u},
      {1000u, 0u},
      {1000u, 4096u},
      {32767u, 0u},
      {32769u, 0u},
      {65536u, 0u},
      {65536u, 65536u},
      {kMaxU32, 0u},
      {0u, 1u},
      {0u, 256u},
      {512u, 256u},
      {0u, 511u},
      {0u, 513u},
      {0u, 1000u},
      {512u, 3000u},
      {0u, kMaxAlloc + 1u},
      {0u, kMaxAlloc * 2u},
      {32768u, kMaxAlloc * 2u},
      {0u, kMaxU32},
      {1024u, 512u},
      {4096u, 512u},
      {4096u, 2048u},
      {32768u, 16384u},
  };
  for (const InvalidCase &tc : invalid_cases) {
    SCOPED_TRACE(tc.in_sector);
    SCOPED_TRACE(tc.in_alloc);
    out_sector = 512u;
    out_alloc = 4096u;
    EXPECT_FALSE(DokanCoreResolveMountGeometry(tc.in_sector, tc.in_alloc,
                                               &out_sector, &out_alloc));
    EXPECT_EQ(out_sector, 0u);
    EXPECT_EQ(out_alloc, 0u);
  }
}

}  // namespace
