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

// Computes the total EVENT_INFORMATION byte size for an inline-payload reply
// without uint32_t overflow: max(min_struct_size, buffer_offset +
// buffer_length). Returns false on NULL `out_size` or uint32_t addition
// overflow (setting `*out_size = 0` when non-NULL).
bool DokanCoreCalcReplySize(uint32_t min_struct_size, uint32_t buffer_offset,
                            uint32_t buffer_length, uint32_t *out_size);

#ifdef __cplusplus
}
#endif

#endif  // DOKAN_CORE_WIRE_VALIDATE_H_
