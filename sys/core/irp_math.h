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

#ifdef __cplusplus
}
#endif

#endif  // DOKAN_CORE_IRP_MATH_H_
