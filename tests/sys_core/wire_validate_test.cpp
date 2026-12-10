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

TEST(WireValidateTest, CalcReplySizeBoundariesAndOverflow) {
  uint32_t size = 99;
  EXPECT_FALSE(DokanCoreCalcReplySize(48, 40, 8, nullptr));

  // Clamped at min_struct_size when buffer_offset + len <= min_struct_size.
  ASSERT_TRUE(DokanCoreCalcReplySize(48, 40, 0, &size));
  EXPECT_EQ(size, 48u);
  ASSERT_TRUE(DokanCoreCalcReplySize(48, 40, 7, &size));
  EXPECT_EQ(size, 48u);
  ASSERT_TRUE(DokanCoreCalcReplySize(48, 40, 8, &size));
  EXPECT_EQ(size, 48u);
  ASSERT_TRUE(DokanCoreCalcReplySize(48, 40, 9, &size));
  EXPECT_EQ(size, 49u);

  // Overflow boundary at UINT32_MAX - buffer_offset.
  const uint32_t max_len = std::numeric_limits<uint32_t>::max() - 40u;
  ASSERT_TRUE(DokanCoreCalcReplySize(48, 40, max_len, &size));
  EXPECT_EQ(size, std::numeric_limits<uint32_t>::max());

  size = 123;
  EXPECT_FALSE(DokanCoreCalcReplySize(48, 40, max_len + 1u, &size));
  EXPECT_EQ(size, 0u);
  EXPECT_FALSE(DokanCoreCalcReplySize(
      48, 40, std::numeric_limits<uint32_t>::max(), &size));
  EXPECT_EQ(size, 0u);
}

}  // namespace
