/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2020 - 2025 Google, Inc.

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

#ifndef FCB_H_
#define FCB_H_

#include "../dokan.h"

// Decrements the OpenCount and RefCount on the given Fcb, which either deletes
// it or schedules it for garbage collection if RefCount becomes 0.
NTSTATUS
DokanFreeFCB(__in PDokanVCB Vcb, __in PDokanFCB Fcb);

// Attempts to add a transient lifetime reference (RefCount) to an active FCB
// without modifying OpenCount. Must be called while holding Vcb->Resource
// (shared or exclusive). Returns FALSE if the FCB has no active handles or is
// already tearing down/scheduled for garbage collection. On TRUE, the caller
// must call DokanUnpinFcb(Vcb, Fcb) after releasing Vcb->Resource.
BOOLEAN DokanTryPinFcb(__in PDokanFCB Fcb);

// Releases a transient reference acquired by DokanTryPinFcb. Must NOT be called
// while holding Vcb->Resource, because dropping the final reference acquires
// Vcb->Resource exclusively to schedule garbage collection or delete the FCB.
VOID DokanUnpinFcb(__in PDokanVCB Vcb, __in PDokanFCB Fcb);

// Return the FCB instance attached to FileName if already present in the
// VolumeControlBlock Fcb table, or allocate and insert a new FCB with an owned
// copy of FileName. Caller retains ownership of FileName->Buffer.
PDokanFCB DokanGetFCB(__in PREQUEST_CONTEXT RequestContext,
                      __in const UNICODE_STRING *FileName);

// Starts the FCB garbage collector thread for the given volume when
// FcbGarbageCollectionIntervalMs is nonzero. Returns STATUS_SUCCESS when
// disabled (leaving Vcb->FcbGarbageCollectorThread NULL) or started (leaving it
// non-NULL).
NTSTATUS DokanStartFcbGarbageCollector(__in PDokanVCB Vcb);

// Schedules the given FCB for garbage collection, and returns whether
// scheduling it was successful. Fails when garbage collection is disabled,
// ReplacedByRename is set, Unlinked is set, or RenameOutcomeUnknown is set.
// Must be called with the VCB locked RW.
BOOLEAN DokanScheduleFcbForGarbageCollection(__in PDokanVCB Vcb,
                                             __in PDokanFCB Fcb);

// Cancels the scheduled garbage collection of the given FCB. This is a no-op if
// collection was never scheduled. It must be called with the VCB locked RW. The
// NewFileName must match the current Fcb->FileName (same length, possibly
// different casing) so casing is refreshed in place without taking ownership of
// NewFileName->Buffer.
VOID DokanCancelFcbGarbageCollection(__in PDokanFCB Fcb,
                                     __in const UNICODE_STRING *NewFileName);

// Forces FCB garbage collection (if enabled) and returns whether anything was
// deleted as a consequence. This must be called with the VCB locked RW.
BOOLEAN DokanForceFcbGarbageCollection(__in PDokanVCB Vcb);

// Deletes the given FCB with no questions asked. This should only be used as a
// helper by e.g. the garbage collector, and not by an I/O handling function.
// The VCB and FCB must both be locked RW when this is called. After it returns,
// do not unlock the FCB.
VOID DokanDeleteFcb(__in PDokanVCB Vcb, __in PDokanFCB Fcb,
                    __in BOOLEAN RemoveFromTable);

// Comparison callback routine for the AVL table.
// Both pointers are FCB. Return the compare result based on the FileName.
RTL_GENERIC_COMPARE_RESULTS DokanCompareFcb(__in struct _RTL_AVL_TABLE* Table,
                                            __in PVOID FirstStruct,
                                            __in PVOID SecondStruct);

// Allocation callback routine for the AVL table.
// The size requested contains the AVL node header and the data.
PVOID DokanAllocateFcbAvl(__in struct _RTL_AVL_TABLE* Table,
                          __in CLONG ByteSize);

// Deallocation callback routine for the AVL table.
VOID DokanFreeFcbAvl(__in struct _RTL_AVL_TABLE* Table, __in PVOID Buffer);

// Returns TRUE if DirFcb is a directory and Vcb->FcbTable contains any proper
// descendant FCB (respecting path-component boundaries and the mount's case
// sensitivity policy) with an open handle (UncleanCount > 0) or an admitted
// in-flight create (PendingCreateCount > 0), observed via a single ReadAcquire8
// of HasOpenOrPendingCreate. Also checks non-Unlinked RenameOutcomeUnknown FCBs
// on Vcb->ReplacedFcbList (ignoring ordinary rename-displaced FCBs) so an
// intervening open/close that detaches a still-open child after a canceled or
// timed-out rename cannot bypass open-descendant rejection before that handle
// closes. Intentionally still checks when DirFcb->ReplacedByRename is TRUE to
// stay conservative for directories left detached by AVL-node-allocation OOM in
// DokanRenameFcb. Acquires and releases Vcb->Resource shared without locking
// any FCB; must be called at PASSIVE_LEVEL with NO FCB locks held.
BOOLEAN DokanHasOpenDescendantFcb(__in PDokanVCB Vcb, __in PDokanFCB DirFcb);

// Prepares Vcb->FcbTable for renaming SourceFcb to NewFileName before the
// caller locks SourceFcb for DokanRenameFcb:
//   1. Evicts GC-queued and removes/detaches live stale descendant FCBs (when
//      SourceFcb is a directory) and alternate-stream FCBs under SourceFcb's
//      vacated key and any displaced NewFileName base key (skipping same-key
//      and same-file stream renames, skipping SourceFcb's old key if SourceFcb
//      is already detached, and skipping stream checks in O(1) when
//      Vcb->StreamFcbCount == 0). Live stale descendant/ADS FCBs are removed
//      from Vcb->FcbTable and marked detached (WriteRelease8) under
//      Vcb->Resource exclusive WITHOUT acquiring each candidate's MainResource,
//      so rename completion on a pull thread cannot deadlock behind a candidate
//      MainResource held across a user-mode round trip (e.g. NtCreateSection or
//      CcFlushCache).
//   2. Evicts any GC-queued conflicting FCB (removing it from
//      Vcb->FcbGarbageList and Vcb->FcbTable) or detaches any live conflicting
//      FCB currently occupying NewFileName in Vcb->FcbTable under that
//      conflicting FCB's exclusive MainResource (leaving its AVL slot for
//      in-place replacement by DokanRenameFcb).
// Must be called at PASSIVE_LEVEL with Vcb->Resource held exclusively and NO
// FCB locks held so single-FCB lock ordering (Vcb->Resource -> single
// Fcb->MainResource) is strictly preserved, keeping
// FsRtlTeardownPerStreamContexts off nested FCB locks while serializing live
// conflicting-target displacement against DokanDispatchCreate.
VOID DokanDetachConflictingRenameTargetLocked(
    __in PDokanVCB Vcb, __in PDokanFCB SourceFcb,
    __in const UNICODE_STRING *NewFileName);

// Update the filename of the given Fcb and re-index it in Vcb->FcbTable.
// On AVL node allocation failure, updates Fcb->FileName and leaves Fcb
// detached (ReplacedByRename = TRUE). Callers must hold Vcb->Resource RW,
// call DokanDetachConflictingRenameTargetLocked before acquiring Fcb RW, and
// hold both Vcb->Resource RW and Fcb->MainResource RW for this call.
VOID DokanRenameFcb(__in PREQUEST_CONTEXT Request, __in PDokanFCB Fcb,
                    __in PWCH FileName, __in USHORT FileNameLength);

// Purges cached data and image sections on all remaining active FCBs (in both
// FcbTable and ReplacedFcbList) during VcbDismountInProgress using fixed stack
// batches (zero pool allocation). Skips CcFlushCache because user-mode I/O is
// already tearing down. Caller must be the sole DokanEventRelease winner and
// must hold no locks.
VOID DokanPurgeVolumeCachedSections(__in PDokanVCB Vcb);

#endif  // FCB_H_
