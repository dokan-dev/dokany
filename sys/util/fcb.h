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
// scheduling it was successful. Returns FALSE when garbage collection is
// disabled, the FCB was never successfully opened (EverOpened == FALSE),
// ReplacedByRename/Unlinked/RenameOutcomeUnknown/PosixUnlinked is set, or
// retaining it would exceed DOKAN_MAX_FCB_GARBAGE_COUNT or
// DOKAN_MAX_FCB_GARBAGE_BYTES. Never evicts another queued FCB so callers
// preserve single-FCB lock ordering. Must be called with both Vcb->Resource
// and Fcb->MainResource locked RW at RefCount == 0.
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

// Returns TRUE if CandidateName names an alternate stream directly on BaseName
// (BaseName followed by ':').
BOOLEAN DokanIsAlternateStreamName(__in const UNICODE_STRING *BaseName,
                                   __in const UNICODE_STRING *CandidateName,
                                   __in BOOLEAN CaseInsensitive);

// Waits at <= APC_LEVEL with no locks held for Event to become signaled,
// returning STATUS_CANCELLED on IRP cancellation or thread termination and
// STATUS_NO_SUCH_DEVICE if the volume begins unmounting. Uses
// FsRtlCancellableWaitForSingleObject on the IRP's originating thread at
// PASSIVE_LEVEL with a short slice so CancelIoEx (which sets Irp->Cancel
// without alerting when CancelRoutine is NULL) and unmount wake promptly.
_IRQL_requires_max_(APC_LEVEL) NTSTATUS
    DokanWaitForPosixRenameEvent(__in PREQUEST_CONTEXT RequestContext,
                                 __in PKEVENT Event);

// Returns a referenced active POSIX rename fence matching Key (and, when
// MatchStreams is TRUE and UseAltStream is enabled, any fence whose DestName is
// the base path of alternate stream Key), or NULL if none is active. Fast-paths
// in O(1) without locking when Vcb->ActivePosixRenameCount == 0; otherwise
// takes leaf Vcb->PosixRenameResource shared (safe while holding
// Fcb->MainResource or Vcb->Resource). Caller must call
// DokanDereferencePosixRenameFence on a non-NULL return.
_IRQL_requires_(PASSIVE_LEVEL) _Ret_maybenull_ PDOKAN_POSIX_RENAME_FENCE
    DokanFindAndRefPosixRenameFence(__in PDokanVCB Vcb,
                                    __in const UNICODE_STRING *Key,
                                    __in BOOLEAN MatchStreams);

// Drops a reference obtained from DokanFindAndRefPosixRenameFence or
// DokanAcquirePosixRenameFence, freeing Fence when RefCount reaches 0.
VOID DokanDereferencePosixRenameFence(__in PDOKAN_POSIX_RENAME_FENCE Fence);

// Inserts a new active POSIX rename fence for DestName (waiting cancellably if
// another POSIX node-replacing rename already fences DestName) and enforces the
// per-VCB count/byte budget. DestName->Buffer must stay alive until
// DokanReleasePosixRenameFence returns. Must be called at PASSIVE_LEVEL with no
// VCB or FCB locks held.
_IRQL_requires_(PASSIVE_LEVEL) _Success_(NT_SUCCESS(return)) NTSTATUS
    DokanAcquirePosixRenameFence(__in PREQUEST_CONTEXT RequestContext,
                                 __in const UNICODE_STRING *DestName,
                                 _Outptr_ PDOKAN_POSIX_RENAME_FENCE *OutFence);

// Removes Fence from Vcb->ActivePosixRenames (under leaf
// Vcb->PosixRenameResource RW), signals DoneEvent to wake waiting creates and
// renames, and drops the owner's reference. Safe while holding Vcb->Resource
// and/or Fcb->MainResource; must be called at <= APC_LEVEL before freeing the
// buffer backing Fence->DestName.
_IRQL_requires_max_(APC_LEVEL) VOID
    DokanReleasePosixRenameFence(__in_opt PDOKAN_POSIX_RENAME_FENCE Fence);

// Looks up FileName in Vcb->FcbTable under Vcb->Resource exclusive (matching
// the WDK RTL_AVL_TABLE synchronization contract) and pins it with
// DokanTryPinFcb if it is live (not GC-queued, detached, unlinked, or
// RenameOutcomeUnknown) and distinct from ExcludeFcb. Sets *OutIsSameKey when
// ExcludeFcb is attached and already owns FileName, and *OutHasResidentStreams
// when UseAltStream is enabled and Vcb->StreamFcbCount > 0. Must be called at
// PASSIVE_LEVEL with no VCB or FCB locks held; caller must release a non-NULL
// return value via DokanUnpinFcb.
_Ret_maybenull_ PDokanFCB DokanFindAndPinLiveFcb(
    __in PDokanVCB Vcb, __in const UNICODE_STRING *FileName,
    __in_opt PDokanFCB ExcludeFcb, __out PBOOLEAN OutIsSameKey,
    __out PBOOLEAN OutHasResidentStreams);

// Collects and pins all live alternate-stream FCBs directly under BaseName
// (excluding ExcludeFcb, and returning 0 if ExcludeFcb is attached at BaseName)
// under Vcb->Resource exclusive. Uses StackBuf when it fits, or allocates a
// heap array that the caller must free with DokanFree when *OutFcbs !=
// StackBuf. On failure, unpins all collected FCBs and leaves *OutCount == 0.
// Must be called at PASSIVE_LEVEL with no VCB or FCB locks held.
NTSTATUS DokanCollectAndPinAlternateStreamFcbs(
    __in PDokanVCB Vcb, __in const UNICODE_STRING *BaseName,
    __in_opt PDokanFCB ExcludeFcb,
    _Inout_updates_(StackCapacity) PDokanFCB *StackBuf,
    __in ULONG StackCapacity,
    _Outptr_result_buffer_(*OutCount) PDokanFCB **OutFcbs,
    __out PULONG OutCount);

// Latches RenameOutcomeUnknown on the FCB currently occupying DestName and any
// alternate-stream FCBs under DestName, including GC-queued entries (so a
// reopen within the GC grace period cannot inherit stale per-stream contexts or
// cached sizes), skipping SourceFcb and same-key renames of an attached
// SourceFcb. The *Locked variant requires Vcb->Resource exclusive and acquires
// no FCB lock; the unlocked variant acquires Vcb->Resource exclusive and
// requires no FCB lock held.
VOID DokanMarkRenameTargetOutcomeUnknownLocked(
    __in PDokanVCB Vcb, __in_opt PDokanFCB SourceFcb,
    __in const UNICODE_STRING *DestName);
VOID DokanMarkRenameTargetOutcomeUnknown(__in PDokanVCB Vcb,
                                         __in_opt PDokanFCB SourceFcb,
                                         __in const UNICODE_STRING *DestName);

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
//      conflicting FCB's exclusive MainResource (removing it from
//      Vcb->FcbTable when MarkTargetPosixUnlinked is TRUE, or leaving its AVL
//      slot for in-place replacement by DokanRenameFcb otherwise).
// Must be called at PASSIVE_LEVEL with Vcb->Resource held exclusively and NO
// FCB locks held so single-FCB lock ordering (Vcb->Resource -> single
// Fcb->MainResource) is strictly preserved, keeping
// FsRtlTeardownPerStreamContexts off nested FCB locks while serializing live
// conflicting-target displacement against DokanDispatchCreate.
// When MarkTargetPosixUnlinked is TRUE, also marks a displaced live base
// target (and any displaced live destination alternate-stream FCBs) with
// PosixUnlinked = TRUE (skipping entries already Unlinked or
// RenameOutcomeUnknown) and clears active directory-change notification waiters
// on a displaced directory target (including directory-index stream aliases
// such as ::$INDEX_ALLOCATION and even if RenameOutcomeUnknown skipped setting
// PosixUnlinked) so they never observe events from the replacement directory.
// When OutContendedFcb is non-NULL and MarkTargetPosixUnlinked is TRUE, uses
// non-blocking DokanFCBTryLockRW so an IPC pull thread never deadlocks behind
// a target MainResource held across a user-mode round trip (e.g.
// NtCreateSection awaiting FileStandardInformation in the same reply batch);
// returns FALSE with a pinned *OutContendedFcb when the caller must release
// Vcb->Resource, wait on *OutContendedFcb, unpin it, and retry. When
// ForceDetachNonDir is TRUE, contended targets without armed directory-change
// waiters are detached lock-free under Vcb->Resource RW instead of returning
// FALSE. Returns TRUE once all conflicting entries are detached.
BOOLEAN DokanDetachConflictingRenameTargetLocked(
    __in PDokanVCB Vcb, __in PDokanFCB SourceFcb,
    __in const UNICODE_STRING *NewFileName,
    __in BOOLEAN MarkTargetPosixUnlinked, __in BOOLEAN ForceDetachNonDir,
    _Outptr_opt_result_maybenull_ PDokanFCB *OutContendedFcb);

// Update the filename of the given Fcb and re-index it in Vcb->FcbTable.
// On AVL node allocation failure, updates Fcb->FileName and leaves Fcb
// detached (ReplacedByRename = TRUE). Callers must hold Vcb->Resource RW,
// call DokanDetachConflictingRenameTargetLocked before acquiring Fcb RW, and
// hold both Vcb->Resource RW and Fcb->MainResource RW for this call. Briefly
// acquires Vcb->DirNotifyNameLock RW around the Fcb->FileName store to fence
// in-flight FsRtlNotify* readers before the caller frees the old buffer.
VOID DokanRenameFcb(__in PREQUEST_CONTEXT Request, __in PDokanFCB Fcb,
                    __in PWCH FileName, __in USHORT FileNameLength);

// Purges cached data and image sections on all remaining active FCBs (in both
// FcbTable and ReplacedFcbList) during VcbDismountInProgress using fixed stack
// batches (zero pool allocation). Skips CcFlushCache because user-mode I/O is
// already tearing down. Caller must be the sole DokanEventRelease winner and
// must hold no locks.
VOID DokanPurgeVolumeCachedSections(__in PDokanVCB Vcb);

// Internal CCB->Flags bit marking an in-flight IRP_MJ_CLEANUP whose
// FILE_DELETE_ON_CLOSE provisionally holds DOKAN_FCB_STATE_DELETE_PENDING
// pending user-mode Cleanup.Outcome. Never transmitted on the wire (masked out
// by DOKAN_EVENT_FILE_FLAGS_MASK in sys/notification.c and sys/volume.c).
//
// Invariant (guarded by Fcb->MainResource): DOKAN_FCB_STATE_DELETE_PENDING is
// provisional iff it is set and at least one CCB in Fcb->NextCCB carries this
// bit (only CCBs with an in-flight IRP_MJ_CLEANUP may carry it, so
// Fcb->PendingCleanupCount == 0 implies none); it is committed iff it is set
// and zero CCBs carry this bit. Clearing DOKAN_FCB_STATE_DELETE_PENDING must
// always clear this bit on all CCBs. Defined here rather than sys/dokan.h to
// avoid editing sys/dokan.h in this change; hoist into
// DOKAN_INTERNAL_FILE_FLAGS_MASK when sys/dokan.h is next updated.
#define DOKAN_CCB_PROVISIONAL_DELETE_PENDING (1u << 13)
_Static_assert((DOKAN_CCB_PROVISIONAL_DELETE_PENDING &
                (DOKAN_INTERNAL_FILE_FLAGS_MASK |
                 DOKAN_EVENT_FILE_FLAGS_MASK)) == 0u,
               "DOKAN_CCB_PROVISIONAL_DELETE_PENDING overlaps existing "
               "CCB/FCB or wire file flags");

// Returns TRUE if any in-flight cleanup CCB on Fcb still holds a provisional
// FILE_DELETE_ON_CLOSE promotion. Caller must hold Fcb->MainResource (shared or
// exclusive).
static __inline BOOLEAN DokanHasProvisionalDeletePendingLocked(
    __in PDokanFCB Fcb) {
  ASSERT(ExIsResourceAcquiredLite(&Fcb->MainResource) != 0);
  if (Fcb->PendingCleanupCount == 0) {
    return FALSE;
  }
  for (PLIST_ENTRY entry = Fcb->NextCCB.Flink; entry != &Fcb->NextCCB;
       entry = entry->Flink) {
    const DokanCCB *ccb = CONTAINING_RECORD(entry, DokanCCB, NextCCB);
    if (DokanCCBFlagsIsSet(ccb, DOKAN_CCB_PROVISIONAL_DELETE_PENDING)) {
      return TRUE;
    }
  }
  return FALSE;
}

// Returns TRUE if any in-flight cleanup CCB on Fcb has FinalDeleteCleanup set.
// Caller must hold Fcb->MainResource exclusively.
static __inline BOOLEAN DokanHasPendingFinalDeleteCleanupLocked(
    __in PDokanFCB Fcb) {
  ASSERT(ExIsResourceAcquiredExclusiveLite(&Fcb->MainResource));
  if (Fcb->PendingCleanupCount == 0) {
    return FALSE;
  }
  for (PLIST_ENTRY entry = Fcb->NextCCB.Flink; entry != &Fcb->NextCCB;
       entry = entry->Flink) {
    const DokanCCB *ccb = CONTAINING_RECORD(entry, DokanCCB, NextCCB);
    if (ccb->FinalDeleteCleanup) {
      return TRUE;
    }
  }
  return FALSE;
}

// Clears DOKAN_CCB_PROVISIONAL_DELETE_PENDING on every in-flight cleanup CCB of
// Fcb (either committing an active DOKAN_FCB_STATE_DELETE_PENDING or matching
// its clear). Caller must hold Fcb->MainResource exclusively, and must clear
// its own CCB's bit separately if PendingCleanupCount was already decremented.
static __inline VOID DokanClearProvisionalDeletePendingLocked(
    __inout PDokanFCB Fcb) {
  ASSERT(ExIsResourceAcquiredExclusiveLite(&Fcb->MainResource));
  if (Fcb->PendingCleanupCount == 0) {
    return;
  }
  for (PLIST_ENTRY entry = Fcb->NextCCB.Flink; entry != &Fcb->NextCCB;
       entry = entry->Flink) {
    PDokanCCB ccb = CONTAINING_RECORD(entry, DokanCCB, NextCCB);
    if (DokanCCBFlagsIsSet(ccb, DOKAN_CCB_PROVISIONAL_DELETE_PENDING)) {
      DokanCCBFlagsClearBit(ccb, DOKAN_CCB_PROVISIONAL_DELETE_PENDING);
    }
  }
}

#endif  // FCB_H_
