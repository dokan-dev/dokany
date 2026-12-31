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

#include "dokan_open_table.h"

#include <assert.h>
#include <stddef.h>
#include <stdlib.h>

#define DOKAN_OPEN_TABLE_SHARD_MASK (DOKAN_OPEN_TABLE_SHARD_COUNT - 1u)
#define DOKAN_OPEN_TABLE_BUCKET_MASK (DOKAN_OPEN_TABLE_BUCKETS_PER_SHARD - 1u)

_Static_assert(DOKAN_OPEN_TABLE_SHARD_BITS > 0u &&
                   DOKAN_OPEN_TABLE_SHARD_BITS < 32u,
               "DOKAN_OPEN_TABLE_SHARD_BITS must be in [1, 31]");
_Static_assert(DOKAN_OPEN_TABLE_BUCKETS_PER_SHARD > 0u &&
                   (DOKAN_OPEN_TABLE_BUCKETS_PER_SHARD &
                    (DOKAN_OPEN_TABLE_BUCKETS_PER_SHARD - 1u)) == 0u,
               "DOKAN_OPEN_TABLE_BUCKETS_PER_SHARD must be a power of two");
_Static_assert(DOKAN_OPEN_TABLE_MAX_SEQ > 0ULL,
               "DOKAN_OPEN_TABLE_MAX_SEQ must be non-zero");

static size_t BucketIndexForOpenId(ULONG64 OpenId) {
  return (size_t)((OpenId >> DOKAN_OPEN_TABLE_SHARD_BITS) &
                  DOKAN_OPEN_TABLE_BUCKET_MASK);
}

static PDOKAN_OPEN_TABLE_SHARD ShardForOpenId(const DOKAN_OPEN_TABLE *Table,
                                              ULONG64 OpenId) {
  // Valid OpenIds encode a non-zero sequence number in the upper bits.
  if (Table == NULL || Table->Shards == NULL ||
      (OpenId >> DOKAN_OPEN_TABLE_SHARD_BITS) == 0) {
    return NULL;
  }
  size_t shardIndex = (size_t)(OpenId & DOKAN_OPEN_TABLE_SHARD_MASK);
  return &Table->Shards[shardIndex];
}

// Caller must hold Shard->Lock (shared or exclusive).
static PDOKAN_OPEN_ENTRY FindEntryLocked(const DOKAN_OPEN_TABLE_SHARD *Shard,
                                         ULONG64 OpenId) {
  const LIST_ENTRY *head = &Shard->Buckets[BucketIndexForOpenId(OpenId)];
  for (PLIST_ENTRY link = head->Flink; link != head; link = link->Flink) {
    PDOKAN_OPEN_ENTRY entry =
        CONTAINING_RECORD(link, DOKAN_OPEN_ENTRY, BucketEntry);
    if (entry->OpenId == OpenId) {
      return entry;
    }
  }
  return NULL;
}

// Caller must hold Shard->Lock exclusively.
static ULONG64 AllocateOpenIdLocked(PDOKAN_OPEN_TABLE_SHARD Shard,
                                    size_t ShardIndex) {
  ULONG64 openId = 0;
  do {
    if (Shard->NextSeq >= DOKAN_OPEN_TABLE_MAX_SEQ) {
      Shard->NextSeq = 1;
      Shard->Wrapped = TRUE;
    } else {
      ++Shard->NextSeq;
    }
    openId =
        (Shard->NextSeq << DOKAN_OPEN_TABLE_SHARD_BITS) | (ULONG64)ShardIndex;
  } while (Shard->Wrapped && FindEntryLocked(Shard, openId) != NULL);
  return openId;
}

static VOID DrainShard(PDOKAN_OPEN_TABLE_SHARD Shard, PLIST_ENTRY OutOrphans) {
  for (size_t b = 0; b < DOKAN_OPEN_TABLE_BUCKETS_PER_SHARD; ++b) {
    while (!IsListEmpty(&Shard->Buckets[b])) {
      PLIST_ENTRY link = RemoveHeadList(&Shard->Buckets[b]);
      if (OutOrphans != NULL) {
        InsertTailList(OutOrphans, link);
      } else {
        InitializeListHead(link);
      }
    }
  }
}

VOID DokanOpenEntryInit(PDOKAN_OPEN_ENTRY Entry) {
  if (Entry == NULL) {
    return;
  }
  InitializeListHead(&Entry->BucketEntry);
  Entry->OpenId = 0;
  Entry->CreateSerialNumber = 0;
  Entry->RefCount = 0;
  Entry->CloseProcessId = 0;
  Entry->ClosePending = FALSE;
  Entry->OrphanCleanupPending = FALSE;
}

BOOL DokanOpenTableInit(PDOKAN_OPEN_TABLE Table) {
  if (Table == NULL) {
    return FALSE;
  }
  Table->Shards = NULL;
  Table->NextShard = 0;
  PDOKAN_OPEN_TABLE_SHARD shards = (PDOKAN_OPEN_TABLE_SHARD)calloc(
      DOKAN_OPEN_TABLE_SHARD_COUNT, sizeof(DOKAN_OPEN_TABLE_SHARD));
  if (shards == NULL) {
    return FALSE;
  }
  for (size_t s = 0; s < DOKAN_OPEN_TABLE_SHARD_COUNT; ++s) {
    InitializeSRWLock(&shards[s].Lock);
    for (size_t b = 0; b < DOKAN_OPEN_TABLE_BUCKETS_PER_SHARD; ++b) {
      InitializeListHead(&shards[s].Buckets[b]);
    }
  }
  Table->Shards = shards;
  return TRUE;
}

VOID DokanOpenTableDestroy(PDOKAN_OPEN_TABLE Table, PLIST_ENTRY OutOrphans) {
  if (OutOrphans != NULL) {
    InitializeListHead(OutOrphans);
  }
  if (Table == NULL || Table->Shards == NULL) {
    return;
  }
  for (size_t s = 0; s < DOKAN_OPEN_TABLE_SHARD_COUNT; ++s) {
    DrainShard(&Table->Shards[s], OutOrphans);
  }
  free(Table->Shards);
  Table->Shards = NULL;
  Table->NextShard = 0;
}

ULONG64 DokanOpenTableInsert(PDOKAN_OPEN_TABLE Table, PDOKAN_OPEN_ENTRY Entry) {
  if (Table == NULL || Table->Shards == NULL || Entry == NULL) {
    return 0;
  }
  assert(IsListEmpty(&Entry->BucketEntry));
  assert(Entry->RefCount == 0);

  // Round-robin with a 32-bit atomic spreads single-threaded opens across all
  // shards without requiring 8-byte-aligned InterlockedIncrement64 on Win32.
  size_t shardIndex = (size_t)((ULONG)InterlockedIncrement(&Table->NextShard) &
                               DOKAN_OPEN_TABLE_SHARD_MASK);
  PDOKAN_OPEN_TABLE_SHARD shard = &Table->Shards[shardIndex];

  AcquireSRWLockExclusive(&shard->Lock);
  ULONG64 openId = AllocateOpenIdLocked(shard, shardIndex);
  Entry->OpenId = openId;
  Entry->RefCount = 1;
  Entry->CloseProcessId = 0;
  Entry->ClosePending = FALSE;
  Entry->OrphanCleanupPending = FALSE;
  InsertHeadList(&shard->Buckets[BucketIndexForOpenId(openId)],
                 &Entry->BucketEntry);
  ReleaseSRWLockExclusive(&shard->Lock);
  return openId;
}

PDOKAN_OPEN_ENTRY DokanOpenTableAcquire(PDOKAN_OPEN_TABLE Table,
                                        ULONG64 OpenId) {
  PDOKAN_OPEN_TABLE_SHARD shard = ShardForOpenId(Table, OpenId);
  if (shard == NULL) {
    return NULL;
  }
  AcquireSRWLockShared(&shard->Lock);
  PDOKAN_OPEN_ENTRY entry = FindEntryLocked(shard, OpenId);
  if (entry != NULL) {
    // The table retains 1 reference until TakeForClose or TakeForOrphan unlinks
    // entry under the exclusive shard lock, so RefCount cannot be 0 here.
    LONG refs = InterlockedIncrement(&entry->RefCount);
    assert(refs >= 2);
    (void)refs;
  }
  ReleaseSRWLockShared(&shard->Lock);
  return entry;
}

PDOKAN_OPEN_ENTRY DokanOpenTableTakeForClose(PDOKAN_OPEN_TABLE Table,
                                             ULONG64 OpenId,
                                             ULONG CloseProcessId) {
  PDOKAN_OPEN_TABLE_SHARD shard = ShardForOpenId(Table, OpenId);
  if (shard == NULL) {
    return NULL;
  }
  AcquireSRWLockExclusive(&shard->Lock);
  PDOKAN_OPEN_ENTRY entry = FindEntryLocked(shard, OpenId);
  if (entry != NULL) {
    RemoveEntryList(&entry->BucketEntry);
    InitializeListHead(&entry->BucketEntry);
    entry->CloseProcessId = CloseProcessId;
    entry->ClosePending = TRUE;
    entry->OrphanCleanupPending = FALSE;
  }
  ReleaseSRWLockExclusive(&shard->Lock);
  return entry;
}

PDOKAN_OPEN_ENTRY DokanOpenTableTakeForOrphan(PDOKAN_OPEN_TABLE Table,
                                              ULONG64 OpenId,
                                              ULONG64 ExpectedCreateSerial) {
  if (ExpectedCreateSerial == 0) {
    return NULL;
  }
  PDOKAN_OPEN_TABLE_SHARD shard = ShardForOpenId(Table, OpenId);
  if (shard == NULL) {
    return NULL;
  }
  AcquireSRWLockExclusive(&shard->Lock);
  PDOKAN_OPEN_ENTRY entry = FindEntryLocked(shard, OpenId);
  if (entry != NULL && entry->CreateSerialNumber == ExpectedCreateSerial) {
    RemoveEntryList(&entry->BucketEntry);
    InitializeListHead(&entry->BucketEntry);
    entry->CloseProcessId = 0;
    entry->ClosePending = TRUE;
    entry->OrphanCleanupPending = TRUE;
  } else {
    entry = NULL;
  }
  ReleaseSRWLockExclusive(&shard->Lock);
  return entry;
}

BOOL DokanOpenEntryRelease(PDOKAN_OPEN_ENTRY Entry) {
  if (Entry == NULL) {
    return FALSE;
  }
  LONG remaining = InterlockedDecrement(&Entry->RefCount);
  assert(remaining >= 0);
  return remaining == 0;
}
