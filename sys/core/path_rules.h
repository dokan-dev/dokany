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

// Plans a relative path composition `base` + optional `\` + `leaf` in counted
// UTF-16 byte lengths.
// - Rejects NULL outputs, odd byte lengths, NULL non-empty spans, empty `base`,
//   absolute `leaf` (`leaf[0] == '\\'`), and any composed length exceeding
//   65534 bytes (`UINT16_MAX - 1`, the maximum even `UNICODE_STRING.Length`).
// - Preserves `base` in full (including `\` when `base` is the volume root).
// - Sets `*insert_separator = true` when `leaf` is non-empty, `leaf[0] != ':'`,
//   and `base` does not already end with `\`.
// Zeroes outputs on failure.
bool DokanCorePlanRelativeName(const uint16_t *base, size_t base_bytes,
                               const uint16_t *leaf, size_t leaf_bytes,
                               bool *insert_separator, size_t *joined_bytes);

// Validates a counted UTF-16 create path (`path`, `path_bytes` bytes) after
// prefix normalization:
// - Rejects NULL, empty, odd byte lengths, and lengths > 65534 bytes.
// - Rejects any embedded NUL code unit (`0x0000`).
// - Rejects any consecutive backslash pair (`\\`).
bool DokanCoreValidateCreatePath(const uint16_t *path, size_t path_bytes);

// Returns the canonical FCB-key byte length for a counted UTF-16 path with
// alternate streams enabled by trimming a redundant trailing case-insensitive
// `::$DATA` (default data stream) or `:<stream>:$DATA` type suffix (`:$DATA`),
// including volume-root forms (`\::$DATA` -> `\`, `\:ads:$DATA` -> `\:ads`).
// Leaves non-matching, malformed, odd-length, NULL, single-colon, non-`$DATA`
// stream types, or non-root empty-component inputs (`\dir\::$DATA`) unchanged
// (returning `path_bytes`).
size_t DokanCoreTrimDefaultDataStream(const uint16_t *path, size_t path_bytes);

// Computes the byte length of the parent directory prefix of a rooted counted
// UTF-16 path (`path`, `path_bytes` bytes) without a trailing `\` (except for
// the volume root `\`, which is 2 bytes).
// - Rejects NULL outputs/inputs, empty or odd byte lengths, lengths > 65534
//   bytes, non-rooted paths (`path[0] != '\\'`), and the volume root `\`.
// - Ignores trailing `\` separators on the target component.
// Zeroes `*parent_bytes` on failure.
bool DokanCoreParentSpan(const uint16_t *path, size_t path_bytes,
                         size_t *parent_bytes);

// Returns true iff a counted UTF-16 path (`path`, `path_bytes` bytes) refers to
// the volume root directory (`\`) or one of its NTFS default directory index
// stream aliases (`\::$INDEX_ALLOCATION` or `\:$I30:$INDEX_ALLOCATION`, ASCII
// case-insensitive). Named alternate data streams on the root (such as `\:ads`
// or `\:ads:$DATA`) return false.
bool DokanCoreIsVolumeRootPath(const uint16_t *path, size_t path_bytes);

// Scans backwards through `str` (`str_bytes` UTF-16 bytes) starting before
// `min(start_char, str_bytes / 2)` for the last occurrence of `target`.
// Returns the matching 0-based code-unit index when `after_match` is false,
// `index + 1` when `after_match` is true, or 0 if `str` is NULL, `str_bytes`
// is odd or 0, `start_char` is 0, or `target` is not found (indistinguishable
// from a match at index 0 when `after_match` is false).
size_t DokanCoreFindLastUtf16Char(const uint16_t *str, size_t str_bytes,
                                  uint16_t target, size_t start_char,
                                  bool after_match);

// Plans a counted UTF-16 prefix replacement `new_prefix + (str without prefix)`
// with 32/64-bit overflow checking:
// - Rejects NULL outputs, odd byte lengths, NULL non-empty inputs, missing
//   prefix when `require_prefix` is true, and outputs exceeding 65534 bytes.
// - Writes the byte count stripped from `str` to `*out_strip_bytes` and the
//   resulting byte length to `*out_result_bytes`.
// Zeroes non-NULL outputs on failure.
bool DokanCorePlanChangePrefix(const uint16_t *str, size_t str_bytes,
                               const uint16_t *prefix, size_t prefix_bytes,
                               bool require_prefix, const uint16_t *new_prefix,
                               size_t new_prefix_bytes, size_t *out_strip_bytes,
                               size_t *out_result_bytes);

// Plans a simple same-directory or `:stream` rename from rooted `fcb_name`
// (`fcb_bytes` bytes) to `new_leaf` (`new_leaf_bytes` bytes):
// - Rejects NULL outputs/inputs, empty or odd lengths, inputs > 65534 bytes,
//   non-rooted `fcb_name`, volume-root `fcb_name` (per
//   `DokanCoreIsVolumeRootPath`, while preserving root-attached named streams
//   such as `\:ads`), embedded NULs, and `\\` in `fcb_name`.
// - For `:stream` leaves (`new_leaf[0] == ':'`), requires `use_alt_stream`,
//   rejects `fcb_name` ending in `\`, rejects bare `:` and any `\` (including
//   trailing `\`), and keeps the base file span of `fcb_name` before any
//   existing `:` in the final component.
// - For non-stream leaves, rejects `:` anywhere, strips at most one trailing
//   `\` when `is_directory` is true (rejecting trailing `\` on regular files),
//   and rejects empty results, literal `.` / `..`, or any remaining `\`.
//   Callers must reject renaming a named-stream source FCB to a non-stream leaf
//   beforehand if a distinct status (`STATUS_INVALID_PARAMETER`) is required.
// - Rejects composed destinations exceeding 65534 bytes.
// Zeroes non-NULL outputs on failure.
bool DokanCorePlanSimpleRename(const uint16_t *fcb_name, size_t fcb_bytes,
                               const uint16_t *new_leaf, size_t new_leaf_bytes,
                               bool use_alt_stream, bool is_directory,
                               size_t *out_fcb_prefix_bytes,
                               size_t *out_trimmed_leaf_bytes,
                               size_t *out_dest_bytes);

// Plans a qualified or `RootDirectory`-relative rename destination by
// extracting the final component from `target_file_name` (`target_bytes` bytes)
// and composing it under rooted `parent_dir` (`parent_bytes` bytes) via
// `DokanCorePlanRelativeName`:
// - `parent_dir` must be the FCB name of the opened `SL_OPEN_TARGET_DIRECTORY`
//   target directory (the immediate parent of the final component), never the
//   `RootDirectory` handle's FCB name. Leading components of `target_file_name`
//   are validated for embedded NULs and consecutive `\\`, then discarded
//   without matching against `parent_dir` or scanning for `:`.
// - Rejects NULL outputs/inputs, empty/odd/overlong inputs, non-rooted
//   `parent_dir`, embedded NULs, and consecutive `\\` separators.
// - Strips at most one trailing `\` unconditionally (matching NTFS qualified
//   and `RootDirectory`-relative rename semantics; consecutive `\\` and bare
//   `\` fail).
// - Rejects empty final components, literal `.` / `..`, and any `:` in the
//   extracted leaf.
// Zeroes non-NULL outputs on failure.
bool DokanCorePlanTargetRename(const uint16_t *parent_dir, size_t parent_bytes,
                               const uint16_t *target_file_name,
                               size_t target_bytes,
                               size_t *out_leaf_offset_bytes,
                               size_t *out_leaf_bytes, bool *out_insert_sep,
                               size_t *out_dest_bytes);

// Calculates the 8-byte-aligned EVENT_CONTEXT byte length for a rename event:
// `align8(event_base_size + rename_header_size + dest_name_bytes + 2)` checked
// against `uint32_t` overflow and `max_frame_size`. Rejects NULL output, zero
// sizes, odd `dest_name_bytes`, overflow, or aligned lengths >
// `max_frame_size`. Zeroes `*out_event_length` on failure when non-NULL.
bool DokanCoreCalcRenameEventLength(uint32_t event_base_size,
                                    uint32_t rename_header_size,
                                    uint32_t dest_name_bytes,
                                    uint32_t max_frame_size,
                                    uint32_t *out_event_length);

#ifdef __cplusplus
}
#endif

#endif  // DOKAN_CORE_PATH_RULES_H_
