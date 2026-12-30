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

#ifndef DOKAN_CORE_FILEINFO_RULES_H_
#define DOKAN_CORE_FILEINFO_RULES_H_

#include "core_types.h"

#ifdef __cplusplus
extern "C" {
#endif

// Private WDK mirrors pinned via _Static_assert in sys/abi_static_asserts.c.
#define DOKAN_CORE_STATUS_NOT_SUPPORTED 0xC00000BBu

// FileDispositionInformationEx flags ([MS-FSCC] 2.4.12 / WDK <ntddk.h>).
#define DOKAN_CORE_FILE_DISPOSITION_DO_NOT_DELETE 0x00000000u
#define DOKAN_CORE_FILE_DISPOSITION_DELETE 0x00000001u
#define DOKAN_CORE_FILE_DISPOSITION_POSIX_SEMANTICS 0x00000002u
#define DOKAN_CORE_FILE_DISPOSITION_FORCE_IMAGE_SECTION_CHECK 0x00000004u
#define DOKAN_CORE_FILE_DISPOSITION_ON_CLOSE 0x00000008u
#define DOKAN_CORE_FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE 0x00000010u

#define DOKAN_CORE_VALID_FILE_DISPOSITION_EX_FLAGS         \
  (DOKAN_CORE_FILE_DISPOSITION_DELETE |                    \
   DOKAN_CORE_FILE_DISPOSITION_POSIX_SEMANTICS |           \
   DOKAN_CORE_FILE_DISPOSITION_FORCE_IMAGE_SECTION_CHECK | \
   DOKAN_CORE_FILE_DISPOSITION_ON_CLOSE |                  \
   DOKAN_CORE_FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE)

// FileRenameInformationEx flags ([MS-FSCC] 2.4.43 / WDK <ntifs.h>).
#define DOKAN_CORE_FILE_RENAME_REPLACE_IF_EXISTS 0x00000001u
#define DOKAN_CORE_FILE_RENAME_POSIX_SEMANTICS 0x00000002u
#define DOKAN_CORE_FILE_RENAME_SUPPRESS_PIN_STATE_INHERITANCE 0x00000004u
#define DOKAN_CORE_FILE_RENAME_SUPPRESS_STORAGE_RESERVE_INHERITANCE 0x00000008u
#define DOKAN_CORE_FILE_RENAME_NO_INCREASE_AVAILABLE_SPACE 0x00000010u
#define DOKAN_CORE_FILE_RENAME_NO_DECREASE_AVAILABLE_SPACE 0x00000020u
#define DOKAN_CORE_FILE_RENAME_IGNORE_READONLY_ATTRIBUTE 0x00000040u
#define DOKAN_CORE_FILE_RENAME_FORCE_RESIZE_TARGET_SR 0x00000080u
#define DOKAN_CORE_FILE_RENAME_FORCE_RESIZE_SOURCE_SR 0x00000100u

#define DOKAN_CORE_VALID_FILE_RENAME_EX_FLAGS                    \
  (DOKAN_CORE_FILE_RENAME_REPLACE_IF_EXISTS |                    \
   DOKAN_CORE_FILE_RENAME_POSIX_SEMANTICS |                      \
   DOKAN_CORE_FILE_RENAME_SUPPRESS_PIN_STATE_INHERITANCE |       \
   DOKAN_CORE_FILE_RENAME_SUPPRESS_STORAGE_RESERVE_INHERITANCE | \
   DOKAN_CORE_FILE_RENAME_NO_INCREASE_AVAILABLE_SPACE |          \
   DOKAN_CORE_FILE_RENAME_NO_DECREASE_AVAILABLE_SPACE |          \
   DOKAN_CORE_FILE_RENAME_IGNORE_READONLY_ATTRIBUTE |            \
   DOKAN_CORE_FILE_RENAME_FORCE_RESIZE_TARGET_SR |               \
   DOKAN_CORE_FILE_RENAME_FORCE_RESIZE_SOURCE_SR)

// Result of validating FileDispositionInformation /
// FileDispositionInformationEx.
typedef struct _DOKAN_CORE_DISPOSITION_DECISION {
  uint32_t status;
  bool forward_to_usermode;
  bool clear_ccb_delete_on_close;
} DOKAN_CORE_DISPOSITION_DECISION;

// Validates FileRenameInformationEx Flags against the defined WDK <ntifs.h>
// mask (0x000001FF). Returns DOKAN_CORE_STATUS_SUCCESS or
// DOKAN_CORE_STATUS_NOT_SUPPORTED when any undefined bit is set.
uint32_t DokanCoreValidateRenameExFlags(uint32_t flags);

// Validates FileDispositionInformation (`is_ex == false`, where any non-zero
// `raw_flags` represents DeleteFile != FALSE) and FileDispositionInformationEx
// (`is_ex == true`) per [MS-FSA] 2.1.5.15.3 / 2.1.5.15.4 and NTFS semantics:
// - Rejects undefined FileDispositionInformationEx bits with
//   DOKAN_CORE_STATUS_NOT_SUPPORTED before checking current FCB/CCB state.
//   Note: DOKAN_CORE_FILE_DISPOSITION_POSIX_SEMANTICS is accepted here as a
//   defined NTFS bit; DokanPrepareDispositionDispatch (sys/fileinfo.c) rejects
//   it with DOKAN_CORE_STATUS_NOT_SUPPORTED until POSIX disposition is added.
// - For FILE_DISPOSITION_ON_CLOSE (which operates solely on the handle's
//   FILE_DELETE_ON_CLOSE state, never on FCB delete-pending):
//   - With FILE_DISPOSITION_DELETE: rejects with
//     DOKAN_CORE_STATUS_NOT_SUPPORTED when `!ccb_delete_on_close`; otherwise
//     succeeds without forwarding so the FCB is not marked delete-pending
//     before cleanup.
//   - Without FILE_DISPOSITION_DELETE (FILE_DISPOSITION_DO_NOT_DELETE): when
//     `ccb_delete_on_close` is true, sets both `clear_ccb_delete_on_close` and
//     `forward_to_usermode` so user-mode backends that latched
//     FILE_DELETE_ON_CLOSE at create time can clear their per-handle state
//     before the kernel clears DOKAN_DELETE_ON_CLOSE on successful completion;
//     when false, succeeds as a no-op without forwarding.
// - Otherwise, sets `forward_to_usermode` iff `delete_requested !=
//   fcb_delete_pending`.
// Returns false when `out` is NULL.
bool DokanCoreValidateDisposition(bool is_ex, uint32_t raw_flags,
                                  bool ccb_delete_on_close,
                                  bool fcb_delete_pending,
                                  DOKAN_CORE_DISPOSITION_DECISION *out);

// Validates FilePositionInformation.CurrentByteOffset per [MS-FSA] 2.1.5.15.10:
// rejects negative offsets and, when `no_intermediate_buffering` is true and
// `sector_size > 0`, offsets that are not an integer multiple of `sector_size`,
// returning DOKAN_CORE_STATUS_INVALID_PARAMETER.
uint32_t DokanCoreValidatePositionInfo(int64_t byte_offset,
                                       bool no_intermediate_buffering,
                                       uint32_t sector_size);

// Validates a requested FileEndOfFileInformation or FileAllocationInformation
// byte size, rejecting negative values with
// DOKAN_CORE_STATUS_INVALID_PARAMETER.
uint32_t DokanCoreValidateSetFileSize(int64_t new_size);

#ifdef __cplusplus
}
#endif

#endif  // DOKAN_CORE_FILEINFO_RULES_H_
