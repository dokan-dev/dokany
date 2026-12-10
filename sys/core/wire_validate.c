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

bool DokanCoreCalcReplySize(uint32_t min_struct_size, uint32_t buffer_offset,
                            uint32_t buffer_length, uint32_t *out_size) {
  if (out_size == NULL) {
    return false;
  }
  *out_size = 0;
  if (buffer_length > UINT32_MAX - buffer_offset) {
    return false;
  }
  uint32_t total = buffer_offset + buffer_length;
  *out_size = (total > min_struct_size) ? total : min_struct_size;
  return true;
}
