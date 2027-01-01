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

#include "dokani.h"

#include <assert.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define DOKAN_DIR_LIST_DEFAULT_ENTRY_CAPACITY 128
#define DOKAN_DIR_LIST_DEFAULT_NAMES_CAPACITY 4096
#define DOKAN_DIR_LIST_POOL_MAX_ENTRY_CAPACITY 2048
#define DOKAN_DIR_LIST_POOL_MAX_NAMES_CAPACITY 65536
#define DOKAN_MAX_DIR_NAME_CHARS (USHRT_MAX / sizeof(WCHAR))

/** \cond */
typedef struct _DOKAN_DIR_ENTRY {
  DOKAN_FIND_DATA Data;
  size_t NameOffset;
  ULONG NameChars;
} DOKAN_DIR_ENTRY, *PDOKAN_DIR_ENTRY;

struct _DOKAN_DIR_LIST {
  PDOKAN_DIR_ENTRY Entries;
  size_t EntryCount;
  size_t EntryCapacity;
  PWCHAR Names;
  size_t NamesUsed;
  size_t NamesCapacity;
};
/** \endcond */

C_ASSERT(DOKAN_DIR_LIST_DEFAULT_ENTRY_CAPACITY <=
         SIZE_MAX / sizeof(DOKAN_DIR_ENTRY));
C_ASSERT(DOKAN_DIR_LIST_DEFAULT_NAMES_CAPACITY <= SIZE_MAX / sizeof(WCHAR));
C_ASSERT(DOKAN_MAX_DIR_NAME_CHARS * sizeof(WCHAR) <= USHRT_MAX);

static BOOL DokanDirList_EnsureBufferCapacity(PVOID *Buffer, size_t *Capacity,
                                              size_t Used, size_t Additional,
                                              size_t ElemSize,
                                              size_t DefaultCapacity) {
  assert(Buffer != NULL && Capacity != NULL && ElemSize > 0);
  if (Additional > SIZE_MAX - Used) {
    return FALSE;
  }
  size_t required = Used + Additional;
  if (required <= *Capacity) {
    return TRUE;
  }
  size_t maxElems = SIZE_MAX / ElemSize;
  if (required > maxElems) {
    return FALSE;
  }
  size_t newCapacity = *Capacity;
  if (newCapacity < DefaultCapacity) {
    newCapacity = DefaultCapacity;
  }
  while (newCapacity < required) {
    if (newCapacity > maxElems / 2) {
      newCapacity = required;
      break;
    }
    newCapacity *= 2;
  }
  PVOID newBuffer = realloc(*Buffer, newCapacity * ElemSize);
  if (newBuffer == NULL) {
    return FALSE;
  }
  *Buffer = newBuffer;
  *Capacity = newCapacity;
  return TRUE;
}

static BOOL DokanDirList_EnsureCapacity(PDOKAN_DIR_LIST DirList,
                                        size_t AdditionalEntries,
                                        size_t AdditionalWchars) {
  PVOID entriesBuf = DirList->Entries;
  if (!DokanDirList_EnsureBufferCapacity(
          &entriesBuf, &DirList->EntryCapacity, DirList->EntryCount,
          AdditionalEntries, sizeof(DOKAN_DIR_ENTRY),
          DOKAN_DIR_LIST_DEFAULT_ENTRY_CAPACITY)) {
    return FALSE;
  }
  DirList->Entries = (PDOKAN_DIR_ENTRY)entriesBuf;

  PVOID namesBuf = DirList->Names;
  if (!DokanDirList_EnsureBufferCapacity(
          &namesBuf, &DirList->NamesCapacity, DirList->NamesUsed,
          AdditionalWchars, sizeof(WCHAR),
          DOKAN_DIR_LIST_DEFAULT_NAMES_CAPACITY)) {
    return FALSE;
  }
  DirList->Names = (PWCHAR)namesBuf;
  return TRUE;
}

static VOID DokanDirEntry_Init(PDOKAN_DIR_ENTRY Entry,
                               const DOKAN_FIND_DATA *FindData,
                               size_t NameOffset, ULONG NameChars) {
  Entry->Data = *FindData;
  Entry->Data.StructSize = (ULONG)sizeof(DOKAN_FIND_DATA);
  Entry->Data.FileName = NULL;
  Entry->NameOffset = NameOffset;
  Entry->NameChars = NameChars;
}

PDOKAN_DIR_LIST DokanDirList_Alloc(VOID) {
  PDOKAN_DIR_LIST dirList = (PDOKAN_DIR_LIST)malloc(sizeof(DOKAN_DIR_LIST));
  if (dirList == NULL) {
    DbgPrintW(L"DOKAN_DIR_LIST allocation failed.\n");
    return NULL;
  }
  dirList->Entries = (PDOKAN_DIR_ENTRY)malloc(
      DOKAN_DIR_LIST_DEFAULT_ENTRY_CAPACITY * sizeof(DOKAN_DIR_ENTRY));
  if (dirList->Entries == NULL) {
    DbgPrintW(L"DOKAN_DIR_LIST Entries allocation failed.\n");
    free(dirList);
    return NULL;
  }
  dirList->Names =
      (PWCHAR)malloc(DOKAN_DIR_LIST_DEFAULT_NAMES_CAPACITY * sizeof(WCHAR));
  if (dirList->Names == NULL) {
    DbgPrintW(L"DOKAN_DIR_LIST Names allocation failed.\n");
    free(dirList->Entries);
    free(dirList);
    return NULL;
  }
  dirList->EntryCount = 0;
  dirList->EntryCapacity = DOKAN_DIR_LIST_DEFAULT_ENTRY_CAPACITY;
  dirList->NamesUsed = 0;
  dirList->NamesCapacity = DOKAN_DIR_LIST_DEFAULT_NAMES_CAPACITY;
  return dirList;
}

VOID DokanDirList_Free(PDOKAN_DIR_LIST DirList) {
  if (DirList == NULL) {
    return;
  }
  free(DirList->Entries);
  free(DirList->Names);
  free(DirList);
}

VOID DokanDirList_Clear(PDOKAN_DIR_LIST DirList) {
  assert(DirList != NULL);
  DirList->EntryCount = 0;
  DirList->NamesUsed = 0;
}

BOOL DokanDirList_IsOversized(const DOKAN_DIR_LIST *DirList) {
  return DirList != NULL &&
         (DirList->EntryCapacity > DOKAN_DIR_LIST_POOL_MAX_ENTRY_CAPACITY ||
          DirList->NamesCapacity > DOKAN_DIR_LIST_POOL_MAX_NAMES_CAPACITY);
}

NTSTATUS DokanDirList_PushBack(PDOKAN_DIR_LIST DirList,
                               const DOKAN_FIND_DATA *FindData) {
  if (DirList == NULL || FindData == NULL || FindData->FileName == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  size_t nameChars = wcsnlen(FindData->FileName, DOKAN_MAX_DIR_NAME_CHARS + 1);
  if (nameChars == 0) {
    return STATUS_INVALID_PARAMETER;
  }
  if (nameChars > DOKAN_MAX_DIR_NAME_CHARS) {
    return STATUS_NAME_TOO_LONG;
  }
  size_t nameWithNul = nameChars + 1;
  if (!DokanDirList_EnsureCapacity(DirList, 1, nameWithNul)) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  size_t nameOffset = DirList->NamesUsed;
  RtlCopyMemory(DirList->Names + nameOffset, FindData->FileName,
                nameChars * sizeof(WCHAR));
  DirList->Names[nameOffset + nameChars] = L'\0';
  DokanDirEntry_Init(&DirList->Entries[DirList->EntryCount], FindData,
                     nameOffset, (ULONG)nameChars);
  DirList->NamesUsed += nameWithNul;
  DirList->EntryCount += 1;
  return STATUS_SUCCESS;
}

BOOL DokanDirList_PrependDotEntries(PDOKAN_DIR_LIST DirList,
                                    const DOKAN_FIND_DATA *Items,
                                    size_t Count) {
  assert(DirList != NULL && (Count == 0 || Items != NULL));
  if (Count == 0) {
    return TRUE;
  }
  size_t totalNameWchars = 0;
  for (size_t i = 0; i < Count; ++i) {
    if (Items[i].FileName == NULL) {
      return FALSE;
    }
    size_t nameChars = wcsnlen(Items[i].FileName, DOKAN_MAX_DIR_NAME_CHARS + 1);
    if (nameChars == 0 || nameChars > DOKAN_MAX_DIR_NAME_CHARS ||
        nameChars + 1 > SIZE_MAX - totalNameWchars) {
      return FALSE;
    }
    totalNameWchars += nameChars + 1;
  }
  if (!DokanDirList_EnsureCapacity(DirList, Count, totalNameWchars)) {
    return FALSE;
  }
  if (DirList->EntryCount > 0) {
    memmove(&DirList->Entries[Count], &DirList->Entries[0],
            DirList->EntryCount * sizeof(DOKAN_DIR_ENTRY));
  }
  for (size_t i = 0; i < Count; ++i) {
    size_t nameChars = wcslen(Items[i].FileName);
    size_t nameOffset = DirList->NamesUsed;
    RtlCopyMemory(DirList->Names + nameOffset, Items[i].FileName,
                  nameChars * sizeof(WCHAR));
    DirList->Names[nameOffset + nameChars] = L'\0';
    DirList->NamesUsed += nameChars + 1;
    DokanDirEntry_Init(&DirList->Entries[i], &Items[i], nameOffset,
                       (ULONG)nameChars);
  }
  DirList->EntryCount += Count;
  return TRUE;
}

size_t DokanDirList_GetCount(const DOKAN_DIR_LIST *DirList) {
  assert(DirList != NULL);
  return DirList->EntryCount;
}

VOID DokanDirList_GetItem(const DOKAN_DIR_LIST *DirList, size_t Index,
                          PDOKAN_FIND_DATA OutFindData, PULONG OutNameChars) {
  assert(DirList != NULL && OutFindData != NULL && Index < DirList->EntryCount);
  const DOKAN_DIR_ENTRY *entry = &DirList->Entries[Index];
  assert(entry->NameOffset < DirList->NamesUsed);
  *OutFindData = entry->Data;
  OutFindData->FileName = DirList->Names + entry->NameOffset;
  if (OutNameChars != NULL) {
    *OutNameChars = entry->NameChars;
  }
}

LPCWSTR DokanDirList_GetName(const DOKAN_DIR_LIST *DirList, size_t Index,
                             PULONG OutNameChars) {
  assert(DirList != NULL && Index < DirList->EntryCount);
  const DOKAN_DIR_ENTRY *entry = &DirList->Entries[Index];
  assert(entry->NameOffset < DirList->NamesUsed);
  if (OutNameChars != NULL) {
    *OutNameChars = entry->NameChars;
  }
  return DirList->Names + entry->NameOffset;
}

VOID DokanDirList_MoveEntry(PDOKAN_DIR_LIST DirList, size_t DstIndex,
                            size_t SrcIndex) {
  assert(DirList != NULL && DstIndex < DirList->EntryCount &&
         SrcIndex < DirList->EntryCount);
  if (DstIndex != SrcIndex) {
    DirList->Entries[DstIndex] = DirList->Entries[SrcIndex];
  }
}

VOID DokanDirList_Truncate(PDOKAN_DIR_LIST DirList, size_t NewCount) {
  assert(DirList != NULL && NewCount <= DirList->EntryCount);
  DirList->EntryCount = NewCount;
}
