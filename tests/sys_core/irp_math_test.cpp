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

TEST(IrpMathTest, ClassifyPendingEntryTable) {
  struct Case {
    const char *name;
    bool async_success;
    bool forced_canceled;
    bool skip_tick_expiry;
    uint64_t now_ticks;
    uint64_t deadline_ticks;
    DOKAN_CORE_SWEEP_ACTION expected_action;
  };
  constexpr Case kCases[] = {
      // Forced-canceled entries always cancel and never count toward unmount,
      // even with a future deadline (e.g. after reset) or skip_tick_expiry.
      {"forced_cancel_future_deadline", true, true, false, 100u, 500u,
       DokanCoreSweepCancel},
      {"forced_cancel_skip_tick_expiry", true, true, true, 100u, 500u,
       DokanCoreSweepCancel},
      {"forced_cancel_async_failure_expired", false, true, false, 500u, 100u,
       DokanCoreSweepCancel},
      {"forced_cancel_async_failure_skip_tick_expiry", false, true, true, 500u,
       100u, DokanCoreSweepCancel},
      // Non-success AsyncStatus without ForcedCanceled yields
      // DokanCoreSweepExpireAsyncFailure (does not count toward pre-keepalive
      // unmount), including when skip_tick_expiry is true.
      {"async_failure_future_deadline", false, false, false, 100u, 500u,
       DokanCoreSweepExpireAsyncFailure},
      {"async_failure_skip_tick_expiry", false, false, true, 100u, 500u,
       DokanCoreSweepExpireAsyncFailure},
      {"async_failure_expired", false, false, false, 500u, 100u,
       DokanCoreSweepExpireAsyncFailure},
      // Sleep-resume grace (skip_tick_expiry == true) keeps expired normal
      // entries.
      {"expired_kept_on_skip_tick_expiry", true, false, true, 500u, 100u,
       DokanCoreSweepKeep},
      {"boundary_kept_on_skip_tick_expiry", true, false, true, 100u, 100u,
       DokanCoreSweepKeep},
      // Normal sweep: before deadline keeps, at/past deadline yields
      // DokanCoreSweepExpireTimeout (counts toward pre-keepalive unmount).
      {"before_deadline_keeps", true, false, false, 99u, 100u,
       DokanCoreSweepKeep},
      {"exact_deadline_expires", true, false, false, 100u, 100u,
       DokanCoreSweepExpireTimeout},
      {"past_deadline_expires", true, false, false, 101u, 100u,
       DokanCoreSweepExpireTimeout},
      // 64-bit tick comparison across 32-bit wrap boundary.
      {"wrap32_before_deadline", true, false, false, 0xffffffffull,
       0x100000005ull, DokanCoreSweepKeep},
      {"wrap32_past_deadline", true, false, false, 0x100000005ull,
       0xffffffffull, DokanCoreSweepExpireTimeout},
      {"uint64_max_exact", true, false, false, UINT64_MAX, UINT64_MAX,
       DokanCoreSweepExpireTimeout},
  };

  for (const auto &tc : kCases) {
    SCOPED_TRACE(tc.name);
    EXPECT_EQ(DokanCoreClassifyPendingEntry(
                  tc.async_success, tc.forced_canceled, tc.skip_tick_expiry,
                  tc.now_ticks, tc.deadline_ticks),
              tc.expected_action);
  }
}

TEST(IrpMathTest, CalcTimeoutTicksBoundariesClampAndOverflow) {
  constexpr uint32_t kDefaultTickIncrement = 156250u;  // 15.625 ms in 100-ns
  constexpr uint32_t kMaxResetMs = 300000u;
  uint64_t deadline = 0;

  // Invalid arguments.
  EXPECT_FALSE(DokanCoreCalcTimeoutTicks(1000u, 15000u, kMaxResetMs,
                                         kDefaultTickIncrement, nullptr));
  deadline = 12345u;
  EXPECT_FALSE(
      DokanCoreCalcTimeoutTicks(1000u, 15000u, kMaxResetMs, 0u, &deadline));
  EXPECT_EQ(deadline, 1000u);

  // Zero timeout and zero cap.
  ASSERT_TRUE(DokanCoreCalcTimeoutTicks(1000u, 0u, kMaxResetMs,
                                        kDefaultTickIncrement, &deadline));
  EXPECT_EQ(deadline, 1000u);
  ASSERT_TRUE(DokanCoreCalcTimeoutTicks(1000u, 15000u, 0u,
                                        kDefaultTickIncrement, &deadline));
  EXPECT_EQ(deadline, 1000u);

  // Standard 15 s and 300 s deadlines.
  ASSERT_TRUE(DokanCoreCalcTimeoutTicks(1000u, 15000u, kMaxResetMs,
                                        kDefaultTickIncrement, &deadline));
  EXPECT_EQ(deadline, 1000u + (15000ull * 10000ull) / kDefaultTickIncrement);
  ASSERT_TRUE(DokanCoreCalcTimeoutTicks(1000u, 300000u, kMaxResetMs,
                                        kDefaultTickIncrement, &deadline));
  EXPECT_EQ(deadline, 1000u + (300000ull * 10000ull) / kDefaultTickIncrement);

  // Values above max_timeout_ms clamp to max_timeout_ms.
  const uint64_t expected_clamped =
      1000u + (300000ull * 10000ull) / kDefaultTickIncrement;
  ASSERT_TRUE(DokanCoreCalcTimeoutTicks(1000u, 500000u, kMaxResetMs,
                                        kDefaultTickIncrement, &deadline));
  EXPECT_EQ(deadline, expected_clamped);
  ASSERT_TRUE(DokanCoreCalcTimeoutTicks(1000u, UINT32_MAX, kMaxResetMs,
                                        kDefaultTickIncrement, &deadline));
  EXPECT_EQ(deadline, expected_clamped);

  // Large unclamped timeouts (where 32-bit Timeout * 10000 would overflow).
  ASSERT_TRUE(DokanCoreCalcTimeoutTicks(1000u, 500000u, UINT32_MAX,
                                        kDefaultTickIncrement, &deadline));
  EXPECT_EQ(deadline, 1000u + (500000ull * 10000ull) / kDefaultTickIncrement);
  ASSERT_TRUE(DokanCoreCalcTimeoutTicks(1000u, UINT32_MAX, UINT32_MAX,
                                        kDefaultTickIncrement, &deadline));
  EXPECT_EQ(deadline, 1000u + (static_cast<uint64_t>(UINT32_MAX) * 10000ull) /
                                  kDefaultTickIncrement);

  // Addition saturation at UINT64_MAX.
  ASSERT_TRUE(DokanCoreCalcTimeoutTicks(UINT64_MAX - 5u, 15000u, kMaxResetMs,
                                        kDefaultTickIncrement, &deadline));
  EXPECT_EQ(deadline, UINT64_MAX);
}

TEST(IrpMathTest, PullDeadlineAndRelativeDueTime) {
  uint64_t deadline = 99u;
  EXPECT_FALSE(DokanCoreCalcPullDeadline(1000u, 500u, nullptr));

  // wait_timeout_ms == 0 preserves infinite wait (0).
  ASSERT_TRUE(DokanCoreCalcPullDeadline(1000u, 0u, &deadline));
  EXPECT_EQ(deadline, 0u);
  EXPECT_EQ(DokanCoreCalcRelativeDueTime100ns(1000u, 0u), 0);

  // Normal deadline and relative due time.
  ASSERT_TRUE(DokanCoreCalcPullDeadline(1000u, 250u, &deadline));
  EXPECT_EQ(deadline, 1000u + 250ull * 10000ull);
  EXPECT_EQ(DokanCoreCalcRelativeDueTime100ns(1000u, deadline),
            -static_cast<int64_t>(250ull * 10000ull));

  // Saturation at UINT64_MAX.
  ASSERT_TRUE(DokanCoreCalcPullDeadline(UINT64_MAX - 5000u, 1u, &deadline));
  EXPECT_EQ(deadline, UINT64_MAX);
  ASSERT_TRUE(DokanCoreCalcPullDeadline(UINT64_MAX, UINT32_MAX, &deadline));
  EXPECT_EQ(deadline, UINT64_MAX);

  // Already-due / exact-boundary deadlines yield -1 (100 ns).
  EXPECT_EQ(DokanCoreCalcRelativeDueTime100ns(5000u, 5000u), -1);
  EXPECT_EQ(DokanCoreCalcRelativeDueTime100ns(5001u, 5000u), -1);

  // Deltas exceeding INT64_MAX clamp to -INT64_MAX without signed overflow.
  constexpr uint64_t kInt64MaxU = static_cast<uint64_t>(INT64_MAX);
  EXPECT_EQ(DokanCoreCalcRelativeDueTime100ns(0u, kInt64MaxU), -INT64_MAX);
  EXPECT_EQ(DokanCoreCalcRelativeDueTime100ns(0u, kInt64MaxU + 1u), -INT64_MAX);
  EXPECT_EQ(DokanCoreCalcRelativeDueTime100ns(0u, UINT64_MAX), -INT64_MAX);
}

TEST(IrpMathTest, PlanUtf16AppendBoundariesAndPolicies) {
  size_t copy_bytes = 99u;
  size_t info = 99u;

  // Null output pointers fail closed and initialize non-null output.
  EXPECT_FALSE(
      DokanCorePlanUtf16Append(32u, 16u, 14u, 4u, true, false, nullptr, &info));
  EXPECT_EQ(info, 16u);
  copy_bytes = 77u;
  EXPECT_FALSE(DokanCorePlanUtf16Append(32u, 16u, 14u, 4u, true, false,
                                        &copy_bytes, nullptr));
  EXPECT_EQ(copy_bytes, 0u);

  // Invalid geometry: dest_offset > reserved or reserved > capacity.
  copy_bytes = 77u;
  info = 77u;
  EXPECT_FALSE(DokanCorePlanUtf16Append(32u, 16u, 17u, 2u, true, true,
                                        &copy_bytes, &info));
  EXPECT_EQ(copy_bytes, 0u);
  EXPECT_EQ(info, 16u);

  copy_bytes = 77u;
  info = 77u;
  EXPECT_FALSE(DokanCorePlanUtf16Append(16u, 18u, 14u, 2u, true, true,
                                        &copy_bytes, &info));
  EXPECT_EQ(copy_bytes, 0u);
  EXPECT_EQ(info, 18u);

  // Empty string succeeds without changing information.
  ASSERT_TRUE(DokanCorePlanUtf16Append(16u, 16u, 16u, 0u, false, false,
                                       &copy_bytes, &info));
  EXPECT_EQ(copy_bytes, 0u);
  EXPECT_EQ(info, 16u);

  // Fits entirely inside reserved tail (e.g. WCHAR Name[1] placeholder).
  ASSERT_TRUE(DokanCorePlanUtf16Append(16u, 16u, 14u, 2u, false, false,
                                       &copy_bytes, &info));
  EXPECT_EQ(copy_bytes, 2u);
  EXPECT_EQ(info, 16u);

  // Extends past reserved up to exact capacity.
  ASSERT_TRUE(DokanCorePlanUtf16Append(24u, 16u, 14u, 10u, false, false,
                                       &copy_bytes, &info));
  EXPECT_EQ(copy_bytes, 10u);
  EXPECT_EQ(info, 24u);

  // 1 byte short with allow_partial=false, report_required=false keeps
  // reserved.
  EXPECT_FALSE(DokanCorePlanUtf16Append(23u, 16u, 14u, 10u, false, false,
                                        &copy_bytes, &info));
  EXPECT_EQ(copy_bytes, 0u);
  EXPECT_EQ(info, 16u);

  // 1 byte short with allow_partial=false, report_required=true reports
  // required total bytes (14 + 10 = 24).
  EXPECT_FALSE(DokanCorePlanUtf16Append(23u, 16u, 14u, 10u, true, false,
                                        &copy_bytes, &info));
  EXPECT_EQ(copy_bytes, 0u);
  EXPECT_EQ(info, 24u);

  // 1 byte short with allow_partial=true (odd remaining space 9 -> copies 8).
  // Partial copy takes precedence over report_required for information.
  EXPECT_FALSE(DokanCorePlanUtf16Append(23u, 16u, 14u, 10u, true, true,
                                        &copy_bytes, &info));
  EXPECT_EQ(copy_bytes, 8u);
  EXPECT_EQ(info, 22u);

  // Odd 1-byte remaining space with allow_partial=true copies 0 whole code
  // units.
  EXPECT_FALSE(DokanCorePlanUtf16Append(17u, 17u, 16u, 4u, false, true,
                                        &copy_bytes, &info));
  EXPECT_EQ(copy_bytes, 0u);
  EXPECT_EQ(info, 16u);

  // Exact 2-byte remaining space with allow_partial=true copies 1 UTF-16 code
  // unit.
  EXPECT_FALSE(DokanCorePlanUtf16Append(18u, 16u, 16u, 4u, false, true,
                                        &copy_bytes, &info));
  EXPECT_EQ(copy_bytes, 2u);
  EXPECT_EQ(info, 18u);
}

TEST(IrpMathTest, ResolveIoRangeExplicitAndZero) {
  struct Mode {
    bool is_write;
    bool is_sync;
    bool is_paging;
  };
  constexpr Mode kModes[] = {
      {false, false, false}, {false, false, true}, {false, true, false},
      {false, true, true},   {true, false, false}, {true, false, true},
      {true, true, false},   {true, true, true},
  };
  constexpr int64_t kOffsets[] = {
      0,
      1,
      4096,
      // LowPart matches FILE_USE_FILE_POINTER_POSITION /
      // FILE_WRITE_TO_END_OF_FILE, but HighPart is 0 (positive ~4 GiB offsets).
      INT64_C(0x00000000fffffffe),
      INT64_C(0x00000000ffffffff),
      INT64_C(0x0000000100000000),
  };
  for (const auto &mode : kModes) {
    for (const int64_t offset : kOffsets) {
      for (const uint32_t length : {0u, 1u, 4096u, UINT32_MAX}) {
        int64_t out = -123;
        // Explicit offsets ignore current_byte_offset even when negative.
        EXPECT_EQ(DokanCoreResolveIoRange(offset, -99, length, mode.is_write,
                                          mode.is_sync, mode.is_paging, &out),
                  DokanCoreIoRangeOk);
        EXPECT_EQ(out, offset);
      }
    }
  }
}

TEST(IrpMathTest, ResolveIoRangeCurrentPositionSyncOnly) {
  constexpr int64_t kUseFilePointer = -2;
  struct Case {
    const char *name;
    bool is_sync;
    bool is_paging;
    int64_t current_offset;
    uint32_t length;
    DOKAN_CORE_IO_RANGE_STATUS expected_status;
    int64_t expected_out;
  };
  constexpr Case kCases[] = {
      {"sync_nonpaging_zero", true, false, 0, 16u, DokanCoreIoRangeOk, 0},
      {"sync_nonpaging_positive", true, false, 8192, 64u, DokanCoreIoRangeOk,
       8192},
      {"sync_nonpaging_zero_len", true, false, 4096, 0u, DokanCoreIoRangeOk,
       4096},
      {"sync_nonpaging_over_4gib", true, false, INT64_C(0x100000004), 512u,
       DokanCoreIoRangeOk, INT64_C(0x100000004)},
      {"sync_paging_rejected", true, true, 8192, 64u,
       DokanCoreIoRangeInvalidOffset, 0},
      {"async_nonpaging_rejected", false, false, 8192, 64u,
       DokanCoreIoRangeInvalidOffset, 0},
      {"async_nonpaging_zero_len_rejected", false, false, 0, 0u,
       DokanCoreIoRangeInvalidOffset, 0},
      {"async_paging_rejected", false, true, 8192, 64u,
       DokanCoreIoRangeInvalidOffset, 0},
      {"sync_nonpaging_neg_one_current", true, false, -1, 16u,
       DokanCoreIoRangeInvalidOffset, 0},
      {"sync_nonpaging_neg_two_current", true, false, -2, 16u,
       DokanCoreIoRangeInvalidOffset, 0},
      {"sync_nonpaging_int64_min_current", true, false, INT64_MIN, 16u,
       DokanCoreIoRangeInvalidOffset, 0},
      {"sync_nonpaging_neg_current_zero_len", true, false, -5, 0u,
       DokanCoreIoRangeInvalidOffset, 0},
  };

  for (const bool is_write : {false, true}) {
    for (const auto &tc : kCases) {
      SCOPED_TRACE(tc.name);
      int64_t out = 777;
      EXPECT_EQ(
          DokanCoreResolveIoRange(kUseFilePointer, tc.current_offset, tc.length,
                                  is_write, tc.is_sync, tc.is_paging, &out),
          tc.expected_status);
      EXPECT_EQ(out, tc.expected_out);
    }
  }
}

TEST(IrpMathTest, ResolveIoRangeWriteToEofAndPaging) {
  constexpr int64_t kWriteToEof = -1;
  struct Mode {
    const char *name;
    bool is_sync;
    bool is_paging;
  };
  constexpr Mode kModes[] = {
      {"async_nonpaging", false, false},
      {"sync_nonpaging", true, false},
      {"async_paging", false, true},
      {"sync_paging", true, true},
  };

  for (const auto &mode : kModes) {
    SCOPED_TRACE(mode.name);
    for (const uint32_t length : {0u, 1u, 4096u, UINT32_MAX}) {
      int64_t read_out = 555;
      EXPECT_EQ(DokanCoreResolveIoRange(kWriteToEof, 128, length,
                                        /*is_write=*/false, mode.is_sync,
                                        mode.is_paging, &read_out),
                DokanCoreIoRangeInvalidOffset);
      EXPECT_EQ(read_out, 0);

      int64_t write_out = 555;
      DOKAN_CORE_IO_RANGE_STATUS expected_write = DokanCoreIoRangeWriteToEof;
      if (mode.is_paging) {
        expected_write = DokanCoreIoRangePagingWriteToEof;
      }
      EXPECT_EQ(DokanCoreResolveIoRange(kWriteToEof, -99, length,
                                        /*is_write=*/true, mode.is_sync,
                                        mode.is_paging, &write_out),
                expected_write);
      EXPECT_EQ(write_out, -1);
    }
  }
}

TEST(IrpMathTest, ResolveIoRangeNegativeSentinels) {
  constexpr int64_t kInvalidOffsets[] = {
      -3,
      -4096,
      // LowPart matches FILE_WRITE_TO_END_OF_FILE /
      // FILE_USE_FILE_POINTER_POSITION, but HighPart is -2.
      -INT64_C(0x100000001),
      -INT64_C(0x100000002),
      INT64_MIN + 1,
      INT64_MIN,
  };
  for (const bool is_write : {false, true}) {
    for (const int64_t offset : kInvalidOffsets) {
      for (const uint32_t length : {0u, 8u, UINT32_MAX}) {
        int64_t out = 321;
        EXPECT_EQ(DokanCoreResolveIoRange(offset, 0, length, is_write,
                                          /*is_synchronous_io=*/true,
                                          /*is_paging_io=*/false, &out),
                  DokanCoreIoRangeInvalidOffset);
        EXPECT_EQ(out, 0);

        out = 321;
        EXPECT_EQ(DokanCoreResolveIoRange(offset, 0, length, is_write,
                                          /*is_synchronous_io=*/false,
                                          /*is_paging_io=*/true, &out),
                  DokanCoreIoRangeInvalidOffset);
        EXPECT_EQ(out, 0);
      }
    }
  }
}

TEST(IrpMathTest, ResolveIoRangeMaxInt64Boundary) {
  constexpr int64_t kMaxMinusU32 = INT64_MAX - static_cast<int64_t>(UINT32_MAX);
  struct Case {
    const char *name;
    int64_t raw_offset;
    int64_t current_offset;
    uint32_t length;
    DOKAN_CORE_IO_RANGE_STATUS expected_status;
    int64_t expected_out;
  };
  constexpr Case kCases[] = {
      {"max_plus_0", INT64_MAX, 0, 0u, DokanCoreIoRangeOk, INT64_MAX},
      {"max_plus_1", INT64_MAX, 0, 1u, DokanCoreIoRangeOverflow, 0},
      {"max_plus_u32max", INT64_MAX, 0, UINT32_MAX, DokanCoreIoRangeOverflow,
       0},
      {"max_minus_63_plus_63", INT64_MAX - 63, 0, 63u, DokanCoreIoRangeOk,
       INT64_MAX - 63},
      {"max_minus_63_plus_64", INT64_MAX - 63, 0, 64u, DokanCoreIoRangeOverflow,
       0},
      {"max_minus_u32max_plus_u32max", kMaxMinusU32, 0, UINT32_MAX,
       DokanCoreIoRangeOk, kMaxMinusU32},
      {"max_minus_u32max_plus_1_plus_u32max", kMaxMinusU32 + 1, 0, UINT32_MAX,
       DokanCoreIoRangeOverflow, 0},
      {"f0_plus_15", INT64_C(0x7ffffffffffffff0), 0, 15u, DokanCoreIoRangeOk,
       INT64_C(0x7ffffffffffffff0)},
      {"f0_plus_16", INT64_C(0x7ffffffffffffff0), 0, 16u,
       DokanCoreIoRangeOverflow, 0},
      {"f0_plus_64", INT64_C(0x7ffffffffffffff0), 0, 64u,
       DokanCoreIoRangeOverflow, 0},
      {"cur_max_minus_4_plus_4", -2, INT64_MAX - 4, 4u, DokanCoreIoRangeOk,
       INT64_MAX - 4},
      {"cur_max_minus_4_plus_8", -2, INT64_MAX - 4, 8u,
       DokanCoreIoRangeOverflow, 0},
      {"cur_max_plus_0", -2, INT64_MAX, 0u, DokanCoreIoRangeOk, INT64_MAX},
      {"cur_max_plus_1", -2, INT64_MAX, 1u, DokanCoreIoRangeOverflow, 0},
  };

  for (const bool is_write : {false, true}) {
    for (const auto &tc : kCases) {
      SCOPED_TRACE(tc.name);
      int64_t out = 999;
      EXPECT_EQ(DokanCoreResolveIoRange(tc.raw_offset, tc.current_offset,
                                        tc.length, is_write,
                                        /*is_synchronous_io=*/true,
                                        /*is_paging_io=*/false, &out),
                tc.expected_status);
      EXPECT_EQ(out, tc.expected_out);
    }
  }

  // Paging I/O with an explicit overflowing range is also rejected.
  int64_t paging_out = 999;
  EXPECT_EQ(DokanCoreResolveIoRange(INT64_MAX, 0, 4096u, /*is_write=*/false,
                                    /*is_synchronous_io=*/false,
                                    /*is_paging_io=*/true, &paging_out),
            DokanCoreIoRangeOverflow);
  EXPECT_EQ(paging_out, 0);
}

TEST(IrpMathTest, ResolveIoRangeNullOut) {
  EXPECT_EQ(DokanCoreResolveIoRange(0, 0, 16u, false, true, false, nullptr),
            DokanCoreIoRangeInvalidOffset);
  EXPECT_EQ(DokanCoreResolveIoRange(-1, 0, 16u, true, true, false, nullptr),
            DokanCoreIoRangeInvalidOffset);
  EXPECT_EQ(DokanCoreResolveIoRange(-1, 0, 16u, true, false, true, nullptr),
            DokanCoreIoRangeInvalidOffset);
  EXPECT_EQ(DokanCoreResolveIoRange(-2, 64, 16u, false, true, false, nullptr),
            DokanCoreIoRangeInvalidOffset);
  EXPECT_EQ(DokanCoreResolveIoRange(-3, 0, 16u, true, true, false, nullptr),
            DokanCoreIoRangeInvalidOffset);
  EXPECT_EQ(
      DokanCoreResolveIoRange(INT64_MAX, 0, 1u, false, true, false, nullptr),
      DokanCoreIoRangeInvalidOffset);
}

}  // namespace
