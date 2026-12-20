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

#ifndef DOKAN_CORE_PATH_RULES_H_
#define DOKAN_CORE_PATH_RULES_H_

#include "core_types.h"

#ifdef __cplusplus
extern "C" {
#endif

// Returns true if UTF-16 byte sequence `str` (`str_bytes` bytes) begins with
// `prefix` (`prefix_bytes` bytes). Rejects odd byte lengths; an empty prefix
// (`prefix_bytes == 0`) matches any even-length `str` (including NULL with 0
// bytes), while a NULL `prefix` or `str` with `prefix_bytes > 0` returns false.
bool DokanCoreStartsWithUtf16(const uint16_t *str, size_t str_bytes,
                              const uint16_t *prefix, size_t prefix_bytes);

// Returns true if `mount_point` (of length `byte_len` bytes) has the exact
// form `\DosDevices\<X>:` (28 bytes) or `\DosDevices\<X>:\0` (30 bytes with
// trailing NUL code unit).
bool DokanCoreIsMountPointDriveLetter(const uint16_t *mount_point,
                                      size_t byte_len);

// Normalizes a counted UTF-16 mount point (`raw_units`, `raw_bytes` bytes) into
// NUL-terminated `dest_units` (`dest_capacity_units` code units).
// - Rejects odd `raw_bytes`, embedded NULs, insufficient destination capacity,
//   and empty input when `allow_empty` is false.
// - Empty input (when `allow_empty` is true) writes `""` (`*out_units = 0`).
// - Short inputs (< 4 UTF-16 units) accept only `"X"`, `"X:"`, or `"X:\\"`
//   with ASCII letter `X`, writing `"\DosDevices\<UPPER(X)>:"` and setting
//   `*out_is_drive_letter = true`.
// - Inputs of >= 4 UTF-16 units write `"\DosDevices\<raw>"` with
//   `*out_is_drive_letter = false`. When `strict_dir_syntax` is true, requires
//   `<ASCII letter>:\<subpath>` with at least one non-separator character and
//   no `".."` path segments (rejecting `Global\...`, leading `\`, etc.).
// Zeroes `dest_units[0]` and non-NULL outputs on failure.
bool DokanCoreNormalizeMountPoint(const uint16_t *raw_units, size_t raw_bytes,
                                  bool allow_empty, bool strict_dir_syntax,
                                  uint16_t *dest_units,
                                  size_t dest_capacity_units, size_t *out_units,
                                  bool *out_is_drive_letter);

// Searches up to the first `INT32_MAX` UTF-16 code units of `str`
// (`byte_len / 2` code units) for the first occurrence of `target`. Returns
// its 0-based code-unit index, or -1 if `str` is NULL or `target` is not found
// within that range.
int32_t DokanCoreSearchUtf16Char(const uint16_t *str, size_t byte_len,
                                 uint16_t target);

// Returns `unc_chars` with all trailing `\` separators stripped, or 0 if `unc`
// is NULL, empty, or consists solely of `\` separators.
size_t DokanCoreEffectiveUncChars(const uint16_t *unc, size_t unc_chars);

// Returns true if non-empty `prefix` (`prefix_chars` UTF-16 code units) ends on
// a path component boundary within `path` (`path_chars` UTF-16 code units):
// either the lengths are equal, `prefix` already ends with `\`, or the next
// code unit in `path` is `\`. Does not compare the prefix contents itself.
bool DokanCoreHasUncBoundary(const uint16_t *path, size_t path_chars,
                             const uint16_t *prefix, size_t prefix_chars);

// Given a UNC prefix `\server\share...` (`unc_chars` UTF-16 code units),
// returns the code-unit length of the leading `\server` segment (excluding the
// separator before `share`), or 0 if `unc` is NULL, does not start with `\`,
// has an empty server component, or has no second `\`.
size_t DokanCoreFindUncServerPrefixChars(const uint16_t *unc, size_t unc_chars);

// Returns the number of leading UTF-16 code units to strip from `path` after
// trimming trailing `\` separators from `unc` and confirming a path component
// boundary (caller must still compare the trimmed prefix contents). Returns 0
// when `unc` is empty/all-backslashes or does not end on a boundary of `path`.
size_t DokanCoreUncStripLengthChars(const uint16_t *path, size_t path_chars,
                                    const uint16_t *unc, size_t unc_chars);

#ifdef __cplusplus
}
#endif

#endif  // DOKAN_CORE_PATH_RULES_H_
