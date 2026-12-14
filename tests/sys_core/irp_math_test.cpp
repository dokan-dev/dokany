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

#include "irp_math.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <limits>

namespace {

TEST(IrpMathTest, CalcExtendOutputBoundariesAndOverflow) {
  size_t new_used = 99;
  EXPECT_FALSE(DokanCoreCalcExtendOutput(100, 10, 10, nullptr));

  // Exact - 1, exact, exact + 1.
  ASSERT_TRUE(DokanCoreCalcExtendOutput(100, 60, 39, &new_used));
  EXPECT_EQ(new_used, 99u);
  ASSERT_TRUE(DokanCoreCalcExtendOutput(100, 60, 40, &new_used));
  EXPECT_EQ(new_used, 100u);
  EXPECT_FALSE(DokanCoreCalcExtendOutput(100, 60, 41, &new_used));
  EXPECT_EQ(new_used, 101u);

  // Zero additional size when used_size <= provided_size vs > provided_size.
  ASSERT_TRUE(DokanCoreCalcExtendOutput(0, 0, 0, &new_used));
  EXPECT_EQ(new_used, 0u);
  EXPECT_FALSE(DokanCoreCalcExtendOutput(10, 11, 0, &new_used));
  EXPECT_EQ(new_used, 11u);

  // size_t addition overflow does not wrap around to pass provided_size check.
  const size_t near_max = std::numeric_limits<size_t>::max() - 5u;
  EXPECT_FALSE(DokanCoreCalcExtendOutput(1024, near_max, 10, &new_used));
  EXPECT_EQ(new_used, near_max);
}

TEST(IrpMathTest, CalcPartialUtf16CopyFullPartialAndBounds) {
  size_t copy_bytes = 99;
  EXPECT_FALSE(DokanCoreCalcPartialUtf16Copy(32, 0, 10, nullptr));

  // Full fit: zero-length, exact - 2, odd str_bytes (copied verbatim per
  // header contract), exact.
  ASSERT_TRUE(DokanCoreCalcPartialUtf16Copy(32, 16, 0, &copy_bytes));
  EXPECT_EQ(copy_bytes, 0u);
  ASSERT_TRUE(DokanCoreCalcPartialUtf16Copy(32, 16, 14, &copy_bytes));
  EXPECT_EQ(copy_bytes, 14u);
  ASSERT_TRUE(DokanCoreCalcPartialUtf16Copy(32, 16, 15, &copy_bytes));
  EXPECT_EQ(copy_bytes, 15u);
  ASSERT_TRUE(DokanCoreCalcPartialUtf16Copy(32, 16, 16, &copy_bytes));
  EXPECT_EQ(copy_bytes, 16u);

  // Overflow truncates down to the largest even UTF-16 byte count.
  EXPECT_FALSE(DokanCoreCalcPartialUtf16Copy(32, 16, 18, &copy_bytes));
  EXPECT_EQ(copy_bytes, 16u);
  EXPECT_FALSE(DokanCoreCalcPartialUtf16Copy(31, 16, 17, &copy_bytes));
  EXPECT_EQ(copy_bytes, 14u);
  EXPECT_FALSE(DokanCoreCalcPartialUtf16Copy(33, 16, 20, &copy_bytes));
  EXPECT_EQ(copy_bytes, 16u);
  EXPECT_FALSE(DokanCoreCalcPartialUtf16Copy(17, 16, 4, &copy_bytes));
  EXPECT_EQ(copy_bytes, 0u);
  EXPECT_FALSE(DokanCoreCalcPartialUtf16Copy(18, 16, 4, &copy_bytes));
  EXPECT_EQ(copy_bytes, 2u);

  // Exact dest_offset == provided_size and zero-size buffer boundaries.
  ASSERT_TRUE(DokanCoreCalcPartialUtf16Copy(16, 16, 0, &copy_bytes));
  EXPECT_EQ(copy_bytes, 0u);
  EXPECT_FALSE(DokanCoreCalcPartialUtf16Copy(16, 16, 2, &copy_bytes));
  EXPECT_EQ(copy_bytes, 0u);
  ASSERT_TRUE(DokanCoreCalcPartialUtf16Copy(0, 0, 0, &copy_bytes));
  EXPECT_EQ(copy_bytes, 0u);
  EXPECT_FALSE(DokanCoreCalcPartialUtf16Copy(0, 0, 2, &copy_bytes));
  EXPECT_EQ(copy_bytes, 0u);

  // dest_offset past provided_size never underflows (even for str_bytes == 0).
  copy_bytes = 99;
  EXPECT_FALSE(DokanCoreCalcPartialUtf16Copy(16, 17, 0, &copy_bytes));
  EXPECT_EQ(copy_bytes, 0u);
  copy_bytes = 99;
  EXPECT_FALSE(DokanCoreCalcPartialUtf16Copy(16, 17, 4, &copy_bytes));
  EXPECT_EQ(copy_bytes, 0u);
}

}  // namespace
