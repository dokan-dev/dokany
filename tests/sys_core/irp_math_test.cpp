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

DOKAN_CORE_IO_REPLY_PLAN MakePoisonedReplyPlan() {
  DOKAN_CORE_IO_REPLY_PLAN plan{};
  plan.end_offset = 123456;
  plan.bytes_transferred = 999u;
  plan.has_valid_end_offset = true;
  plan.update_modified_flags = true;
  plan.update_current_offset = true;
  plan.zero_paging_tail = true;
  return plan;
}

void ExpectZeroedReplyPlan(const DOKAN_CORE_IO_REPLY_PLAN &plan) {
  EXPECT_EQ(plan.bytes_transferred, 0u);
  EXPECT_EQ(plan.end_offset, 0);
  EXPECT_FALSE(plan.has_valid_end_offset);
  EXPECT_FALSE(plan.update_modified_flags);
  EXPECT_FALSE(plan.update_current_offset);
  EXPECT_FALSE(plan.zero_paging_tail);
}

TEST(IrpMathTest, ValidateIoReplyFailureZeroesInfo) {
  // NULL out_plan or NULL input always fails closed with Invalid (zeroing
  // out_plan when non-NULL).
  const DOKAN_CORE_IO_REPLY_INPUT failed_read = {
      .resolved_start_offset = 0,
      .reported_end_offset = 0,
      .requested_length = 64u,
      .reply_length = 0u,
      .is_success = false,
      .is_write = false,
      .is_append = false,
      .has_end_offset = false,
      .is_synchronous_io = true,
      .is_paging_io = false,
  };
  const DOKAN_CORE_IO_REPLY_INPUT ok_write = {
      .resolved_start_offset = 0,
      .reported_end_offset = 16,
      .requested_length = 64u,
      .reply_length = 16u,
      .is_success = true,
      .is_write = true,
      .is_append = false,
      .has_end_offset = true,
      .is_synchronous_io = true,
      .is_paging_io = false,
  };
  EXPECT_EQ(DokanCoreValidateIoReply(&failed_read, nullptr),
            DokanCoreIoReplyInvalid);
  EXPECT_EQ(DokanCoreValidateIoReply(&ok_write, nullptr),
            DokanCoreIoReplyInvalid);
  EXPECT_EQ(DokanCoreValidateIoReply(nullptr, nullptr),
            DokanCoreIoReplyInvalid);
  {
    DOKAN_CORE_IO_REPLY_PLAN plan = MakePoisonedReplyPlan();
    EXPECT_EQ(DokanCoreValidateIoReply(nullptr, &plan),
              DokanCoreIoReplyInvalid);
    ExpectZeroedReplyPlan(plan);
  }

  struct Mode {
    const char *name;
    bool is_write;
    bool is_append;
    bool is_sync;
    bool is_paging;
  };
  constexpr Mode kModes[] = {
      {"read_sync", false, false, true, false},
      {"read_async", false, false, false, false},
      {"read_paging", false, false, false, true},
      {"read_sync_paging", false, false, true, true},
      {"write_sync", true, false, true, false},
      {"write_async", true, false, false, false},
      {"write_paging", true, false, false, true},
      {"write_append_sync", true, true, true, false},
      {"write_append_async", true, true, false, false},
  };
  // Even oversized reply_length and negative/wrapping offsets return Failed (so
  // callers keep the backend's !NT_SUCCESS status) with a zeroed plan.
  for (const auto &mode : kModes) {
    SCOPED_TRACE(mode.name);
    for (const uint32_t reply_len : {0u, 16u, 65u, UINT32_MAX}) {
      const DOKAN_CORE_IO_REPLY_INPUT input = {
          .resolved_start_offset = INT64_MAX,
          .reported_end_offset = -5,
          .requested_length = 64u,
          .reply_length = reply_len,
          .is_success = false,
          .is_write = mode.is_write,
          .is_append = mode.is_append,
          .has_end_offset = mode.is_write,
          .is_synchronous_io = mode.is_sync,
          .is_paging_io = mode.is_paging,
      };
      DOKAN_CORE_IO_REPLY_PLAN plan = MakePoisonedReplyPlan();
      EXPECT_EQ(DokanCoreValidateIoReply(&input, &plan),
                DokanCoreIoReplyFailed);
      ExpectZeroedReplyPlan(plan);
    }
  }
}

TEST(IrpMathTest, ValidateIoReplyOversizedRejected) {
  struct Mode {
    const char *name;
    bool is_write;
    bool is_append;
    bool is_sync;
    bool is_paging;
  };
  constexpr Mode kModes[] = {
      {"read_sync", false, false, true, false},
      {"read_paging", false, false, false, true},
      {"write_sync", true, false, true, false},
      {"write_async", true, false, false, false},
      {"write_paging", true, false, false, true},
      {"write_append", true, true, true, false},
  };
  struct LenCase {
    uint32_t requested;
    uint32_t reply;
  };
  constexpr LenCase kOversized[] = {
      {0u, 1u},
      {0u, UINT32_MAX},
      {64u, 65u},
      {64u, UINT32_MAX},
      {UINT32_MAX - 1u, UINT32_MAX},
  };
  for (const auto &mode : kModes) {
    SCOPED_TRACE(mode.name);
    for (const auto &lc : kOversized) {
      const DOKAN_CORE_IO_REPLY_INPUT input = {
          .resolved_start_offset = mode.is_append ? -1 : 0,
          .reported_end_offset = static_cast<int64_t>(lc.reply),
          .requested_length = lc.requested,
          .reply_length = lc.reply,
          .is_success = true,
          .is_write = mode.is_write,
          .is_append = mode.is_append,
          .has_end_offset = mode.is_write,
          .is_synchronous_io = mode.is_sync,
          .is_paging_io = mode.is_paging,
      };
      DOKAN_CORE_IO_REPLY_PLAN plan = MakePoisonedReplyPlan();
      EXPECT_EQ(DokanCoreValidateIoReply(&input, &plan),
                DokanCoreIoReplyInvalid);
      ExpectZeroedReplyPlan(plan);
    }
  }

  // Exact-fit boundaries (including UINT32_MAX) succeed.
  for (const bool is_write : {false, true}) {
    for (const uint32_t len : {1u, 64u, UINT32_MAX}) {
      const DOKAN_CORE_IO_REPLY_INPUT input = {
          .resolved_start_offset = 0,
          .reported_end_offset = 0,
          .requested_length = len,
          .reply_length = len,
          .is_success = true,
          .is_write = is_write,
          .is_append = false,
          .has_end_offset = false,
          .is_synchronous_io = true,
          .is_paging_io = false,
      };
      DOKAN_CORE_IO_REPLY_PLAN plan = MakePoisonedReplyPlan();
      EXPECT_EQ(DokanCoreValidateIoReply(&input, &plan), DokanCoreIoReplyOk);
      EXPECT_EQ(plan.bytes_transferred, len);
      EXPECT_EQ(plan.end_offset, static_cast<int64_t>(len));
      EXPECT_TRUE(plan.has_valid_end_offset);
      EXPECT_EQ(plan.update_modified_flags, is_write);
      EXPECT_TRUE(plan.update_current_offset);
      EXPECT_FALSE(plan.zero_paging_tail);
    }
  }

  // Invalid append combinations (append read, paging append write) fail closed.
  for (const uint32_t reply_len : {0u, 16u}) {
    const DOKAN_CORE_IO_REPLY_INPUT append_read = {
        .resolved_start_offset = -1,
        .reported_end_offset = 16,
        .requested_length = 64u,
        .reply_length = reply_len,
        .is_success = true,
        .is_write = false,
        .is_append = true,
        .has_end_offset = false,
        .is_synchronous_io = true,
        .is_paging_io = false,
    };
    DOKAN_CORE_IO_REPLY_PLAN plan = MakePoisonedReplyPlan();
    EXPECT_EQ(DokanCoreValidateIoReply(&append_read, &plan),
              DokanCoreIoReplyInvalid);
    ExpectZeroedReplyPlan(plan);

    const DOKAN_CORE_IO_REPLY_INPUT paging_append_write = {
        .resolved_start_offset = -1,
        .reported_end_offset = 16,
        .requested_length = 64u,
        .reply_length = reply_len,
        .is_success = true,
        .is_write = true,
        .is_append = true,
        .has_end_offset = true,
        .is_synchronous_io = false,
        .is_paging_io = true,
    };
    plan = MakePoisonedReplyPlan();
    EXPECT_EQ(DokanCoreValidateIoReply(&paging_append_write, &plan),
              DokanCoreIoReplyInvalid);
    ExpectZeroedReplyPlan(plan);
  }
}

TEST(IrpMathTest, ValidateIoReplyZeroByteSuppressesMetadata) {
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
  for (const auto &mode : kModes) {
    for (const uint32_t requested : {0u, 1u, 4096u}) {
      for (const int64_t reported : {int64_t{0}, int64_t{8192}, INT64_MAX}) {
        const DOKAN_CORE_IO_REPLY_INPUT input = {
            .resolved_start_offset = 8192,
            .reported_end_offset = reported,
            .requested_length = requested,
            .reply_length = 0u,
            .is_success = true,
            .is_write = mode.is_write,
            .is_append = false,
            .has_end_offset = mode.is_write && reported != 0,
            .is_synchronous_io = mode.is_sync,
            .is_paging_io = mode.is_paging,
        };
        DOKAN_CORE_IO_REPLY_PLAN plan = MakePoisonedReplyPlan();
        EXPECT_EQ(DokanCoreValidateIoReply(&input, &plan), DokanCoreIoReplyOk);
        EXPECT_EQ(plan.bytes_transferred, 0u);
        EXPECT_EQ(plan.end_offset, 0);
        EXPECT_FALSE(plan.has_valid_end_offset);
        EXPECT_FALSE(plan.update_modified_flags);
        EXPECT_FALSE(plan.update_current_offset);
        EXPECT_EQ(plan.zero_paging_tail,
                  !mode.is_write && mode.is_paging && requested > 0u);
      }
    }
  }

  // Zero-byte writes still validate has_end_offset / reported_end_offset, and
  // reads always reject has_end_offset == true.
  for (const bool has_end : {false, true}) {
    const DOKAN_CORE_IO_REPLY_INPUT bad_write = {
        .resolved_start_offset = 8192,
        .reported_end_offset = has_end ? int64_t{-1} : int64_t{8192},
        .requested_length = 16u,
        .reply_length = 0u,
        .is_success = true,
        .is_write = true,
        .is_append = false,
        .has_end_offset = has_end,
        .is_synchronous_io = true,
        .is_paging_io = false,
    };
    DOKAN_CORE_IO_REPLY_PLAN plan = MakePoisonedReplyPlan();
    EXPECT_EQ(DokanCoreValidateIoReply(&bad_write, &plan),
              DokanCoreIoReplyInvalid);
    ExpectZeroedReplyPlan(plan);
  }
  for (const uint32_t reply_len : {0u, 16u}) {
    const DOKAN_CORE_IO_REPLY_INPUT bad_read = {
        .resolved_start_offset = 0,
        .reported_end_offset = static_cast<int64_t>(reply_len),
        .requested_length = 16u,
        .reply_length = reply_len,
        .is_success = true,
        .is_write = false,
        .is_append = false,
        .has_end_offset = true,
        .is_synchronous_io = true,
        .is_paging_io = false,
    };
    DOKAN_CORE_IO_REPLY_PLAN plan = MakePoisonedReplyPlan();
    EXPECT_EQ(DokanCoreValidateIoReply(&bad_read, &plan),
              DokanCoreIoReplyInvalid);
    ExpectZeroedReplyPlan(plan);
  }

  // Short vs. full non-zero paging reads and writes.
  for (const bool is_write : {false, true}) {
    for (const bool is_paging : {false, true}) {
      const DOKAN_CORE_IO_REPLY_INPUT short_input = {
          .resolved_start_offset = 4096,
          .reported_end_offset = 0,
          .requested_length = 4096u,
          .reply_length = 904u,
          .is_success = true,
          .is_write = is_write,
          .is_append = false,
          .has_end_offset = false,
          .is_synchronous_io = false,
          .is_paging_io = is_paging,
      };
      DOKAN_CORE_IO_REPLY_PLAN short_plan = MakePoisonedReplyPlan();
      EXPECT_EQ(DokanCoreValidateIoReply(&short_input, &short_plan),
                DokanCoreIoReplyOk);
      EXPECT_EQ(short_plan.zero_paging_tail, !is_write && is_paging);

      const DOKAN_CORE_IO_REPLY_INPUT full_input = {
          .resolved_start_offset = 4096,
          .reported_end_offset = 0,
          .requested_length = 4096u,
          .reply_length = 4096u,
          .is_success = true,
          .is_write = is_write,
          .is_append = false,
          .has_end_offset = false,
          .is_synchronous_io = false,
          .is_paging_io = is_paging,
      };
      DOKAN_CORE_IO_REPLY_PLAN full_plan = MakePoisonedReplyPlan();
      EXPECT_EQ(DokanCoreValidateIoReply(&full_input, &full_plan),
                DokanCoreIoReplyOk);
      EXPECT_FALSE(full_plan.zero_paging_tail);
    }
  }
}

TEST(IrpMathTest, ValidateIoReplyNonAppendComputesEndInKernel) {
  constexpr int64_t kMaxMinusU32 = INT64_MAX - static_cast<int64_t>(UINT32_MAX);
  struct ValidCase {
    const char *name;
    int64_t start;
    uint32_t requested;
    uint32_t reply;
    int64_t expected_end;
  };
  constexpr ValidCase kValid[] = {
      {"zero_start", 0, 64u, 16u, 16},
      {"partial_page", 4096, 4096u, 904u, 5000},
      {"cross_4gib", INT64_C(0xffffffff), 16u, 2u, INT64_C(0x100000001)},
      {"exact_int64_max", INT64_MAX - 63, 63u, 63u, INT64_MAX},
      {"exact_int64_max_u32", kMaxMinusU32, UINT32_MAX, UINT32_MAX, INT64_MAX},
      {"short_reply_fits_int64_max", INT64_MAX - 4, 8u, 4u, INT64_MAX},
  };
  // Non-append reads ignore reported_end_offset; non-append writes accept
  // either (has_end_offset == false, reported == 0) or (has_end_offset == true,
  // reported >= reply_length, even if smaller or larger than start + reply) and
  // always compute end_offset = start + reply in the kernel.
  for (const auto &tc : kValid) {
    SCOPED_TRACE(tc.name);
    struct ReportedCase {
      bool is_write;
      bool has_end;
      int64_t reported;
    };
    const ReportedCase kReported[] = {
        {false, false, 0},
        {false, false, -5},
        {false, false, INT64_MAX},
        {true, false, 0},
        {true, true, static_cast<int64_t>(tc.reply)},
        {true, true, tc.expected_end},
        {true, true, INT64_MAX},
    };
    for (const auto &rc : kReported) {
      const DOKAN_CORE_IO_REPLY_INPUT input = {
          .resolved_start_offset = tc.start,
          .reported_end_offset = rc.reported,
          .requested_length = tc.requested,
          .reply_length = tc.reply,
          .is_success = true,
          .is_write = rc.is_write,
          .is_append = false,
          .has_end_offset = rc.has_end,
          .is_synchronous_io = true,
          .is_paging_io = false,
      };
      DOKAN_CORE_IO_REPLY_PLAN plan = MakePoisonedReplyPlan();
      EXPECT_EQ(DokanCoreValidateIoReply(&input, &plan), DokanCoreIoReplyOk);
      EXPECT_EQ(plan.bytes_transferred, tc.reply);
      EXPECT_EQ(plan.end_offset, tc.expected_end);
      EXPECT_TRUE(plan.has_valid_end_offset);
      EXPECT_EQ(plan.update_modified_flags, rc.is_write);
      EXPECT_TRUE(plan.update_current_offset);
      EXPECT_FALSE(plan.zero_paging_tail);
    }

    // Non-append writes reject reported < reply_length when has_end_offset is
    // set, and reject non-zero reported when has_end_offset is clear.
    const ReportedCase kBadWriteReported[] = {
        {true, true, INT64_MIN},
        {true, true, -1},
        {true, true, static_cast<int64_t>(tc.reply) - 1},
        {true, false, -1},
        {true, false, 1},
        {true, false, tc.expected_end},
    };
    for (const auto &rc : kBadWriteReported) {
      const DOKAN_CORE_IO_REPLY_INPUT input = {
          .resolved_start_offset = tc.start,
          .reported_end_offset = rc.reported,
          .requested_length = tc.requested,
          .reply_length = tc.reply,
          .is_success = true,
          .is_write = true,
          .is_append = false,
          .has_end_offset = rc.has_end,
          .is_synchronous_io = true,
          .is_paging_io = false,
      };
      DOKAN_CORE_IO_REPLY_PLAN plan = MakePoisonedReplyPlan();
      EXPECT_EQ(DokanCoreValidateIoReply(&input, &plan),
                DokanCoreIoReplyInvalid);
      ExpectZeroedReplyPlan(plan);
    }
  }

  struct InvalidCase {
    const char *name;
    int64_t start;
    uint32_t requested;
    uint32_t reply;
  };
  constexpr InvalidCase kInvalid[] = {
      {"neg_one_start", -1, 16u, 1u},
      {"neg_two_start", -2, 16u, 16u},
      {"int64_min_start", INT64_MIN, 16u, 1u},
      {"max_plus_1", INT64_MAX, 1u, 1u},
      {"max_minus_63_plus_64", INT64_MAX - 63, 64u, 64u},
      {"max_minus_4_plus_5", INT64_MAX - 4, 8u, 5u},
      {"max_minus_u32_plus_1_plus_u32", kMaxMinusU32 + 1, UINT32_MAX,
       UINT32_MAX},
  };
  for (const bool is_write : {false, true}) {
    for (const auto &tc : kInvalid) {
      SCOPED_TRACE(tc.name);
      const DOKAN_CORE_IO_REPLY_INPUT input = {
          .resolved_start_offset = tc.start,
          .reported_end_offset = 0,
          .requested_length = tc.requested,
          .reply_length = tc.reply,
          .is_success = true,
          .is_write = is_write,
          .is_append = false,
          .has_end_offset = false,
          .is_synchronous_io = true,
          .is_paging_io = false,
      };
      DOKAN_CORE_IO_REPLY_PLAN plan = MakePoisonedReplyPlan();
      EXPECT_EQ(DokanCoreValidateIoReply(&input, &plan),
                DokanCoreIoReplyInvalid);
      ExpectZeroedReplyPlan(plan);
    }
  }
}

TEST(IrpMathTest, ValidateIoReplyAppendHasEndOffset) {
  struct Case {
    const char *name;
    uint32_t requested;
    uint32_t written;
    bool has_end_offset;
    int64_t reported;
    DOKAN_CORE_IO_REPLY_ACTION expected_action;
    bool expected_has_end;
    int64_t expected_end;
    bool expected_modified;
  };
  constexpr Case kCases[] = {
      {"zero_written_no_flag_zero", 10u, 0u, false, 0, DokanCoreIoReplyOk,
       false, 0, false},
      {"zero_written_no_flag_neg_one", 10u, 0u, false, -1,
       DokanCoreIoReplyInvalid, false, 0, false},
      {"zero_written_no_flag_pos", 10u, 0u, false, 5, DokanCoreIoReplyInvalid,
       false, 0, false},
      {"zero_written_flag_zero", 10u, 0u, true, 0, DokanCoreIoReplyOk, false, 0,
       false},
      {"zero_written_flag_pos", 10u, 0u, true, 500, DokanCoreIoReplyOk, false,
       0, false},
      {"zero_written_flag_neg_one", 10u, 0u, true, -1, DokanCoreIoReplyInvalid,
       false, 0, false},
      {"no_flag_zero_written_1", 1u, 1u, false, 0, DokanCoreIoReplyInvalid,
       false, 0, false},
      {"no_flag_zero_written_10", 10u, 10u, false, 0, DokanCoreIoReplyInvalid,
       false, 0, false},
      {"no_flag_zero_written_u32max", UINT32_MAX, UINT32_MAX, false, 0,
       DokanCoreIoReplyInvalid, false, 0, false},
      {"no_flag_nonzero_written_10_short", 10u, 10u, false, 9,
       DokanCoreIoReplyInvalid, false, 0, false},
      {"no_flag_nonzero_written_10_exact", 10u, 10u, false, 10,
       DokanCoreIoReplyInvalid, false, 0, false},
      {"no_flag_neg_one_written_10", 10u, 10u, false, -1,
       DokanCoreIoReplyInvalid, false, 0, false},
      {"flag_neg_one_written_10", 10u, 10u, true, -1, DokanCoreIoReplyInvalid,
       false, 0, false},
      {"flag_int64_min_written_1", 10u, 1u, true, INT64_MIN,
       DokanCoreIoReplyInvalid, false, 0, false},
      {"flag_written_1_reported_0", 1u, 1u, true, 0, DokanCoreIoReplyInvalid,
       false, 0, false},
      {"flag_written_10_reported_0", 10u, 10u, true, 0, DokanCoreIoReplyInvalid,
       false, 0, false},
      {"flag_written_10_reported_9", 10u, 10u, true, 9, DokanCoreIoReplyInvalid,
       false, 0, false},
      {"flag_u32max_minus_1", UINT32_MAX, UINT32_MAX, true,
       static_cast<int64_t>(UINT32_MAX) - 1, DokanCoreIoReplyInvalid, false, 0,
       false},
      {"flag_exact_written_10", 10u, 10u, true, 10, DokanCoreIoReplyOk, true,
       10, true},
      {"flag_valid_written_10_500", 10u, 10u, true, 500, DokanCoreIoReplyOk,
       true, 500, true},
      {"flag_valid_written_10_max", 10u, 10u, true, INT64_MAX,
       DokanCoreIoReplyOk, true, INT64_MAX, true},
      {"flag_valid_u32max_exact", UINT32_MAX, UINT32_MAX, true,
       static_cast<int64_t>(UINT32_MAX), DokanCoreIoReplyOk, true,
       static_cast<int64_t>(UINT32_MAX), true},
  };

  for (const bool is_sync : {false, true}) {
    for (const auto &tc : kCases) {
      SCOPED_TRACE(tc.name);
      const DOKAN_CORE_IO_REPLY_INPUT input = {
          .resolved_start_offset = -1,
          .reported_end_offset = tc.reported,
          .requested_length = tc.requested,
          .reply_length = tc.written,
          .is_success = true,
          .is_write = true,
          .is_append = true,
          .has_end_offset = tc.has_end_offset,
          .is_synchronous_io = is_sync,
          .is_paging_io = false,
      };
      DOKAN_CORE_IO_REPLY_PLAN plan = MakePoisonedReplyPlan();
      EXPECT_EQ(DokanCoreValidateIoReply(&input, &plan), tc.expected_action);
      if (tc.expected_action != DokanCoreIoReplyOk) {
        ExpectZeroedReplyPlan(plan);
        continue;
      }
      EXPECT_EQ(plan.bytes_transferred, tc.written);
      EXPECT_EQ(plan.has_valid_end_offset, tc.expected_has_end);
      EXPECT_EQ(plan.end_offset, tc.expected_end);
      EXPECT_EQ(plan.update_modified_flags, tc.expected_modified);
      EXPECT_EQ(plan.update_current_offset, tc.expected_has_end && is_sync);
      EXPECT_FALSE(plan.zero_paging_tail);
    }
  }
}

TEST(IrpMathTest, ValidateIoReplyCurrentOffsetSyncNonPagingOnly) {
  for (const bool is_write : {false, true}) {
    for (const bool is_sync : {false, true}) {
      for (const bool is_paging : {false, true}) {
        const DOKAN_CORE_IO_REPLY_INPUT input = {
            .resolved_start_offset = 100,
            .reported_end_offset = 999,
            .requested_length = 64u,
            .reply_length = 32u,
            .is_success = true,
            .is_write = is_write,
            .is_append = false,
            .has_end_offset = is_write,
            .is_synchronous_io = is_sync,
            .is_paging_io = is_paging,
        };
        DOKAN_CORE_IO_REPLY_PLAN plan = MakePoisonedReplyPlan();
        EXPECT_EQ(DokanCoreValidateIoReply(&input, &plan), DokanCoreIoReplyOk);
        EXPECT_EQ(plan.bytes_transferred, 32u);
        EXPECT_EQ(plan.end_offset, 132);
        EXPECT_TRUE(plan.has_valid_end_offset);
        EXPECT_EQ(plan.update_modified_flags, is_write);
        EXPECT_EQ(plan.update_current_offset, is_sync && !is_paging);
        EXPECT_EQ(plan.zero_paging_tail, !is_write && is_paging);
      }
    }
  }
}

TEST(IrpMathTest, ValidateWriteReplyFlagsAndSizes) {
  constexpr uint32_t kHasEnd = DOKAN_CORE_WRITE_REPLY_HAS_END_OFFSET;
  constexpr uint32_t kHasSizes = DOKAN_CORE_WRITE_REPLY_HAS_SIZES;
  constexpr uint32_t kGrowth = DOKAN_CORE_WRITE_REPLY_GROWTH_KNOWN;
  constexpr uint32_t kExtended = DOKAN_CORE_WRITE_REPLY_EOF_EXTENDED;

  // Unknown bits and EOF_EXTENDED without GROWTH_KNOWN fail even on !success.
  for (const bool is_success : {false, true}) {
    EXPECT_FALSE(DokanCoreValidateWriteReplyFlags(0x10u, is_success, 0, 0));
    EXPECT_FALSE(
        DokanCoreValidateWriteReplyFlags(0x80000000u, is_success, 0, 0));
    EXPECT_FALSE(
        DokanCoreValidateWriteReplyFlags(UINT32_MAX, is_success, 0, 0));
    EXPECT_FALSE(DokanCoreValidateWriteReplyFlags(kExtended, is_success, 0, 0));
    EXPECT_FALSE(DokanCoreValidateWriteReplyFlags(kHasEnd | kExtended,
                                                  is_success, 0, 0));
    EXPECT_TRUE(DokanCoreValidateWriteReplyFlags(0u, is_success, 0, 0));
    EXPECT_TRUE(DokanCoreValidateWriteReplyFlags(kGrowth, is_success, 0, 0));
    EXPECT_TRUE(DokanCoreValidateWriteReplyFlags(kGrowth | kExtended,
                                                 is_success, 0, 0));
  }

  // On success, HAS_SIZES requires both >= 0; clear requires both == 0.
  EXPECT_TRUE(DokanCoreValidateWriteReplyFlags(kHasSizes, true, 0, 0));
  EXPECT_TRUE(
      DokanCoreValidateWriteReplyFlags(kHasSizes, true, INT64_MAX, INT64_MAX));
  EXPECT_TRUE(DokanCoreValidateWriteReplyFlags(
      kHasEnd | kHasSizes | kGrowth | kExtended, true, 8192, 4096));
  EXPECT_FALSE(DokanCoreValidateWriteReplyFlags(kHasSizes, true, -1, 0));
  EXPECT_FALSE(DokanCoreValidateWriteReplyFlags(kHasSizes, true, 0, -1));
  EXPECT_FALSE(
      DokanCoreValidateWriteReplyFlags(kHasSizes, true, INT64_MIN, INT64_MIN));
  EXPECT_FALSE(DokanCoreValidateWriteReplyFlags(0u, true, 1, 0));
  EXPECT_FALSE(DokanCoreValidateWriteReplyFlags(0u, true, 0, 1));
  EXPECT_FALSE(DokanCoreValidateWriteReplyFlags(kHasEnd, true, -1, 0));

  // On !success, size payloads are ignored when flags themselves are valid.
  EXPECT_TRUE(DokanCoreValidateWriteReplyFlags(0u, false, 123, 456));
  EXPECT_TRUE(DokanCoreValidateWriteReplyFlags(kHasSizes, false, -1, -1));
}

}  // namespace
