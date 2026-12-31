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

#include "path_rules.h"

static const uint16_t kDosDevicesPrefix[] = {
    '\\', 'D', 'o', 's', 'D', 'e', 'v', 'i', 'c', 'e', 's', '\\',
};

static const size_t kDosDevicesPrefixBytes = sizeof(kDosDevicesPrefix);
static const size_t kDosDevicesPrefixChars =
    sizeof(kDosDevicesPrefix) / sizeof(kDosDevicesPrefix[0]);

_Static_assert(sizeof(kDosDevicesPrefix) / sizeof(kDosDevicesPrefix[0]) ==
                   DOKAN_CORE_DOS_DEVICES_PREFIX_CHARS,
               "kDosDevicesPrefix length drift");
_Static_assert((DOKAN_CORE_MAX_NUL_TERM_UTF16_CHARS + 1u) * sizeof(uint16_t) ==
                   UINT16_MAX - 1u,
               "DOKAN_CORE_MAX_NUL_TERM_UTF16_CHARS must fit NUL in uint16_t");

bool DokanCoreStartsWithUtf16(const uint16_t *str, size_t str_bytes,
                              const uint16_t *prefix, size_t prefix_bytes) {
  if ((str_bytes % sizeof(uint16_t)) != 0 ||
      (prefix_bytes % sizeof(uint16_t)) != 0) {
    return false;
  }
  if (prefix_bytes == 0) {
    return true;
  }
  if (prefix == NULL || str == NULL || prefix_bytes > str_bytes) {
    return false;
  }
  const size_t prefix_chars = prefix_bytes / sizeof(uint16_t);
  for (size_t i = 0; i < prefix_chars; ++i) {
    if (str[i] != prefix[i]) {
      return false;
    }
  }
  return true;
}

bool DokanCoreIsMountPointDriveLetter(const uint16_t *mount_point,
                                      size_t byte_len) {
  if (mount_point == NULL || (byte_len % sizeof(uint16_t)) != 0) {
    return false;
  }
  const size_t colon_index = kDosDevicesPrefixChars + 1u;
  const size_t drive_letter_bytes =
      (kDosDevicesPrefixChars + 2u) * sizeof(uint16_t);
  const bool non_terminated = (byte_len == drive_letter_bytes);
  const bool null_terminated =
      (byte_len == drive_letter_bytes + sizeof(uint16_t)) &&
      (mount_point[colon_index + 1u] == 0u);
  if (!non_terminated && !null_terminated) {
    return false;
  }
  return DokanCoreStartsWithUtf16(mount_point, byte_len, kDosDevicesPrefix,
                                  kDosDevicesPrefixBytes) &&
         mount_point[colon_index] == (uint16_t)':';
}

static bool IsAsciiAlpha(uint16_t ch) {
  return (ch >= (uint16_t)'A' && ch <= (uint16_t)'Z') ||
         (ch >= (uint16_t)'a' && ch <= (uint16_t)'z');
}

static uint16_t ToUpperAscii(uint16_t ch) {
  if (ch >= (uint16_t)'a' && ch <= (uint16_t)'z') {
    return (uint16_t)(ch - (uint16_t)'a' + (uint16_t)'A');
  }
  return ch;
}

static bool IsStrictDirectoryMountSyntax(const uint16_t *raw_units,
                                         size_t raw_chars) {
  if (raw_chars < 4u || !IsAsciiAlpha(raw_units[0]) ||
      raw_units[1] != (uint16_t)':' || raw_units[2] != (uint16_t)'\\') {
    return false;
  }
  bool has_non_sep = false;
  size_t seg_start = 3u;
  for (size_t i = 3u; i <= raw_chars; ++i) {
    bool at_sep = (i == raw_chars) || (raw_units[i] == (uint16_t)'\\') ||
                  (raw_units[i] == (uint16_t)'/');
    if (!at_sep) {
      has_non_sep = true;
      continue;
    }
    size_t seg_len = i - seg_start;
    if (seg_len == 2u && raw_units[seg_start] == (uint16_t)'.' &&
        raw_units[seg_start + 1u] == (uint16_t)'.') {
      return false;
    }
    seg_start = i + 1u;
  }
  return has_non_sep;
}

static bool HasEmbeddedNul(const uint16_t *str, size_t chars) {
  for (size_t i = 0u; i < chars; ++i) {
    if (str[i] == 0u) {
      return true;
    }
  }
  return false;
}

static bool IsDriveLetterMountSyntax(const uint16_t *raw_units,
                                     size_t raw_chars) {
  return IsAsciiAlpha(raw_units[0]) &&
         (raw_chars < 2u || raw_units[1] == (uint16_t)':') &&
         (raw_chars < 3u || raw_units[2] == (uint16_t)'\\');
}

bool DokanCorePlanNormalizeMountPoint(const uint16_t *raw_units,
                                      size_t raw_bytes, bool allow_empty,
                                      bool strict_dir_syntax, size_t *out_units,
                                      bool *out_is_drive_letter) {
  if (out_units != NULL) {
    *out_units = 0u;
  }
  if (out_is_drive_letter != NULL) {
    *out_is_drive_letter = false;
  }
  if (out_units == NULL || (raw_bytes % sizeof(uint16_t)) != 0u) {
    return false;
  }
  if (raw_bytes == 0u) {
    return allow_empty;
  }
  if (raw_units == NULL) {
    return false;
  }

  const size_t raw_chars = raw_bytes / sizeof(uint16_t);
  // Bound before scanning raw_units so overflow-sized lengths fail in O(1).
  if (raw_chars > DOKAN_CORE_MAX_RAW_MOUNT_POINT_CHARS ||
      HasEmbeddedNul(raw_units, raw_chars)) {
    return false;
  }

  if (raw_chars < 4u) {
    if (!IsDriveLetterMountSyntax(raw_units, raw_chars)) {
      return false;
    }
    *out_units = kDosDevicesPrefixChars + 2u;
    if (out_is_drive_letter != NULL) {
      *out_is_drive_letter = true;
    }
    return true;
  }

  if (strict_dir_syntax &&
      !IsStrictDirectoryMountSyntax(raw_units, raw_chars)) {
    return false;
  }
  *out_units = kDosDevicesPrefixChars + raw_chars;
  return true;
}

bool DokanCoreNormalizeMountPoint(const uint16_t *raw_units, size_t raw_bytes,
                                  bool allow_empty, bool strict_dir_syntax,
                                  uint16_t *dest_units,
                                  size_t dest_capacity_units, size_t *out_units,
                                  bool *out_is_drive_letter) {
  if (out_units != NULL) {
    *out_units = 0u;
  }
  if (out_is_drive_letter != NULL) {
    *out_is_drive_letter = false;
  }
  if (dest_units == NULL || dest_capacity_units == 0u) {
    return false;
  }
  dest_units[0] = 0u;

  size_t needed_units = 0u;
  bool is_drive = false;
  if (!DokanCorePlanNormalizeMountPoint(raw_units, raw_bytes, allow_empty,
                                        strict_dir_syntax, &needed_units,
                                        &is_drive) ||
      needed_units >= dest_capacity_units) {
    return false;
  }

  if (needed_units > 0u) {
    for (size_t i = 0u; i < kDosDevicesPrefixChars; ++i) {
      dest_units[i] = kDosDevicesPrefix[i];
    }
    if (is_drive) {
      dest_units[kDosDevicesPrefixChars] = ToUpperAscii(raw_units[0]);
      dest_units[kDosDevicesPrefixChars + 1u] = (uint16_t)':';
    } else {
      const size_t raw_chars = raw_bytes / sizeof(uint16_t);
      for (size_t i = 0u; i < raw_chars; ++i) {
        dest_units[kDosDevicesPrefixChars + i] = raw_units[i];
      }
    }
    dest_units[needed_units] = 0u;
  }

  if (out_units != NULL) {
    *out_units = needed_units;
  }
  if (out_is_drive_letter != NULL) {
    *out_is_drive_letter = is_drive;
  }
  return true;
}

int32_t DokanCoreSearchUtf16Char(const uint16_t *str, size_t byte_len,
                                 uint16_t target) {
  if (str == NULL) {
    return -1;
  }
  size_t char_count = byte_len / sizeof(uint16_t);
  if (char_count > (size_t)INT32_MAX) {
    char_count = (size_t)INT32_MAX;
  }
  for (size_t i = 0; i < char_count; ++i) {
    if (str[i] == target) {
      return (int32_t)i;
    }
  }
  return -1;
}

size_t DokanCoreEffectiveUncChars(const uint16_t *unc, size_t unc_chars) {
  if (unc == NULL || unc_chars == 0u) {
    return 0u;
  }
  while (unc_chars > 0u && unc[unc_chars - 1u] == (uint16_t)'\\') {
    --unc_chars;
  }
  return unc_chars;
}

bool DokanCoreHasUncBoundary(const uint16_t *path, size_t path_chars,
                             const uint16_t *prefix, size_t prefix_chars) {
  if (path == NULL || prefix == NULL || prefix_chars == 0u ||
      path_chars < prefix_chars) {
    return false;
  }
  if (path_chars == prefix_chars) {
    return true;
  }
  return prefix[prefix_chars - 1u] == (uint16_t)'\\' ||
         path[prefix_chars] == (uint16_t)'\\';
}

size_t DokanCoreFindUncServerPrefixChars(const uint16_t *unc,
                                         size_t unc_chars) {
  if (unc == NULL || unc_chars < 3u || unc[0] != (uint16_t)'\\') {
    return 0u;
  }
  size_t i = 1u;
  while (i < unc_chars && unc[i] != (uint16_t)'\\') {
    ++i;
  }
  if (i == 1u || i == unc_chars) {
    return 0u;
  }
  return i;
}

size_t DokanCoreUncStripLengthChars(const uint16_t *path, size_t path_chars,
                                    const uint16_t *unc, size_t unc_chars) {
  const size_t effective = DokanCoreEffectiveUncChars(unc, unc_chars);
  if (!DokanCoreHasUncBoundary(path, path_chars, unc, effective)) {
    return 0u;
  }
  return effective;
}

// Maximum even byte length representable in a Windows UNICODE_STRING.Length
// (32767 UTF-16 code units = 65534 bytes = 0xFFFE).
static const size_t kMaxUtf16PathBytes = (size_t)UINT16_MAX - 1u;

bool DokanCorePlanRelativeName(const uint16_t *base, size_t base_bytes,
                               const uint16_t *leaf, size_t leaf_bytes,
                               bool *insert_separator, size_t *joined_bytes) {
  if (insert_separator != NULL) {
    *insert_separator = false;
  }
  if (joined_bytes != NULL) {
    *joined_bytes = 0u;
  }
  if (insert_separator == NULL || joined_bytes == NULL) {
    return false;
  }
  if ((base_bytes % sizeof(uint16_t)) != 0u ||
      (leaf_bytes % sizeof(uint16_t)) != 0u) {
    return false;
  }
  if (base == NULL || base_bytes == 0u) {
    return false;
  }
  if (leaf_bytes > 0u && leaf == NULL) {
    return false;
  }
  if (leaf_bytes > 0u && leaf[0] == (uint16_t)'\\') {
    return false;
  }
  if (base_bytes > kMaxUtf16PathBytes ||
      leaf_bytes > kMaxUtf16PathBytes - base_bytes) {
    return false;
  }

  const size_t base_chars = base_bytes / sizeof(uint16_t);
  const bool need_sep = (leaf_bytes > 0u) && (leaf[0] != (uint16_t)':') &&
                        (base[base_chars - 1u] != (uint16_t)'\\');
  const size_t sep_bytes = need_sep ? sizeof(uint16_t) : 0u;
  const size_t sum_bytes = base_bytes + leaf_bytes;
  if (sep_bytes > kMaxUtf16PathBytes - sum_bytes) {
    return false;
  }

  *insert_separator = need_sep;
  *joined_bytes = sum_bytes + sep_bytes;
  return true;
}

bool DokanCoreValidateCreatePath(const uint16_t *path, size_t path_bytes) {
  if (path == NULL || path_bytes == 0u ||
      (path_bytes % sizeof(uint16_t)) != 0u ||
      path_bytes > kMaxUtf16PathBytes) {
    return false;
  }
  const size_t chars = path_bytes / sizeof(uint16_t);
  for (size_t i = 0u; i < chars; ++i) {
    if (path[i] == 0u) {
      return false;
    }
    if (path[i] == (uint16_t)'\\' && i > 0u && path[i - 1u] == (uint16_t)'\\') {
      return false;
    }
  }
  return true;
}

static bool IsDollarDataSuffix(const uint16_t *units, size_t count) {
  return count == 5u && units[0] == (uint16_t)'$' &&
         ToUpperAscii(units[1]) == (uint16_t)'D' &&
         ToUpperAscii(units[2]) == (uint16_t)'A' &&
         ToUpperAscii(units[3]) == (uint16_t)'T' &&
         ToUpperAscii(units[4]) == (uint16_t)'A';
}

size_t DokanCoreTrimDefaultDataStream(const uint16_t *path, size_t path_bytes) {
  if (path == NULL || path_bytes == 0u ||
      (path_bytes % sizeof(uint16_t)) != 0u) {
    return path_bytes;
  }
  const size_t chars = path_bytes / sizeof(uint16_t);
  size_t comp_start = 0u;
  for (size_t i = chars; i > 0u; --i) {
    if (path[i - 1u] == (uint16_t)'\\') {
      comp_start = i;
      break;
    }
  }

  size_t first_colon = 0u;
  size_t second_colon = 0u;
  size_t colon_count = 0u;
  for (size_t i = comp_start; i < chars; ++i) {
    if (path[i] != (uint16_t)':') {
      continue;
    }
    if (colon_count == 0u) {
      first_colon = i;
    } else if (colon_count == 1u) {
      second_colon = i;
    } else {
      return path_bytes;
    }
    ++colon_count;
  }

  if (colon_count != 2u || !IsDollarDataSuffix(path + second_colon + 1u,
                                               chars - (second_colon + 1u))) {
    return path_bytes;
  }
  // Reject empty base names except directly at the volume root (`\::$DATA` or
  // `\:stream:$DATA`, where `comp_start == 1`).
  if (first_colon == comp_start && comp_start != 1u) {
    return path_bytes;
  }

  const size_t trimmed_chars =
      (second_colon == first_colon + 1u) ? first_colon : second_colon;
  return trimmed_chars * sizeof(uint16_t);
}

bool DokanCoreParentSpan(const uint16_t *path, size_t path_bytes,
                         size_t *parent_bytes) {
  if (parent_bytes == NULL) {
    return false;
  }
  *parent_bytes = 0u;
  if (path == NULL || path_bytes == 0u ||
      (path_bytes % sizeof(uint16_t)) != 0u ||
      path_bytes > kMaxUtf16PathBytes) {
    return false;
  }
  if (path[0] != (uint16_t)'\\') {
    return false;
  }

  size_t end = path_bytes / sizeof(uint16_t);
  while (end > 0u && path[end - 1u] == (uint16_t)'\\') {
    --end;
  }
  if (end == 0u) {
    return false;
  }

  size_t slash = end;
  while (slash > 0u && path[slash - 1u] != (uint16_t)'\\') {
    --slash;
  }
  size_t parent_chars = (slash <= 1u) ? 1u : (slash - 1u);
  while (parent_chars > 1u && path[parent_chars - 1u] == (uint16_t)'\\') {
    --parent_chars;
  }
  *parent_bytes = parent_chars * sizeof(uint16_t);
  return true;
}

static bool EqualsAsciiCaseInsensitive(const uint16_t *units, size_t count,
                                       const char *ascii, size_t ascii_len) {
  if (count != ascii_len) {
    return false;
  }
  for (size_t i = 0u; i < count; ++i) {
    if (ToUpperAscii(units[i]) != ToUpperAscii((uint16_t)(uint8_t)ascii[i])) {
      return false;
    }
  }
  return true;
}

bool DokanCoreIsVolumeRootPath(const uint16_t *path, size_t path_bytes) {
  if (path == NULL || path_bytes == 0u ||
      (path_bytes % sizeof(uint16_t)) != 0u) {
    return false;
  }
  const size_t chars = path_bytes / sizeof(uint16_t);
  if (path[0] != (uint16_t)'\\') {
    return false;
  }
  if (chars == 1u) {
    return true;
  }
  static const char kUnnamedIndex[] = "::$INDEX_ALLOCATION";
  static const char kI30Index[] = ":$I30:$INDEX_ALLOCATION";
  return EqualsAsciiCaseInsensitive(path + 1u, chars - 1u, kUnnamedIndex,
                                    sizeof(kUnnamedIndex) - 1u) ||
         EqualsAsciiCaseInsensitive(path + 1u, chars - 1u, kI30Index,
                                    sizeof(kI30Index) - 1u);
}

static bool HasUtf16CharInRange(const uint16_t *str, size_t start, size_t end,
                                uint16_t target) {
  for (size_t i = start; i < end; ++i) {
    if (str[i] == target) {
      return true;
    }
  }
  return false;
}

static size_t FindFirstUtf16CharInRange(const uint16_t *str, size_t start,
                                        size_t end, uint16_t target) {
  for (size_t i = start; i < end; ++i) {
    if (str[i] == target) {
      return i;
    }
  }
  return end;
}

static bool IsDotOrDotDot(const uint16_t *units, size_t chars) {
  return (chars == 1u && units[0] == (uint16_t)'.') ||
         (chars == 2u && units[0] == (uint16_t)'.' &&
          units[1] == (uint16_t)'.');
}

size_t DokanCoreFindLastUtf16Char(const uint16_t *str, size_t str_bytes,
                                  uint16_t target, size_t start_char,
                                  bool after_match) {
  if (str == NULL || (str_bytes % sizeof(uint16_t)) != 0u) {
    return 0u;
  }
  const size_t char_count = str_bytes / sizeof(uint16_t);
  size_t pos = (start_char > char_count) ? char_count : start_char;
  while (pos > 0u) {
    --pos;
    if (str[pos] == target) {
      return after_match ? (pos + 1u) : pos;
    }
  }
  return 0u;
}

bool DokanCorePlanChangePrefix(const uint16_t *str, size_t str_bytes,
                               const uint16_t *prefix, size_t prefix_bytes,
                               bool require_prefix, const uint16_t *new_prefix,
                               size_t new_prefix_bytes, size_t *out_strip_bytes,
                               size_t *out_result_bytes) {
  if (out_strip_bytes != NULL) {
    *out_strip_bytes = 0u;
  }
  if (out_result_bytes != NULL) {
    *out_result_bytes = 0u;
  }
  if (out_strip_bytes == NULL || out_result_bytes == NULL) {
    return false;
  }
  if ((str_bytes % sizeof(uint16_t)) != 0u ||
      (prefix_bytes % sizeof(uint16_t)) != 0u ||
      (new_prefix_bytes % sizeof(uint16_t)) != 0u) {
    return false;
  }
  if ((str_bytes > 0u && str == NULL) ||
      (prefix_bytes > 0u && prefix == NULL) ||
      (new_prefix_bytes > 0u && new_prefix == NULL)) {
    return false;
  }

  const bool has_prefix =
      DokanCoreStartsWithUtf16(str, str_bytes, prefix, prefix_bytes);
  if (!has_prefix && require_prefix) {
    return false;
  }

  const size_t strip_bytes = has_prefix ? prefix_bytes : 0u;
  const size_t tail_bytes = str_bytes - strip_bytes;
  if (new_prefix_bytes > kMaxUtf16PathBytes ||
      tail_bytes > kMaxUtf16PathBytes - new_prefix_bytes) {
    return false;
  }

  *out_strip_bytes = strip_bytes;
  *out_result_bytes = new_prefix_bytes + tail_bytes;
  return true;
}

static bool ValidateSimpleRenameLeaf(const uint16_t *new_leaf,
                                     size_t leaf_chars, bool use_alt_stream,
                                     bool is_directory, bool *out_is_stream,
                                     size_t *out_trimmed_chars) {
  if (HasEmbeddedNul(new_leaf, leaf_chars)) {
    return false;
  }
  const bool is_stream = (new_leaf[0] == (uint16_t)':');
  if (is_stream && !use_alt_stream) {
    return false;
  }

  size_t trimmed_chars = leaf_chars;
  if (new_leaf[trimmed_chars - 1u] == (uint16_t)'\\') {
    if (!is_directory || is_stream) {
      return false;
    }
    --trimmed_chars;
  }
  if (trimmed_chars == 0u || (is_stream && trimmed_chars == 1u)) {
    return false;
  }
  if (HasUtf16CharInRange(new_leaf, 0u, trimmed_chars, (uint16_t)'\\')) {
    return false;
  }
  if (!is_stream &&
      (HasUtf16CharInRange(new_leaf, 0u, trimmed_chars, (uint16_t)':') ||
       IsDotOrDotDot(new_leaf, trimmed_chars))) {
    return false;
  }

  *out_is_stream = is_stream;
  *out_trimmed_chars = trimmed_chars;
  return true;
}

bool DokanCorePlanSimpleRename(const uint16_t *fcb_name, size_t fcb_bytes,
                               const uint16_t *new_leaf, size_t new_leaf_bytes,
                               bool use_alt_stream, bool is_directory,
                               size_t *out_fcb_prefix_bytes,
                               size_t *out_trimmed_leaf_bytes,
                               size_t *out_dest_bytes) {
  if (out_fcb_prefix_bytes != NULL) {
    *out_fcb_prefix_bytes = 0u;
  }
  if (out_trimmed_leaf_bytes != NULL) {
    *out_trimmed_leaf_bytes = 0u;
  }
  if (out_dest_bytes != NULL) {
    *out_dest_bytes = 0u;
  }
  if (out_fcb_prefix_bytes == NULL || out_trimmed_leaf_bytes == NULL ||
      out_dest_bytes == NULL) {
    return false;
  }
  if (!DokanCoreValidateCreatePath(fcb_name, fcb_bytes) ||
      fcb_name[0] != (uint16_t)'\\' ||
      DokanCoreIsVolumeRootPath(fcb_name, fcb_bytes) || new_leaf == NULL ||
      new_leaf_bytes == 0u || (new_leaf_bytes % sizeof(uint16_t)) != 0u ||
      new_leaf_bytes > kMaxUtf16PathBytes) {
    return false;
  }

  bool is_stream = false;
  size_t trimmed_leaf_chars = 0u;
  if (!ValidateSimpleRenameLeaf(new_leaf, new_leaf_bytes / sizeof(uint16_t),
                                use_alt_stream, is_directory, &is_stream,
                                &trimmed_leaf_chars)) {
    return false;
  }

  const size_t fcb_chars = fcb_bytes / sizeof(uint16_t);
  const size_t last_slash_after = DokanCoreFindLastUtf16Char(
      fcb_name, fcb_bytes, (uint16_t)'\\', fcb_chars - 1u, true);
  if (last_slash_after == 0u) {
    return false;
  }

  size_t prefix_chars = last_slash_after;
  if (is_stream) {
    if (fcb_name[fcb_chars - 1u] == (uint16_t)'\\') {
      return false;
    }
    prefix_chars = FindFirstUtf16CharInRange(fcb_name, last_slash_after,
                                             fcb_chars, (uint16_t)':');
  }

  const size_t prefix_bytes = prefix_chars * sizeof(uint16_t);
  const size_t trimmed_leaf_bytes = trimmed_leaf_chars * sizeof(uint16_t);
  if (trimmed_leaf_bytes > kMaxUtf16PathBytes - prefix_bytes) {
    return false;
  }

  *out_fcb_prefix_bytes = prefix_bytes;
  *out_trimmed_leaf_bytes = trimmed_leaf_bytes;
  *out_dest_bytes = prefix_bytes + trimmed_leaf_bytes;
  return true;
}

bool DokanCorePlanTargetRename(const uint16_t *parent_dir, size_t parent_bytes,
                               const uint16_t *target_file_name,
                               size_t target_bytes,
                               size_t *out_leaf_offset_bytes,
                               size_t *out_leaf_bytes, bool *out_insert_sep,
                               size_t *out_dest_bytes) {
  if (out_leaf_offset_bytes != NULL) {
    *out_leaf_offset_bytes = 0u;
  }
  if (out_leaf_bytes != NULL) {
    *out_leaf_bytes = 0u;
  }
  if (out_insert_sep != NULL) {
    *out_insert_sep = false;
  }
  if (out_dest_bytes != NULL) {
    *out_dest_bytes = 0u;
  }
  if (out_leaf_offset_bytes == NULL || out_leaf_bytes == NULL ||
      out_insert_sep == NULL || out_dest_bytes == NULL) {
    return false;
  }
  if (!DokanCoreValidateCreatePath(parent_dir, parent_bytes) ||
      parent_dir[0] != (uint16_t)'\\' ||
      !DokanCoreValidateCreatePath(target_file_name, target_bytes)) {
    return false;
  }

  size_t effective_chars = target_bytes / sizeof(uint16_t);
  if (target_file_name[effective_chars - 1u] == (uint16_t)'\\') {
    --effective_chars;
  }
  if (effective_chars == 0u) {
    return false;
  }

  const size_t leaf_start_chars = DokanCoreFindLastUtf16Char(
      target_file_name, effective_chars * sizeof(uint16_t), (uint16_t)'\\',
      effective_chars, true);
  const size_t leaf_chars = effective_chars - leaf_start_chars;
  if (leaf_chars == 0u ||
      IsDotOrDotDot(target_file_name + leaf_start_chars, leaf_chars) ||
      HasUtf16CharInRange(target_file_name, leaf_start_chars, effective_chars,
                          (uint16_t)':')) {
    return false;
  }

  const size_t leaf_bytes = leaf_chars * sizeof(uint16_t);
  bool insert_sep = false;
  size_t dest_bytes = 0u;
  if (!DokanCorePlanRelativeName(parent_dir, parent_bytes,
                                 target_file_name + leaf_start_chars,
                                 leaf_bytes, &insert_sep, &dest_bytes)) {
    return false;
  }

  *out_leaf_offset_bytes = leaf_start_chars * sizeof(uint16_t);
  *out_leaf_bytes = leaf_bytes;
  *out_insert_sep = insert_sep;
  *out_dest_bytes = dest_bytes;
  return true;
}

bool DokanCoreCalcRenameEventLength(uint32_t event_base_size,
                                    uint32_t rename_header_size,
                                    uint32_t dest_name_bytes,
                                    uint32_t max_frame_size,
                                    uint32_t *out_event_length) {
  if (out_event_length != NULL) {
    *out_event_length = 0u;
  }
  if (out_event_length == NULL || event_base_size == 0u ||
      rename_header_size == 0u || dest_name_bytes == 0u ||
      (dest_name_bytes & 1u) != 0u) {
    return false;
  }
  if (dest_name_bytes > UINT32_MAX - (uint32_t)sizeof(uint16_t)) {
    return false;
  }
  const uint32_t name_with_nul = dest_name_bytes + (uint32_t)sizeof(uint16_t);
  if (rename_header_size > UINT32_MAX - name_with_nul) {
    return false;
  }
  const uint32_t payload_bytes = rename_header_size + name_with_nul;
  if (event_base_size > UINT32_MAX - payload_bytes) {
    return false;
  }
  const uint32_t raw_length = event_base_size + payload_bytes;
  if (raw_length > UINT32_MAX - 7u) {
    return false;
  }
  const uint32_t aligned_length = (raw_length + 7u) & ~7u;
  if (aligned_length > max_frame_size) {
    return false;
  }
  *out_event_length = aligned_length;
  return true;
}
