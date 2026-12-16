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
