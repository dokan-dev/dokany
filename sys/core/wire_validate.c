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

bool DokanCoreValidateReplyFrame(uint32_t struct_size, uint32_t min_header_size,
                                 uint32_t remaining_bytes,
                                 uint32_t *out_advance) {
  if (out_advance == NULL) {
    return false;
  }
  *out_advance = 0;
  if (struct_size < min_header_size || struct_size > UINT32_MAX - 7u ||
      struct_size > remaining_bytes) {
    return false;
  }
  if (struct_size == remaining_bytes) {
    *out_advance = struct_size;
    return true;
  }
  uint32_t aligned = (struct_size + 7u) & ~7u;
  if (aligned > remaining_bytes) {
    return false;
  }
  *out_advance = aligned;
  return true;
}

DOKAN_CORE_REPLY_STEP_STATUS DokanCoreStepReplyBatch(
    uint32_t buffer_length, uint32_t offset, uint32_t min_header_size,
    uint32_t struct_size, uint64_t serial_number, uint64_t last_serial_number,
    bool allow_batching, bool allow_zero_sentinel, uint32_t *out_next_offset) {
  if (out_next_offset == NULL) {
    return DokanCoreReplyStepInvalidArg;
  }
  *out_next_offset = offset;
  if (min_header_size == 0u) {
    return DokanCoreReplyStepInvalidArg;
  }
  if (offset >= buffer_length) {
    return DokanCoreReplyStepTruncated;
  }
  const uint32_t remaining = buffer_length - offset;
  if (remaining < min_header_size) {
    return DokanCoreReplyStepTruncated;
  }
  uint32_t advance = 0u;
  if (!DokanCoreValidateReplyFrame(struct_size, min_header_size, remaining,
                                   &advance)) {
    return DokanCoreReplyStepInvalidSize;
  }
  if (advance < remaining) {
    if (!allow_batching) {
      return DokanCoreReplyStepBatchDisabled;
    }
    if (remaining - advance < min_header_size) {
      return DokanCoreReplyStepTruncated;
    }
  }
  if (serial_number == 0u) {
    if (!allow_zero_sentinel || offset != 0u || struct_size != buffer_length) {
      return DokanCoreReplyStepInvalidSerial;
    }
  } else if (serial_number <= last_serial_number) {
    return DokanCoreReplyStepInvalidSerial;
  }
  *out_next_offset = offset + advance;
  return DokanCoreReplyStepOk;
}

bool DokanCoreValidateEventInfoReserved(
    uint32_t flags, uint32_t valid_flags, uint32_t reserved0, uint32_t meta_off,
    uint32_t meta_bytes,
    const uint64_t reserved6[DOKAN_CORE_EVENT_INFO_RESERVED_COUNT]) {
  const uint32_t kPullModeMask =
      DOKAN_CORE_EVENT_INFO_NONBLOCKING | DOKAN_CORE_EVENT_INFO_NO_PULL;
  if (reserved6 == NULL || (flags & ~valid_flags) != 0u ||
      (flags & kPullModeMask) == kPullModeMask || reserved0 != 0u ||
      meta_off != 0u || meta_bytes != 0u) {
    return false;
  }
  for (uint32_t i = 0u; i < DOKAN_CORE_EVENT_INFO_RESERVED_COUNT; ++i) {
    if (reserved6[i] != 0ULL) {
      return false;
    }
  }
  return true;
}

bool DokanCoreValidateReplyPayload(uint32_t struct_size, uint32_t buffer_offset,
                                   uint32_t buffer_length) {
  if (struct_size < buffer_offset) {
    return false;
  }
  return buffer_length <= struct_size - buffer_offset;
}

bool DokanCoreValidateTrailingSlice(uint32_t header_size, uint32_t total_bytes,
                                    uint32_t offset, uint32_t length,
                                    uint32_t max_length) {
  if (header_size > total_bytes) {
    return false;
  }
  if (length == 0) {
    return offset == 0;
  }
  return length <= max_length && offset >= header_size &&
         offset <= total_bytes && length <= total_bytes - offset;
}

bool DokanCoreSlicesOverlap(uint32_t offset_a, uint32_t length_a,
                            uint32_t offset_b, uint32_t length_b) {
  if (length_a == 0u || length_b == 0u) {
    return false;
  }
  if (offset_a <= offset_b) {
    return (offset_b - offset_a) < length_a;
  }
  return (offset_a - offset_b) < length_b;
}

DOKAN_CORE_EVENT_START_STATUS DokanCoreValidateEventStartHeader(
    const uint8_t *raw, uint32_t in_len,
    const DOKAN_CORE_EVENT_START_PARAMS *params,
    DOKAN_CORE_EVENT_START_CHECK *out) {
  if (out != NULL) {
    static const DOKAN_CORE_EVENT_START_CHECK kZeroCheck = {0};
    *out = kZeroCheck;
  }
  if (raw == NULL || params == NULL || out == NULL) {
    return DokanCoreEventStartInvalidArg;
  }
  if (params->v3_0_size == 0u || (params->v3_0_size & 7u) != 0u ||
      params->known_size < params->v3_0_size ||
      (params->known_size & 7u) != 0u) {
    return DokanCoreEventStartInvalidArg;
  }
  if (in_len < params->v3_0_size || params->struct_size < params->v3_0_size ||
      params->struct_size > in_len || (params->struct_size & 7u) != 0u) {
    return DokanCoreEventStartInvalidStructSize;
  }

  out->copy_size = params->struct_size > params->known_size
                       ? params->known_size
                       : params->struct_size;
  for (uint32_t i = params->known_size; i < params->struct_size; ++i) {
    if (raw[i] != 0u) {
      out->has_nonzero_tail = true;
      break;
    }
  }

  const uint64_t std_mask = ~DOKAN_CORE_PRIVATE_MASK;
  const uint64_t std_flags = params->flags & std_mask;
  const uint64_t valid_std_flags = params->valid_std_flags & std_mask;
  const uint64_t std_req = params->requested_features & std_mask;
  const uint64_t std_need = params->required_features & std_mask;
  const uint64_t std_supported = params->supported_features & std_mask;

  out->std_flags = std_flags;
  out->std_requested_features = std_req;
  out->std_required_features = std_need;
  out->has_unknown_flags = (std_flags & ~valid_std_flags) != 0ULL;
  out->required_not_requested = (std_need & ~std_req) != 0ULL;
  out->has_unsupported_feature = (std_need & ~std_supported) != 0ULL;

  if (out->has_nonzero_tail) {
    return DokanCoreEventStartNonZeroTail;
  }
  if (out->has_unknown_flags) {
    return DokanCoreEventStartUnknownFlags;
  }
  if (out->required_not_requested) {
    return DokanCoreEventStartRequiredNotRequested;
  }
  if (out->has_unsupported_feature) {
    return DokanCoreEventStartUnsupportedFeature;
  }
  out->active_features = std_req & std_supported;
  return DokanCoreEventStartOk;
}

static bool IsPowerOfTwoInRangeU32(uint32_t value, uint32_t min_value,
                                   uint32_t max_value) {
  return value >= min_value && value <= max_value &&
         (value & (value - 1u)) == 0u;
}

bool DokanCoreResolveMountGeometry(uint32_t in_sector, uint32_t in_alloc,
                                   uint32_t *out_sector, uint32_t *out_alloc) {
  if (out_sector != NULL) {
    *out_sector = 0u;
  }
  if (out_alloc != NULL) {
    *out_alloc = 0u;
  }
  if (out_sector == NULL || out_alloc == NULL) {
    return false;
  }
  const uint32_t sector =
      (in_sector == 0u) ? DOKAN_CORE_MIN_SECTOR_SIZE : in_sector;
  if (!IsPowerOfTwoInRangeU32(sector, DOKAN_CORE_MIN_SECTOR_SIZE,
                              DOKAN_CORE_MAX_SECTOR_SIZE)) {
    return false;
  }
  const uint32_t alloc = (in_alloc == 0u) ? sector : in_alloc;
  if (!IsPowerOfTwoInRangeU32(alloc, DOKAN_CORE_MIN_ALLOCATION_UNIT_SIZE,
                              DOKAN_CORE_MAX_ALLOCATION_UNIT_SIZE) ||
      alloc < sector) {
    return false;
  }
  *out_sector = sector;
  *out_alloc = alloc;
  return true;
}

bool DokanCoreCalcEventInfoLength(uint32_t min_struct_size,
                                  uint32_t buffer_offset, uint32_t buffer_size,
                                  uint32_t *out_length) {
  if (out_length == NULL) {
    return false;
  }
  *out_length = 0;
  if (min_struct_size < buffer_offset ||
      buffer_size > UINT32_MAX - buffer_offset) {
    return false;
  }
  uint32_t total = buffer_offset + buffer_size;
  *out_length = total > min_struct_size ? total : min_struct_size;
  return true;
}

static uint16_t ReadLeU16(const uint8_t *p) {
  return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8u));
}

static uint32_t ReadLeU32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) | ((uint32_t)p[2] << 16u) |
         ((uint32_t)p[3] << 24u);
}

bool DokanCoreCalcMountPointReparseSize(
    uint32_t target_bytes, uint32_t path_buffer_offset,
    uint32_t reparse_header_size, uint32_t max_reparse_bytes,
    uint32_t *out_total_bytes, uint16_t *out_reparse_data_length,
    uint16_t *out_subst_bytes, uint16_t *out_print_offset) {
  if (out_total_bytes != NULL) {
    *out_total_bytes = 0;
  }
  if (out_reparse_data_length != NULL) {
    *out_reparse_data_length = 0;
  }
  if (out_subst_bytes != NULL) {
    *out_subst_bytes = 0;
  }
  if (out_print_offset != NULL) {
    *out_print_offset = 0;
  }
  if (out_total_bytes == NULL || out_reparse_data_length == NULL ||
      out_subst_bytes == NULL || out_print_offset == NULL) {
    return false;
  }
  if (path_buffer_offset < reparse_header_size ||
      max_reparse_bytes < path_buffer_offset || target_bytes == 0 ||
      (target_bytes & 1u) != 0) {
    return false;
  }
  // SubstituteName appends L'\\' (2 bytes) and PrintNameOffset adds the NUL
  // terminator (2 more bytes); both must fit in uint16_t.
  if (target_bytes > (uint32_t)UINT16_MAX - 4u) {
    return false;
  }
  uint32_t subst_bytes = target_bytes + 2u;
  uint32_t print_offset = subst_bytes + 2u;
  // Empty PrintName still carries a 2-byte NUL terminator.
  uint32_t path_tail_bytes = print_offset + 2u;
  if (path_tail_bytes > max_reparse_bytes - path_buffer_offset) {
    return false;
  }
  uint32_t total_bytes = path_buffer_offset + path_tail_bytes;
  uint32_t reparse_data_length = total_bytes - reparse_header_size;
  if (reparse_data_length > (uint32_t)UINT16_MAX) {
    return false;
  }
  *out_total_bytes = total_bytes;
  *out_reparse_data_length = (uint16_t)reparse_data_length;
  *out_subst_bytes = (uint16_t)subst_bytes;
  *out_print_offset = (uint16_t)print_offset;
  return true;
}

bool DokanCoreParseMountPointReparseTarget(
    const uint8_t *buf, uint32_t buf_bytes, uint32_t path_buffer_offset,
    uint32_t reparse_header_size, uint32_t expected_tag,
    uint32_t *out_subst_offset, uint32_t *out_subst_bytes) {
  if (out_subst_offset != NULL) {
    *out_subst_offset = 0;
  }
  if (out_subst_bytes != NULL) {
    *out_subst_bytes = 0;
  }
  if (buf == NULL || out_subst_offset == NULL || out_subst_bytes == NULL) {
    return false;
  }
  if (reparse_header_size < 8u || reparse_header_size > UINT32_MAX - 8u ||
      path_buffer_offset < reparse_header_size + 8u ||
      buf_bytes < path_buffer_offset) {
    return false;
  }
  uint32_t tag = ReadLeU32(buf);
  if (tag != expected_tag) {
    return false;
  }
  uint32_t reparse_data_length = (uint32_t)ReadLeU16(buf + 4u);
  if (reparse_data_length > buf_bytes - reparse_header_size) {
    return false;
  }
  uint32_t total_valid_bytes = reparse_header_size + reparse_data_length;
  if (total_valid_bytes < path_buffer_offset) {
    return false;
  }
  uint32_t path_buf_bytes = total_valid_bytes - path_buffer_offset;
  uint32_t subst_rel_offset = (uint32_t)ReadLeU16(buf + reparse_header_size);
  uint32_t subst_len = (uint32_t)ReadLeU16(buf + reparse_header_size + 2u);
  if (subst_len == 0 || (subst_len & 1u) != 0 || (subst_rel_offset & 1u) != 0) {
    return false;
  }
  if (subst_rel_offset > path_buf_bytes ||
      subst_len > path_buf_bytes - subst_rel_offset) {
    return false;
  }
  *out_subst_offset = path_buffer_offset + subst_rel_offset;
  *out_subst_bytes = subst_len;
  return true;
}

bool DokanCoreValidateMountDevName(uint32_t buffer_len, uint32_t name_offset,
                                   uint16_t name_length) {
  if (buffer_len < name_offset || (name_length & 1u) != 0) {
    return false;
  }
  return (uint32_t)name_length <= buffer_len - name_offset;
}

bool DokanCoreValidateQueryPathRequest(uint32_t buffer_len,
                                       uint32_t path_offset,
                                       uint32_t path_length_bytes) {
  if (path_length_bytes > (uint32_t)UINT16_MAX - 1u) {
    return false;
  }
  return DokanCoreValidateMountDevName(buffer_len, path_offset,
                                       (uint16_t)path_length_bytes);
}

bool DokanCoreValidateCountedUtf16LE(const uint8_t *bytes, uint32_t length,
                                     bool allow_empty) {
  if (length == 0u) {
    return allow_empty;
  }
  if (bytes == NULL || (length & 1u) != 0u) {
    return false;
  }
  const uint32_t pair_count = length / 2u;
  for (uint32_t i = 0u; i < pair_count; ++i) {
    if (bytes[i * 2u] == 0u && bytes[i * 2u + 1u] == 0u) {
      return false;
    }
  }
  return true;
}

bool DokanCoreValidateEntryNameUtf16LE(const uint8_t *bytes, uint32_t byte_len,
                                       bool allow_colon) {
  if (byte_len == 0u) {
    return true;
  }
  if (bytes == NULL || (byte_len & 1u) != 0u) {
    return false;
  }
  const uint32_t unit_count = byte_len / 2u;
  for (uint32_t i = 0u; i < unit_count; ++i) {
    const uint16_t ch = ReadLeU16(bytes + (size_t)i * 2u);
    if (ch == 0x0000u || ch == 0x005Cu || ch == 0x002Fu ||
        (!allow_colon && ch == 0x003Au)) {
      return false;
    }
  }
  return true;
}

bool DokanCoreAlignEventContextLength(uint32_t raw_length,
                                      uint32_t min_header_size,
                                      uint32_t max_driver_overhead,
                                      uint32_t *out_aligned_length) {
  if (out_aligned_length == NULL) {
    return false;
  }
  *out_aligned_length = 0u;
  if (min_header_size == 0u || raw_length < min_header_size ||
      raw_length > UINT32_MAX - 7u) {
    return false;
  }
  const uint32_t aligned = (raw_length + 7u) & ~7u;
  if (aligned > UINT32_MAX - max_driver_overhead) {
    return false;
  }
  *out_aligned_length = aligned;
  return true;
}

bool DokanCoreStepEventContextBatch(size_t remaining_bytes,
                                    uint32_t frame_length,
                                    uint32_t min_header_size,
                                    size_t *out_advance) {
  if (out_advance == NULL) {
    return false;
  }
  *out_advance = 0u;
  if (min_header_size == 0u || remaining_bytes < (size_t)min_header_size) {
    return false;
  }
  if (frame_length < min_header_size ||
      (size_t)frame_length > remaining_bytes || (frame_length & 7u) != 0u) {
    return false;
  }
  *out_advance = (size_t)frame_length;
  return true;
}

static bool AlignUpU32(uint32_t value, uint32_t align, uint32_t *out_aligned) {
  const uint32_t mask = align - 1u;
  if (value > UINT32_MAX - mask) {
    return false;
  }
  *out_aligned = (value + mask) & ~mask;
  return true;
}

static bool CheckedAddU32(uint32_t a, uint32_t b, uint32_t *out_sum) {
  if (b > UINT32_MAX - a) {
    return false;
  }
  *out_sum = a + b;
  return true;
}

static bool PlanIntermediateUnicodeSlot(uint32_t str_len, uint32_t header_size,
                                        uint32_t struct_size,
                                        uint32_t slot_align,
                                        uint32_t *out_slot_size,
                                        uint16_t *out_max_len) {
  if ((str_len & 1u) != 0u) {
    return false;
  }
  if (str_len == 0u) {
    *out_slot_size = 0u;
    *out_max_len = 0u;
    return true;
  }
  uint32_t with_nul = 0u;
  uint32_t raw_slot = 0u;
  if (!CheckedAddU32(str_len, 2u, &with_nul) ||
      !CheckedAddU32(struct_size, with_nul, &raw_slot)) {
    return false;
  }
  uint32_t aligned_slot = 0u;
  if (!AlignUpU32(raw_slot, slot_align, &aligned_slot)) {
    return false;
  }
  const uint32_t max_len = aligned_slot - header_size;
  if (max_len > (uint32_t)UINT16_MAX) {
    return false;
  }
  *out_slot_size = aligned_slot;
  *out_max_len = (uint16_t)max_len;
  return true;
}

bool DokanCorePlanCreateEvent(uint32_t base_event_size,
                              uint32_t intermediate_header_size,
                              uint32_t intermediate_struct_size,
                              uint32_t slot_align, uint32_t sd_len,
                              uint32_t obj_name_len, uint32_t obj_type_len,
                              uint32_t file_name_len, uint32_t max_frame_size,
                              DOKAN_CORE_CREATE_EVENT_LAYOUT *out_layout) {
  if (out_layout == NULL) {
    return false;
  }
  static const DOKAN_CORE_CREATE_EVENT_LAYOUT kZeroLayout = {0};
  *out_layout = kZeroLayout;

  if ((slot_align != 4u && slot_align != 8u) || base_event_size == 0u ||
      intermediate_header_size == 0u ||
      intermediate_header_size > UINT32_MAX - 2u ||
      intermediate_struct_size < intermediate_header_size + 2u ||
      (file_name_len & 1u) != 0u) {
    return false;
  }

  uint32_t aligned_base = 0u;
  if (!AlignUpU32(base_event_size, slot_align, &aligned_base)) {
    return false;
  }

  uint32_t sd_slot = 0u;
  if (sd_len > 0u && !AlignUpU32(sd_len, slot_align, &sd_slot)) {
    return false;
  }

  uint32_t obj_name_slot = 0u;
  uint16_t obj_name_max_len = 0u;
  if (!PlanIntermediateUnicodeSlot(obj_name_len, intermediate_header_size,
                                   intermediate_struct_size, slot_align,
                                   &obj_name_slot, &obj_name_max_len)) {
    return false;
  }

  uint32_t obj_type_slot = 0u;
  uint16_t obj_type_max_len = 0u;
  if (!PlanIntermediateUnicodeSlot(obj_type_len, intermediate_header_size,
                                   intermediate_struct_size, slot_align,
                                   &obj_type_slot, &obj_type_max_len)) {
    return false;
  }

  uint32_t obj_name_abs = 0u;
  uint32_t obj_type_abs = 0u;
  uint32_t file_name_abs = 0u;
  uint32_t file_name_with_nul = 0u;
  uint32_t raw_total = 0u;
  uint32_t aligned_total = 0u;
  if (file_name_len > 0u &&
      !CheckedAddU32(file_name_len, 2u, &file_name_with_nul)) {
    return false;
  }
  if (!CheckedAddU32(aligned_base, sd_slot, &obj_name_abs) ||
      !CheckedAddU32(obj_name_abs, obj_name_slot, &obj_type_abs) ||
      !CheckedAddU32(obj_type_abs, obj_type_slot, &file_name_abs) ||
      !CheckedAddU32(file_name_abs, file_name_with_nul, &raw_total) ||
      !DokanCoreAlignEventContextLength(raw_total, base_event_size, 0u,
                                        &aligned_total) ||
      aligned_total > max_frame_size) {
    return false;
  }

  out_layout->aligned_base_size = aligned_base;
  out_layout->sd_slot_size = sd_slot;
  out_layout->obj_name_slot_size = obj_name_slot;
  out_layout->obj_type_slot_size = obj_type_slot;
  out_layout->sd_offset = (sd_slot > 0u) ? aligned_base : 0u;
  out_layout->obj_name_offset = (obj_name_slot > 0u) ? obj_name_abs : 0u;
  out_layout->obj_type_offset = (obj_type_slot > 0u) ? obj_type_abs : 0u;
  out_layout->file_name_offset = (file_name_len > 0u) ? file_name_abs : 0u;
  out_layout->obj_name_max_len = obj_name_max_len;
  out_layout->obj_type_max_len = obj_type_max_len;
  out_layout->raw_event_length = raw_total;
  out_layout->aligned_event_length = aligned_total;
  return true;
}

// Maximum even UTF-16LE byte count representable in a 16-bit UNICODE_STRING
// length (32767 code units = 65534 bytes), matching dokan_dir_list.c.
static const uint32_t kMaxDirEntryNameBytes = (uint32_t)UINT16_MAX - 1u;

static bool IsValidDirEntryGeometry(uint32_t name_length_offset,
                                    uint32_t name_offset,
                                    uint32_t entry_alignment) {
  if (entry_alignment == 0u ||
      (entry_alignment & (entry_alignment - 1u)) != 0u) {
    return false;
  }
  // NextEntryOffset occupies [0, 4) and FileNameLength occupies
  // [name_length_offset, name_length_offset + 4), both before name_offset.
  if (name_length_offset < 4u || name_offset < 8u ||
      name_length_offset > name_offset - 4u) {
    return false;
  }
  return true;
}

bool DokanCoreValidateDirEntryChain(const uint8_t *buf, uint32_t buf_bytes,
                                    uint32_t name_length_offset,
                                    uint32_t name_offset,
                                    uint32_t entry_alignment,
                                    bool allow_truncated_single_entry,
                                    bool allow_colon) {
  if (buf == NULL || !IsValidDirEntryGeometry(name_length_offset, name_offset,
                                              entry_alignment)) {
    return false;
  }

  const uint32_t align_mask = entry_alignment - 1u;
  uint32_t pos = 0u;
  for (;;) {
    const uint32_t remaining = buf_bytes - pos;
    if (remaining < name_offset) {
      return false;
    }
    // Use byte-wise ReadLeU32 rather than memcpy: sys/core forbids <string.h>,
    // and byte-wise loads stay strictly UBSan-safe for unaligned buffers.
    const uint8_t *entry = buf + pos;
    const uint32_t next_entry_offset = ReadLeU32(entry);
    const uint32_t file_name_length = ReadLeU32(entry + name_length_offset);
    if (file_name_length == 0u || (file_name_length & 1u) != 0u ||
        file_name_length > kMaxDirEntryNameBytes) {
      return false;
    }

    if (next_entry_offset == 0u) {
      const uint32_t avail_name_bytes = remaining - name_offset;
      if (file_name_length <= avail_name_bytes) {
        return DokanCoreValidateEntryNameUtf16LE(entry + name_offset,
                                                 file_name_length, allow_colon);
      }
      if (!allow_truncated_single_entry) {
        return false;
      }
      // Non-zero NextEntryOffset is rejected below when
      // allow_truncated_single_entry is true, so this truncated-entry return is
      // reachable only at pos == 0. Odd avail_name_bytes is allowed because
      // NTFS fills every remaining byte of an odd-length buffer on
      // STATUS_BUFFER_OVERFLOW ([MS-FSA] 2.1.5.6.3); check every complete
      // UTF-16LE code unit in the truncated prefix (a lone trailing low byte
      // cannot be classified without its high byte).
      return DokanCoreValidateEntryNameUtf16LE(
          entry + name_offset, avail_name_bytes & ~1u, allow_colon);
    }

    if (allow_truncated_single_entry || next_entry_offset < name_offset ||
        (next_entry_offset & align_mask) != 0u ||
        next_entry_offset > remaining ||
        file_name_length > next_entry_offset - name_offset ||
        !DokanCoreValidateEntryNameUtf16LE(entry + name_offset,
                                           file_name_length, allow_colon)) {
      return false;
    }
    pos += next_entry_offset;
  }
}
