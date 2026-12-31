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

#ifndef DOKAN_OPEN_TABLE_H_
#define DOKAN_OPEN_TABLE_H_

#include <windows.h>

#include "list.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DOKAN_OPEN_TABLE_SHARD_BITS 6u
#define DOKAN_OPEN_TABLE_SHARD_COUNT (1u << DOKAN_OPEN_TABLE_SHARD_BITS)
#define DOKAN_OPEN_TABLE_BUCKETS_PER_SHARD 64u
#define DOKAN_OPEN_TABLE_MAX_SEQ \
  ((1ULL << (64u - DOKAN_OPEN_TABLE_SHARD_BITS)) - 1ULL)

/**
 * Intrusive handle-table entry embedded in each DOKAN_OPEN_INFO.
 *
 * CreateSerialNumber must be populated by the caller before
 * DokanOpenTableInsert (and is preserved by Insert, cleared by
 * DokanOpenEntryInit). ClosePending, OrphanCleanupPending, and CloseProcessId
 * are written by DokanOpenTableTakeForClose or DokanOpenTableTakeForOrphan
 * before the table's reference is dropped; read them only after
 * DokanOpenEntryRelease returns TRUE.
 */
typedef struct _DOKAN_OPEN_ENTRY {
  LIST_ENTRY BucketEntry;
  ULONG64 OpenId;
  ULONG64 CreateSerialNumber;
  volatile LONG RefCount;
  ULONG CloseProcessId;
  BOOL ClosePending;
  BOOL OrphanCleanupPending;
} DOKAN_OPEN_ENTRY, *PDOKAN_OPEN_ENTRY;

/** Single lock-striped shard of a DOKAN_OPEN_TABLE. */
typedef struct _DOKAN_OPEN_TABLE_SHARD {
  SRWLOCK Lock;
  ULONG64 NextSeq;
  BOOL Wrapped;
  LIST_ENTRY Buckets[DOKAN_OPEN_TABLE_BUCKETS_PER_SHARD];
} DOKAN_OPEN_TABLE_SHARD, *PDOKAN_OPEN_TABLE_SHARD;

/**
 * Per-mount sharded hash table mapping opaque non-zero 64-bit OpenIds to live
 * DOKAN_OPEN_ENTRY records. Shards are heap-allocated once in
 * DokanOpenTableInit so insertions stay allocation-free and infallible.
 */
typedef struct _DOKAN_OPEN_TABLE {
  PDOKAN_OPEN_TABLE_SHARD Shards;
  volatile LONG NextShard;
} DOKAN_OPEN_TABLE, *PDOKAN_OPEN_TABLE;

/** Resets Entry to an unlinked state with OpenId 0 and RefCount 0. */
VOID DokanOpenEntryInit(PDOKAN_OPEN_ENTRY Entry);

/**
 * Allocates and initializes Table's shard array. Returns FALSE (leaving
 * Table->Shards NULL) if Table is NULL or allocation fails.
 */
BOOL DokanOpenTableInit(PDOKAN_OPEN_TABLE Table);

/**
 * Unlinks all remaining entries and frees Table's shard array. Call only after
 * all worker threads accessing Table have stopped. When OutOrphans is
 * non-NULL, initializes it and moves every remaining entry's BucketEntry onto
 * it (transferring each entry's table reference of 1); otherwise re-initializes
 * each entry's BucketEntry in place. Safe on NULL or already-destroyed tables.
 */
VOID DokanOpenTableDestroy(PDOKAN_OPEN_TABLE Table, PLIST_ENTRY OutOrphans);

/**
 * Publishes Entry with an initial table-owned reference count of 1 and returns
 * its assigned non-zero OpenId. Entry must be initialized via
 * DokanOpenEntryInit and not currently inserted. Returns 0 only if Table is
 * NULL, Table is uninitialized, or Entry is NULL.
 */
ULONG64 DokanOpenTableInsert(PDOKAN_OPEN_TABLE Table, PDOKAN_OPEN_ENTRY Entry);

/**
 * Looks up OpenId and acquires one caller-owned reference. Returns NULL if
 * Table is NULL or uninitialized, OpenId is invalid (including 0), or the
 * entry is absent or already removed by DokanOpenTableTakeForClose or
 * DokanOpenTableTakeForOrphan.
 */
PDOKAN_OPEN_ENTRY DokanOpenTableAcquire(PDOKAN_OPEN_TABLE Table,
                                        ULONG64 OpenId);

/**
 * Atomically removes OpenId from Table, records CloseProcessId and sets
 * ClosePending to TRUE, and transfers the table's reference to the caller.
 * Subsequent Acquire, TakeForClose, or TakeForOrphan calls for OpenId return
 * NULL. Returns NULL if Table is NULL or uninitialized, OpenId is invalid, or
 * OpenId is absent.
 */
PDOKAN_OPEN_ENTRY DokanOpenTableTakeForClose(PDOKAN_OPEN_TABLE Table,
                                             ULONG64 OpenId,
                                             ULONG CloseProcessId);

/**
 * Atomically removes OpenId from Table only when ExpectedCreateSerial is
 * non-zero and matches Entry->CreateSerialNumber, leaving the entry intact on
 * mismatch. On match, sets ClosePending and OrphanCleanupPending to TRUE and
 * CloseProcessId to 0, and transfers the table's reference to the caller.
 * Subsequent Acquire, TakeForClose, or TakeForOrphan calls for OpenId return
 * NULL. Returns NULL if Table is NULL or uninitialized, OpenId is invalid,
 * ExpectedCreateSerial is 0, OpenId is absent, or CreateSerialNumber differs.
 */
PDOKAN_OPEN_ENTRY DokanOpenTableTakeForOrphan(PDOKAN_OPEN_TABLE Table,
                                              ULONG64 OpenId,
                                              ULONG64 ExpectedCreateSerial);

/**
 * Releases one reference acquired from DokanOpenTableAcquire,
 * DokanOpenTableTakeForClose, DokanOpenTableTakeForOrphan, or
 * DokanOpenTableDestroy. Returns TRUE when the reference count drops to 0,
 * granting the caller exclusive ownership to destroy or recycle Entry (and
 * synchronizing with all prior releases, TakeForClose, and TakeForOrphan).
 * Returns FALSE if Entry is NULL or references remain.
 */
BOOL DokanOpenEntryRelease(PDOKAN_OPEN_ENTRY Entry);

#ifdef __cplusplus
}
#endif

#endif  // DOKAN_OPEN_TABLE_H_
