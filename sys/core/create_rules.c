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

#include "create_rules.h"

_Static_assert(
    ((DOKAN_CORE_FILE_ALL_ACCESS | DOKAN_CORE_ACCESS_SYSTEM_SECURITY) &
     (DOKAN_CORE_MAXIMUM_ALLOWED | DOKAN_CORE_GENERIC_ACCESS_MASK)) == 0u,
    "allowed granted-access mask must exclude MAXIMUM_ALLOWED and "
    "GENERIC_* bits");

static bool IsNtSuccess(uint32_t status) {
  return (status & 0x80000000u) == 0u;
}

uint32_t DokanCoreValidateVolumeOpen(uint32_t disposition,
                                     uint32_t create_options,
                                     bool open_target_dir) {
  if (disposition > DOKAN_CORE_FILE_OVERWRITE_IF || open_target_dir) {
    return DOKAN_CORE_STATUS_INVALID_PARAMETER;
  }
  if (disposition != DOKAN_CORE_FILE_OPEN &&
      disposition != DOKAN_CORE_FILE_OPEN_IF) {
    return DOKAN_CORE_STATUS_ACCESS_DENIED;
  }
  if ((create_options & DOKAN_CORE_FILE_DIRECTORY_FILE) != 0u) {
    return DOKAN_CORE_STATUS_NOT_A_DIRECTORY;
  }
  if ((create_options & DOKAN_CORE_FILE_DELETE_ON_CLOSE) != 0u) {
    return DOKAN_CORE_STATUS_INVALID_PARAMETER;
  }
  return DOKAN_CORE_STATUS_SUCCESS;
}

uint32_t DokanCoreValidateCreatePolicy(bool is_read_only, uint32_t disposition,
                                       uint32_t create_options,
                                       uint32_t file_attributes,
                                       bool open_target_dir) {
  if (disposition > DOKAN_CORE_FILE_OVERWRITE_IF) {
    return DOKAN_CORE_STATUS_INVALID_PARAMETER;
  }
  if (is_read_only) {
    const bool is_write_disp = (disposition == DOKAN_CORE_FILE_SUPERSEDE) ||
                               (disposition == DOKAN_CORE_FILE_CREATE) ||
                               (disposition == DOKAN_CORE_FILE_OVERWRITE) ||
                               (disposition == DOKAN_CORE_FILE_OVERWRITE_IF);
    const bool is_delete_on_close =
        (create_options & DOKAN_CORE_FILE_DELETE_ON_CLOSE) != 0u;
    if (is_write_disp || is_delete_on_close) {
      return DOKAN_CORE_STATUS_MEDIA_WRITE_PROTECTED;
    }
  }
  if (!open_target_dir &&
      (create_options & DOKAN_CORE_FILE_DIRECTORY_FILE) != 0u &&
      (file_attributes & DOKAN_CORE_FILE_ATTRIBUTE_TEMPORARY) != 0u &&
      (disposition == DOKAN_CORE_FILE_CREATE ||
       disposition == DOKAN_CORE_FILE_OPEN_IF)) {
    return DOKAN_CORE_STATUS_INVALID_PARAMETER;
  }
  return DOKAN_CORE_STATUS_SUCCESS;
}

uint32_t DokanCoreEffectiveCreateOptions(bool is_read_only,
                                         uint32_t raw_create_options,
                                         bool open_target_dir) {
  const uint32_t disposition = (raw_create_options >> 24u) & 0xFFu;
  if (is_read_only && !open_target_dir &&
      disposition == DOKAN_CORE_FILE_OPEN_IF) {
    return (raw_create_options & 0x00FFFFFFu) | (DOKAN_CORE_FILE_OPEN << 24u);
  }
  return raw_create_options;
}

bool DokanCoreShouldMarkDeleteOnClose(uint32_t create_options,
                                      bool open_target_dir,
                                      bool is_volume_root) {
  return (create_options & DOKAN_CORE_FILE_DELETE_ON_CLOSE) != 0u &&
         !open_target_dir && !is_volume_root;
}

static bool IsValidSuccessCreateInfo(uint32_t effective_disposition,
                                     bool open_target_dir, uint64_t info) {
  if (effective_disposition > DOKAN_CORE_FILE_OVERWRITE_IF) {
    return false;
  }
  if (open_target_dir) {
    return info == DOKAN_CORE_FILE_EXISTS ||
           info == DOKAN_CORE_FILE_DOES_NOT_EXIST;
  }
  switch (effective_disposition) {
    case DOKAN_CORE_FILE_OPEN:
      return info == DOKAN_CORE_FILE_OPENED;
    case DOKAN_CORE_FILE_CREATE:
      return info == DOKAN_CORE_FILE_CREATED;
    case DOKAN_CORE_FILE_OPEN_IF:
      return info == DOKAN_CORE_FILE_OPENED || info == DOKAN_CORE_FILE_CREATED;
    case DOKAN_CORE_FILE_OVERWRITE:
      return info == DOKAN_CORE_FILE_OVERWRITTEN;
    case DOKAN_CORE_FILE_OVERWRITE_IF:
      return info == DOKAN_CORE_FILE_OVERWRITTEN ||
             info == DOKAN_CORE_FILE_CREATED;
    case DOKAN_CORE_FILE_SUPERSEDE:
      return info == DOKAN_CORE_FILE_SUPERSEDED ||
             info == DOKAN_CORE_FILE_CREATED;
    default:
      return false;
  }
}

static uint64_t NormalizeFailureCreateInfo(uint32_t status, uint64_t info) {
  if (status == DOKAN_CORE_STATUS_OBJECT_NAME_COLLISION) {
    return (info == DOKAN_CORE_FILE_EXISTS) ? info : 0u;
  }
  return (info == DOKAN_CORE_FILE_DOES_NOT_EXIST) ? info : 0u;
}

bool DokanCoreNormalizeCreateReply(uint32_t reply_status, uint64_t reply_info,
                                   bool is_read_only, uint32_t orig_disposition,
                                   bool open_target_dir, uint32_t *out_status,
                                   uint64_t *out_info) {
  if (out_status == NULL || out_info == NULL) {
    return false;
  }
  const bool is_ro_open_if = is_read_only && !open_target_dir &&
                             orig_disposition == DOKAN_CORE_FILE_OPEN_IF;
  uint32_t status = reply_status;
  uint64_t info = reply_info;
  if (status == DOKAN_CORE_STATUS_SUCCESS) {
    const uint32_t effective_disp =
        is_ro_open_if ? DOKAN_CORE_FILE_OPEN : orig_disposition;
    if (!IsValidSuccessCreateInfo(effective_disp, open_target_dir, info)) {
      status = DOKAN_CORE_STATUS_INVALID_PARAMETER;
      info = 0u;
    }
  } else if (IsNtSuccess(status)) {
    status = DOKAN_CORE_STATUS_INVALID_PARAMETER;
    info = 0u;
  } else {
    if (is_ro_open_if && status == DOKAN_CORE_STATUS_OBJECT_NAME_NOT_FOUND) {
      status = DOKAN_CORE_STATUS_MEDIA_WRITE_PROTECTED;
    }
    info = NormalizeFailureCreateInfo(status, info);
  }
  *out_status = status;
  *out_info = info;
  return true;
}

bool DokanCoreValidateCreateReplyDirectory(uint32_t create_options,
                                           uint32_t effective_disposition,
                                           bool open_target_dir,
                                           bool fcb_is_dir, bool fcb_known_file,
                                           bool reply_is_dir) {
  if (effective_disposition > DOKAN_CORE_FILE_OVERWRITE_IF) {
    return false;
  }
  const bool want_dir = (create_options & DOKAN_CORE_FILE_DIRECTORY_FILE) != 0u;
  const bool want_non_dir =
      (create_options & DOKAN_CORE_FILE_NON_DIRECTORY_FILE) != 0u;
  if (fcb_known_file && (reply_is_dir || want_dir)) {
    return false;
  }
  if (fcb_is_dir && !reply_is_dir) {
    return false;
  }
  if (open_target_dir) {
    return reply_is_dir;
  }
  if (reply_is_dir && (effective_disposition == DOKAN_CORE_FILE_SUPERSEDE ||
                       effective_disposition == DOKAN_CORE_FILE_OVERWRITE ||
                       effective_disposition == DOKAN_CORE_FILE_OVERWRITE_IF)) {
    return false;
  }
  if (want_dir && !reply_is_dir) {
    return false;
  }
  // fcb_is_dir implies reply_is_dir after the check above.
  return !(want_non_dir && reply_is_dir);
}

bool DokanCoreValidateCreateReplyFlags(uint32_t flags, uint32_t reserved0,
                                       bool is_success, int64_t end_of_file,
                                       int64_t allocation_size) {
  if ((flags & ~DOKAN_CORE_CREATE_REPLY_VALID_FLAGS) != 0u || reserved0 != 0u) {
    return false;
  }
  if (!is_success) {
    return true;
  }
  if ((flags & DOKAN_CORE_CREATE_REPLY_HAS_SIZES) != 0u) {
    return end_of_file >= 0 && allocation_size >= 0;
  }
  return end_of_file == 0 && allocation_size == 0;
}

uint32_t DokanCoreValidateCreateGrantedAccess(bool has_granted_access,
                                              uint32_t granted,
                                              uint32_t remaining, uint32_t prev,
                                              bool require_on_max_allowed) {
  const bool has_max_allowed = (remaining & DOKAN_CORE_MAXIMUM_ALLOWED) != 0u;
  if (!has_granted_access) {
    if (granted != 0u || (require_on_max_allowed && has_max_allowed)) {
      return DOKAN_CORE_STATUS_INVALID_PARAMETER;
    }
    return DOKAN_CORE_STATUS_SUCCESS;
  }
  if (!has_max_allowed) {
    return DOKAN_CORE_STATUS_INVALID_PARAMETER;
  }
  const uint32_t allowed =
      DOKAN_CORE_FILE_ALL_ACCESS |
      ((remaining | prev) & DOKAN_CORE_ACCESS_SYSTEM_SECURITY);
  if ((granted & ~allowed) != 0u) {
    return DOKAN_CORE_STATUS_INVALID_PARAMETER;
  }
  const uint32_t required = remaining & ~DOKAN_CORE_MAXIMUM_ALLOWED;
  const uint32_t combined = granted | prev;
  if ((required & ~combined) != 0u || combined == 0u) {
    return DOKAN_CORE_STATUS_ACCESS_DENIED;
  }
  return DOKAN_CORE_STATUS_SUCCESS;
}

bool DokanCoreIsAttributeOnlyAccess(uint32_t access_mask,
                                    bool is_destructive_create) {
  return !is_destructive_create && access_mask != 0u &&
         (access_mask & ~DOKAN_CORE_ATTRIBUTE_ONLY_ACCESS_MASK) == 0u;
}

uint32_t DokanCoreExclusiveOplockOpenCount(uint32_t total_open_or_pending,
                                           uint32_t attr_only_open_or_pending,
                                           bool requester_is_attr_only,
                                           bool is_modern_request) {
  if (!is_modern_request || attr_only_open_or_pending > total_open_or_pending ||
      (requester_is_attr_only && attr_only_open_or_pending == 0u) ||
      (!requester_is_attr_only &&
       attr_only_open_or_pending == total_open_or_pending)) {
    return total_open_or_pending;
  }
  const uint32_t other_attr_only =
      attr_only_open_or_pending - (requester_is_attr_only ? 1u : 0u);
  return total_open_or_pending - other_attr_only;
}
