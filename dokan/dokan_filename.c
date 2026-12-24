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

#include "dokan_filename.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "core/path_rules.h"

#define DOKAN_FILENAME_BUCKET_MASK (DOKAN_FILENAME_BUCKET_COUNT - 1u)
_Static_assert(DOKAN_FILENAME_BUCKET_COUNT > 0 &&
                   (DOKAN_FILENAME_BUCKET_COUNT &
                    (DOKAN_FILENAME_BUCKET_COUNT - 1)) == 0,
               "DOKAN_FILENAME_BUCKET_COUNT must be a power of two");
_Static_assert(sizeof(WCHAR) == sizeof(uint16_t),
               "WCHAR must be a 16-bit UTF-16 code unit");
#define DOKAN_FNV1A_OFFSET_BASIS 2166136261u
#define DOKAN_FNV1A_PRIME 16777619u

struct _DOKAN_FILENAME_SLOT {
  LIST_ENTRY BucketEntry;
  LIST_ENTRY AllEntry;
  PDOKAN_SHARED_FILENAME Current;
  SIZE_T OpenRefs;
  UINT32 Hash;
  BOOLEAN Replaced;
};

typedef struct _DOKAN_RENAME_UPDATE {
  PDOKAN_FILENAME_SLOT Slot;
  PDOKAN_SHARED_FILENAME NewStr;
  PDOKAN_SHARED_FILENAME OldStr;
  UINT32 NewHash;
} DOKAN_RENAME_UPDATE;

static WCHAR NTAPI DefaultUpcaseWchar(WCHAR SourceCharacter) {
  if (SourceCharacter >= L'a' && SourceCharacter <= L'z') {
    return (WCHAR)(SourceCharacter - L'a' + L'A');
  }
  return SourceCharacter;
}

static WCHAR FoldChar(const DOKAN_FILENAME_TABLE *Table, WCHAR Ch) {
  return Table->CaseSensitive ? Ch : Table->UpcaseFn(Ch);
}

static VOID NormalizePathSlice(const DOKAN_FILENAME_TABLE *Table,
                               LPCWSTR FileName, LPCWSTR *OutStart,
                               size_t *OutLength) {
  LPCWSTR start = FileName;
  size_t len = wcslen(start);
  while (len >= 2 && start[0] == L'\\' && start[1] == L'\\') {
    ++start;
    --len;
  }
  while (len > 1 && start[len - 1] == L'\\') {
    --len;
  }
  if (Table->UseAltStream && len > 0 && len <= SIZE_MAX / sizeof(uint16_t)) {
    // Match kernel FCB keying (sys/create.c and sys/fileinfo.c) so :$DATA and
    // ::$DATA aliases share one slot across renames.
    len = DokanCoreTrimDefaultDataStream((const uint16_t *)start,
                                         len * sizeof(uint16_t)) /
          sizeof(uint16_t);
  }
  *OutStart = start;
  *OutLength = len;
}

static BOOL IsVolumeRootSlice(LPCWSTR Data, size_t Length) {
  return Length == 1 && Data[0] == L'\\';
}

static UINT32 HashSlice(const DOKAN_FILENAME_TABLE *Table, LPCWSTR Data,
                        size_t Length) {
  UINT32 hash = DOKAN_FNV1A_OFFSET_BASIS;
  for (size_t i = 0; i < Length; ++i) {
    UINT32 folded = (UINT32)FoldChar(Table, Data[i]);
    hash ^= folded & 0xFFu;
    hash *= DOKAN_FNV1A_PRIME;
    hash ^= (folded >> 8) & 0xFFu;
    hash *= DOKAN_FNV1A_PRIME;
  }
  return hash;
}

static BOOL SlicesEqualFolded(const DOKAN_FILENAME_TABLE *Table, LPCWSTR Left,
                              size_t LeftLength, LPCWSTR Right,
                              size_t RightLength) {
  if (LeftLength != RightLength) {
    return FALSE;
  }
  if (Table->CaseSensitive) {
    return LeftLength == 0 || wmemcmp(Left, Right, LeftLength) == 0;
  }
  for (size_t i = 0; i < LeftLength; ++i) {
    if (Table->UpcaseFn(Left[i]) != Table->UpcaseFn(Right[i])) {
      return FALSE;
    }
  }
  return TRUE;
}

static BOOL IsDescendantPath(const DOKAN_FILENAME_TABLE *Table,
                             const DOKAN_SHARED_FILENAME *Candidate,
                             const DOKAN_SHARED_FILENAME *Prefix) {
  if (Candidate->Length <= Prefix->Length) {
    return FALSE;
  }
  WCHAR sep = Candidate->Buffer[Prefix->Length];
  if (sep != L'\\' && sep != L':') {
    return FALSE;
  }
  return SlicesEqualFolded(Table, Candidate->Buffer, Prefix->Length,
                           Prefix->Buffer, Prefix->Length);
}

static PDOKAN_SHARED_FILENAME AllocSharedFilenameParts(LPCWSTR Prefix,
                                                       size_t PrefixLen,
                                                       LPCWSTR Suffix,
                                                       size_t SuffixLen) {
  const size_t headerSize = offsetof(DOKAN_SHARED_FILENAME, Buffer);
  const size_t maxChars = (SIZE_MAX - headerSize) / sizeof(WCHAR) - 1;
  if (PrefixLen > maxChars || SuffixLen > maxChars - PrefixLen) {
    return NULL;
  }
  const size_t totalLen = PrefixLen + SuffixLen;
  PDOKAN_SHARED_FILENAME str = (PDOKAN_SHARED_FILENAME)malloc(
      headerSize + (totalLen + 1) * sizeof(WCHAR));
  if (str == NULL) {
    return NULL;
  }
  str->RefCount = 1;
  str->Length = totalLen;
  if (PrefixLen > 0) {
    memcpy(str->Buffer, Prefix, PrefixLen * sizeof(WCHAR));
  }
  if (SuffixLen > 0) {
    memcpy(str->Buffer + PrefixLen, Suffix, SuffixLen * sizeof(WCHAR));
  }
  str->Buffer[totalLen] = L'\0';
  return str;
}

static PDOKAN_SHARED_FILENAME AllocSharedFilename(LPCWSTR Source,
                                                  size_t Length) {
  return AllocSharedFilenameParts(Source, Length, NULL, 0);
}

static BOOL FindNthChar(LPCWSTR Data, size_t Length, WCHAR Target,
                        size_t Occurrence, size_t *OutIndex) {
  size_t seen = 0;
  for (size_t i = 0; i < Length; ++i) {
    if (Data[i] == Target) {
      ++seen;
      if (seen == Occurrence) {
        *OutIndex = i;
        return TRUE;
      }
    }
  }
  return FALSE;
}

static PDOKAN_SHARED_FILENAME AllocRelocatedFilename(
    const DOKAN_SHARED_FILENAME *NewPrefix, size_t NewPrefixLen,
    const DOKAN_SHARED_FILENAME *Candidate, size_t OldPrefixLen) {
  return AllocSharedFilenameParts(NewPrefix->Buffer, NewPrefixLen,
                                  Candidate->Buffer + OldPrefixLen,
                                  Candidate->Length - OldPrefixLen);
}

static PDOKAN_SHARED_FILENAME DokanFilenameStringRetain(
    PDOKAN_SHARED_FILENAME FileName) {
  if (FileName != NULL) {
    InterlockedIncrement(&FileName->RefCount);
  }
  return FileName;
}

static PDOKAN_FILENAME_SLOT FindActiveSlotLocked(
    const DOKAN_FILENAME_TABLE *Table, LPCWSTR Data, size_t Length,
    UINT32 Hash) {
  const LIST_ENTRY *bucket = &Table->Buckets[Hash & DOKAN_FILENAME_BUCKET_MASK];
  for (PLIST_ENTRY entry = bucket->Flink; entry != bucket;
       entry = entry->Flink) {
    PDOKAN_FILENAME_SLOT slot =
        CONTAINING_RECORD(entry, DOKAN_FILENAME_SLOT, BucketEntry);
    if (!slot->Replaced && slot->Hash == Hash && slot->Current != NULL &&
        SlicesEqualFolded(Table, slot->Current->Buffer, slot->Current->Length,
                          Data, Length)) {
      return slot;
    }
  }
  return NULL;
}

static VOID InsertSlotBucketLocked(PDOKAN_FILENAME_TABLE Table,
                                   PDOKAN_FILENAME_SLOT Slot) {
  InsertHeadList(&Table->Buckets[Slot->Hash & DOKAN_FILENAME_BUCKET_MASK],
                 &Slot->BucketEntry);
}

static VOID DisplaceOccupantLocked(PDOKAN_FILENAME_TABLE Table,
                                   const DOKAN_FILENAME_SLOT *MovingSlot,
                                   const DOKAN_SHARED_FILENAME *TargetStr,
                                   UINT32 TargetHash) {
  PDOKAN_FILENAME_SLOT occupant = FindActiveSlotLocked(
      Table, TargetStr->Buffer, TargetStr->Length, TargetHash);
  if (occupant != NULL && occupant != MovingSlot) {
    RemoveEntryList(&occupant->BucketEntry);
    InitializeListHead(&occupant->BucketEntry);
    occupant->Replaced = TRUE;
  }
}

static VOID DisplaceTargetSubtreeLocked(PDOKAN_FILENAME_TABLE Table,
                                        const DOKAN_FILENAME_SLOT *RootSlot,
                                        const DOKAN_SHARED_FILENAME *NewRootStr,
                                        UINT32 NewRootHash) {
  for (PLIST_ENTRY entry = Table->AllSlots.Flink; entry != &Table->AllSlots;
       entry = entry->Flink) {
    PDOKAN_FILENAME_SLOT slot =
        CONTAINING_RECORD(entry, DOKAN_FILENAME_SLOT, AllEntry);
    if (slot == RootSlot || slot->Replaced || slot->Current == NULL) {
      continue;
    }
    const BOOL exactMatch =
        slot->Hash == NewRootHash &&
        SlicesEqualFolded(Table, slot->Current->Buffer, slot->Current->Length,
                          NewRootStr->Buffer, NewRootStr->Length);
    if (exactMatch || IsDescendantPath(Table, slot->Current, NewRootStr)) {
      RemoveEntryList(&slot->BucketEntry);
      InitializeListHead(&slot->BucketEntry);
      slot->Replaced = TRUE;
    }
  }
}

static VOID FreeRenameUpdates(DOKAN_RENAME_UPDATE *Updates, size_t Count,
                              BOOL ReleaseNew) {
  if (Updates == NULL) {
    return;
  }
  for (size_t i = 0; i < Count; ++i) {
    PDOKAN_SHARED_FILENAME str = Updates[i].OldStr;
    if (ReleaseNew) {
      str = Updates[i].NewStr;
    }
    DokanFilenameStringRelease(str);
  }
  free(Updates);
}

static BOOL GrowRenameUpdates(DOKAN_RENAME_UPDATE **Updates, size_t *Capacity,
                              size_t Count) {
  if (Count < *Capacity) {
    return TRUE;
  }
  size_t newCapacity = *Capacity == 0 ? 8 : (*Capacity) * 2;
  if (newCapacity < *Capacity ||
      newCapacity > SIZE_MAX / sizeof(DOKAN_RENAME_UPDATE)) {
    return FALSE;
  }
  DOKAN_RENAME_UPDATE *grown = (DOKAN_RENAME_UPDATE *)realloc(
      *Updates, newCapacity * sizeof(DOKAN_RENAME_UPDATE));
  if (grown == NULL) {
    return FALSE;
  }
  *Updates = grown;
  *Capacity = newCapacity;
  return TRUE;
}

static BOOL CollectDescendantUpdatesLocked(
    const DOKAN_FILENAME_TABLE *Table, const DOKAN_FILENAME_SLOT *RootSlot,
    const DOKAN_SHARED_FILENAME *OldPrefix,
    const DOKAN_SHARED_FILENAME *NewPrefix, size_t NewPrefixLen,
    DOKAN_RENAME_UPDATE **OutUpdates, size_t *OutCount) {
  DOKAN_RENAME_UPDATE *updates = NULL;
  size_t count = 0;
  size_t capacity = 0;

  for (PLIST_ENTRY entry = Table->AllSlots.Flink; entry != &Table->AllSlots;
       entry = entry->Flink) {
    PDOKAN_FILENAME_SLOT candidate =
        CONTAINING_RECORD(entry, DOKAN_FILENAME_SLOT, AllEntry);
    if (candidate == RootSlot || candidate->Replaced ||
        candidate->Current == NULL ||
        !IsDescendantPath(Table, candidate->Current, OldPrefix)) {
      continue;
    }
    if (!GrowRenameUpdates(&updates, &capacity, count)) {
      FreeRenameUpdates(updates, count, /*ReleaseNew=*/TRUE);
      return FALSE;
    }
    PDOKAN_SHARED_FILENAME relocated = AllocRelocatedFilename(
        NewPrefix, NewPrefixLen, candidate->Current, OldPrefix->Length);
    if (relocated == NULL) {
      FreeRenameUpdates(updates, count, /*ReleaseNew=*/TRUE);
      return FALSE;
    }
    updates[count].Slot = candidate;
    updates[count].NewStr = relocated;
    updates[count].OldStr = NULL;
    updates[count].NewHash =
        HashSlice(Table, relocated->Buffer, relocated->Length);
    ++count;
  }

  *OutUpdates = updates;
  *OutCount = count;
  return TRUE;
}

typedef enum _DOKAN_DISPLACE_MODE {
  DOKAN_DISPLACE_NONE = 0,
  DOKAN_DISPLACE_EXACT,
  DOKAN_DISPLACE_SUBTREE,
} DOKAN_DISPLACE_MODE;

static BOOL IsSameFileStreamToDefault(const DOKAN_FILENAME_TABLE *Table,
                                      const DOKAN_SHARED_FILENAME *OldStr,
                                      const DOKAN_SHARED_FILENAME *NewStr) {
  return wmemchr(NewStr->Buffer, L':', NewStr->Length) == NULL &&
         IsDescendantPath(Table, OldStr, NewStr) &&
         OldStr->Buffer[NewStr->Length] == L':';
}

static DOKAN_DISPLACE_MODE SelectRenameScope(
    const DOKAN_FILENAME_TABLE *Table, const DOKAN_SHARED_FILENAME *OldStr,
    const DOKAN_SHARED_FILENAME *NewStr, BOOL SameKey, BOOL Replaced,
    BOOL *OutRelocateDescendants) {
  const BOOL oldHasColon =
      wmemchr(OldStr->Buffer, L':', OldStr->Length) != NULL;
  const BOOL newHasColon =
      wmemchr(NewStr->Buffer, L':', NewStr->Length) != NULL;
  // Moving a file's default stream to a named stream (\f -> \f:s) renames only
  // that stream; sibling alternate streams (\f:other) stay untouched.
  const BOOL isDefaultStreamRename = !oldHasColon &&
                                     IsDescendantPath(Table, NewStr, OldStr) &&
                                     NewStr->Buffer[OldStr->Length] == L':';

  BOOL skipDescendants = isDefaultStreamRename;
  BOOL displaceExact = FALSE;
  if (Table->UseAltStream) {
    // All :$DATA aliases already share one slot, so match sys/util/fcb.c:
    // stream-source renames never relocate descendants (such as
    // \d:$I30:$INDEX_ALLOCATION under \d:$I30), and stream-source or
    // stream-target renames displace only the exact target slot.
    skipDescendants = skipDescendants || oldHasColon;
    displaceExact = oldHasColon || newHasColon;
  } else if (IsSameFileStreamToDefault(Table, OldStr, NewStr)) {
    skipDescendants = TRUE;
    displaceExact = TRUE;
  }

  *OutRelocateDescendants = !Replaced && !skipDescendants;
  if (SameKey && !Replaced) {
    return DOKAN_DISPLACE_NONE;
  }
  return displaceExact ? DOKAN_DISPLACE_EXACT : DOKAN_DISPLACE_SUBTREE;
}

static VOID ApplyRenameUpdatesLocked(PDOKAN_FILENAME_TABLE Table,
                                     PDOKAN_FILENAME_SLOT RootSlot,
                                     PDOKAN_SHARED_FILENAME NewRootStr,
                                     UINT32 NewRootHash,
                                     DOKAN_DISPLACE_MODE DisplaceMode,
                                     DOKAN_RENAME_UPDATE *Updates,
                                     size_t UpdateCount) {
  if (DisplaceMode == DOKAN_DISPLACE_EXACT) {
    DisplaceOccupantLocked(Table, RootSlot, NewRootStr, NewRootHash);
  } else if (DisplaceMode == DOKAN_DISPLACE_SUBTREE) {
    DisplaceTargetSubtreeLocked(Table, RootSlot, NewRootStr, NewRootHash);
  }
  if (!RootSlot->Replaced) {
    RemoveEntryList(&RootSlot->BucketEntry);
  }
  RootSlot->Replaced = FALSE;
  RootSlot->Current = NewRootStr;
  RootSlot->Hash = NewRootHash;
  InsertSlotBucketLocked(Table, RootSlot);

  for (size_t i = 0; i < UpdateCount; ++i) {
    PDOKAN_FILENAME_SLOT desc = Updates[i].Slot;
    if (Updates[i].NewHash == NewRootHash &&
        SlicesEqualFolded(Table, Updates[i].NewStr->Buffer,
                          Updates[i].NewStr->Length, NewRootStr->Buffer,
                          NewRootStr->Length)) {
      // Avoid duplicating or evicting RootSlot when a stream alias (e.g.
      // \f:old:$DATA -> \f:new:$DATA) folds onto the renamed root key.
      if (!desc->Replaced) {
        RemoveEntryList(&desc->BucketEntry);
        InitializeListHead(&desc->BucketEntry);
      }
      Updates[i].OldStr = desc->Current;
      desc->Replaced = TRUE;
      desc->Current = Updates[i].NewStr;
      desc->Hash = Updates[i].NewHash;
      continue;
    }
    DisplaceOccupantLocked(Table, desc, Updates[i].NewStr, Updates[i].NewHash);
    if (!desc->Replaced) {
      RemoveEntryList(&desc->BucketEntry);
    }
    Updates[i].OldStr = desc->Current;
    desc->Replaced = FALSE;
    desc->Current = Updates[i].NewStr;
    desc->Hash = Updates[i].NewHash;
    InsertSlotBucketLocked(Table, desc);
  }
}

VOID DokanFilenameTableInit(PDOKAN_FILENAME_TABLE Table, BOOL CaseSensitive,
                            BOOL UseAltStream, DOKAN_UPCASE_WCHAR_FN UpcaseFn) {
  if (Table == NULL) {
    return;
  }
  InitializeSRWLock(&Table->Lock);
  for (size_t i = 0; i < DOKAN_FILENAME_BUCKET_COUNT; ++i) {
    InitializeListHead(&Table->Buckets[i]);
  }
  InitializeListHead(&Table->AllSlots);
  Table->CaseSensitive = CaseSensitive != FALSE;
  Table->UseAltStream = UseAltStream != FALSE;
  Table->UpcaseFn = UpcaseFn != NULL ? UpcaseFn : &DefaultUpcaseWchar;
}

VOID DokanFilenameTableDestroy(PDOKAN_FILENAME_TABLE Table) {
  if (Table == NULL) {
    return;
  }
  while (!IsListEmpty(&Table->AllSlots)) {
    PLIST_ENTRY entry = RemoveHeadList(&Table->AllSlots);
    PDOKAN_FILENAME_SLOT slot =
        CONTAINING_RECORD(entry, DOKAN_FILENAME_SLOT, AllEntry);
    DokanFilenameStringRelease(slot->Current);
    free(slot);
  }
  for (size_t i = 0; i < DOKAN_FILENAME_BUCKET_COUNT; ++i) {
    InitializeListHead(&Table->Buckets[i]);
  }
}

PDOKAN_FILENAME_SLOT
DokanFilenameTablePrepare(const DOKAN_FILENAME_TABLE *Table, LPCWSTR FileName) {
  if (Table == NULL || FileName == NULL) {
    return NULL;
  }
  LPCWSTR start = NULL;
  size_t len = 0;
  NormalizePathSlice(Table, FileName, &start, &len);
  if (len == 0) {
    return NULL;
  }

  PDOKAN_FILENAME_SLOT slot = (PDOKAN_FILENAME_SLOT)malloc(sizeof(*slot));
  if (slot == NULL) {
    return NULL;
  }
  PDOKAN_SHARED_FILENAME str = AllocSharedFilename(start, len);
  if (str == NULL) {
    free(slot);
    return NULL;
  }
  InitializeListHead(&slot->BucketEntry);
  InitializeListHead(&slot->AllEntry);
  slot->Current = str;
  slot->OpenRefs = 0;
  slot->Hash = HashSlice(Table, str->Buffer, str->Length);
  slot->Replaced = FALSE;
  return slot;
}

VOID DokanFilenameTableDiscard(PDOKAN_FILENAME_SLOT Prepared) {
  if (Prepared == NULL) {
    return;
  }
  DokanFilenameStringRelease(Prepared->Current);
  free(Prepared);
}

PDOKAN_FILENAME_SLOT DokanFilenameTableCommit(PDOKAN_FILENAME_TABLE Table,
                                              PDOKAN_FILENAME_SLOT Prepared) {
  if (Prepared == NULL) {
    return NULL;
  }
  if (Table == NULL) {
    DokanFilenameTableDiscard(Prepared);
    return NULL;
  }

  PDOKAN_FILENAME_SLOT result = NULL;
  PDOKAN_FILENAME_SLOT discard = NULL;

  AcquireSRWLockExclusive(&Table->Lock);
  PDOKAN_FILENAME_SLOT existing =
      FindActiveSlotLocked(Table, Prepared->Current->Buffer,
                           Prepared->Current->Length, Prepared->Hash);
  if (existing != NULL) {
    ++existing->OpenRefs;
    result = existing;
    discard = Prepared;
  } else {
    Prepared->OpenRefs = 1;
    Prepared->Replaced = FALSE;
    InsertSlotBucketLocked(Table, Prepared);
    InsertTailList(&Table->AllSlots, &Prepared->AllEntry);
    result = Prepared;
  }
  ReleaseSRWLockExclusive(&Table->Lock);

  DokanFilenameTableDiscard(discard);
  return result;
}

VOID DokanFilenameTableDetach(PDOKAN_FILENAME_TABLE Table,
                              PDOKAN_FILENAME_SLOT *SlotPtr) {
  if (Table == NULL || SlotPtr == NULL || *SlotPtr == NULL) {
    return;
  }
  PDOKAN_FILENAME_SLOT slot = *SlotPtr;
  *SlotPtr = NULL;
  PDOKAN_FILENAME_SLOT toFree = NULL;

  AcquireSRWLockExclusive(&Table->Lock);
  if (slot->OpenRefs > 0) {
    --slot->OpenRefs;
  }
  if (slot->OpenRefs == 0) {
    if (!slot->Replaced) {
      RemoveEntryList(&slot->BucketEntry);
    }
    RemoveEntryList(&slot->AllEntry);
    toFree = slot;
  }
  ReleaseSRWLockExclusive(&Table->Lock);

  DokanFilenameTableDiscard(toFree);
}

PDOKAN_SHARED_FILENAME DokanFilenameTableAcquire(PDOKAN_FILENAME_TABLE Table,
                                                 PDOKAN_FILENAME_SLOT Slot) {
  if (Table == NULL || Slot == NULL) {
    return NULL;
  }
  AcquireSRWLockShared(&Table->Lock);
  PDOKAN_SHARED_FILENAME fileName = DokanFilenameStringRetain(Slot->Current);
  ReleaseSRWLockShared(&Table->Lock);
  return fileName;
}

VOID DokanFilenameStringRelease(PDOKAN_SHARED_FILENAME FileName) {
  if (FileName != NULL && InterlockedDecrement(&FileName->RefCount) == 0) {
    free(FileName);
  }
}

BOOL DokanFilenameTableRename(PDOKAN_FILENAME_TABLE Table,
                              PDOKAN_FILENAME_SLOT Slot, LPCWSTR NewFileName) {
  if (Table == NULL || Slot == NULL || NewFileName == NULL) {
    return FALSE;
  }

  LPCWSTR newStart = NULL;
  size_t newLen = 0;
  NormalizePathSlice(Table, NewFileName, &newStart, &newLen);
  if (newLen == 0 || IsVolumeRootSlice(newStart, newLen)) {
    return FALSE;
  }

  PDOKAN_SHARED_FILENAME newStr = AllocSharedFilename(newStart, newLen);
  if (newStr == NULL) {
    return FALSE;
  }
  const UINT32 newHash = HashSlice(Table, newStr->Buffer, newStr->Length);

  DOKAN_RENAME_UPDATE *updates = NULL;
  size_t updateCount = 0;

  AcquireSRWLockExclusive(&Table->Lock);
  PDOKAN_SHARED_FILENAME oldRootStr = Slot->Current;
  if (oldRootStr == NULL || oldRootStr->Length == 0 ||
      IsVolumeRootSlice(oldRootStr->Buffer, oldRootStr->Length)) {
    ReleaseSRWLockExclusive(&Table->Lock);
    DokanFilenameStringRelease(newStr);
    return FALSE;
  }

  if (!Slot->Replaced && oldRootStr->Length == newStr->Length &&
      wmemcmp(oldRootStr->Buffer, newStr->Buffer, oldRootStr->Length) == 0) {
    ReleaseSRWLockExclusive(&Table->Lock);
    DokanFilenameStringRelease(newStr);
    return TRUE;
  }

  const BOOL sameKey =
      Slot->Hash == newHash &&
      SlicesEqualFolded(Table, oldRootStr->Buffer, oldRootStr->Length,
                        newStr->Buffer, newStr->Length);
  BOOL relocateDescendants = FALSE;
  const DOKAN_DISPLACE_MODE displaceMode = SelectRenameScope(
      Table, oldRootStr, newStr, sameKey, Slot->Replaced, &relocateDescendants);
  size_t relocPrefixLen = newStr->Length;
  if (relocateDescendants &&
      wmemchr(oldRootStr->Buffer, L':', oldRootStr->Length) != NULL) {
    size_t secondColonIdx = 0;
    if (FindNthChar(newStr->Buffer, newStr->Length, L':', 2, &secondColonIdx)) {
      relocPrefixLen = secondColonIdx;
    }
  }
  if (relocateDescendants &&
      !CollectDescendantUpdatesLocked(Table, Slot, oldRootStr, newStr,
                                      relocPrefixLen, &updates, &updateCount)) {
    ReleaseSRWLockExclusive(&Table->Lock);
    DokanFilenameStringRelease(newStr);
    return FALSE;
  }

  ApplyRenameUpdatesLocked(Table, Slot, newStr, newHash, displaceMode, updates,
                           updateCount);
  ReleaseSRWLockExclusive(&Table->Lock);

  DokanFilenameStringRelease(oldRootStr);
  FreeRenameUpdates(updates, updateCount, /*ReleaseNew=*/FALSE);
  return TRUE;
}
