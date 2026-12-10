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
