/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2020 - 2026 Google, Inc.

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

#ifndef DOKAN_DIR_LIST_H_
#define DOKAN_DIR_LIST_H_

#include "dokan.h"

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Opaque packed directory enumeration list (descriptors + WCHAR name arena). */
typedef struct _DOKAN_DIR_LIST DOKAN_DIR_LIST, *PDOKAN_DIR_LIST;

/** Allocates a new empty directory list with default initial capacities. */
PDOKAN_DIR_LIST DokanDirList_Alloc(VOID);

/** Frees a directory list and its internal descriptor and name buffers. */
VOID DokanDirList_Free(PDOKAN_DIR_LIST DirList);

/** Resets entry count and name arena usage to zero without freeing buffers. */
VOID DokanDirList_Clear(PDOKAN_DIR_LIST DirList);

/** Returns TRUE if internal buffer capacities exceed pool retention limits. */
BOOL DokanDirList_IsOversized(const DOKAN_DIR_LIST *DirList);

/**
 * Appends a directory entry, copying its non-empty NUL-terminated FileName
 * (at most 32767 WCHARs) into the internal arena.
 */
NTSTATUS DokanDirList_PushBack(PDOKAN_DIR_LIST DirList,
                               const DOKAN_FIND_DATA *FindData);

/**
 * Atomically prepends synthetic directory entries (such as "." and "..")
 * to the front of the list.
 */
BOOL DokanDirList_PrependDotEntries(PDOKAN_DIR_LIST DirList,
                                    const DOKAN_FIND_DATA *Items, size_t Count);

/** Returns the number of entries currently stored in the directory list. */
size_t DokanDirList_GetCount(const DOKAN_DIR_LIST *DirList);

/**
 * Populates OutFindData with the entry at Index, pointing OutFindData->FileName
 * into the list's internal arena, and optionally returns its WCHAR length.
 */
VOID DokanDirList_GetItem(const DOKAN_DIR_LIST *DirList, size_t Index,
                          PDOKAN_FIND_DATA OutFindData, PULONG OutNameChars);

/**
 * Returns the NUL-terminated entry name at Index and optionally its WCHAR
 * length (excluding the NUL terminator).
 */
LPCWSTR DokanDirList_GetName(const DOKAN_DIR_LIST *DirList, size_t Index,
                             PULONG OutNameChars);

/** Moves the descriptor at SrcIndex into DstIndex during in-place compaction. */
VOID DokanDirList_MoveEntry(PDOKAN_DIR_LIST DirList, size_t DstIndex,
                            size_t SrcIndex);

/** Shrinks the logical entry count to NewCount (must be <= current count). */
VOID DokanDirList_Truncate(PDOKAN_DIR_LIST DirList, size_t NewCount);

#ifdef __cplusplus
}
#endif

#endif // DOKAN_DIR_LIST_H_
