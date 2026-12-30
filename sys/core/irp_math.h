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

#ifndef DOKAN_CORE_IRP_MATH_H_
#define DOKAN_CORE_IRP_MATH_H_

#include "core_types.h"

#ifdef __cplusplus
extern "C" {
#endif

// Overflow-safe check for extending an IRP output buffer of capacity
// `provided_size` from `used_size` by `additional_size` bytes.
// - On integer overflow (`additional_size > SIZE_MAX - used_size`): sets
//   `*new_used_size = used_size` and returns false.
// - On non-overflowing insufficient capacity (`used_size + additional_size >
//   provided_size`): sets `*new_used_size = used_size + additional_size`
//   (allowing callers to report required size if requested) and returns false.
// - When the extension fits: sets `*new_used_size = used_size +
//   additional_size` and returns true.
bool DokanCoreCalcExtendOutput(uint32_t provided_size, size_t used_size,
                               uint32_t additional_size, size_t *new_used_size);

// Computes how many UTF-16 string bytes can be copied at `dest_offset` inside
// a buffer of `provided_size` bytes without splitting a 2-byte UTF-16 code
// unit.
// - If `dest_offset > provided_size`: sets `*copy_bytes = 0` and returns false.
// - If `str_bytes <= provided_size - dest_offset`: sets `*copy_bytes =
//   str_bytes` and returns true (full fit).
// - Otherwise (overflow): sets `*copy_bytes` to the largest even byte count
//   `<= provided_size - dest_offset` and returns false.
bool DokanCoreCalcPartialUtf16Copy(uint32_t provided_size, size_t dest_offset,
                                   size_t str_bytes, size_t *copy_bytes);

// Plans appending `text_bytes` of UTF-16 data at `dest_offset` inside a
// `capacity`-byte output buffer whose first `reserved` bytes are already
// accounted for, composing `DokanCoreCalcExtendOutput` and
// `DokanCoreCalcPartialUtf16Copy`.
// - Fails closed (`*copy_bytes = 0`, `*information = reserved`) on NULL output
//   pointers, `dest_offset > reserved`, or `reserved > capacity`.
// - When `text_bytes == 0`: sets `*copy_bytes = 0`, `*information = reserved`,
//   and returns true.
// - When the string fits (within `reserved` or after extending up to
//   `capacity`): sets `*copy_bytes = text_bytes`, `*information` to the new
//   high-water mark, and returns true.
// - On insufficient capacity: when `allow_partial` is true, computes the
//   largest even UTF-16 prefix fitting in `[dest_offset, capacity)`, sets
//   `*information = dest_offset + *copy_bytes`, and returns false; otherwise
//   sets `*copy_bytes = 0`, sets `*information` to the required size when
//   `report_required` is true (or `reserved` when false or overflowing
//   `size_t`), and returns false.
bool DokanCorePlanUtf16Append(uint32_t capacity, size_t reserved,
                              size_t dest_offset, uint32_t text_bytes,
                              bool report_required, bool allow_partial,
                              size_t *copy_bytes, size_t *information);

typedef enum _DOKAN_CORE_SWEEP_ACTION {
  DokanCoreSweepKeep = 0,
  DokanCoreSweepCancel = 1,
  DokanCoreSweepExpireAsyncFailure = 2,
  DokanCoreSweepExpireTimeout = 3,
} DOKAN_CORE_SWEEP_ACTION;

// Classifies a pending IRP entry during a timeout sweep.
// - `forced_canceled` always yields `DokanCoreSweepCancel` (even when
//   `skip_tick_expiry` is true or `now_ticks < deadline_ticks`) and does not
//   count toward pre-keepalive unmount.
// - `!async_status_is_success` (when not `forced_canceled`) yields
//   `DokanCoreSweepExpireAsyncFailure` and does not count toward pre-keepalive
//   unmount.
// - Genuine timeout (`!skip_tick_expiry && async_status_is_success &&
//   !forced_canceled && now_ticks >= deadline_ticks`) yields
//   `DokanCoreSweepExpireTimeout` (the sole action that counts toward
//   pre-keepalive unmount).
// - Otherwise yields `DokanCoreSweepKeep`.
DOKAN_CORE_SWEEP_ACTION DokanCoreClassifyPendingEntry(
    bool async_status_is_success, bool forced_canceled, bool skip_tick_expiry,
    uint64_t now_ticks, uint64_t deadline_ticks);

// Computes a 64-bit tick deadline from `current_ticks` plus `timeout_ms`
// clamped to `max_timeout_ms`, converted using `time_increment_100ns`
// (100-ns units per tick). Saturates at `UINT64_MAX` on addition overflow.
// Returns false if `out_deadline_ticks == NULL` or `time_increment_100ns == 0`.
bool DokanCoreCalcTimeoutTicks(uint64_t current_ticks, uint32_t timeout_ms,
                               uint32_t max_timeout_ms,
                               uint32_t time_increment_100ns,
                               uint64_t *out_deadline_ticks);

// Computes a 100-ns pull-timer deadline from `now_100ns` and `wait_timeout_ms`,
// preserving `0` as an infinite wait and saturating at `UINT64_MAX`.
// Returns false if `out_deadline_100ns == NULL`.
bool DokanCoreCalcPullDeadline(uint64_t now_100ns, uint32_t wait_timeout_ms,
                               uint64_t *out_deadline_100ns);

// Computes a negative relative 100-ns due time for `KeSetTimer` from
// `now_100ns` and `deadline_100ns`. Returns `0` when `deadline_100ns == 0`
// (meaning do not arm; callers must not pass `0` to `KeSetTimer`), returns `-1`
// when already due (`deadline_100ns <= now_100ns`), and clamps large deltas to
// `-INT64_MAX`.
int64_t DokanCoreCalcRelativeDueTime100ns(uint64_t now_100ns,
                                          uint64_t deadline_100ns);

// WDK LARGE_INTEGER.QuadPart sentinel mirrors (HighPart == -1), pinned via
// _Static_assert against FILE_WRITE_TO_END_OF_FILE and
// FILE_USE_FILE_POINTER_POSITION in sys/util/irp_buffer_helper.h.
#define DOKAN_CORE_FILE_WRITE_TO_END_OF_FILE ((int64_t)-1)
#define DOKAN_CORE_FILE_USE_FILE_POINTER_POSITION ((int64_t)-2)

typedef enum _DOKAN_CORE_IO_RANGE_STATUS {
  DokanCoreIoRangeOk = 0,
  DokanCoreIoRangeWriteToEof = 1,
  DokanCoreIoRangePagingWriteToEof = 2,
  DokanCoreIoRangeInvalidOffset = 3,
  DokanCoreIoRangeOverflow = 4,
} DOKAN_CORE_IO_RANGE_STATUS;

// Resolves and bounds-checks a read or write `(raw_offset, length)` byte range
// without signed integer overflow.
// - Initializes `*out_offset = 0` when non-NULL; returns
//   `DokanCoreIoRangeInvalidOffset` if `out_offset == NULL`.
// - When `is_write` is true and `raw_offset ==
//   DOKAN_CORE_FILE_WRITE_TO_END_OF_FILE` (-1): sets `*out_offset = -1` and
//   returns `DokanCoreIoRangePagingWriteToEof` if `is_paging_io` is true, else
//   `DokanCoreIoRangeWriteToEof`.
// - When `raw_offset == DOKAN_CORE_FILE_USE_FILE_POINTER_POSITION` (-2):
//   requires `is_synchronous_io && !is_paging_io` and
//   `current_byte_offset >= 0` (otherwise returns
//   `DokanCoreIoRangeInvalidOffset`), then resolves to `current_byte_offset`.
//   Callers should read `FileObject->CurrentByteOffset` only when
//   `FO_SYNCHRONOUS_IO` is set and the request is not paging I/O.
// - Any other negative `raw_offset` (including -1 on reads) returns
//   `DokanCoreIoRangeInvalidOffset`.
// - When `length > 0` and `resolved + length` would exceed `INT64_MAX`, leaves
//   `*out_offset = 0` and returns `DokanCoreIoRangeOverflow`.
// - Otherwise sets `*out_offset = resolved` and returns `DokanCoreIoRangeOk`.
DOKAN_CORE_IO_RANGE_STATUS DokanCoreResolveIoRange(
    int64_t raw_offset, int64_t current_byte_offset, uint32_t length,
    bool is_write, bool is_synchronous_io, bool is_paging_io,
    int64_t *out_offset);

typedef enum _DOKAN_CORE_IO_REPLY_ACTION {
  DokanCoreIoReplyFailed = 0,
  DokanCoreIoReplyInvalid = 1,
  DokanCoreIoReplyOk = 2,
} DOKAN_CORE_IO_REPLY_ACTION;

// Mirrors of DOKAN_WRITE_REPLY_* from sys/public.h, pinned via _Static_assert
// in sys/util/irp_buffer_helper.h and sys/abi_static_asserts.c.
#define DOKAN_CORE_WRITE_REPLY_HAS_END_OFFSET (1u << 0)
#define DOKAN_CORE_WRITE_REPLY_HAS_SIZES (1u << 1)
#define DOKAN_CORE_WRITE_REPLY_GROWTH_KNOWN (1u << 2)
#define DOKAN_CORE_WRITE_REPLY_EOF_EXTENDED (1u << 3)
#define DOKAN_CORE_WRITE_REPLY_VALID_FLAGS                                    \
  (DOKAN_CORE_WRITE_REPLY_HAS_END_OFFSET | DOKAN_CORE_WRITE_REPLY_HAS_SIZES | \
   DOKAN_CORE_WRITE_REPLY_GROWTH_KNOWN | DOKAN_CORE_WRITE_REPLY_EOF_EXTENDED)

// Validates EVENT_INFORMATION.Operation.Write.Flags and its optional size pair.
// Always rejects unknown bits outside DOKAN_CORE_WRITE_REPLY_VALID_FLAGS and
// EOF_EXTENDED without GROWTH_KNOWN (even when `!is_success`). When
// `is_success` is true, requires `end_of_file >= 0 && allocation_size >= 0` if
// HAS_SIZES is set, and `end_of_file == 0 && allocation_size == 0` otherwise.
bool DokanCoreValidateWriteReplyFlags(uint32_t flags, bool is_success,
                                      int64_t end_of_file,
                                      int64_t allocation_size);

typedef struct _DOKAN_CORE_IO_REPLY_INPUT {
  int64_t resolved_start_offset;
  int64_t reported_end_offset;
  uint32_t requested_length;
  uint32_t reply_length;
  bool is_success;
  bool is_write;
  bool is_append;
  bool has_end_offset;
  bool is_synchronous_io;
  bool is_paging_io;
} DOKAN_CORE_IO_REPLY_INPUT;

typedef struct _DOKAN_CORE_IO_REPLY_PLAN {
  int64_t end_offset;
  uint32_t bytes_transferred;
  bool has_valid_end_offset;
  bool update_modified_flags;
  bool update_current_offset;
  bool zero_paging_tail;
} DOKAN_CORE_IO_REPLY_PLAN;

// Validates a read or write completion reply and computes the post-reply plan
// without signed integer overflow.
// - Zeroes `*out_plan` when non-NULL; returns `DokanCoreIoReplyInvalid` if
//   `out_plan == NULL` or `input == NULL`.
// - When `!input->is_success`: returns `DokanCoreIoReplyFailed` with
//   `*out_plan` zeroed so callers keep the reply status, report 0 bytes, and
//   skip buffer writes and metadata updates (even when
//   `reply_length > requested_length`).
// - Rejects `is_append` on reads or paging writes, rejects `has_end_offset` on
//   reads, rejects `reply_length > requested_length` (never clamps), and on
//   writes requires `reported_end_offset >= reply_length` when
//   `has_end_offset` is true or `reported_end_offset == 0` when false
//   (including zero-byte and non-append writes), returning
//   `DokanCoreIoReplyInvalid` with `*out_plan` zeroed.
// - When `reply_length == 0`: suppresses end-offset, modified-flag, and
//   current-offset updates; sets `zero_paging_tail` only for paging reads with
//   `requested_length > 0`; returns `DokanCoreIoReplyOk`.
// - For non-append (`!is_append`) replies with `reply_length > 0`: requires
//   `resolved_start_offset >= 0` and `resolved_start_offset + reply_length <=
//   INT64_MAX` (else `DokanCoreIoReplyInvalid`), computing `end_offset` in the
//   kernel rather than trusting `reported_end_offset`.
// - For append (`is_write && is_append && !is_paging_io`) replies with
//   `reply_length > 0`: when `has_end_offset` is true, accepts
//   `reported_end_offset` (already verified `>= reply_length`) with
//   `has_valid_end_offset = true`. When `has_end_offset` is false (with
//   `reported_end_offset == 0`), returns `DokanCoreIoReplyOk` with
//   `has_valid_end_offset = false` so callers skip updating cached file size
//   and current byte offset until `DOKAN_OPERATIONS::WriteFile` returns the
//   resolved append end offset (#1555).
// - On non-zero `DokanCoreIoReplyOk`: sets `bytes_transferred = reply_length`,
//   `update_modified_flags = is_write`, `update_current_offset =
//   has_valid_end_offset && is_synchronous_io && !is_paging_io`, and
//   `zero_paging_tail = !is_write && is_paging_io &&
//   reply_length < requested_length`.
DOKAN_CORE_IO_REPLY_ACTION DokanCoreValidateIoReply(
    const DOKAN_CORE_IO_REPLY_INPUT *input, DOKAN_CORE_IO_REPLY_PLAN *out_plan);

#ifdef __cplusplus
}
#endif

#endif  // DOKAN_CORE_IRP_MATH_H_
