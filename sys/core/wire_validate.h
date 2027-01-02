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

#ifndef DOKAN_CORE_WIRE_VALIDATE_H_
#define DOKAN_CORE_WIRE_VALIDATE_H_

#include "core_types.h"

#ifdef __cplusplus
extern "C" {
#endif

// Validates a reply frame's declared `struct_size` against `min_header_size`
// and `remaining_bytes`, writing the byte advance to `*out_advance` (0 on
// failure when non-NULL). Exact trailing frames (`struct_size ==
// remaining_bytes`) advance by `struct_size`; otherwise `struct_size` is
// rounded up to an 8-byte boundary and must fit within `remaining_bytes`.
bool DokanCoreValidateReplyFrame(uint32_t struct_size, uint32_t min_header_size,
                                 uint32_t remaining_bytes,
                                 uint32_t *out_advance);

typedef enum _DOKAN_CORE_REPLY_STEP_STATUS {
  DokanCoreReplyStepOk = 0,
  DokanCoreReplyStepInvalidArg = 1,
  DokanCoreReplyStepTruncated = 2,
  DokanCoreReplyStepInvalidSize = 3,
  DokanCoreReplyStepBatchDisabled = 4,
  DokanCoreReplyStepInvalidSerial = 5,
} DOKAN_CORE_REPLY_STEP_STATUS;

// Validates one reply frame at `offset` within a `buffer_length`-byte reply
// buffer and writes the next frame offset to `*out_next_offset` (unchanged
// `offset` on failure when non-NULL).
// - Rejects `out_next_offset == NULL` or `min_header_size == 0` (InvalidArg).
// - Rejects `offset >= buffer_length` or `buffer_length - offset <
//   min_header_size` (Truncated).
// - Validates `struct_size` via `DokanCoreValidateReplyFrame` (exact-fit final
//   frame or 8-byte-rounded non-final frame) (InvalidSize).
// - When more bytes follow (`advance < remaining`): rejects if
//   `!allow_batching` (BatchDisabled) or if the remaining tail is smaller than
//   `min_header_size` (Truncated).
// - Enforces non-zero strictly increasing serial numbers (`serial_number >
//   last_serial_number`, rejecting duplicates) unless `allow_zero_sentinel` is
//   true and `serial_number == 0 && offset == 0 && struct_size ==
//   buffer_length` (first-frame no-reply control sentinel).
DOKAN_CORE_REPLY_STEP_STATUS DokanCoreStepReplyBatch(
    uint32_t buffer_length, uint32_t offset, uint32_t min_header_size,
    uint32_t struct_size, uint64_t serial_number, uint64_t last_serial_number,
    bool allow_batching, bool allow_zero_sentinel, uint32_t *out_next_offset);

// Element count of EVENT_INFORMATION.Reserved; pinned in
// sys/abi_static_asserts.c.
#define DOKAN_CORE_EVENT_INFO_RESERVED_COUNT 6u

// EVENT_INFORMATION.Flags bits; pinned in sys/abi_static_asserts.c.
#define DOKAN_CORE_EVENT_INFO_NONBLOCKING 1u
#define DOKAN_CORE_EVENT_INFO_CREATE_REPLY (1u << 1)
#define DOKAN_CORE_EVENT_INFO_NO_PULL (1u << 2)
#define DOKAN_CORE_EVENT_INFO_VALID_FLAGS                                   \
  (DOKAN_CORE_EVENT_INFO_NONBLOCKING | DOKAN_CORE_EVENT_INFO_CREATE_REPLY | \
   DOKAN_CORE_EVENT_INFO_NO_PULL)

// Validates EVENT_INFORMATION flags and must-be-zero reserved/metadata fields.
// Returns false if `reserved6 == NULL`, any bit in `flags` lies outside
// `valid_flags`, both `DOKAN_CORE_EVENT_INFO_NONBLOCKING` and
// `DOKAN_CORE_EVENT_INFO_NO_PULL` are set, or any of `reserved0`, `meta_off`,
// `meta_bytes`, or `reserved6[0..DOKAN_CORE_EVENT_INFO_RESERVED_COUNT - 1]` is
// non-zero.
bool DokanCoreValidateEventInfoReserved(
    uint32_t flags, uint32_t valid_flags, uint32_t reserved0, uint32_t meta_off,
    uint32_t meta_bytes,
    const uint64_t reserved6[DOKAN_CORE_EVENT_INFO_RESERVED_COUNT]);

// Validates unconditionally that `struct_size >= buffer_offset` and that an
// inline reply payload of `buffer_length` bytes fits within
// `[buffer_offset, struct_size)` without overflow (no per-IRP exemptions).
bool DokanCoreValidateReplyPayload(uint32_t struct_size, uint32_t buffer_offset,
                                   uint32_t buffer_length);

// Validates a variable-length trailing slice `[offset, offset + length)` inside
// a `total_bytes` message whose fixed header spans `header_size` bytes.
// Requires `header_size <= total_bytes`; empty slices (`length == 0`) require
// `offset == 0`; non-empty slices must satisfy `length <= max_length`,
// `offset >= header_size`, and fit within `total_bytes` without overflow.
bool DokanCoreValidateTrailingSlice(uint32_t header_size, uint32_t total_bytes,
                                    uint32_t offset, uint32_t length,
                                    uint32_t max_length);

// Returns true if two half-open byte slices `[offset_a, offset_a + length_a)`
// and `[offset_b, offset_b + length_b)` overlap, using overflow-free
// arithmetic. Empty slices (`length == 0`) never overlap any slice.
bool DokanCoreSlicesOverlap(uint32_t offset_a, uint32_t length_a,
                            uint32_t offset_b, uint32_t length_b);

// Upper byte (bits 56..63) permanently reserved for implementation-private
// flags and feature bits; pinned to DOKAN_EVENT_PRIVATE_MASK and
// DOKAN_FEATURE_PRIVATE_MASK in sys/abi_static_asserts.c.
#define DOKAN_CORE_PRIVATE_MASK 0xFF00000000000000ULL

typedef enum _DOKAN_CORE_EVENT_START_STATUS {
  DokanCoreEventStartOk = 0,
  // Tier 1 invalid-argument or framing errors (fail IRP directly).
  DokanCoreEventStartInvalidArg = 1,
  DokanCoreEventStartInvalidStructSize = 2,
  // Tier 2 well-formed negotiation errors (DOKAN_START_FAILED + DetailStatus).
  DokanCoreEventStartNonZeroTail = 3,
  DokanCoreEventStartUnknownFlags = 4,
  DokanCoreEventStartRequiredNotRequested = 5,
  DokanCoreEventStartUnsupportedFeature = 6,
} DOKAN_CORE_EVENT_START_STATUS;

typedef struct _DOKAN_CORE_EVENT_START_PARAMS {
  uint32_t struct_size;
  uint32_t v3_0_size;
  uint32_t known_size;
  uint64_t flags;
  uint64_t valid_std_flags;
  uint64_t requested_features;
  uint64_t required_features;
  uint64_t supported_features;
} DOKAN_CORE_EVENT_START_PARAMS;

typedef struct _DOKAN_CORE_EVENT_START_CHECK {
  uint32_t copy_size;
  bool has_nonzero_tail;
  bool has_unknown_flags;
  bool required_not_requested;
  bool has_unsupported_feature;
  uint64_t std_flags;
  uint64_t std_requested_features;
  uint64_t std_required_features;
  uint64_t active_features;
} DOKAN_CORE_EVENT_START_CHECK;

// Validates EVENT_START fixed-header framing, unknown-tail zeroing, and
// standard flag/feature-mask negotiation in `raw[0, in_len)`.
// - Zeroes `*out` on entry when non-NULL.
// - Rejects NULL pointers or invalid `v3_0_size`/`known_size` (zero, not
//   8-byte aligned, or `known_size < v3_0_size`) with InvalidArg.
// - Rejects `in_len < v3_0_size`, `struct_size < v3_0_size`,
//   `struct_size > in_len`, or `(struct_size & 7u) != 0u` with
//   InvalidStructSize.
// - Sets `out->copy_size = min(struct_size, known_size)` and scans
//   `raw[known_size, struct_size)` for any non-zero byte (ignoring bytes in
//   `[struct_size, in_len)`).
// - Masks `DOKAN_CORE_PRIVATE_MASK` (bits 56..63) off `flags`,
//   `valid_std_flags`, `requested_features`, `required_features`, and
//   `supported_features` before all checks; private bits are never rejected or
//   copied into `out->std_*` or `out->active_features`.
// - Populates all boolean mismatch fields on `*out` when framing succeeds,
//   returns the first failing Tier 2 status (NonZeroTail, UnknownFlags,
//   RequiredNotRequested, UnsupportedFeature) with `out->active_features = 0`,
//   or sets `out->active_features = std_req & std_supported` and returns Ok.
DOKAN_CORE_EVENT_START_STATUS DokanCoreValidateEventStartHeader(
    const uint8_t *raw, uint32_t in_len,
    const DOKAN_CORE_EVENT_START_PARAMS *params,
    DOKAN_CORE_EVENT_START_CHECK *out);

// Per-mount geometry bounds pinned to
// DOKAN_{MIN,MAX}_{SECTOR,ALLOCATION_UNIT}_SIZE in sys/abi_static_asserts.c.
#define DOKAN_CORE_MIN_SECTOR_SIZE 512u
#define DOKAN_CORE_MAX_SECTOR_SIZE 32768u
#define DOKAN_CORE_MIN_ALLOCATION_UNIT_SIZE 512u
#define DOKAN_CORE_MAX_ALLOCATION_UNIT_SIZE (32u * 1024u * 1024u)

// Validates and resolves per-mount `in_sector` and `in_alloc` byte sizes.
// - Zeroes non-NULL outputs on entry (and leaves them 0 on failure).
// - Rejects NULL `out_sector` or `out_alloc`.
// - `in_sector == 0` resolves to `DOKAN_CORE_MIN_SECTOR_SIZE` (512); non-zero
//   `in_sector` must be a power of two in `[512, 32768]`.
// - `in_alloc == 0` resolves to the resolved sector size; non-zero `in_alloc`
//   must be a power of two in `[512, 32 MiB]` and `>=` the resolved sector
//   size.
bool DokanCoreResolveMountGeometry(uint32_t in_sector, uint32_t in_alloc,
                                   uint32_t *out_sector, uint32_t *out_alloc);

// Computes the total EVENT_INFORMATION byte length for a payload of
// `buffer_size` bytes starting at `buffer_offset`, clamped up to
// `min_struct_size`. On failure (`out_length == NULL`,
// `min_struct_size < buffer_offset`, or `buffer_offset + buffer_size`
// overflowing `uint32_t`), writes 0 to `*out_length` when non-NULL and returns
// false.
bool DokanCoreCalcEventInfoLength(uint32_t min_struct_size,
                                  uint32_t buffer_offset, uint32_t buffer_size,
                                  uint32_t *out_length);

// Computes validated buffer sizes and 16-bit REPARSE_DATA_BUFFER fields for an
// IO_REPARSE_TAG_MOUNT_POINT request whose SubstituteName is `target_bytes`
// UTF-16LE bytes plus a trailing backslash, followed by a NUL terminator and an
// empty NUL-terminated PrintName. Fails closed (zeroing all non-NULL outputs)
// if `target_bytes` is 0 or odd, if any 16-bit field or 32-bit sum would
// overflow, or if the total size exceeds `max_reparse_bytes`.
bool DokanCoreCalcMountPointReparseSize(
    uint32_t target_bytes, uint32_t path_buffer_offset,
    uint32_t reparse_header_size, uint32_t max_reparse_bytes,
    uint32_t *out_total_bytes, uint16_t *out_reparse_data_length,
    uint16_t *out_subst_bytes, uint16_t *out_print_offset);

// Validates a returned REPARSE_DATA_BUFFER (`buf`, `buf_bytes`) for
// `expected_tag` and returns the byte offset from `buf` (`*out_subst_offset`)
// and byte length (`*out_subst_bytes`) of the non-empty even-length
// SubstituteName slice within `PathBuffer`. Zeroes non-NULL outputs on failure.
bool DokanCoreParseMountPointReparseTarget(
    const uint8_t *buf, uint32_t buf_bytes, uint32_t path_buffer_offset,
    uint32_t reparse_header_size, uint32_t expected_tag,
    uint32_t *out_subst_offset, uint32_t *out_subst_bytes);

// Validates a MOUNTDEV_NAME input buffer (`buffer_len` total bytes, `Name`
// starting at `name_offset`, declared `name_length` UTF-16LE bytes). Requires
// `buffer_len >= name_offset`, even `name_length`, and `name_length` fitting
// within `buffer_len - name_offset` without overflow.
bool DokanCoreValidateMountDevName(uint32_t buffer_len, uint32_t name_offset,
                                   uint16_t name_length);

// Validates a QUERY_PATH_REQUEST input buffer (`buffer_len` total bytes,
// `FilePathName` starting at `path_offset`, declared `path_length_bytes`
// UTF-16LE bytes). Requires `path_length_bytes <= 65534` (`UINT16_MAX - 1`, the
// maximum even `UNICODE_STRING.Length`), `buffer_len >= path_offset`, even
// `path_length_bytes`, and `path_length_bytes <= buffer_len - path_offset`
// without overflow.
bool DokanCoreValidateQueryPathRequest(uint32_t buffer_len,
                                       uint32_t path_offset,
                                       uint32_t path_length_bytes);

// Validates a counted UTF-16LE byte slice (`bytes`, `length` bytes) without
// assuming 2-byte alignment. Reads zero bytes when `length == 0` (returning
// `allow_empty`). For non-empty slices, requires non-NULL `bytes`, even
// `length`, and zero embedded UTF-16 NUL code units (`0x00, 0x00`).
bool DokanCoreValidateCountedUtf16LE(const uint8_t *bytes, uint32_t length,
                                     bool allow_empty);

// Validates a counted UTF-16LE directory-entry (or stream) name byte slice
// (`bytes`, `byte_len` bytes) without assuming 2-byte alignment. Reads zero
// bytes and returns true when `byte_len == 0` (callers requiring non-empty
// names must enforce `byte_len > 0` separately). Returns false if
// `byte_len > 0 && bytes == NULL` or if `byte_len` is odd (never silently
// masks an odd trailing byte). Rejects `U+0000`, `U+005C` (`\`), `U+002F`
// (`/`), and, when `!allow_colon`, `U+003A` (`:`). Keeps `.` and `..` valid.
bool DokanCoreValidateEntryNameUtf16LE(const uint8_t *bytes, uint32_t byte_len,
                                       bool allow_colon);

// Rounds an outbound EVENT_CONTEXT byte length up to an 8-byte boundary while
// checking `raw_length >= min_header_size`, 32-bit round-up overflow, and
// `aligned <= UINT32_MAX - max_driver_overhead`. Zeroes `*out_aligned_length`
// on failure when non-NULL.
bool DokanCoreAlignEventContextLength(uint32_t raw_length,
                                      uint32_t min_header_size,
                                      uint32_t max_driver_overhead,
                                      uint32_t *out_aligned_length);

// Validates one outbound EVENT_CONTEXT frame within `remaining_bytes` of a
// pulled batch buffer, requiring `min_header_size > 0`,
// `remaining_bytes >= min_header_size`, `frame_length >= min_header_size`,
// `frame_length <= remaining_bytes`, and `(frame_length & 7u) == 0u`. Writes
// `frame_length` to `*out_advance` on success (0 on failure when non-NULL).
bool DokanCoreStepEventContextBatch(size_t remaining_bytes,
                                    uint32_t frame_length,
                                    uint32_t min_header_size,
                                    size_t *out_advance);

typedef struct _DOKAN_CORE_CREATE_EVENT_LAYOUT {
  uint32_t aligned_base_size;
  uint32_t sd_slot_size;
  uint32_t obj_name_slot_size;
  uint32_t obj_type_slot_size;
  uint32_t sd_offset;
  uint32_t obj_name_offset;
  uint32_t obj_type_offset;
  uint32_t file_name_offset;
  uint16_t obj_name_max_len;
  uint16_t obj_type_max_len;
  uint32_t raw_event_length;
  uint32_t aligned_event_length;
} DOKAN_CORE_CREATE_EVENT_LAYOUT;

// Plans the variable-length tail of an outbound IRP_MJ_CREATE EVENT_CONTEXT
// frame (optional SecurityDescriptor, ObjectName and ObjectTypeName
// DOKAN_UNICODE_STRING_INTERMEDIATE slots, and NUL-terminated FileName).
// - Uses slot_align (4 or 8; pass 8u for the 3.0 wire format) for slot spacing.
//   Every returned offset (sd_offset, obj_name_offset, obj_type_offset,
//   file_name_offset) is relative to the beginning of EVENT_CONTEXT:
//   >= aligned_base_size (>= base_event_size) when the corresponding length is
//   non-zero, and 0 (with zero slot size and zero max_len) iff that length is
//   0. Non-zero file_name_len reserves 2 extra bytes for the trailing UTF-16
//   NUL terminator.
// - For non-empty ObjectName/ObjectTypeName, sets
//   obj_*_max_len = obj_*_slot_size - intermediate_header_size so MaximumLength
//   reflects actual Buffer[] capacity without overlapping the adjacent slot
//   header.
// - Rejects NULL out_layout, invalid slot_align/header geometry, odd UTF-16
//   string byte lengths, 16-bit MaximumLength overflow, 32-bit sum overflow, or
//   8-byte-aligned total length exceeding max_frame_size (zeroing *out_layout
//   on failure).
bool DokanCorePlanCreateEvent(uint32_t base_event_size,
                              uint32_t intermediate_header_size,
                              uint32_t intermediate_struct_size,
                              uint32_t slot_align, uint32_t sd_len,
                              uint32_t obj_name_len, uint32_t obj_type_len,
                              uint32_t file_name_len, uint32_t max_frame_size,
                              DOKAN_CORE_CREATE_EVENT_LAYOUT *out_layout);

// Validates a non-empty chain of FILE_*_DIR_INFORMATION-style entries stored in
// `buf[0, buf_bytes)` without assuming `buf` alignment (little-endian reads).
// Each entry carries a 32-bit `NextEntryOffset` at offset 0, a 32-bit
// `FileNameLength` at `name_length_offset`, and trailing UTF-16LE name bytes at
// `name_offset`.
// - Rejects `buf == NULL`, empty/short buffers (`buf_bytes < name_offset`),
//   zero or non-power-of-two `entry_alignment`, `name_length_offset < 4`
//   (overlapping `NextEntryOffset`), `name_offset < 8`, or
//   `name_length_offset > name_offset - 4` (without 32-bit overflow).
// - Requires every entry's `FileNameLength` to be non-zero, even, and
//   `<= 65534` (`UINT16_MAX - 1`, the maximum even `UNICODE_STRING.Length`),
//   and validates each entry's UTF-16LE name bytes via
//   `DokanCoreValidateEntryNameUtf16LE(..., allow_colon)` (rejecting `U+0000`,
//   `\`, `/`, and, when `!allow_colon`, `:`, while keeping `.` and `..` valid).
// - For non-final entries (`NextEntryOffset != 0`), rejects when
//   `allow_truncated_single_entry` is true, and requires
//   `NextEntryOffset >= name_offset`, alignment to `entry_alignment`,
//   `NextEntryOffset <= remaining`, `FileNameLength <= NextEntryOffset -
//   name_offset`, and at least `name_offset` bytes remaining for the next
//   entry.
// - For the final entry (`NextEntryOffset == 0`), requires
//   `FileNameLength <= remaining - name_offset`, except when
//   `allow_truncated_single_entry` is true (single-entry
//   `STATUS_BUFFER_OVERFLOW` reply), which permits a larger `FileNameLength`
//   and either an even or odd available name tail (matching [MS-FSA] 2.1.5.6.3
//   / NTFS), validating all complete UTF-16LE code units in the truncated
//   prefix (`(remaining - name_offset) & ~1u` bytes).
bool DokanCoreValidateDirEntryChain(const uint8_t *buf, uint32_t buf_bytes,
                                    uint32_t name_length_offset,
                                    uint32_t name_offset,
                                    uint32_t entry_alignment,
                                    bool allow_truncated_single_entry,
                                    bool allow_colon);

#ifdef __cplusplus
}
#endif

#endif  // DOKAN_CORE_WIRE_VALIDATE_H_
