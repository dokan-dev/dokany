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

#include "fileinfo_rules.h"

uint32_t DokanCoreValidateRenameExFlags(uint32_t flags) {
  if ((flags & ~DOKAN_CORE_VALID_FILE_RENAME_EX_FLAGS) != 0u) {
    return DOKAN_CORE_STATUS_NOT_SUPPORTED;
  }
  return DOKAN_CORE_STATUS_SUCCESS;
}

bool DokanCoreValidateDisposition(bool is_ex, uint32_t raw_flags,
                                  bool ccb_delete_on_close,
                                  bool fcb_delete_pending,
                                  DOKAN_CORE_DISPOSITION_DECISION *out) {
  if (out == NULL) {
    return false;
  }
  out->status = DOKAN_CORE_STATUS_SUCCESS;
  out->forward_to_usermode = false;
  out->clear_ccb_delete_on_close = false;

  if (!is_ex) {
    const bool delete_requested = (raw_flags != 0u);
    out->forward_to_usermode = (delete_requested != fcb_delete_pending);
    return true;
  }

  if ((raw_flags & ~DOKAN_CORE_VALID_FILE_DISPOSITION_EX_FLAGS) != 0u) {
    out->status = DOKAN_CORE_STATUS_NOT_SUPPORTED;
    return true;
  }

  const bool delete_requested =
      (raw_flags & DOKAN_CORE_FILE_DISPOSITION_DELETE) != 0u;
  const bool on_close =
      (raw_flags & DOKAN_CORE_FILE_DISPOSITION_ON_CLOSE) != 0u;
  if (on_close) {
    if (delete_requested && !ccb_delete_on_close) {
      out->status = DOKAN_CORE_STATUS_NOT_SUPPORTED;
    } else if (!delete_requested && ccb_delete_on_close) {
      out->clear_ccb_delete_on_close = true;
      out->forward_to_usermode = true;
    }
    return true;
  }

  out->forward_to_usermode = (delete_requested != fcb_delete_pending);
  return true;
}

uint32_t DokanCoreValidatePositionInfo(int64_t byte_offset,
                                       bool no_intermediate_buffering,
                                       uint32_t sector_size) {
  if (byte_offset < 0) {
    return DOKAN_CORE_STATUS_INVALID_PARAMETER;
  }
  if (no_intermediate_buffering && sector_size > 0u &&
      ((uint64_t)byte_offset % (uint64_t)sector_size) != 0u) {
    return DOKAN_CORE_STATUS_INVALID_PARAMETER;
  }
  return DOKAN_CORE_STATUS_SUCCESS;
}

uint32_t DokanCoreValidateSetFileSize(int64_t new_size) {
  if (new_size < 0) {
    return DOKAN_CORE_STATUS_INVALID_PARAMETER;
  }
  return DOKAN_CORE_STATUS_SUCCESS;
}
