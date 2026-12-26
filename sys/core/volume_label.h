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

#ifndef DOKAN_CORE_VOLUME_LABEL_H_
#define DOKAN_CORE_VOLUME_LABEL_H_

#include "core_types.h"

#ifdef __cplusplus
extern "C" {
#endif

// Copies a NUL-terminated UTF-16 volume label from `label` (`label_bytes`
// bytes, including the trailing NUL code unit) into `out` (`out_bytes` bytes
// capacity) and stores the copied byte count in `*bytes_written`.
//
// Rejects NULL pointers, `label_bytes < sizeof(uint16_t)`, odd `label_bytes`,
// inputs lacking a trailing NUL code unit, and output buffers smaller than
// `label_bytes`. On failure, sets `*bytes_written = 0` when non-NULL, leaves
// `out` untouched, and returns false.
bool DokanCoreCopyVolumeLabel(const uint16_t *label, size_t label_bytes,
                              uint16_t *out, size_t out_bytes,
                              size_t *bytes_written);

typedef enum _DOKAN_CORE_FS_VAR_STRING_STATUS {
  DokanCoreFsVarStringOk = 0,
  DokanCoreFsVarStringOverflow = 1,
  DokanCoreFsVarStringTooSmall = 2,
  DokanCoreFsVarStringInvalid = 3,
} DOKAN_CORE_FS_VAR_STRING_STATUS;

typedef struct _DOKAN_CORE_FS_VAR_STRING_PLAN {
  uint32_t copy_bytes;
  uint32_t declared_length;
  uint32_t information;
} DOKAN_CORE_FS_VAR_STRING_PLAN;

// Plans copying a trailing UTF-16 string (`name_bytes` bytes, excluding any
// NUL terminator) at `name_offset` inside a `buffer_len`-byte volume-info
// output buffer whose minimum valid structure size is `min_struct_size`.
//
// Unlike `DokanCorePlanUtf16Append`, this helper supports class-specific NTFS
// overflow semantics where a partial copy may include a trailing odd byte
// (`allow_odd_partial_copy`) and where the embedded length field reports either
// the full untruncated `name_bytes` or the copied prefix length
// (`report_full_length_on_overflow`).
//
// - Returns `DokanCoreFsVarStringInvalid` (zeroing `*out_plan` when non-NULL)
//   if `out_plan == NULL`, `name_offset > min_struct_size`, `name_bytes` is
//   odd, or `name_offset + name_bytes` would overflow `uint32_t`.
// - Returns `DokanCoreFsVarStringTooSmall` (zeroing `*out_plan`) when
//   `buffer_len < min_struct_size`.
// - Returns `DokanCoreFsVarStringOk` when the full string fits, setting
//   `copy_bytes = declared_length = name_bytes` and
//   `information = name_offset + name_bytes`.
// - Returns `DokanCoreFsVarStringOverflow` otherwise, setting `copy_bytes` to
//   `buffer_len - name_offset` (masked to an even byte count when
//   `!allow_odd_partial_copy`), `declared_length` to `name_bytes` when
//   `report_full_length_on_overflow` is true or `copy_bytes` otherwise, and
//   `information = name_offset + copy_bytes`.
DOKAN_CORE_FS_VAR_STRING_STATUS DokanCorePlanFsVarStringOutput(
    uint32_t buffer_len, uint32_t min_struct_size, uint32_t name_offset,
    uint32_t name_bytes, bool report_full_length_on_overflow,
    bool allow_odd_partial_copy, DOKAN_CORE_FS_VAR_STRING_PLAN *out_plan);

#ifdef __cplusplus
}
#endif

#endif  // DOKAN_CORE_VOLUME_LABEL_H_
