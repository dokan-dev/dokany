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

#include "volume_label.h"

bool DokanCoreCopyVolumeLabel(const uint16_t *label, size_t label_bytes,
                              uint16_t *out, size_t out_bytes,
                              size_t *bytes_written) {
  if (bytes_written == NULL) {
    return false;
  }
  *bytes_written = 0;
  if (label == NULL || label_bytes < sizeof(uint16_t) ||
      (label_bytes % sizeof(uint16_t)) != 0) {
    return false;
  }
  const size_t code_units = label_bytes / sizeof(uint16_t);
  if (label[code_units - 1u] != 0u || out == NULL || out_bytes < label_bytes) {
    return false;
  }
  for (size_t i = 0; i < code_units; ++i) {
    out[i] = label[i];
  }
  *bytes_written = label_bytes;
  return true;
}
