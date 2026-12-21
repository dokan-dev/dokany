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

#include <stddef.h>

bool DokanCoreValidateReplyFrame(uint32_t struct_size, uint32_t min_header_size,
                                 uint32_t remaining_bytes,
                                 uint32_t *out_advance) {
  if (out_advance == NULL) {
    return false;
  }
  *out_advance = 0;
  if (struct_size < min_header_size || struct_size > UINT32_MAX - 7u ||
      struct_size > remaining_bytes) {
    return false;
  }
  if (struct_size == remaining_bytes) {
    *out_advance = struct_size;
    return true;
  }
  uint32_t aligned = (struct_size + 7u) & ~7u;
  if (aligned > remaining_bytes) {
    return false;
  }
  *out_advance = aligned;
  return true;
}

DOKAN_CORE_REPLY_STEP_STATUS DokanCoreStepReplyBatch(
    uint32_t buffer_length, uint32_t offset, uint32_t min_header_size,
    uint32_t struct_size, uint32_t serial_number, uint32_t last_serial_number,
    bool allow_batching, bool allow_zero_sentinel, uint32_t *out_next_offset) {
  if (out_next_offset == NULL) {
    return DokanCoreReplyStepInvalidArg;
  }
  *out_next_offset = offset;
  if (min_header_size == 0u) {
    return DokanCoreReplyStepInvalidArg;
  }
  if (offset >= buffer_length) {
    return DokanCoreReplyStepTruncated;
  }
  const uint32_t remaining = buffer_length - offset;
  if (remaining < min_header_size) {
    return DokanCoreReplyStepTruncated;
  }
  uint32_t advance = 0u;
  if (!DokanCoreValidateReplyFrame(struct_size, min_header_size, remaining,
                                   &advance)) {
    return DokanCoreReplyStepInvalidSize;
  }
  if (advance < remaining) {
    if (!allow_batching) {
      return DokanCoreReplyStepBatchDisabled;
    }
    if (remaining - advance < min_header_size) {
      return DokanCoreReplyStepTruncated;
    }
  }
  if (serial_number == 0u) {
    if (!allow_zero_sentinel || offset != 0u || struct_size != buffer_length) {
      return DokanCoreReplyStepInvalidSerial;
    }
  } else if (serial_number < last_serial_number) {
    return DokanCoreReplyStepInvalidSerial;
  }
  *out_next_offset = offset + advance;
  return DokanCoreReplyStepOk;
}

bool DokanCoreValidateReplyPayload(uint32_t struct_size, uint32_t buffer_offset,
                                   uint32_t buffer_length,
                                   bool reads_inline_buffer) {
  if (struct_size < buffer_offset) {
    return false;
  }
  if (!reads_inline_buffer) {
    return true;
  }
  return buffer_length <= struct_size - buffer_offset;
}

bool DokanCoreValidateTrailingSlice(uint32_t header_size, uint32_t total_bytes,
                                    uint32_t offset, uint32_t length,
                                    uint32_t max_length) {
  if (header_size > total_bytes) {
    return false;
  }
  if (length == 0) {
    return offset == 0;
  }
  return length <= max_length && offset >= header_size &&
         offset <= total_bytes && length <= total_bytes - offset;
}

bool DokanCoreCalcEventInfoLength(uint32_t min_struct_size,
                                  uint32_t buffer_offset, uint32_t buffer_size,
                                  uint32_t *out_length) {
  if (out_length == NULL) {
    return false;
  }
  *out_length = 0;
  if (min_struct_size < buffer_offset ||
      buffer_size > UINT32_MAX - buffer_offset) {
    return false;
  }
  uint32_t total = buffer_offset + buffer_size;
  *out_length = total > min_struct_size ? total : min_struct_size;
  return true;
}

static uint16_t ReadLeU16(const uint8_t *p) {
  return (uint16_t)((uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8u));
}

static uint32_t ReadLeU32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) | ((uint32_t)p[2] << 16u) |
         ((uint32_t)p[3] << 24u);
}

bool DokanCoreCalcMountPointReparseSize(
    uint32_t target_bytes, uint32_t path_buffer_offset,
    uint32_t reparse_header_size, uint32_t max_reparse_bytes,
    uint32_t *out_total_bytes, uint16_t *out_reparse_data_length,
    uint16_t *out_subst_bytes, uint16_t *out_print_offset) {
  if (out_total_bytes != NULL) {
    *out_total_bytes = 0;
  }
  if (out_reparse_data_length != NULL) {
    *out_reparse_data_length = 0;
  }
  if (out_subst_bytes != NULL) {
    *out_subst_bytes = 0;
  }
  if (out_print_offset != NULL) {
    *out_print_offset = 0;
  }
  if (out_total_bytes == NULL || out_reparse_data_length == NULL ||
      out_subst_bytes == NULL || out_print_offset == NULL) {
    return false;
  }
  if (path_buffer_offset < reparse_header_size ||
      max_reparse_bytes < path_buffer_offset || target_bytes == 0 ||
      (target_bytes & 1u) != 0) {
    return false;
  }
  // SubstituteName appends L'\\' (2 bytes) and PrintNameOffset adds the NUL
  // terminator (2 more bytes); both must fit in uint16_t.
  if (target_bytes > (uint32_t)UINT16_MAX - 4u) {
    return false;
  }
  uint32_t subst_bytes = target_bytes + 2u;
  uint32_t print_offset = subst_bytes + 2u;
  // Empty PrintName still carries a 2-byte NUL terminator.
  uint32_t path_tail_bytes = print_offset + 2u;
  if (path_tail_bytes > max_reparse_bytes - path_buffer_offset) {
    return false;
  }
  uint32_t total_bytes = path_buffer_offset + path_tail_bytes;
  uint32_t reparse_data_length = total_bytes - reparse_header_size;
  if (reparse_data_length > (uint32_t)UINT16_MAX) {
    return false;
  }
  *out_total_bytes = total_bytes;
  *out_reparse_data_length = (uint16_t)reparse_data_length;
  *out_subst_bytes = (uint16_t)subst_bytes;
  *out_print_offset = (uint16_t)print_offset;
  return true;
}

bool DokanCoreParseMountPointReparseTarget(
    const uint8_t *buf, uint32_t buf_bytes, uint32_t path_buffer_offset,
    uint32_t reparse_header_size, uint32_t expected_tag,
    uint32_t *out_subst_offset, uint32_t *out_subst_bytes) {
  if (out_subst_offset != NULL) {
    *out_subst_offset = 0;
  }
  if (out_subst_bytes != NULL) {
    *out_subst_bytes = 0;
  }
  if (buf == NULL || out_subst_offset == NULL || out_subst_bytes == NULL) {
    return false;
  }
  if (reparse_header_size < 8u || reparse_header_size > UINT32_MAX - 8u ||
      path_buffer_offset < reparse_header_size + 8u ||
      buf_bytes < path_buffer_offset) {
    return false;
  }
  uint32_t tag = ReadLeU32(buf);
  if (tag != expected_tag) {
    return false;
  }
  uint32_t reparse_data_length = (uint32_t)ReadLeU16(buf + 4u);
  if (reparse_data_length > buf_bytes - reparse_header_size) {
    return false;
  }
  uint32_t total_valid_bytes = reparse_header_size + reparse_data_length;
  if (total_valid_bytes < path_buffer_offset) {
    return false;
  }
  uint32_t path_buf_bytes = total_valid_bytes - path_buffer_offset;
  uint32_t subst_rel_offset = (uint32_t)ReadLeU16(buf + reparse_header_size);
  uint32_t subst_len = (uint32_t)ReadLeU16(buf + reparse_header_size + 2u);
  if (subst_len == 0 || (subst_len & 1u) != 0 || (subst_rel_offset & 1u) != 0) {
    return false;
  }
  if (subst_rel_offset > path_buf_bytes ||
      subst_len > path_buf_bytes - subst_rel_offset) {
    return false;
  }
  *out_subst_offset = path_buffer_offset + subst_rel_offset;
  *out_subst_bytes = subst_len;
  return true;
}

bool DokanCoreValidateMountDevName(uint32_t buffer_len, uint32_t name_offset,
                                   uint16_t name_length) {
  if (buffer_len < name_offset || (name_length & 1u) != 0) {
    return false;
  }
  return (uint32_t)name_length <= buffer_len - name_offset;
}

bool DokanCoreValidateCountedUtf16LE(const uint8_t *bytes, uint32_t length,
                                     bool allow_empty) {
  if (length == 0u) {
    return allow_empty;
  }
  if (bytes == NULL || (length & 1u) != 0u) {
    return false;
  }
  const uint32_t pair_count = length / 2u;
  for (uint32_t i = 0u; i < pair_count; ++i) {
    if (bytes[i * 2u] == 0u && bytes[i * 2u + 1u] == 0u) {
      return false;
    }
  }
  return true;
}

bool DokanCoreAlignEventContextLength(uint32_t raw_length,
                                      uint32_t min_header_size,
                                      uint32_t max_driver_overhead,
                                      uint32_t *out_aligned_length) {
  if (out_aligned_length == NULL) {
    return false;
  }
  *out_aligned_length = 0u;
  if (min_header_size == 0u || raw_length < min_header_size ||
      raw_length > UINT32_MAX - 7u) {
    return false;
  }
  const uint32_t aligned = (raw_length + 7u) & ~7u;
  if (aligned > UINT32_MAX - max_driver_overhead) {
    return false;
  }
  *out_aligned_length = aligned;
  return true;
}

bool DokanCoreStepEventContextBatch(size_t remaining_bytes,
                                    uint32_t frame_length,
                                    uint32_t min_header_size,
                                    size_t *out_advance) {
  if (out_advance == NULL) {
    return false;
  }
  *out_advance = 0u;
  if (min_header_size == 0u || remaining_bytes < (size_t)min_header_size) {
    return false;
  }
  if (frame_length < min_header_size ||
      (size_t)frame_length > remaining_bytes || (frame_length & 7u) != 0u) {
    return false;
  }
  *out_advance = (size_t)frame_length;
  return true;
}
