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

bool DokanCoreCalcExtendOutput(uint32_t provided_size, size_t used_size,
                               uint32_t additional_size,
                               size_t *new_used_size) {
  if (new_used_size == NULL) {
    return false;
  }
  if ((size_t)additional_size > SIZE_MAX - used_size) {
    *new_used_size = used_size;
    return false;
  }
  const size_t candidate = used_size + (size_t)additional_size;
  *new_used_size = candidate;
  return candidate <= (size_t)provided_size;
}

bool DokanCoreCalcPartialUtf16Copy(uint32_t provided_size, size_t dest_offset,
                                   size_t str_bytes, size_t *copy_bytes) {
  if (copy_bytes == NULL) {
    return false;
  }
  *copy_bytes = 0;
  if (dest_offset > (size_t)provided_size) {
    return false;
  }
  const size_t available = (size_t)provided_size - dest_offset;
  if (str_bytes <= available) {
    *copy_bytes = str_bytes;
    return true;
  }
  *copy_bytes = available & ~(size_t)1u;
  return false;
}

bool DokanCorePlanUtf16Append(uint32_t capacity, size_t reserved,
                              size_t dest_offset, uint32_t text_bytes,
                              bool report_required, bool allow_partial,
                              size_t *copy_bytes, size_t *information) {
  if (copy_bytes != NULL) {
    *copy_bytes = 0;
  }
  if (information != NULL) {
    *information = reserved;
  }
  if (copy_bytes == NULL || information == NULL) {
    return false;
  }
  if (dest_offset > reserved || reserved > (size_t)capacity) {
    return false;
  }
  if (text_bytes == 0u) {
    return true;
  }
  const size_t remaining = reserved - dest_offset;
  if ((size_t)text_bytes <= remaining) {
    *copy_bytes = (size_t)text_bytes;
    *information = reserved;
    return true;
  }
  const uint32_t additional = text_bytes - (uint32_t)remaining;
  size_t new_used = reserved;
  if (DokanCoreCalcExtendOutput(capacity, reserved, additional, &new_used)) {
    *copy_bytes = (size_t)text_bytes;
    *information = new_used;
    return true;
  }
  if (allow_partial) {
    size_t partial = 0;
    (void)DokanCoreCalcPartialUtf16Copy(capacity, dest_offset,
                                        (size_t)text_bytes, &partial);
    *copy_bytes = partial;
    *information = dest_offset + partial;
    return false;
  }
  *copy_bytes = 0;
  *information = report_required ? new_used : reserved;
  return false;
}

DOKAN_CORE_SWEEP_ACTION DokanCoreClassifyPendingEntry(
    bool async_status_is_success, bool forced_canceled, bool skip_tick_expiry,
    uint64_t now_ticks, uint64_t deadline_ticks) {
  if (forced_canceled) {
    return DokanCoreSweepCancel;
  }
  if (!async_status_is_success) {
    return DokanCoreSweepExpireAsyncFailure;
  }
  if (skip_tick_expiry) {
    return DokanCoreSweepKeep;
  }
  if (now_ticks >= deadline_ticks) {
    return DokanCoreSweepExpireTimeout;
  }
  return DokanCoreSweepKeep;
}

bool DokanCoreCalcTimeoutTicks(uint64_t current_ticks, uint32_t timeout_ms,
                               uint32_t max_timeout_ms,
                               uint32_t time_increment_100ns,
                               uint64_t *out_deadline_ticks) {
  if (out_deadline_ticks == NULL) {
    return false;
  }
  if (time_increment_100ns == 0u) {
    *out_deadline_ticks = current_ticks;
    return false;
  }
  const uint32_t clamped_ms =
      (timeout_ms > max_timeout_ms) ? max_timeout_ms : timeout_ms;
  const uint64_t delta_ticks =
      ((uint64_t)clamped_ms * 10000ull) / (uint64_t)time_increment_100ns;
  if (delta_ticks > UINT64_MAX - current_ticks) {
    *out_deadline_ticks = UINT64_MAX;
  } else {
    *out_deadline_ticks = current_ticks + delta_ticks;
  }
  return true;
}

bool DokanCoreCalcPullDeadline(uint64_t now_100ns, uint32_t wait_timeout_ms,
                               uint64_t *out_deadline_100ns) {
  if (out_deadline_100ns == NULL) {
    return false;
  }
  if (wait_timeout_ms == 0u) {
    *out_deadline_100ns = 0u;
    return true;
  }
  const uint64_t delta = (uint64_t)wait_timeout_ms * 10000ull;
  if (delta >= UINT64_MAX - now_100ns) {
    *out_deadline_100ns = UINT64_MAX;
  } else {
    *out_deadline_100ns = now_100ns + delta;
  }
  return true;
}

int64_t DokanCoreCalcRelativeDueTime100ns(uint64_t now_100ns,
                                          uint64_t deadline_100ns) {
  if (deadline_100ns == 0u) {
    return 0;
  }
  uint64_t remaining =
      (deadline_100ns > now_100ns) ? (deadline_100ns - now_100ns) : 1ull;
  if (remaining > (uint64_t)INT64_MAX) {
    remaining = (uint64_t)INT64_MAX;
  }
  return -((int64_t)remaining);
}

DOKAN_CORE_IO_RANGE_STATUS DokanCoreResolveIoRange(
    int64_t raw_offset, int64_t current_byte_offset, uint32_t length,
    bool is_write, bool is_synchronous_io, bool is_paging_io,
    int64_t *out_offset) {
  if (out_offset == NULL) {
    return DokanCoreIoRangeInvalidOffset;
  }
  *out_offset = 0;

  if (is_write && raw_offset == DOKAN_CORE_FILE_WRITE_TO_END_OF_FILE) {
    *out_offset = DOKAN_CORE_FILE_WRITE_TO_END_OF_FILE;
    if (is_paging_io) {
      return DokanCoreIoRangePagingWriteToEof;
    }
    return DokanCoreIoRangeWriteToEof;
  }

  int64_t resolved = 0;
  if (raw_offset == DOKAN_CORE_FILE_USE_FILE_POINTER_POSITION) {
    if (!is_synchronous_io || is_paging_io || current_byte_offset < 0) {
      return DokanCoreIoRangeInvalidOffset;
    }
    resolved = current_byte_offset;
  } else if (raw_offset < 0) {
    return DokanCoreIoRangeInvalidOffset;
  } else {
    resolved = raw_offset;
  }

  if (length > 0u && (uint64_t)length > (uint64_t)(INT64_MAX - resolved)) {
    return DokanCoreIoRangeOverflow;
  }

  *out_offset = resolved;
  return DokanCoreIoRangeOk;
}

bool DokanCoreValidateWriteReplyFlags(uint32_t flags, bool is_success,
                                      int64_t end_of_file,
                                      int64_t allocation_size) {
  if ((flags & ~DOKAN_CORE_WRITE_REPLY_VALID_FLAGS) != 0u) {
    return false;
  }
  if ((flags & DOKAN_CORE_WRITE_REPLY_EOF_EXTENDED) != 0u &&
      (flags & DOKAN_CORE_WRITE_REPLY_GROWTH_KNOWN) == 0u) {
    return false;
  }
  if (!is_success) {
    return true;
  }
  if ((flags & DOKAN_CORE_WRITE_REPLY_HAS_SIZES) != 0u) {
    return end_of_file >= 0 && allocation_size >= 0;
  }
  return end_of_file == 0 && allocation_size == 0;
}

static bool DokanCoreValidateReportedEndOffset(
    const DOKAN_CORE_IO_REPLY_INPUT *input) {
  if (!input->is_write) {
    return !input->has_end_offset;
  }
  if (input->has_end_offset) {
    return input->reported_end_offset >= (int64_t)input->reply_length;
  }
  return input->reported_end_offset == 0;
}

DOKAN_CORE_IO_REPLY_ACTION DokanCoreValidateIoReply(
    const DOKAN_CORE_IO_REPLY_INPUT *input,
    DOKAN_CORE_IO_REPLY_PLAN *out_plan) {
  if (out_plan == NULL) {
    return DokanCoreIoReplyInvalid;
  }
  static const DOKAN_CORE_IO_REPLY_PLAN kZeroPlan = {0};
  *out_plan = kZeroPlan;
  if (input == NULL) {
    return DokanCoreIoReplyInvalid;
  }

  if (!input->is_success) {
    return DokanCoreIoReplyFailed;
  }
  if (input->is_append && (!input->is_write || input->is_paging_io)) {
    return DokanCoreIoReplyInvalid;
  }
  if (input->reply_length > input->requested_length ||
      !DokanCoreValidateReportedEndOffset(input)) {
    return DokanCoreIoReplyInvalid;
  }
  if (input->reply_length == 0u) {
    out_plan->zero_paging_tail =
        !input->is_write && input->is_paging_io && input->requested_length > 0u;
    return DokanCoreIoReplyOk;
  }

  if (!input->is_append) {
    if (input->resolved_start_offset < 0 ||
        (uint64_t)input->reply_length >
            (uint64_t)(INT64_MAX - input->resolved_start_offset)) {
      return DokanCoreIoReplyInvalid;
    }
    out_plan->end_offset =
        input->resolved_start_offset + (int64_t)input->reply_length;
    out_plan->has_valid_end_offset = true;
  } else if (input->has_end_offset) {
    out_plan->end_offset = input->reported_end_offset;
    out_plan->has_valid_end_offset = true;
  }
  // Until DOKAN_OPERATIONS::WriteFile exposes a resolved append end offset
  // (#1555), FILE_WRITE_TO_END_OF_FILE replies with has_end_offset == false
  // (and reported_end_offset == 0, verified above) leave has_valid_end_offset
  // false; flip the missing else branch to DokanCoreIoReplyInvalid once the
  // user-mode callback reports it.

  out_plan->bytes_transferred = input->reply_length;
  out_plan->update_modified_flags = input->is_write;
  out_plan->update_current_offset = out_plan->has_valid_end_offset &&
                                    input->is_synchronous_io &&
                                    !input->is_paging_io;
  out_plan->zero_paging_tail = !input->is_write && input->is_paging_io &&
                               input->reply_length < input->requested_length;
  return DokanCoreIoReplyOk;
}
