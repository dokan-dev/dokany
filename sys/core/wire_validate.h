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

#ifndef DOKAN_CORE_WIRE_VALIDATE_H_
#define DOKAN_CORE_WIRE_VALIDATE_H_

#include "core_types.h"

#ifdef __cplusplus
extern "C" {
#endif

// Validates a reply frame's declared `struct_size` against `min_header_size`
// and `remaining_bytes`, writing the byte advance to `*out_advance` (0 on
// failure when non-NULL). Exact trailing frames (`struct_size ==
// remaining_bytes`) advance by `struct_size`; otherwise `struct_size` is
// rounded up to an 8-byte boundary and must fit within `remaining_bytes`.
bool DokanCoreValidateReplyFrame(uint32_t struct_size, uint32_t min_header_size,
                                 uint32_t remaining_bytes,
                                 uint32_t *out_advance);

// Validates that an inline reply payload of `buffer_length` bytes fits within
// `[buffer_offset, struct_size)` when `reads_inline_buffer` is true, and always
// verifies `struct_size >= buffer_offset`.
bool DokanCoreValidateReplyPayload(uint32_t struct_size, uint32_t buffer_offset,
                                   uint32_t buffer_length,
                                   bool reads_inline_buffer);

// Validates a variable-length trailing slice `[offset, offset + length)` inside
// a `total_bytes` message whose fixed header spans `header_size` bytes.
// Requires `header_size <= total_bytes`; empty slices (`length == 0`) require
// `offset == 0`; non-empty slices must satisfy `length <= max_length`,
// `offset >= header_size`, and fit within `total_bytes` without overflow.
bool DokanCoreValidateTrailingSlice(uint32_t header_size, uint32_t total_bytes,
                                    uint32_t offset, uint32_t length,
                                    uint32_t max_length);

// Computes the total EVENT_INFORMATION byte length for a payload of
// `buffer_size` bytes starting at `buffer_offset`, clamped up to
// `min_struct_size`. On failure (`out_length == NULL`,
// `min_struct_size < buffer_offset`, or `buffer_offset + buffer_size`
// overflowing `uint32_t`), writes 0 to `*out_length` when non-NULL and returns
// false.
bool DokanCoreCalcEventInfoLength(uint32_t min_struct_size,
                                  uint32_t buffer_offset, uint32_t buffer_size,
                                  uint32_t *out_length);

#ifdef __cplusplus
}
#endif

#endif  // DOKAN_CORE_WIRE_VALIDATE_H_
