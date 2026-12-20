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

static bool NormalizeDriveLetterMountPoint(
    const uint16_t *raw_units, size_t raw_chars, uint16_t *dest_units,
    size_t dest_capacity_units, size_t *out_units, bool *out_is_drive_letter) {
  if (!IsAsciiAlpha(raw_units[0]) ||
      (raw_chars >= 2u && raw_units[1] != (uint16_t)':') ||
      (raw_chars == 3u && raw_units[2] != (uint16_t)'\\')) {
    return false;
  }
  if (dest_capacity_units <= kDosDevicesPrefixChars + 2u) {
    return false;
  }
  for (size_t i = 0u; i < kDosDevicesPrefixChars; ++i) {
    dest_units[i] = kDosDevicesPrefix[i];
  }
  dest_units[kDosDevicesPrefixChars] = ToUpperAscii(raw_units[0]);
  dest_units[kDosDevicesPrefixChars + 1u] = (uint16_t)':';
  dest_units[kDosDevicesPrefixChars + 2u] = 0u;
  if (out_units != NULL) {
    *out_units = kDosDevicesPrefixChars + 2u;
  }
  if (out_is_drive_letter != NULL) {
    *out_is_drive_letter = true;
  }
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

  if ((raw_bytes % sizeof(uint16_t)) != 0u) {
    return false;
  }
  if (raw_bytes == 0u) {
    return allow_empty;
  }
  if (raw_units == NULL) {
    return false;
  }

  const size_t raw_chars = raw_bytes / sizeof(uint16_t);
  for (size_t i = 0u; i < raw_chars; ++i) {
    if (raw_units[i] == 0u) {
      return false;
    }
  }

  if (raw_chars < 4u) {
    return NormalizeDriveLetterMountPoint(raw_units, raw_chars, dest_units,
                                          dest_capacity_units, out_units,
                                          out_is_drive_letter);
  }

  if (strict_dir_syntax &&
      !IsStrictDirectoryMountSyntax(raw_units, raw_chars)) {
    return false;
  }
  if (dest_capacity_units <= kDosDevicesPrefixChars ||
      raw_chars > dest_capacity_units - kDosDevicesPrefixChars - 1u) {
    return false;
  }
  for (size_t i = 0u; i < kDosDevicesPrefixChars; ++i) {
    dest_units[i] = kDosDevicesPrefix[i];
  }
  for (size_t i = 0u; i < raw_chars; ++i) {
    dest_units[kDosDevicesPrefixChars + i] = raw_units[i];
  }
  dest_units[kDosDevicesPrefixChars + raw_chars] = 0u;
  if (out_units != NULL) {
    *out_units = kDosDevicesPrefixChars + raw_chars;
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
