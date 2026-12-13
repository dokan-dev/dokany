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

#ifdef __cplusplus
}
#endif

#endif  // DOKAN_CORE_VOLUME_LABEL_H_
