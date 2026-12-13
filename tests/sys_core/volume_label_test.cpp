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

}  // namespace
