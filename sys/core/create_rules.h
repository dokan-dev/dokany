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

#ifndef DOKAN_CORE_CREATE_RULES_H_
#define DOKAN_CORE_CREATE_RULES_H_

#include "core_types.h"

#ifdef __cplusplus
extern "C" {
#endif

// Private WDK mirrors pinned via _Static_assert in sys/abi_static_asserts.c.
#define DOKAN_CORE_FILE_SUPERSEDE 0x00000000u
#define DOKAN_CORE_FILE_OPEN 0x00000001u
#define DOKAN_CORE_FILE_CREATE 0x00000002u
#define DOKAN_CORE_FILE_OPEN_IF 0x00000003u
#define DOKAN_CORE_FILE_OVERWRITE 0x00000004u
#define DOKAN_CORE_FILE_OVERWRITE_IF 0x00000005u

#define DOKAN_CORE_FILE_DIRECTORY_FILE 0x00000001u
#define DOKAN_CORE_FILE_DELETE_ON_CLOSE 0x00001000u

#define DOKAN_CORE_FILE_ATTRIBUTE_TEMPORARY 0x00000100u

#define DOKAN_CORE_FILE_READ_ATTRIBUTES 0x00000080u
#define DOKAN_CORE_FILE_WRITE_ATTRIBUTES 0x00000100u
#define DOKAN_CORE_SYNCHRONIZE 0x00100000u
#define DOKAN_CORE_ATTRIBUTE_ONLY_ACCESS_MASK                           \
  (DOKAN_CORE_FILE_READ_ATTRIBUTES | DOKAN_CORE_FILE_WRITE_ATTRIBUTES | \
   DOKAN_CORE_SYNCHRONIZE)

// Private WDK and sys/public.h mirrors pinned via _Static_assert in
// sys/create.c.
#define DOKAN_CORE_FILE_SUPERSEDED 0x00000000u
#define DOKAN_CORE_FILE_OPENED 0x00000001u
#define DOKAN_CORE_FILE_CREATED 0x00000002u
#define DOKAN_CORE_FILE_OVERWRITTEN 0x00000003u
#define DOKAN_CORE_FILE_EXISTS 0x00000004u
#define DOKAN_CORE_FILE_DOES_NOT_EXIST 0x00000005u

#define DOKAN_CORE_FILE_NON_DIRECTORY_FILE 0x00000040u

#define DOKAN_CORE_STATUS_OBJECT_NAME_COLLISION 0xC0000035u

#define DOKAN_CORE_FILE_ALL_ACCESS 0x001F01FFu
#define DOKAN_CORE_ACCESS_SYSTEM_SECURITY 0x01000000u
#define DOKAN_CORE_MAXIMUM_ALLOWED 0x02000000u
#define DOKAN_CORE_GENERIC_ALL 0x10000000u
#define DOKAN_CORE_GENERIC_EXECUTE 0x20000000u
#define DOKAN_CORE_GENERIC_WRITE 0x40000000u
#define DOKAN_CORE_GENERIC_READ 0x80000000u
#define DOKAN_CORE_GENERIC_ACCESS_MASK                  \
  (DOKAN_CORE_GENERIC_READ | DOKAN_CORE_GENERIC_WRITE | \
   DOKAN_CORE_GENERIC_EXECUTE | DOKAN_CORE_GENERIC_ALL)

#define DOKAN_CORE_CREATE_REPLY_DIRECTORY 1u
#define DOKAN_CORE_CREATE_REPLY_HAS_GRANTED_ACCESS (1u << 1)
#define DOKAN_CORE_CREATE_REPLY_HAS_SIZES (1u << 2)
#define DOKAN_CORE_CREATE_REPLY_VALID_FLAGS     \
  (DOKAN_CORE_CREATE_REPLY_DIRECTORY |          \
   DOKAN_CORE_CREATE_REPLY_HAS_GRANTED_ACCESS | \
   DOKAN_CORE_CREATE_REPLY_HAS_SIZES)

#define DOKAN_CORE_STATUS_ACCESS_DENIED 0xC0000022u
#define DOKAN_CORE_STATUS_OBJECT_NAME_NOT_FOUND 0xC0000034u
#define DOKAN_CORE_STATUS_MEDIA_WRITE_PROTECTED 0xC00000A2u
#define DOKAN_CORE_STATUS_NOT_A_DIRECTORY 0xC0000103u

// Validates a volume open (empty FileName, no non-volume related FCB) matching
// WDK FastFAT (FatCommonCreate / FatOpenVolume) and NTFS volume-open rules:
// - Rejects out-of-range dispositions (> FILE_OVERWRITE_IF) and
//   SL_OPEN_TARGET_DIRECTORY with STATUS_INVALID_PARAMETER.
// - Rejects dispositions other than FILE_OPEN or FILE_OPEN_IF (FILE_SUPERSEDE,
//   FILE_CREATE, FILE_OVERWRITE, FILE_OVERWRITE_IF) with STATUS_ACCESS_DENIED
//   (evaluated ahead of FILE_DIRECTORY_FILE and FILE_DELETE_ON_CLOSE).
// - Rejects FILE_DIRECTORY_FILE with STATUS_NOT_A_DIRECTORY (preserving Dokan
//   and FastFAT behavior) and FILE_DELETE_ON_CLOSE with
//   STATUS_INVALID_PARAMETER.
uint32_t DokanCoreValidateVolumeOpen(uint32_t disposition,
                                     uint32_t create_options,
                                     bool open_target_dir);

// Validates pre-FCB IRP_MJ_CREATE policy rules per [MS-FSA 2.1.5.1]:
// - Rejects out-of-range dispositions (> FILE_OVERWRITE_IF) with
//   STATUS_INVALID_PARAMETER.
// - On read-only volumes, rejects write dispositions (FILE_SUPERSEDE,
//   FILE_CREATE, FILE_OVERWRITE, FILE_OVERWRITE_IF) and FILE_DELETE_ON_CLOSE
//   with STATUS_MEDIA_WRITE_PROTECTED.
// - Rejects temporary directory creation (FILE_DIRECTORY_FILE with
//   FILE_ATTRIBUTE_TEMPORARY on FILE_CREATE or FILE_OPEN_IF, when not
//   SL_OPEN_TARGET_DIRECTORY) with STATUS_INVALID_PARAMETER.
uint32_t DokanCoreValidateCreatePolicy(bool is_read_only, uint32_t disposition,
                                       uint32_t create_options,
                                       uint32_t file_attributes,
                                       bool open_target_dir);

// Computes the packed CreateOptions (disposition in bits 24..31, options in
// bits 0..23) sent in CREATE_CONTEXT: on read-only volumes, downgrades
// FILE_OPEN_IF to FILE_OPEN (when not SL_OPEN_TARGET_DIRECTORY) so user mode
// probes existence without creating a file.
uint32_t DokanCoreEffectiveCreateOptions(bool is_read_only,
                                         uint32_t raw_create_options,
                                         bool open_target_dir);

// Returns true iff a successful IRP_MJ_CREATE should latch
// DOKAN_DELETE_ON_CLOSE on the CCB. Suppresses delete-on-close for
// SL_OPEN_TARGET_DIRECTORY (parent open) and for volume-root opens (matching
// NTFS, where opening the volume root with FILE_DELETE_ON_CLOSE succeeds
// without marking the root directory pending deletion).
bool DokanCoreShouldMarkDeleteOnClose(uint32_t create_options,
                                      bool open_target_dir,
                                      bool is_volume_root);

// Normalizes the user-mode IRP_MJ_CREATE reply status and IoStatus.Information:
// - Translates STATUS_OBJECT_NAME_NOT_FOUND to STATUS_MEDIA_WRITE_PROTECTED
//   only when `is_read_only && orig_disposition == FILE_OPEN_IF &&
//   !open_target_dir` (preserving STATUS_NOT_A_DIRECTORY,
//   STATUS_OBJECT_PATH_NOT_FOUND, STATUS_ACCESS_DENIED, etc.).
// - Rewrites any non-zero NT_SUCCESS reply code to STATUS_INVALID_PARAMETER
//   with `*out_info = 0`.
// - On STATUS_SUCCESS, rejects `orig_disposition > FILE_OVERWRITE_IF` and
//   validates `reply_info` against `open_target_dir` and the effective
//   disposition (downgrading `FILE_OPEN_IF` to `FILE_OPEN` when
//   `is_read_only && !open_target_dir`, matching
//   DokanCoreEffectiveCreateOptions and dokan/create.c):
//   - `open_target_dir`: {FILE_EXISTS, FILE_DOES_NOT_EXIST}
//   - FILE_OPEN: {FILE_OPENED}
//   - FILE_CREATE: {FILE_CREATED}
//   - FILE_OPEN_IF: {FILE_OPENED, FILE_CREATED}
//   - FILE_OVERWRITE: {FILE_OVERWRITTEN}
//   - FILE_OVERWRITE_IF: {FILE_OVERWRITTEN, FILE_CREATED}
//   - FILE_SUPERSEDE: {FILE_SUPERSEDED, FILE_CREATED}
//   Any other value rewrites `*out_status` to STATUS_INVALID_PARAMETER and
//   `*out_info` to 0.
// - On !NT_SUCCESS, preserves FILE_EXISTS only on STATUS_OBJECT_NAME_COLLISION
//   and FILE_DOES_NOT_EXIST on all other !NT_SUCCESS statuses (matching
//   dokan/create.c), clamping any other value to 0.
// Returns false on NULL output pointers.
bool DokanCoreNormalizeCreateReply(uint32_t reply_status, uint64_t reply_info,
                                   bool is_read_only, uint32_t orig_disposition,
                                   bool open_target_dir, uint32_t *out_status,
                                   uint64_t *out_info);

// Validates DOKAN_CREATE_REPLY_DIRECTORY on a STATUS_SUCCESS IRP_MJ_CREATE
// reply against the live FCB state, effective disposition, and request options
// (`effective_disposition` is passed explicitly; bits 24..31 of
// `create_options` are ignored):
// - Rejects `effective_disposition > FILE_OVERWRITE_IF`.
// - Rejects `reply_is_dir` or FILE_DIRECTORY_FILE when `fcb_known_file` is true
//   (a non-directory FCB with UncleanCount > 0 or a non-NULL
//   DataSectionObject / ImageSectionObject).
// - Rejects `!reply_is_dir` when `fcb_is_dir` is true (DOKAN_FILE_DIRECTORY is
//   already set on the FCB).
// - When `open_target_dir` is true (SL_OPEN_TARGET_DIRECTORY parent open),
//   requires `reply_is_dir` and ignores FILE_NON_DIRECTORY_FILE and destructive
//   dispositions.
// - When `open_target_dir` is false, rejects `reply_is_dir` on destructive
//   dispositions (FILE_SUPERSEDE, FILE_OVERWRITE, FILE_OVERWRITE_IF; [MS-FSA]
//   2.1.5.1.2), FILE_DIRECTORY_FILE with `!reply_is_dir`, and
//   FILE_NON_DIRECTORY_FILE with `reply_is_dir` (or `fcb_is_dir`).
//   FILE_CREATED with `reply_is_dir` and without FILE_DIRECTORY_FILE remains
//   permitted so directory-index creates (`::$INDEX_ALLOCATION` /
//   `:$I30:$INDEX_ALLOCATION`) can succeed.
// Callers must not derive `fcb_known_file` from sticky EverOpened or
// OpenCount > 1: GC-window resurrection clears DOKAN_FILE_DIRECTORY while
// keeping EverOpened, and concurrent first creates of a directory increment
// OpenCount before UncleanCount.
bool DokanCoreValidateCreateReplyDirectory(uint32_t create_options,
                                           uint32_t effective_disposition,
                                           bool open_target_dir,
                                           bool fcb_is_dir, bool fcb_known_file,
                                           bool reply_is_dir);

// Validates EVENT_INFORMATION.Operation.Create.{Flags, Reserved0} and, on
// NT_SUCCESS replies (`is_success == true`), the reported EndOfFile and
// AllocationSize pair:
// - Rejects unknown Flags bits and non-zero Reserved0 on both success and
//   failure replies.
// - On success, requires EndOfFile >= 0 and AllocationSize >= 0 when
//   DOKAN_CORE_CREATE_REPLY_HAS_SIZES is set, and both == 0 when clear.
bool DokanCoreValidateCreateReplyFlags(uint32_t flags, uint32_t reserved0,
                                       bool is_success, int64_t end_of_file,
                                       int64_t allocation_size);

// Validates EVENT_INFORMATION.Operation.Create.GrantedAccess on an NT_SUCCESS
// IRP_MJ_CREATE reply. When `has_granted_access` is true, callers must map any
// GENERIC_* bits in `remaining` beforehand (e.g. via RtlMapGenericMask with
// IoGetFileObjectGenericMapping); when false, only MAXIMUM_ALLOWED is inspected
// in `remaining`.
// - When `!has_granted_access`: rejects non-zero `granted`, and rejects
//   `MAXIMUM_ALLOWED` opens when `require_on_max_allowed` is true, with
//   STATUS_INVALID_PARAMETER.
// - When `has_granted_access`: restricts strictly to opens where `remaining`
//   contains `MAXIMUM_ALLOWED`; rejects `MAXIMUM_ALLOWED`, `GENERIC_*`, and any
//   bit outside `FILE_ALL_ACCESS | ((remaining | prev) &
//   ACCESS_SYSTEM_SECURITY)` with STATUS_INVALID_PARAMETER; rejects replies
//   missing any explicit bit of `remaining & ~MAXIMUM_ALLOWED` from
//   `granted | prev`, or with `(granted | prev) == 0`, with
//   STATUS_ACCESS_DENIED.
uint32_t DokanCoreValidateCreateGrantedAccess(bool has_granted_access,
                                              uint32_t granted,
                                              uint32_t remaining, uint32_t prev,
                                              bool require_on_max_allowed);

// Returns true iff a non-destructive create requests a non-empty subset of
// DOKAN_CORE_ATTRIBUTE_ONLY_ACCESS_MASK (FILE_READ_ATTRIBUTES,
// FILE_WRITE_ATTRIBUTES, SYNCHRONIZE). NTFS excludes peer opens with only these
// bits when counting handles for exclusive FSCTL_REQUEST_OPLOCK (RW / RWH).
bool DokanCoreIsAttributeOnlyAccess(uint32_t access_mask,
                                    bool is_destructive_create);

// Computes the OpenCount passed to FsRtlOplockFsctrl for an exclusive oplock
// request. Caller must ensure the requester is still counted in
// total_open_or_pending (not FO_CLEANUP_COMPLETE). Legacy oplocks (Level 1,
// Batch, Filter) count every open and admitted create. Modern
// FSCTL_REQUEST_OPLOCK (RW / RWH) excludes peer attribute-only opens. Unlike
// NTFS (which omits an attribute-only requester beside a single
// non-attribute-only peer), this still counts the requester itself so an
// exclusive oplock never coexists with another non-attribute-only open (see
// DokanLockNeedsOplockCheck in sys/lock.c). Falls back to
// total_open_or_pending without subtraction when attr_only_open_or_pending is
// inconsistent with total_open_or_pending or requester_is_attr_only.
uint32_t DokanCoreExclusiveOplockOpenCount(uint32_t total_open_or_pending,
                                           uint32_t attr_only_open_or_pending,
                                           bool requester_is_attr_only,
                                           bool is_modern_request);

#ifdef __cplusplus
}
#endif

#endif  // DOKAN_CORE_CREATE_RULES_H_
