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

DOKAN_CORE_FS_VAR_STRING_STATUS DokanCorePlanFsVarStringOutput(
    uint32_t buffer_len, uint32_t min_struct_size, uint32_t name_offset,
    uint32_t name_bytes, bool report_full_length_on_overflow,
    bool allow_odd_partial_copy, DOKAN_CORE_FS_VAR_STRING_PLAN *out_plan) {
  if (out_plan == NULL) {
    return DokanCoreFsVarStringInvalid;
  }
  out_plan->copy_bytes = 0u;
  out_plan->declared_length = 0u;
  out_plan->information = 0u;

  if (name_offset > min_struct_size || (name_bytes & 1u) != 0u ||
      name_bytes > UINT32_MAX - name_offset) {
    return DokanCoreFsVarStringInvalid;
  }
  if (buffer_len < min_struct_size) {
    return DokanCoreFsVarStringTooSmall;
  }

  const uint32_t avail = buffer_len - name_offset;
  if (name_bytes <= avail) {
    out_plan->copy_bytes = name_bytes;
    out_plan->declared_length = name_bytes;
    out_plan->information = name_offset + name_bytes;
    return DokanCoreFsVarStringOk;
  }

  const uint32_t copy_bytes =
      allow_odd_partial_copy ? avail : (avail & ~(uint32_t)1u);
  out_plan->copy_bytes = copy_bytes;
  out_plan->declared_length =
      report_full_length_on_overflow ? name_bytes : copy_bytes;
  out_plan->information = name_offset + copy_bytes;
  return DokanCoreFsVarStringOverflow;
}

// Maximum even UTF-16LE byte count representable in a 16-bit UNICODE_STRING
// length (32767 code units = 65534 bytes), matching wire_validate.c and
// path_rules.c while leaving room above dokan/volume.c's MAX_PATH buffer.
static const uint32_t kMaxVolumeLabelBytes = (uint32_t)UINT16_MAX - 1u;

static bool IsValidVolReplyKind(DOKAN_CORE_VOL_REPLY_KIND kind) {
  return kind == DokanCoreVolReplyFixed ||
         kind == DokanCoreVolReplyVolumeInfo ||
         kind == DokanCoreVolReplyAttributeInfo;
}

static DOKAN_CORE_VOL_REPLY_STATUS ValidateVarVolReplyNameLen(
    DOKAN_CORE_VOL_REPLY_KIND kind, bool is_success, uint32_t min_struct_size,
    uint32_t avail_name_bytes, uint32_t name_len,
    bool allow_odd_attr_overflow) {
  const bool is_odd = (name_len & 1u) != 0u;
  if (is_success) {
    if (is_odd || name_len > avail_name_bytes) {
      return DokanCoreVolReplyInvalid;
    }
    return DokanCoreVolReplyOk;
  }
  if (kind == DokanCoreVolReplyVolumeInfo) {
    if (is_odd || name_len > kMaxVolumeLabelBytes ||
        name_len > UINT32_MAX - min_struct_size) {
      return DokanCoreVolReplyInvalid;
    }
    return DokanCoreVolReplyOk;
  }
  if (name_len > avail_name_bytes || (is_odd && !allow_odd_attr_overflow)) {
    return DokanCoreVolReplyInvalid;
  }
  return DokanCoreVolReplyOk;
}

DOKAN_CORE_VOL_REPLY_STATUS DokanCoreValidateQueryVolumeReply(
    DOKAN_CORE_VOL_REPLY_KIND kind, bool is_success, bool is_buffer_overflow,
    uint32_t caller_buffer_len, uint32_t written_len, uint32_t min_struct_size,
    uint32_t min_header_bytes, bool has_name_len, uint32_t name_len,
    bool allow_odd_attr_overflow) {
  if ((is_success && is_buffer_overflow) || !IsValidVolReplyKind(kind) ||
      min_header_bytes > min_struct_size) {
    return DokanCoreVolReplyInvalid;
  }
  if (!is_success && !is_buffer_overflow) {
    return DokanCoreVolReplyNoOutput;
  }
  if (written_len > caller_buffer_len) {
    return DokanCoreVolReplyInvalid;
  }
  if (is_buffer_overflow && written_len == 0u &&
      caller_buffer_len < min_struct_size) {
    return DokanCoreVolReplyNoOutput;
  }
  if (kind == DokanCoreVolReplyFixed) {
    if (is_buffer_overflow || written_len != min_struct_size) {
      return DokanCoreVolReplyInvalid;
    }
    return DokanCoreVolReplyOk;
  }
  if (written_len < min_header_bytes || !has_name_len) {
    return DokanCoreVolReplyInvalid;
  }
  return ValidateVarVolReplyNameLen(kind, is_success, min_struct_size,
                                    written_len - min_header_bytes, name_len,
                                    allow_odd_attr_overflow);
}
