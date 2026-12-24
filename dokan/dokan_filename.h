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

#ifndef DOKAN_FILENAME_H_
#define DOKAN_FILENAME_H_

#include <windows.h>

#include <stddef.h>

#include "list.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DOKAN_FILENAME_BUCKET_COUNT 256

/** Callback folding a single UTF-16 code unit to uppercase. */
typedef WCHAR(NTAPI *DOKAN_UPCASE_WCHAR_FN)(WCHAR SourceCharacter);

/**
 * Immutable reference-counted NUL-terminated UTF-16 path string shared across
 * open handles and active IRP dispatches.
 */
typedef struct _DOKAN_SHARED_FILENAME {
  volatile LONG RefCount;
  size_t Length;
  WCHAR Buffer[1];
} DOKAN_SHARED_FILENAME, *PDOKAN_SHARED_FILENAME;

/** Opaque per-path slot shared by sibling open handles to the same name. */
typedef struct _DOKAN_FILENAME_SLOT DOKAN_FILENAME_SLOT, *PDOKAN_FILENAME_SLOT;

/**
 * Per-mount hash table mapping normalized open paths to shared filename slots.
 * CaseSensitive, UseAltStream, and UpcaseFn are fixed at initialization for
 * the mount lifetime. When UseAltStream is TRUE, default-data-stream suffixes
 * (:$DATA and ::$DATA) are trimmed during normalization to match kernel FCB
 * keying.
 */
typedef struct _DOKAN_FILENAME_TABLE {
  SRWLOCK Lock;
  LIST_ENTRY Buckets[DOKAN_FILENAME_BUCKET_COUNT];
  LIST_ENTRY AllSlots;
  BOOL CaseSensitive;
  BOOL UseAltStream;
  DOKAN_UPCASE_WCHAR_FN UpcaseFn;
} DOKAN_FILENAME_TABLE, *PDOKAN_FILENAME_TABLE;

/** Initializes Table in place; NULL UpcaseFn selects ASCII folding. */
VOID DokanFilenameTableInit(PDOKAN_FILENAME_TABLE Table, BOOL CaseSensitive,
                            BOOL UseAltStream, DOKAN_UPCASE_WCHAR_FN UpcaseFn);

/** Releases all remaining slots and strings after all workers have stopped. */
VOID DokanFilenameTableDestroy(PDOKAN_FILENAME_TABLE Table);

/**
 * Normalizes FileName and allocates an uncommitted slot outside Table->Lock.
 * Returns NULL if Table or FileName is NULL, FileName is empty, or allocation
 * fails.
 */
PDOKAN_FILENAME_SLOT
DokanFilenameTablePrepare(const DOKAN_FILENAME_TABLE *Table, LPCWSTR FileName);

/** Frees an uncommitted slot returned by DokanFilenameTablePrepare. */
VOID DokanFilenameTableDiscard(PDOKAN_FILENAME_SLOT Prepared);

/**
 * Publishes Prepared into Table (infallible for non-NULL Table and Prepared).
 * Reuses a matching active slot (discarding Prepared outside Table->Lock) or
 * inserts Prepared with an open reference count of 1.
 */
PDOKAN_FILENAME_SLOT DokanFilenameTableCommit(PDOKAN_FILENAME_TABLE Table,
                                              PDOKAN_FILENAME_SLOT Prepared);

/**
 * Clears *SlotPtr and releases one open reference, freeing the slot and its
 * current string outside Table->Lock once the open reference count reaches 0.
 */
VOID DokanFilenameTableDetach(PDOKAN_FILENAME_TABLE Table,
                              PDOKAN_FILENAME_SLOT *SlotPtr);

/**
 * Returns a retained immutable snapshot of Slot's current path, or NULL if
 * Table, Slot, or the slot's string is NULL.
 */
PDOKAN_SHARED_FILENAME DokanFilenameTableAcquire(PDOKAN_FILENAME_TABLE Table,
                                                 PDOKAN_FILENAME_SLOT Slot);

/** Decrements FileName's reference count and frees it at 0 (NULL-safe). */
VOID DokanFilenameStringRelease(PDOKAN_SHARED_FILENAME FileName);

/**
 * Atomically updates Slot (and, for non-replaced file or directory moves,
 * active descendant and alternate-stream slots) to reflect a completed rename
 * to NewFileName, displacing any active target slot and its descendants or
 * streams. Same-file default-stream renames (\f -> \f:s) update only Slot, and
 * same-file stream-to-default renames (\f:s -> \f) update only Slot and
 * displace only \f. When UseAltStream is TRUE, stream-source renames update
 * only Slot and stream-source or stream-target renames (including
 * \f:s -> \f::$DATA and \d:foo -> \d:$I30:$DATA) displace only the exact target
 * slot, leaving sibling streams and non-$DATA stream types (such as
 * \d:$I30:$INDEX_ALLOCATION) active. Returns FALSE without mutating Table on
 * invalid input, empty or volume-root source/target, or allocation failure.
 */
BOOL DokanFilenameTableRename(PDOKAN_FILENAME_TABLE Table,
                              PDOKAN_FILENAME_SLOT Slot, LPCWSTR NewFileName);

#ifdef __cplusplus
}
#endif

#endif  // DOKAN_FILENAME_H_
