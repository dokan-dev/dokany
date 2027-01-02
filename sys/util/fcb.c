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

#include "fcb.h"
#include "str.h"
#include "../core/path_rules.h"

// We must NOT call without VCB lock
BOOLEAN DokanInitializeFcb(__in PREQUEST_CONTEXT RequestContext,
                           __in PDokanFCB Fcb) {
  NTSTATUS status = ExInitializeResourceLite(&Fcb->PagingIoResource);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Failed to initialize FCB PagingIoResource for %p: %s",
                       Fcb, DokanGetNTSTATUSStr(status));
    return FALSE;
  }
  status = ExInitializeResourceLite(&Fcb->MainResource);
  if (!NT_SUCCESS(status)) {
    ExDeleteResourceLite(&Fcb->PagingIoResource);
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Failed to initialize FCB MainResource for %p: %s", Fcb,
                       DokanGetNTSTATUSStr(status));
    return FALSE;
  }

  Fcb->Identifier.Type = FCB;
  Fcb->Identifier.Size = sizeof(DokanFCB);

  Fcb->Vcb = RequestContext->Vcb;

  ExInitializeFastMutex(&Fcb->AdvancedFCBHeaderMutex);

  FsRtlSetupAdvancedHeader(&Fcb->AdvancedFCBHeader,
                           &Fcb->AdvancedFCBHeaderMutex);

  // ValidDataLength not supported - initialize to 0x7fffffff / 0xffffffff
  // If fcb->Header.IsFastIoPossible was set the Cache manager would send
  // us a SetFilelnformation IRP to update this value
  Fcb->AdvancedFCBHeader.ValidDataLength.QuadPart = MAXLONGLONG;

  Fcb->AdvancedFCBHeader.Resource = &Fcb->MainResource;
  Fcb->AdvancedFCBHeader.PagingIoResource = &Fcb->PagingIoResource;

  Fcb->AdvancedFCBHeader.AllocationSize.QuadPart = 4096;
  Fcb->AdvancedFCBHeader.FileSize.QuadPart = 4096;

  Fcb->AdvancedFCBHeader.IsFastIoPossible = FastIoIsNotPossible;
  FsRtlInitializeFileLock(&Fcb->FileLock, NULL, NULL);
  FsRtlInitializeOplock(DokanGetFcbOplock(Fcb));
  KeInitializeEvent(&Fcb->PendingCreateDoneEvent, NotificationEvent, TRUE);
  KeInitializeSpinLock(&Fcb->OverwriteEventLock);
  KeInitializeEvent(&Fcb->OverwriteDoneEvent, NotificationEvent, TRUE);
  InitializeListHead(&Fcb->PendingTruncateList);
  KeInitializeSpinLock(&Fcb->DeferredWriteLock);
  InitializeListHead(&Fcb->DeferredWriteList);
  Fcb->DeferredWriteWorkerActive = FALSE;
  KeInitializeSpinLock(&Fcb->SizeLock);
  Fcb->SizeEpoch = 0;

  InitializeListHead(&Fcb->NextCCB);
  InitializeListHead(&Fcb->ReplacedFcbLinks);

  InterlockedIncrement(&RequestContext->Vcb->FcbAllocated);
  InterlockedAnd64(&RequestContext->Vcb->ValidFcbMask, (LONG64)Fcb);
  ++RequestContext->Vcb->VolumeMetrics.FcbAllocations;
  return TRUE;
}

_IRQL_requires_max_(DISPATCH_LEVEL) _IRQL_requires_same_ DECLSPEC_NOINLINE VOID
    DokanAcquirePendingOverwriteRef(__inout PDokanFCB Fcb) {
  KIRQL oldIrql;
  KeAcquireSpinLock(&Fcb->OverwriteEventLock, &oldIrql);
  if (InterlockedIncrement(&Fcb->PendingOverwriteCount) == 1) {
    KeClearEvent(&Fcb->OverwriteDoneEvent);
  }
  KeReleaseSpinLock(&Fcb->OverwriteEventLock, oldIrql);
}

_IRQL_requires_max_(DISPATCH_LEVEL) _IRQL_requires_same_ DECLSPEC_NOINLINE VOID
    DokanAcquirePendingTruncateRef(__inout PDokanFCB Fcb,
                                   __inout PDOKAN_PENDING_TRUNCATE
                                       PendingTruncate) {
  PendingTruncate->ConcurrentWriteEnd = 0;
  KIRQL oldIrql;
  KeAcquireSpinLock(&Fcb->OverwriteEventLock, &oldIrql);
  InsertTailList(&Fcb->PendingTruncateList, &PendingTruncate->ListEntry);
  if (InterlockedIncrement(&Fcb->PendingOverwriteCount) == 1) {
    KeClearEvent(&Fcb->OverwriteDoneEvent);
  }
  KeReleaseSpinLock(&Fcb->OverwriteEventLock, oldIrql);
}

_IRQL_requires_max_(DISPATCH_LEVEL) _IRQL_requires_same_ DECLSPEC_NOINLINE VOID
    DokanReleasePendingTruncateRef(__inout PDokanFCB Fcb,
                                   __inout_opt PDOKAN_PENDING_TRUNCATE
                                       PendingTruncate) {
  KIRQL oldIrql;
  KeAcquireSpinLock(&Fcb->OverwriteEventLock, &oldIrql);
  if (PendingTruncate != NULL) {
    RemoveEntryList(&PendingTruncate->ListEntry);
    InitializeListHead(&PendingTruncate->ListEntry);
  }
  LONG remaining = InterlockedDecrement(&Fcb->PendingOverwriteCount);
  ASSERT(remaining >= 0);
  if (remaining == 0) {
    KeSetEvent(&Fcb->OverwriteDoneEvent, IO_NO_INCREMENT, FALSE);
  }
  KeReleaseSpinLock(&Fcb->OverwriteEventLock, oldIrql);
  if (PendingTruncate != NULL) {
    DokanFree(PendingTruncate);
  }
}

_IRQL_requires_max_(DISPATCH_LEVEL) _IRQL_requires_same_ DECLSPEC_NOINLINE VOID
    DokanReleasePendingOverwriteRef(__inout PDokanFCB Fcb) {
  DokanReleasePendingTruncateRef(Fcb, /*PendingTruncate=*/NULL);
}

_IRQL_requires_max_(DISPATCH_LEVEL) _IRQL_requires_same_ DECLSPEC_NOINLINE VOID
    DokanRecordPendingTruncateWriteEnd(__inout PDokanFCB Fcb,
                                       __in LONG64 EndOffset) {
  KIRQL oldIrql;
  KeAcquireSpinLock(&Fcb->OverwriteEventLock, &oldIrql);
  for (PLIST_ENTRY entry = Fcb->PendingTruncateList.Flink;
       entry != &Fcb->PendingTruncateList; entry = entry->Flink) {
    PDOKAN_PENDING_TRUNCATE node =
        CONTAINING_RECORD(entry, DOKAN_PENDING_TRUNCATE, ListEntry);
    if (EndOffset > node->ConcurrentWriteEnd) {
      node->ConcurrentWriteEnd = EndOffset;
    }
  }
  KeReleaseSpinLock(&Fcb->OverwriteEventLock, oldIrql);
}

_IRQL_requires_max_(DISPATCH_LEVEL) _IRQL_requires_same_
    DECLSPEC_NOINLINE LONG64 DokanReadPendingTruncateWriteEnd(
        __inout PDokanFCB Fcb,
        __in const DOKAN_PENDING_TRUNCATE *PendingTruncate) {
  KIRQL oldIrql;
  KeAcquireSpinLock(&Fcb->OverwriteEventLock, &oldIrql);
  const LONG64 writeEnd = PendingTruncate->ConcurrentWriteEnd;
  KeReleaseSpinLock(&Fcb->OverwriteEventLock, oldIrql);
  return writeEnd;
}

_IRQL_requires_max_(DISPATCH_LEVEL) _IRQL_requires_same_ DECLSPEC_NOINLINE VOID
    DokanCapPendingTruncateWriteEnds(
        __inout PDokanFCB Fcb,
        __in_opt const DOKAN_PENDING_TRUNCATE *CompletingTruncate,
        __in LONG64 CapEndOffset) {
  KIRQL oldIrql;
  KeAcquireSpinLock(&Fcb->OverwriteEventLock, &oldIrql);
  for (PLIST_ENTRY entry = Fcb->PendingTruncateList.Flink;
       entry != &Fcb->PendingTruncateList; entry = entry->Flink) {
    PDOKAN_PENDING_TRUNCATE node =
        CONTAINING_RECORD(entry, DOKAN_PENDING_TRUNCATE, ListEntry);
    if (CompletingTruncate != NULL && node == CompletingTruncate) {
      continue;
    }
    if (node->ConcurrentWriteEnd > CapEndOffset) {
      node->ConcurrentWriteEnd = CapEndOffset;
    }
  }
  KeReleaseSpinLock(&Fcb->OverwriteEventLock, oldIrql);
}

_IRQL_requires_max_(DISPATCH_LEVEL) _IRQL_requires_same_ DECLSPEC_NOINLINE VOID
    DokanCapPendingOverwriteWriteEnds(
        __inout PDokanFCB Fcb, __in_opt const DokanCCB *CompletingCcb,
        __in_opt const DOKAN_PENDING_TRUNCATE *CompletingTruncate,
        __in LONG64 CapEndOffset) {
  for (PLIST_ENTRY entry = Fcb->NextCCB.Flink; entry != &Fcb->NextCCB;
       entry = entry->Flink) {
    PDokanCCB other = CONTAINING_RECORD(entry, DokanCCB, NextCCB);
    if (CompletingCcb != NULL && other == CompletingCcb) {
      continue;
    }
    if (other->PendingOverwriteCounted &&
        ReadAcquire64(&other->OverwriteConcurrentWriteEnd) > CapEndOffset) {
      InterlockedExchange64(&other->OverwriteConcurrentWriteEnd, CapEndOffset);
    }
  }
  DokanCapPendingTruncateWriteEnds(Fcb, CompletingTruncate, CapEndOffset);
}

static VOID MarkFcbDetachedLocked(__in PDokanVCB Vcb, __inout PDokanFCB Fcb);
VOID GarbageCollectFCB(__in PDokanVCB Vcb, __in PDokanFCB Fcb,
                       __in BOOLEAN RemoveFromTable);

static BOOLEAN DokanNameContainsStreamColon(__in const UNICODE_STRING *Name) {
  return (BOOLEAN)(DokanCoreSearchUtf16Char((const uint16_t *)Name->Buffer,
                                            Name->Length, (uint16_t)L':') >= 0);
}

static VOID DokanAccountFcbTableInsertLocked(
    __inout PDokanVCB Vcb, __in const UNICODE_STRING *FileName) {
  ASSERT(ExIsResourceAcquiredExclusiveLite(&Vcb->Resource));
  if (Vcb->Dcb->UseAltStream != 0 && DokanNameContainsStreamColon(FileName)) {
    ++Vcb->StreamFcbCount;
  }
}

static VOID DokanAccountFcbTableRemoveLocked(
    __inout PDokanVCB Vcb, __in const UNICODE_STRING *FileName) {
  ASSERT(ExIsResourceAcquiredExclusiveLite(&Vcb->Resource));
  if (Vcb->Dcb->UseAltStream != 0 && DokanNameContainsStreamColon(FileName)) {
    ASSERT(Vcb->StreamFcbCount > 0);
    if (Vcb->StreamFcbCount > 0) {
      --Vcb->StreamFcbCount;
    }
  }
}

static BOOLEAN DokanCopyUnicodeStringBuffer(__in const UNICODE_STRING *Source,
                                            __out PUNICODE_STRING Dest) {
  Dest->Buffer = NULL;
  Dest->Length = 0;
  Dest->MaximumLength = 0;
  PWCHAR copy = (PWCHAR)DokanAllocZero((SIZE_T)Source->Length + sizeof(WCHAR));
  if (copy == NULL) {
    return FALSE;
  }
  if (Source->Length > 0) {
    RtlCopyMemory(copy, Source->Buffer, Source->Length);
  }
  *Dest = DokanWrapUnicodeString(copy, Source->Length);
  return TRUE;
}

static PDokanFCB DokanAllocateCandidateFcb(
    __in PDokanVCB Vcb, __in const UNICODE_STRING *FileName) {
  PDokanFCB fcb = ExAllocateFromLookasideListEx(&g_DokanFCBLookasideList);
  // Try again if garbage collection frees up space. This is a no-op when
  // garbage collection is disabled.
  if (fcb == NULL && DokanForceFcbGarbageCollection(Vcb)) {
    fcb = ExAllocateFromLookasideListEx(&g_DokanFCBLookasideList);
  }
  if (fcb == NULL) {
    return NULL;
  }
  RtlZeroMemory(fcb, sizeof(DokanFCB));
  // Temporarily alias the caller's FileName solely for AVL key comparison;
  // DokanGetFCB replaces it with an owned pool copy before publishing the FCB.
  fcb->FileName = *FileName;
  return fcb;
}

// Copies FileName into an owned pool buffer, assigns FcbId, and initializes
// Candidate under exclusive Vcb->Resource. On failure, frees any allocated
// FileName buffer and restores Candidate->FileName to the caller's non-owning
// FileName alias so an already-inserted table entry can be removed safely.
static BOOLEAN DokanInitCandidateFcb(__in PREQUEST_CONTEXT RequestContext,
                                     __in PDokanVCB Vcb,
                                     __inout PDokanFCB Candidate,
                                     __in const UNICODE_STRING *FileName) {
  ASSERT(ExIsResourceAcquiredExclusiveLite(&Vcb->Resource));

  UNICODE_STRING ownedName;
  if (!DokanCopyUnicodeStringBuffer(FileName, &ownedName)) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Failed to copy FileName for FCB %p (%wZ)", Candidate,
                       FileName);
    return FALSE;
  }
  Candidate->FileName = ownedName;
  Candidate->FcbId = (ULONG64)InterlockedIncrement64(&Vcb->NextFcbId);
  if (!DokanInitializeFcb(RequestContext, Candidate)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Failed to init FCB %p for %wZ",
                       Candidate, &Candidate->FileName);
    DokanFree(Candidate->FileName.Buffer);
    Candidate->FileName = *FileName;
    return FALSE;
  }
  return TRUE;
}

// Replaces an Unlinked or RenameOutcomeUnknown FCB currently occupying
// *FcbInTable with a freshly initialized Candidate under exclusive
// Vcb->Resource. Allocates an owned FileName copy and initializes Candidate
// before mutating the table so failure leaves the existing entry intact and
// returns NULL without freeing Candidate (caller retains ownership).
static PDokanFCB DokanReplaceUnlinkedFcbLocked(
    __in PREQUEST_CONTEXT RequestContext, __in PDokanVCB Vcb,
    __inout PDokanFCB *FcbInTable, __in PDokanFCB Candidate,
    __in const UNICODE_STRING *FileName) {
  PDokanFCB existingFcb = *FcbInTable;
  ASSERT(ExIsResourceAcquiredExclusiveLite(&Vcb->Resource));
  ASSERT(!existingFcb->ReplacedByRename);

  if (!DokanInitCandidateFcb(RequestContext, Vcb, Candidate, FileName)) {
    return NULL;
  }

  DOKAN_LOG_FINE_IRP(
      RequestContext,
      "Replacing stale FCB %p (Unlinked=%u RenameUnknown=%u) with new FCB %p "
      "for %wZ",
      existingFcb,
      (ULONG)(ReadAcquire8((CHAR const volatile *)&existingFcb->Unlinked) !=
              FALSE),
      (ULONG)(ReadAcquire8(
                  (CHAR const volatile *)&existingFcb->RenameOutcomeUnknown) !=
              FALSE),
      Candidate, &Candidate->FileName);
  DokanAccountFcbTableRemoveLocked(Vcb, &existingFcb->FileName);
  if (existingFcb->NextGarbageCollectableFcb.Flink != NULL) {
    GarbageCollectFCB(Vcb, existingFcb, /*RemoveFromTable=*/FALSE);
  } else {
    MarkFcbDetachedLocked(Vcb, existingFcb);
  }
  *FcbInTable = Candidate;
  DokanAccountFcbTableInsertLocked(Vcb, &Candidate->FileName);
  return Candidate;
}

static VOID DokanResetFcbOpenLifetimeFlags(__in PDokanFCB Fcb) {
  DokanFCBFlagsClearBit(Fcb, DOKAN_FCB_STATE_DELETE_PENDING);
  DokanFCBFlagsClearBit(Fcb, DOKAN_FILE_DIRECTORY);
  DokanFCBFlagsClearBit(Fcb, DOKAN_FILE_CHANGE_LAST_WRITE);
  Fcb->FinalDeleteCompleted = FALSE;
}

// Attempts one FcbTable lookup, insert, or stale-entry replacement using the
// caller-owned uninitialized *CandidateInOut (whose FileName aliases FileName).
// Caller must hold Vcb->Resource exclusively and no FCB lock. On non-NULL
// return, *CandidateInOut is cleared to NULL (published or returned to
// g_DokanFCBLookasideList). On NULL return, Vcb->FcbTable is unchanged, no
// table-slot or existing-FCB pointer is retained, and *CandidateInOut stays
// caller-owned so DokanGetFCB may safely run DokanForceFcbGarbageCollection
// and retry or free it.
static _Ret_maybenull_ PDokanFCB DokanTryGetOrInsertFcbLocked(
    __in PREQUEST_CONTEXT RequestContext, __in PDokanVCB Vcb,
    __inout PDokanFCB *CandidateInOut, __in const UNICODE_STRING *FileName) {
  ASSERT(ExIsResourceAcquiredExclusiveLite(&Vcb->Resource));
  PDokanFCB candidate = *CandidateInOut;
  ASSERT(candidate != NULL);
  if (candidate == NULL) {
    return NULL;
  }

  BOOLEAN newElement = FALSE;
  PDokanFCB *fcbInTable = (PDokanFCB *)RtlInsertElementGenericTableAvl(
      &Vcb->FcbTable, &candidate, sizeof(PDokanFCB), &newElement);
  if (fcbInTable == NULL) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Failed to insert FCB for %wZ",
                       FileName);
    return NULL;
  }

  PDokanFCB fcb = *fcbInTable;
  if (newElement) {
    ASSERT(fcb == candidate);
    if (!DokanInitCandidateFcb(RequestContext, Vcb, fcb, FileName)) {
      BOOLEAN removed = RtlDeleteElementGenericTableAvl(&Vcb->FcbTable, &fcb);
      ASSERT(removed);
      UNREFERENCED_PARAMETER(removed);
      return NULL;
    }
    DokanAccountFcbTableInsertLocked(Vcb, &fcb->FileName);
    DOKAN_LOG_FINE_IRP(RequestContext, "New FCB %p allocated for %wZ", fcb,
                       &fcb->FileName);
    *CandidateInOut = NULL;
    return fcb;
  }

  if (ReadAcquire8((CHAR const volatile *)&fcb->Unlinked) != FALSE ||
      ReadAcquire8((CHAR const volatile *)&fcb->RenameOutcomeUnknown) !=
          FALSE) {
    PDokanFCB replaced = DokanReplaceUnlinkedFcbLocked(
        RequestContext, Vcb, fcbInTable, candidate, FileName);
    if (replaced != NULL) {
      *CandidateInOut = NULL;
    }
    return replaced;
  }

  ExFreeToLookasideListEx(&g_DokanFCBLookasideList, candidate);
  *CandidateInOut = NULL;
  DOKAN_LOG_FINE_IRP(RequestContext, "Found existing FCB %p for %wZ", fcb,
                     &fcb->FileName);
  DokanCancelFcbGarbageCollection(fcb, FileName);
  if (InterlockedCompareExchange(&fcb->OpenCount, 0, 0) == 0) {
    // No open handles remain (either the FCB is kept alive by a transient
    // kernel pin such as FlushAllCachedFcb, or its last DokanFreeFCB just
    // decremented OpenCount before acquiring Vcb->Resource). Reset
    // per-open-lifetime flags without freeing FileName.Buffer while
    // references remain active.
    DokanResetFcbOpenLifetimeFlags(fcb);
  }
  return fcb;
}

PDokanFCB DokanGetFCB(__in PREQUEST_CONTEXT RequestContext,
                      __in const UNICODE_STRING *FileName) {
  PDokanVCB vcb = RequestContext->Vcb;

  DokanVCBLockRW(vcb);

  PDokanFCB candidate = DokanAllocateCandidateFcb(vcb, FileName);
  if (candidate == NULL) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Failed to allocate FCB for %wZ",
                       FileName);
    DokanVCBUnlock(vcb);
    return NULL;
  }

  PDokanFCB fcb =
      DokanTryGetOrInsertFcbLocked(RequestContext, vcb, &candidate, FileName);
  // Retry once after forcing GC when AVL-node, FileName.Buffer, or FCB resource
  // initialization fails. Run forced GC strictly here with no fcbInTable or
  // existingFcb pointer held (never inside DokanInitCandidateFcb), because
  // forced GC can reap and unlink a GC-queued entry before
  // DokanReplaceUnlinkedFcbLocked finishes.
  if (fcb == NULL && candidate != NULL && DokanForceFcbGarbageCollection(vcb)) {
    RtlZeroMemory(candidate, sizeof(DokanFCB));
    candidate->FileName = *FileName;
    fcb =
        DokanTryGetOrInsertFcbLocked(RequestContext, vcb, &candidate, FileName);
  }
  if (candidate != NULL) {
    ExFreeToLookasideListEx(&g_DokanFCBLookasideList, candidate);
  }
  if (fcb == NULL) {
    DokanVCBUnlock(vcb);
    return NULL;
  }

  InterlockedIncrement(&fcb->RefCount);
  InterlockedIncrement(&fcb->OpenCount);
  DokanVCBUnlock(vcb);
  return fcb;
}

static VOID DokanReleaseFcbReference(__in PDokanVCB Vcb, __in PDokanFCB Fcb) {
  // Locklessly drop non-final references (RefCount > 1) without acquiring
  // Vcb->Resource. This preserves the fast path for recursive IRP_MJ_CLOSE
  // triggered by CcPurgeCacheSection while an outer handle or flush pin holds
  // a reference (when an FCB lock may already be held on the stack). Keep our
  // final reference (RefCount >= 1) alive while waiting on Vcb->Resource so no
  // concurrent DokanGetFCB + DokanFreeFCB cycle can free Fcb out from under
  // us.
  LONG oldRef = InterlockedCompareExchange(&Fcb->RefCount, 0, 0);
  ASSERT(oldRef > 0);
  while (oldRef > 1) {
    LONG prevRef =
        InterlockedCompareExchange(&Fcb->RefCount, oldRef - 1, oldRef);
    if (prevRef == oldRef) {
      return;
    }
    oldRef = prevRef;
  }

  DokanVCBLockRW(Vcb);
  if (InterlockedDecrement(&Fcb->RefCount) != 0) {
    DokanVCBUnlock(Vcb);
    return;
  }

  DokanFCBLockRW(Fcb);
  // Every caller that increments RefCount from 0 holds Vcb->Resource
  // exclusively, so RefCount == 0 is stable while we hold Vcb->Resource.
  if (!DokanScheduleFcbForGarbageCollection(Vcb, Fcb)) {
    // Delete immediately when GC is disabled, the FCB was never opened, it is
    // detached/unlinked/rename-unknown, or FcbGarbageList is at its count or
    // byte cap.
    DokanDeleteFcb(Vcb, Fcb, /*RemoveFromTable=*/!Fcb->ReplacedByRename);
  } else {
    DokanFCBUnlock(Fcb);
  }

  DokanVCBUnlock(Vcb);
}

BOOLEAN DokanTryPinFcb(__in PDokanFCB Fcb) {
  ASSERT(Fcb != NULL);
  ASSERT(ExIsResourceAcquiredSharedLite(&Fcb->Vcb->Resource));
  if (InterlockedCompareExchange(&Fcb->OpenCount, 0, 0) <= 0) {
    return FALSE;
  }

  LONG oldRef = InterlockedCompareExchange(&Fcb->RefCount, 0, 0);
  while (oldRef > 0) {
    LONG prevRef =
        InterlockedCompareExchange(&Fcb->RefCount, oldRef + 1, oldRef);
    if (prevRef == oldRef) {
      return TRUE;
    }
    oldRef = prevRef;
  }
  return FALSE;
}

VOID DokanUnpinFcb(__in PDokanVCB Vcb, __in PDokanFCB Fcb) {
  ASSERT(Vcb != NULL);
  ASSERT(Fcb != NULL);
  ASSERT(Fcb->Vcb == Vcb);
  DokanReleaseFcbReference(Vcb, Fcb);
}

NTSTATUS
DokanFreeFCB(__in PDokanVCB Vcb, __in PDokanFCB Fcb) {
  DOKAN_INIT_LOGGER(logger, Vcb->DeviceObject->DriverObject, 0);
  DokanBackTrace trace = {0};
  ASSERT(Vcb != NULL);
  ASSERT(Fcb != NULL);

  // First try to make sure the FCB is good. We have had some BSODs trying to
  // access fields in an invalid FCB before adding these checks.

  if (GetIdentifierType(Vcb) != VCB) {
    DokanCaptureBackTrace(&trace);
    return DokanLogError(&logger, STATUS_INVALID_PARAMETER,
        L"Freeing an FCB with an invalid VCB at %I64x:%I64x,"
        L" identifier type: %x",
        trace.Address, trace.ReturnAddresses, GetIdentifierType(Vcb));
  }

  // This check should identify wildly bogus FCB addresses like 12345.
  LONG64 validFcbMask = Vcb->ValidFcbMask;
  if ((validFcbMask & (LONG64)Fcb) != validFcbMask) {
    DokanCaptureBackTrace(&trace);
    return DokanLogError(
        &logger, STATUS_INVALID_PARAMETER,
        L"Freeing invalid FCB at %I64x:%I64x: %p, which does not match mask:"
        L" %I64x",
        trace.Address, trace.ReturnAddresses, Fcb, validFcbMask);
  }

  // Hopefully if it passes the above check we can at least dereference it,
  // although that's not necessarily true. If we can read 4 bytes at the
  // address, we can determine if it's an invalid or already freed FCB.
  if (GetIdentifierType(Fcb) != FCB) {
    DokanCaptureBackTrace(&trace);
    return DokanLogError(&logger, STATUS_INVALID_PARAMETER,
        L"Freeing FCB that has wrong identifier type at %I64x:%I64x: %x",
        trace.Address, trace.ReturnAddresses, GetIdentifierType(Fcb));
  }

  ASSERT(Fcb->Vcb == Vcb);

  InterlockedDecrement(&Fcb->OpenCount);
  DokanReleaseFcbReference(Vcb, Fcb);
  return STATUS_SUCCESS;
}

VOID DokanDeleteFcb(__in PDokanVCB Vcb, __in PDokanFCB Fcb,
                    __in BOOLEAN DeleteFromTable) {
  ++Vcb->VolumeMetrics.FcbDeletions;

  ASSERT(Fcb->UncleanCount == 0);
  ASSERT(Fcb->PendingCreateCount == 0);
  ASSERT(Fcb->AttributeOnlyOpenCount == 0);
  ASSERT(!Fcb->HasOpenOrPendingCreate);
  ASSERT(Fcb->PendingOverwriteCount == 0);
  ASSERT(IsListEmpty(&Fcb->PendingTruncateList));
  ASSERT(IsListEmpty(&Fcb->DeferredWriteList));
  ASSERT(!Fcb->DeferredWriteWorkerActive);
  ASSERT(Fcb->PendingCleanupCount == 0);
  ASSERT(Fcb->OpenCount == 0);
  ASSERT(Fcb->RefCount == 0);
  ASSERT(Fcb->NextGarbageCollectableFcb.Flink == NULL);

  if (DeleteFromTable) {
    BOOLEAN removed = RtlDeleteElementGenericTableAvl(&Vcb->FcbTable, &Fcb);
    ASSERT(removed);
    if (removed) {
      DokanAccountFcbTableRemoveLocked(Vcb, &Fcb->FileName);
    }
  }
  if (!IsListEmpty(&Fcb->ReplacedFcbLinks)) {
    RemoveEntryList(&Fcb->ReplacedFcbLinks);
    InitializeListHead(&Fcb->ReplacedFcbLinks);
  }
  ASSERT(IsListEmpty(&Fcb->NextCCB));
  InitializeListHead(&Fcb->NextCCB);

  DOKAN_LOG_("Free FCB %p", Fcb);

  DokanFree(Fcb->FileName.Buffer);
  Fcb->FileName.Buffer = NULL;
  Fcb->FileName.Length = 0;
  Fcb->FileName.MaximumLength = 0;

  FsRtlUninitializeFileLock(&Fcb->FileLock);
  FsRtlUninitializeOplock(DokanGetFcbOplock(Fcb));

  FsRtlTeardownPerStreamContexts(&Fcb->AdvancedFCBHeader);

  Fcb->Identifier.Type = FREED_FCB;
  DokanFCBUnlock(Fcb);
  ExDeleteResourceLite(&Fcb->MainResource);
  ExDeleteResourceLite(&Fcb->PagingIoResource);

  InterlockedIncrement(&Vcb->FcbFreed);
  ExFreeToLookasideListEx(&g_DokanFCBLookasideList, Fcb);
}

// Returns the non-paged bytes tracked for an FCB queued in Vcb->FcbGarbageList:
// the DokanFCB struct, its NUL-terminated FileName buffer
// (DokanWrapUnicodeString records MaximumLength == Length, excluding the
// trailing NUL allocated by DokanCopyUnicodeStringBuffer and
// DokanAllocPendingRenameContext), and its Vcb->FcbTable AVL node.
static SIZE_T DokanGetFcbGarbageBytes(__in const DokanFCB *Fcb) {
  return sizeof(DokanFCB) + (SIZE_T)Fcb->FileName.MaximumLength +
         sizeof(WCHAR) + g_DokanFcbAvlNodeSize;
}

static VOID DokanRemoveFcbFromGarbageListLocked(__inout PDokanVCB Vcb,
                                                __inout PDokanFCB Fcb) {
  ASSERT(ExIsResourceAcquiredExclusiveLite(&Vcb->Resource));
  ASSERT(Fcb->NextGarbageCollectableFcb.Flink != NULL);
  if (Fcb->NextGarbageCollectableFcb.Flink == NULL) {
    return;
  }
  const SIZE_T fcbBytes = DokanGetFcbGarbageBytes(Fcb);
  RemoveEntryList(&Fcb->NextGarbageCollectableFcb);
  Fcb->NextGarbageCollectableFcb.Flink = NULL;
  Fcb->NextGarbageCollectableFcb.Blink = NULL;
  Fcb->GarbageCollectionGracePeriodPassed = FALSE;
  ASSERT(Vcb->FcbGarbageCount > 0);
  if (Vcb->FcbGarbageCount > 0) {
    --Vcb->FcbGarbageCount;
  }
  ASSERT(Vcb->FcbGarbageBytes >= fcbBytes);
  if (Vcb->FcbGarbageBytes >= fcbBytes) {
    Vcb->FcbGarbageBytes -= fcbBytes;
  } else {
    Vcb->FcbGarbageBytes = 0;
  }
}

BOOLEAN DokanScheduleFcbForGarbageCollection(__in PDokanVCB Vcb,
                                             __in PDokanFCB Fcb) {
  ASSERT(ExIsResourceAcquiredExclusiveLite(&Vcb->Resource));
  ASSERT(ExIsResourceAcquiredExclusiveLite(&Fcb->MainResource));
  if (Fcb->NextGarbageCollectableFcb.Flink != NULL) {
    // Keep an already-queued FCB listed without double-counting so the caller
    // does not delete an entry that is still linked into FcbGarbageList.
    DOKAN_INIT_LOGGER(logger, Vcb->Dcb->DeviceObject->DriverObject, 0);
    DokanLogInfo(&logger,
                 L"Warning: scheduled an FCB for garbage collection when it is"
                 L" already scheduled.");
    return TRUE;
  }
  if (Vcb->FcbGarbageCollectorThread == NULL) {
    return FALSE;
  }
  if (!Fcb->EverOpened || Fcb->ReplacedByRename ||
      ReadAcquire8((CHAR const volatile *)&Fcb->Unlinked) != FALSE ||
      ReadAcquire8((CHAR const volatile *)&Fcb->RenameOutcomeUnknown) !=
          FALSE ||
      DokanFCBIsPosixUnlinked(Fcb)) {
    return FALSE;
  }
  // Do not reap another queued FCB here: the caller holds Fcb->MainResource RW,
  // so calling GarbageCollectFCB would nest two Fcb->MainResource locks.
  const SIZE_T maxGarbageBytes = (SIZE_T)DOKAN_MAX_FCB_GARBAGE_BYTES;
  const SIZE_T fcbBytes = DokanGetFcbGarbageBytes(Fcb);
  if (Vcb->FcbGarbageCount >= (ULONG)DOKAN_MAX_FCB_GARBAGE_COUNT ||
      fcbBytes > maxGarbageBytes ||
      Vcb->FcbGarbageBytes > maxGarbageBytes - fcbBytes) {
    return FALSE;
  }
  Fcb->GarbageCollectionGracePeriodPassed = FALSE;
  InsertTailList(&Vcb->FcbGarbageList, &Fcb->NextGarbageCollectableFcb);
  ++Vcb->FcbGarbageCount;
  Vcb->FcbGarbageBytes += fcbBytes;
  KeSetEvent(&Vcb->FcbGarbageListNotEmpty, IO_NO_INCREMENT, FALSE);
  return TRUE;
}

VOID DokanCancelFcbGarbageCollection(__in PDokanFCB Fcb,
                                     __in const UNICODE_STRING *NewFileName) {
  ASSERT(ExIsResourceAcquiredExclusiveLite(&Fcb->Vcb->Resource));
  if (Fcb->NextGarbageCollectableFcb.Flink != NULL) {
    ++Fcb->Vcb->VolumeMetrics.FcbGarbageCollectionCancellations;
    // Refresh casing in place and clear per-open-lifetime flags. No concurrent
    // readers exist while an FCB is scheduled for GC under Vcb->Resource RW.
    ASSERT(Fcb->FileName.Length == NewFileName->Length);
    if (Fcb->FileName.Length == NewFileName->Length &&
        NewFileName->Length > 0) {
      RtlCopyMemory(Fcb->FileName.Buffer, NewFileName->Buffer,
                    NewFileName->Length);
    }
    DokanRemoveFcbFromGarbageListLocked(Fcb->Vcb, Fcb);
    DokanResetFcbOpenLifetimeFlags(Fcb);
  }
}

VOID GarbageCollectFCB(__in PDokanVCB Vcb, __in PDokanFCB Fcb,
                       __in BOOLEAN RemoveFromTable) {
  DokanRemoveFcbFromGarbageListLocked(Vcb, Fcb);
  DokanFCBLockRW(Fcb);
  DokanDeleteFcb(Vcb, Fcb, RemoveFromTable);
}

// Called with the VCB locked. Immediately deletes the FCBs that are ready to
// delete. Returns how many are skipped due to having been scheduled too
// recently. If Force is TRUE then all the scheduled ones are deleted, and the
// return value is 0.
ULONG DeleteFcbGarbageAndGetRemainingCount(__in PDokanVCB Vcb,
                                           __in BOOLEAN Force) {
  ULONG remainingCount = 0;
  PLIST_ENTRY thisEntry = NULL;
  PLIST_ENTRY nextEntry = NULL;
  PDokanFCB nextFcb = NULL;
  for (thisEntry = Vcb->FcbGarbageList.Flink; thisEntry != &Vcb->FcbGarbageList;
       thisEntry = nextEntry) {
    nextEntry = thisEntry->Flink;
    nextFcb = CONTAINING_RECORD(thisEntry, DokanFCB, NextGarbageCollectableFcb);
    // We want it to have been scheduled for at least one timer interval so
    // that there is a guaranteed window of possible reuse, which achieves the
    // performance gains we are aiming for with GC.
    if (Force || nextFcb->GarbageCollectionGracePeriodPassed) {
      GarbageCollectFCB(Vcb, nextFcb, /*RemoveFromTable=*/TRUE);
    } else {
      nextFcb->GarbageCollectionGracePeriodPassed = TRUE;
      ++remainingCount;
    }
  }
  ASSERT(!Force || remainingCount == 0);
  ASSERT(remainingCount == Vcb->FcbGarbageCount);
  // When an FCB gets deleted by a GC cycle already in progress at the time of
  // its scheduling, there's no point in triggering a follow-up cycle for that
  // one.
  if (remainingCount == 0) {
    ASSERT(Vcb->FcbGarbageBytes == 0);
    KeClearEvent(&Vcb->FcbGarbageListNotEmpty);
  }
  return remainingCount;
}

BOOLEAN DokanForceFcbGarbageCollection(__in PDokanVCB Vcb) {
  ASSERT(ExIsResourceAcquiredExclusiveLite(&Vcb->Resource));
  if (Vcb->FcbGarbageCollectorThread == NULL ||
      IsListEmpty(&Vcb->FcbGarbageList)) {
    return FALSE;
  }
  ++Vcb->VolumeMetrics.ForcedFcbGarbageCollectionPasses;
  DeleteFcbGarbageAndGetRemainingCount(Vcb, /*Force=*/TRUE);
  return TRUE;
}

// Called when there are no pending garbage FCBs and we may need to wait
// indefinitely for one to appear.
NTSTATUS WaitForNewFcbGarbage(__in PDokanVCB Vcb) {
  PVOID events[2];
  events[0] = &Vcb->FcbGarbageCollectorStopEvent;
  events[1] = &Vcb->FcbGarbageListNotEmpty;
  NTSTATUS status = KeWaitForMultipleObjects(2, events, WaitAny, Executive,
                                             KernelMode, FALSE, NULL, NULL);
  return status == STATUS_WAIT_1 ? STATUS_SUCCESS : STATUS_CANCELLED;
}

// Called when there are some pending garbage FCBs. This function keeps an eye
// on them until they expire and then deletes them, returning when there are no
// more pending ones.
NTSTATUS AgeAndDeleteFcbGarbage(__in PDokanVCB Vcb, __in PKTIMER Timer) {
  NTSTATUS status = STATUS_INVALID_PARAMETER;
  ULONG pendingCount = 0;
  PVOID events[2];
  BOOLEAN waited = FALSE;
  events[0] = &Vcb->FcbGarbageCollectorStopEvent;
  events[1] = Timer;
  ++Vcb->VolumeMetrics.NormalFcbGarbageCollectionCycles;
  for (;;) {
    // Get rid of any garbage that is ready to delete.
    DokanVCBLockRW(Vcb);
    ++Vcb->VolumeMetrics.NormalFcbGarbageCollectionPasses;
    pendingCount = DeleteFcbGarbageAndGetRemainingCount(Vcb, /*Force=*/FALSE);
    DokanVCBUnlock(Vcb);
    // If we have cleared out all the garbage, return so the garbage collector
    // will do an indefinite wait for new garbage. But we wait at least once on
    // the GC interval timer to avoid having multiple no-op cycles in one
    // interval.
    if (pendingCount == 0 && waited) {
      status = STATUS_SUCCESS;
      break;
    }
    // If there are any entries that haven't aged long enough, age them using
    // the timer until they are ready.
    status = KeWaitForMultipleObjects(2, events, WaitAny, Executive, KernelMode,
                                      FALSE, NULL, NULL);
    waited = TRUE;
    if (status != STATUS_WAIT_1) {
      status = STATUS_CANCELLED;
      break;
    }
  }
  return status;
}

// The thread function for the dedicated FCB garbage collection thread.
VOID FcbGarbageCollectorThread(__in PVOID pVcb) {
  KTIMER timer;
  NTSTATUS status = STATUS_INVALID_PARAMETER;
  LARGE_INTEGER timeout = {0};
  PDokanVCB Vcb = pVcb;
  DOKAN_INIT_LOGGER(logger, Vcb->Dcb->DeviceObject->DriverObject, 0);
  // Defensively clamp Period so the cast to KeSetTimerEx's signed LONG Period
  // is always positive and bounded.
  ULONG intervalMs = Vcb->Dcb->FcbGarbageCollectionIntervalMs;
  if (intervalMs < MIN_FCB_GARBAGE_COLLECTION_INTERVAL) {
    intervalMs = MIN_FCB_GARBAGE_COLLECTION_INTERVAL;
  } else if (intervalMs > MAX_FCB_GARBAGE_COLLECTION_INTERVAL) {
    intervalMs = MAX_FCB_GARBAGE_COLLECTION_INTERVAL;
  }
  KeInitializeTimerEx(&timer, SynchronizationTimer);
  KeSetTimerEx(&timer, timeout, (LONG)intervalMs, NULL);
  DokanLogInfo(&logger, L"Starting FCB garbage collector with %lu ms interval.",
               intervalMs);
  for (;;) {
    status = WaitForNewFcbGarbage(Vcb);
    if (status != STATUS_SUCCESS) {
      break;
    }
    status = AgeAndDeleteFcbGarbage(Vcb, &timer);
    if (status != STATUS_SUCCESS) {
      break;
    }
  }
  DokanLogInfo(&logger, L"Stopping FCB garbage collector.");
  KeCancelTimer(&timer);
}

NTSTATUS DokanStartFcbGarbageCollector(__in PDokanVCB Vcb) {
  Vcb->FcbGarbageCollectorThread = NULL;
  if (Vcb->Dcb->FcbGarbageCollectionIntervalMs == 0) {
    return STATUS_SUCCESS;
  }
  KeResetEvent(&Vcb->FcbGarbageCollectorStopEvent);
  return DokanStartSystemThread((PKSTART_ROUTINE)FcbGarbageCollectorThread, Vcb,
                                &Vcb->FcbGarbageCollectorStopEvent,
                                &Vcb->FcbGarbageCollectorThread);
}

RTL_GENERIC_COMPARE_RESULTS DokanCompareFcb(__in struct _RTL_AVL_TABLE *Table,
                                            __in PVOID FirstStruct,
                                            __in PVOID SecondStruct) {
  PDokanVCB vcb = (PDokanVCB)Table->TableContext;
  PDokanFCB firstFcb = *(PDokanFCB *)FirstStruct;
  PDokanFCB secondFcb = *(PDokanFCB *)SecondStruct;
  LONG result = RtlCompareUnicodeString(
      &firstFcb->FileName, &secondFcb->FileName,
      !(vcb->Dcb->MountOptions & DOKAN_EVENT_CASE_SENSITIVE));
  DOKAN_LOG_VCB(vcb, "First: %p %wZ Second: %p %wZ - Result: %ld", firstFcb,
                &firstFcb->FileName, secondFcb, &secondFcb->FileName, result);
  if (result < 0) {
    return GenericLessThan;
  } else if (result > 0) {
    return GenericGreaterThan;
  }
  return GenericEqual;
}

PVOID DokanAllocateFcbAvl(__in struct _RTL_AVL_TABLE *Table,
                          __in CLONG ByteSize) {
  PDokanVCB vcb = (PDokanVCB)Table->TableContext;
  ASSERT((size_t)ByteSize == g_DokanFcbAvlNodeSize);
  if ((size_t)ByteSize > g_DokanFcbAvlNodeSize) {
    DOKAN_LOG_VCB(vcb,
                  "Unexpected FCB AVL node ByteSize %lu (expected <= %lu).",
                  (ULONG)ByteSize, (ULONG)g_DokanFcbAvlNodeSize);
    return NULL;
  }
  return ExAllocateFromLookasideListEx(&g_DokanFcbAvlNodeLookasideList);
}

VOID DokanFreeFcbAvl(__in struct _RTL_AVL_TABLE *Table, __in PVOID Buffer) {
  UNREFERENCED_PARAMETER(Table);
  ExFreeToLookasideListEx(&g_DokanFcbAvlNodeLookasideList, Buffer);
}

static VOID MarkFcbDetachedLocked(__in PDokanVCB Vcb, __inout PDokanFCB Fcb) {
  ASSERT(ExIsResourceAcquiredExclusiveLite(&Vcb->Resource));
  if (!Fcb->ReplacedByRename) {
    WriteRelease8((CHAR volatile *)&Fcb->ReplacedByRename, (CHAR)TRUE);
    ASSERT(IsListEmpty(&Fcb->ReplacedFcbLinks));
    InsertTailList(&Vcb->ReplacedFcbList, &Fcb->ReplacedFcbLinks);
  }
}

static VOID MarkFcbAttachedLocked(__in PDokanVCB Vcb, __inout PDokanFCB Fcb) {
  UNREFERENCED_PARAMETER(Vcb);
  ASSERT(ExIsResourceAcquiredExclusiveLite(&Vcb->Resource));
  if (Fcb->ReplacedByRename) {
    if (!IsListEmpty(&Fcb->ReplacedFcbLinks)) {
      RemoveEntryList(&Fcb->ReplacedFcbLinks);
      InitializeListHead(&Fcb->ReplacedFcbLinks);
    }
    WriteRelease8((CHAR volatile *)&Fcb->ReplacedByRename, (CHAR)FALSE);
  }
}

static PDokanFCB DokanLookupFcbByNameLocked(
    __in PDokanVCB Vcb, __in const UNICODE_STRING *FileName) {
  ASSERT(ExIsResourceAcquiredExclusiveLite(&Vcb->Resource));
  if (FileName->Buffer == NULL || FileName->Length == 0 ||
      (FileName->Length % sizeof(WCHAR)) != 0) {
    return NULL;
  }
  // Allocate directly from the lookaside list without forcing a full GC pass;
  // NULL falls back to an allocation-free linear AVL scan.
  PDokanFCB lookupKey =
      (PDokanFCB)ExAllocateFromLookasideListEx(&g_DokanFCBLookasideList);
  if (lookupKey != NULL) {
    RtlZeroMemory(lookupKey, sizeof(DokanFCB));
    lookupKey->FileName = *FileName;
    PDokanFCB *fcbInTable = (PDokanFCB *)RtlLookupElementGenericTableAvl(
        &Vcb->FcbTable, &lookupKey);
    ExFreeToLookasideListEx(&g_DokanFCBLookasideList, lookupKey);
    return fcbInTable != NULL ? *fcbInTable : NULL;
  }

  // OOM fallback: enumerate without allocation so live rename-target
  // detachment cannot fail or skip serialization under memory pressure.
  BOOLEAN caseInsensitive =
      !(Vcb->Dcb->MountOptions & DOKAN_EVENT_CASE_SENSITIVE);
  PVOID restartKey = NULL;
  for (PDokanFCB *fcbInTable =
           (PDokanFCB *)RtlEnumerateGenericTableWithoutSplayingAvl(
               &Vcb->FcbTable, &restartKey);
       fcbInTable != NULL;
       fcbInTable = (PDokanFCB *)RtlEnumerateGenericTableWithoutSplayingAvl(
           &Vcb->FcbTable, &restartKey)) {
    if (RtlEqualUnicodeString(&(*fcbInTable)->FileName, FileName,
                              caseInsensitive)) {
      return *fcbInTable;
    }
  }
  return NULL;
}

// Removes a live (non-GC-queued) FCB from Vcb->FcbTable and marks it detached
// on Vcb->ReplacedFcbList under exclusive Vcb->Resource. Unlike in-place
// rename-target replacement (where DokanRenameFcb overwrites *fcbInTable),
// callers detaching an FCB without replacing its slot must delete it from
// Vcb->FcbTable first so DokanReleaseFcbReference (RemoveFromTable =
// !Fcb->ReplacedByRename) never leaves a dangling pointer in the table.
//
// Intentionally does NOT acquire Fcb->MainResource: Fcb->FileName is immutable
// under Vcb->Resource RW, FcbTable and ReplacedFcbList are guarded solely by
// Vcb->Resource, RefCount >= 1 cannot drop to 0 without Vcb->Resource RW, and
// MarkFcbDetachedLocked publishes ReplacedByRename via WriteRelease8 (paired
// with ReadAcquire8 in DokanDispatchCreate). Avoiding Fcb->MainResource ensures
// rename completion on a pull thread never blocks or deadlocks behind a live
// descendant or ADS MainResource held across a user-mode round trip (for
// example, NtCreateSection awaiting FileStandardInformation in the same IPC
// reply batch or on a single-threaded mount, or CcFlushCache).
static BOOLEAN DokanRemoveAndDetachFcbLocked(__in PDokanVCB Vcb,
                                             __inout PDokanFCB Fcb) {
  ASSERT(ExIsResourceAcquiredExclusiveLite(&Vcb->Resource));
  ASSERT(!Fcb->ReplacedByRename);
  ASSERT(Fcb->NextGarbageCollectableFcb.Flink == NULL);
  if (Fcb->ReplacedByRename) {
    return FALSE;
  }
  BOOLEAN removed = RtlDeleteElementGenericTableAvl(&Vcb->FcbTable, &Fcb);
  ASSERT(removed);
  if (!removed) {
    return FALSE;
  }
  DokanAccountFcbTableRemoveLocked(Vcb, &Fcb->FileName);
  MarkFcbDetachedLocked(Vcb, Fcb);
  return TRUE;
}

static BOOLEAN DokanCanBeStrictPrefixName(
    __in const UNICODE_STRING *Prefix, __in const UNICODE_STRING *Candidate) {
  return (BOOLEAN)(Prefix->Buffer != NULL && Candidate->Buffer != NULL &&
                   Prefix->Length > 0 &&
                   (Prefix->Length % sizeof(WCHAR)) == 0 &&
                   (Candidate->Length % sizeof(WCHAR)) == 0 &&
                   Candidate->Length > Prefix->Length);
}

static BOOLEAN DokanIsProperDirectoryDescendantName(
    __in const UNICODE_STRING *DirName,
    __in const UNICODE_STRING *CandidateName, __in BOOLEAN CaseInsensitive) {
  if (!DokanCanBeStrictPrefixName(DirName, CandidateName)) {
    return FALSE;
  }
  const size_t dirChars = DirName->Length / sizeof(WCHAR);
  const size_t candidateChars = CandidateName->Length / sizeof(WCHAR);
  if (!DokanCoreHasUncBoundary((const uint16_t *)CandidateName->Buffer,
                               candidateChars,
                               (const uint16_t *)DirName->Buffer, dirChars)) {
    return FALSE;
  }
  if (CandidateName->Buffer[dirChars] == L':') {
    // Volume-root alternate data streams (such as "\:ads") reside on "\"
    // itself rather than beneath it as child entries.
    return FALSE;
  }
  return RtlPrefixUnicodeString(DirName, CandidateName, CaseInsensitive);
}

BOOLEAN DokanIsAlternateStreamName(__in const UNICODE_STRING *BaseName,
                                   __in const UNICODE_STRING *CandidateName,
                                   __in BOOLEAN CaseInsensitive) {
  if (!DokanCanBeStrictPrefixName(BaseName, CandidateName)) {
    return FALSE;
  }
  const size_t baseChars = BaseName->Length / sizeof(WCHAR);
  if (CandidateName->Buffer[baseChars] != L':') {
    return FALSE;
  }
  return RtlPrefixUnicodeString(BaseName, CandidateName, CaseInsensitive);
}

#define DOKAN_RENAME_DETACH_BATCH_SIZE 16
#define DOKAN_RENAME_SEEK_STACK_CHARS 128

typedef struct _DOKAN_RENAME_EVICT_FILTER {
  UNICODE_STRING SourceName;
  UNICODE_STRING DestName;
  BOOLEAN CaseInsensitive;
  BOOLEAN EvictSourceDescendants;
  BOOLEAN EvictSourceAds;
  BOOLEAN EvictDestAds;
} DOKAN_RENAME_EVICT_FILTER;

typedef struct _DOKAN_RENAME_PREFIX_QUERY {
  const UNICODE_STRING *BaseName;
  PDokanFCB SourceFcb;
  WCHAR Separator;
  BOOLEAN CaseInsensitive;
} DOKAN_RENAME_PREFIX_QUERY;

static BOOLEAN DokanInitRenameEvictFilter(
    __in PDokanVCB Vcb, __in PDokanFCB SourceFcb,
    __in const UNICODE_STRING *NewFileName,
    __out DOKAN_RENAME_EVICT_FILTER *Filter) {
  RtlZeroMemory(Filter, sizeof(*Filter));
  const BOOLEAN hasResidentStreams =
      (BOOLEAN)(Vcb->Dcb->UseAltStream != 0 && Vcb->StreamFcbCount > 0);
  const BOOLEAN isDirectory =
      (BOOLEAN)(DokanFCBFlagsIsSet(SourceFcb, DOKAN_FILE_DIRECTORY) != 0);
  if (!isDirectory && !hasResidentStreams) {
    return FALSE;
  }
  const BOOLEAN caseInsensitive =
      (BOOLEAN) !(Vcb->Dcb->MountOptions & DOKAN_EVENT_CASE_SENSITIVE);
  // Same-key renames (no-op, or case-only on case-insensitive mounts) keep the
  // same AVL key and underlying object identity when SourceFcb is still
  // attached.
  if (!SourceFcb->ReplacedByRename &&
      RtlEqualUnicodeString(&SourceFcb->FileName, NewFileName,
                            caseInsensitive)) {
    return FALSE;
  }
  const BOOLEAN sourceIsStream =
      (BOOLEAN)(hasResidentStreams &&
                DokanNameContainsStreamColon(&SourceFcb->FileName));
  const BOOLEAN destIsStream =
      (BOOLEAN)(hasResidentStreams &&
                DokanNameContainsStreamColon(NewFileName));
  // Renaming a file's unnamed default stream ("\a" -> "\a:s1") leaves the base
  // file and its other alternate streams ("\a:s2") in place; only "\a:s1" is
  // handled as the conflicting rename target.
  const BOOLEAN isDefaultStreamRename =
      (BOOLEAN)(!isDirectory && hasResidentStreams && !sourceIsStream &&
                DokanIsAlternateStreamName(&SourceFcb->FileName, NewFileName,
                                           caseInsensitive));
  // A detached SourceFcb no longer owns SourceFcb->FileName in Vcb->FcbTable,
  // so entries under that key belong to a replacement object.
  const BOOLEAN evictSource =
      (BOOLEAN)(!SourceFcb->ReplacedByRename && !isDefaultStreamRename);

  Filter->SourceName = SourceFcb->FileName;
  Filter->DestName = *NewFileName;
  Filter->CaseInsensitive = caseInsensitive;
  Filter->EvictSourceDescendants = (BOOLEAN)(evictSource && isDirectory);
  Filter->EvictSourceAds =
      (BOOLEAN)(evictSource && hasResidentStreams && !sourceIsStream);
  // Also evict stale ADS FCBs under a replaced destination base path (for
  // example "\b:ads" left GC-queued after "\a" replaces "\b"), while leaving
  // sibling streams untouched when renaming a named stream onto "::$DATA".
  Filter->EvictDestAds =
      (BOOLEAN)(hasResidentStreams && !sourceIsStream && !destIsStream);
  return (BOOLEAN)(Filter->EvictSourceDescendants || Filter->EvictSourceAds ||
                   Filter->EvictDestAds);
}

static BOOLEAN DokanMatchesRenamePrefix(
    __in const DOKAN_RENAME_PREFIX_QUERY *Query, __in PDokanFCB Candidate) {
  if (Candidate == Query->SourceFcb) {
    return FALSE;
  }
  if (Query->Separator == L'\\') {
    return DokanIsProperDirectoryDescendantName(
        Query->BaseName, &Candidate->FileName, Query->CaseInsensitive);
  }
  return DokanIsAlternateStreamName(Query->BaseName, &Candidate->FileName,
                                    Query->CaseInsensitive);
}

static ULONG DokanCollectRenamePrefixBatchSeekLocked(
    __in PDokanVCB Vcb, __in const DOKAN_RENAME_PREFIX_QUERY *Query,
    __in PDokanFCB LookupKey,
    _Out_writes_to_(Capacity, return) PDokanFCB *Batch, __in ULONG Capacity) {
  ULONG count = 0;
  PVOID restartKey = NULL;
  ULONG deleteCount = 0;
  ULONG nextFlag = FALSE;
  PDokanFCB keyPtr = LookupKey;
  while (count < Capacity) {
    PDokanFCB *fcbInTable = (PDokanFCB *)RtlEnumerateGenericTableLikeADirectory(
        &Vcb->FcbTable, /*MatchFunction=*/NULL, /*MatchData=*/NULL, nextFlag,
        &restartKey, &deleteCount, &keyPtr);
    if (fcbInTable == NULL) {
      break;
    }
    nextFlag = TRUE;
    PDokanFCB candidate = *fcbInTable;
    // Vcb->FcbTable is ordered by RtlCompareUnicodeString (1:1 NLS upcase when
    // case-insensitive), so all keys sharing LookupKey->FileName form a single
    // contiguous range starting at the first entry >= LookupKey->FileName.
    if (!RtlPrefixUnicodeString(&LookupKey->FileName, &candidate->FileName,
                                Query->CaseInsensitive)) {
      break;
    }
    if (!DokanMatchesRenamePrefix(Query, candidate)) {
      continue;
    }
    Batch[count++] = candidate;
  }
  return count;
}

static ULONG DokanCollectRenamePrefixBatchLinearLocked(
    __in PDokanVCB Vcb, __in const DOKAN_RENAME_PREFIX_QUERY *Query,
    _Out_writes_to_(Capacity, return) PDokanFCB *Batch, __in ULONG Capacity) {
  ULONG count = 0;
  PVOID restartKey = NULL;
  for (PDokanFCB *fcbInTable =
           (PDokanFCB *)RtlEnumerateGenericTableWithoutSplayingAvl(
               &Vcb->FcbTable, &restartKey);
       fcbInTable != NULL && count < Capacity;
       fcbInTable = (PDokanFCB *)RtlEnumerateGenericTableWithoutSplayingAvl(
           &Vcb->FcbTable, &restartKey)) {
    PDokanFCB candidate = *fcbInTable;
    if (!DokanMatchesRenamePrefix(Query, candidate)) {
      continue;
    }
    Batch[count++] = candidate;
  }
  return count;
}

static VOID DokanMaybeMarkPosixUnlinkedLocked(__inout PDokanFCB Fcb) {
  // Skip entries already finalized as Unlinked or whose prior rename outcome
  // is unknown (they may have already moved away from this path).
  if (ReadAcquire8((CHAR const volatile *)&Fcb->Unlinked) != FALSE ||
      ReadAcquire8((CHAR const volatile *)&Fcb->RenameOutcomeUnknown) !=
          FALSE) {
    return;
  }
  WriteRelease8((CHAR volatile *)&Fcb->PosixUnlinked, (CHAR)TRUE);
}

static BOOLEAN DokanNeedsDisplacedDirNotifyCleanup(__in const DokanFCB *Fcb) {
  // DokanNotifyChangeDirectory holds Vcb->Resource RO when setting
  // DOKAN_EVER_USED_IN_NOTIFY_LIST, so checking it under Vcb->Resource RW is
  // race-free against new waiter registrations.
  return (BOOLEAN)(DokanFCBFlagsIsSet(Fcb, DOKAN_FILE_DIRECTORY) != 0 &&
                   DokanFCBFlagsIsSet(Fcb, DOKAN_EVER_USED_IN_NOTIFY_LIST) !=
                       0);
}

// Removes active directory-change notification waiters on a POSIX-displaced
// directory FCB (or directory-index alias such as ::$INDEX_ALLOCATION).
// DirNotifyList matches by Fcb->FileName, which still holds the old path, so
// leaving waiters armed would leak events from the replacement directory or
// leave alias waiters parked after new watches fail. Caller holds Vcb->Resource
// RW and Fcb->MainResource RW (matching Vcb->Resource -> Fcb->MainResource ->
// Vcb->DirNotifyNameLock -> Vcb->NotifySync order).
static VOID DokanCleanupDisplacedDirNotifyWaitersLocked(__in PDokanVCB Vcb,
                                                        __in PDokanFCB Fcb) {
  if (!DokanNeedsDisplacedDirNotifyCleanup(Fcb)) {
    return;
  }
  for (PLIST_ENTRY entry = Fcb->NextCCB.Flink; entry != &Fcb->NextCCB;
       entry = entry->Flink) {
    PDokanCCB ccb = CONTAINING_RECORD(entry, DokanCCB, NextCCB);
    if (DokanCCBFlagsIsSet(ccb, DOKAN_EVER_USED_IN_NOTIFY_LIST)) {
      DokanResourceLockRO(&Vcb->DirNotifyNameLock);
      FsRtlNotifyCleanup(Vcb->NotifySync, &Vcb->DirNotifyList, ccb);
      DokanResourceUnlock(&Vcb->DirNotifyNameLock);
    }
  }
}

// Returns FALSE only when Candidate is a watched directory-index alias whose
// MainResource is contended and was pinned into *OutContendedFcb (leaving
// Candidate in Vcb->FcbTable for retry). Regular ADS and descendant FCBs are
// detached without acquiring MainResource.
static BOOLEAN DokanEvictLiveRenameCandidateLocked(
    __in PDokanVCB Vcb, __inout PDokanFCB Candidate,
    __in BOOLEAN MarkPosixUnlinked, __inout PBOOLEAN RemovedAny,
    _Outptr_opt_result_maybenull_ PDokanFCB *OutContendedFcb) {
  if (OutContendedFcb != NULL) {
    *OutContendedFcb = NULL;
  }
  const BOOLEAN drainNotify =
      (BOOLEAN)(MarkPosixUnlinked &&
                DokanNeedsDisplacedDirNotifyCleanup(Candidate));
  if (drainNotify && !DokanFCBTryLockRW(Candidate)) {
    if (OutContendedFcb != NULL && DokanTryPinFcb(Candidate)) {
      *OutContendedFcb = Candidate;
      return FALSE;
    }
    DokanFCBLockRW(Candidate);
  }
  if (DokanRemoveAndDetachFcbLocked(Vcb, Candidate)) {
    if (MarkPosixUnlinked) {
      DokanMaybeMarkPosixUnlinkedLocked(Candidate);
    }
    if (drainNotify) {
      DokanCleanupDisplacedDirNotifyWaitersLocked(Vcb, Candidate);
    }
    *RemovedAny = TRUE;
  }
  if (drainNotify) {
    DokanFCBUnlock(Candidate);
  }
  return TRUE;
}

static BOOLEAN DokanEvictRenameBatchLocked(
    __in PDokanVCB Vcb, _In_reads_(Count) PDokanFCB const *Batch,
    __in ULONG Count, __in BOOLEAN MarkPosixUnlinked,
    __out PBOOLEAN OutRemovedAny,
    _Outptr_opt_result_maybenull_ PDokanFCB *OutContendedFcb) {
  *OutRemovedAny = FALSE;
  if (OutContendedFcb != NULL) {
    *OutContendedFcb = NULL;
  }
  for (ULONG i = 0; i < Count; ++i) {
    PDokanFCB candidate = Batch[i];
    if (candidate->NextGarbageCollectableFcb.Flink != NULL) {
      // GC-queued FCBs have RefCount == 0 and are unreachable while
      // Vcb->Resource is held exclusively, so GarbageCollectFCB cannot contend
      // on candidate->MainResource and removes it from both FcbGarbageList and
      // FcbTable with zero outer FCB locks held.
      ASSERT(!candidate->ReplacedByRename);
      GarbageCollectFCB(Vcb, candidate, /*RemoveFromTable=*/TRUE);
      *OutRemovedAny = TRUE;
    } else if (!DokanEvictLiveRenameCandidateLocked(
                   Vcb, candidate, MarkPosixUnlinked, OutRemovedAny,
                   OutContendedFcb)) {
      return FALSE;
    }
  }
  return TRUE;
}

static _Ret_maybenull_ PDokanFCB DokanInitRenameSeekKey(
    __in const DOKAN_RENAME_PREFIX_QUERY *Query, __in_opt PDokanFCB LookupKey,
    _Pre_writable_byte_size_(StackBufBytes) PWCHAR StackBuf,
    __in USHORT StackBufBytes, _Outptr_result_maybenull_ PWCHAR *OutHeapBuf) {
  *OutHeapBuf = NULL;
  const UNICODE_STRING *base = Query->BaseName;
  if (LookupKey == NULL || base->Buffer == NULL ||
      base->Length < sizeof(WCHAR) || (base->Length % sizeof(WCHAR)) != 0 ||
      base->Length > MAXUSHORT - sizeof(WCHAR)) {
    return NULL;
  }
  const size_t baseChars = base->Length / sizeof(WCHAR);
  if (Query->Separator == L'\\' && base->Buffer[baseChars - 1] == L'\\') {
    LookupKey->FileName = *base;
    return LookupKey;
  }
  const USHORT neededBytes = (USHORT)(base->Length + sizeof(WCHAR));
  PWCHAR buf = StackBuf;
  if (neededBytes > StackBufBytes) {
    buf = (PWCHAR)DokanAlloc(neededBytes);
    if (buf == NULL) {
      return NULL;
    }
    *OutHeapBuf = buf;
  }
  RtlCopyMemory(buf, base->Buffer, base->Length);
  buf[baseChars] = Query->Separator;
  LookupKey->FileName = DokanWrapUnicodeString(buf, neededBytes);
  return LookupKey;
}

static BOOLEAN DokanIsValidRenamePrefixBase(__in const UNICODE_STRING *Base) {
  // No even-length UNICODE_STRING can be strictly longer than 65534 bytes.
  return (BOOLEAN)(Base->Buffer != NULL && Base->Length > 0 &&
                   (Base->Length % sizeof(WCHAR)) == 0 &&
                   Base->Length <= MAXUSHORT - sizeof(WCHAR));
}

typedef BOOLEAN (*PDOKAN_RENAME_PREFIX_VISITOR)(__in PDokanFCB Candidate,
                                                __inout_opt PVOID Context);

static VOID DokanVisitRenamePrefixSeekLocked(
    __in PDokanVCB Vcb, __in const DOKAN_RENAME_PREFIX_QUERY *Query,
    __in PDokanFCB SeekKey, __in PDOKAN_RENAME_PREFIX_VISITOR Visitor,
    __inout_opt PVOID Context) {
  PVOID restartKey = NULL;
  ULONG deleteCount = 0;
  ULONG nextFlag = FALSE;
  PDokanFCB keyPtr = SeekKey;
  for (;;) {
    PDokanFCB *fcbInTable = (PDokanFCB *)RtlEnumerateGenericTableLikeADirectory(
        &Vcb->FcbTable, /*MatchFunction=*/NULL, /*MatchData=*/NULL, nextFlag,
        &restartKey, &deleteCount, &keyPtr);
    if (fcbInTable == NULL) {
      return;
    }
    nextFlag = TRUE;
    PDokanFCB candidate = *fcbInTable;
    if (!RtlPrefixUnicodeString(&SeekKey->FileName, &candidate->FileName,
                                Query->CaseInsensitive)) {
      return;
    }
    if (DokanMatchesRenamePrefix(Query, candidate) &&
        !Visitor(candidate, Context)) {
      return;
    }
  }
}

// Visits every entry in Vcb->FcbTable matching Query without mutating the AVL
// table. Caller must hold Vcb->Resource exclusive (matching the WDK
// RTL_AVL_TABLE synchronization contract).
static VOID DokanVisitRenamePrefixLocked(
    __in PDokanVCB Vcb, __in const DOKAN_RENAME_PREFIX_QUERY *Query,
    __in PDOKAN_RENAME_PREFIX_VISITOR Visitor, __inout_opt PVOID Context) {
  ASSERT(ExIsResourceAcquiredExclusiveLite(&Vcb->Resource));
  if (!DokanIsValidRenamePrefixBase(Query->BaseName)) {
    return;
  }
  PDokanFCB lookupKey =
      (PDokanFCB)ExAllocateFromLookasideListEx(&g_DokanFCBLookasideList);
  if (lookupKey != NULL) {
    RtlZeroMemory(lookupKey, sizeof(DokanFCB));
  }
  WCHAR stackBuf[DOKAN_RENAME_SEEK_STACK_CHARS] = {0};
  PWCHAR heapBuf = NULL;
  PDokanFCB seekKey = DokanInitRenameSeekKey(
      Query, lookupKey, stackBuf, (USHORT)sizeof(stackBuf), &heapBuf);

  if (seekKey != NULL) {
    DokanVisitRenamePrefixSeekLocked(Vcb, Query, seekKey, Visitor, Context);
  } else {
    PVOID restartKey = NULL;
    for (PDokanFCB *fcbInTable =
             (PDokanFCB *)RtlEnumerateGenericTableWithoutSplayingAvl(
                 &Vcb->FcbTable, &restartKey);
         fcbInTable != NULL;
         fcbInTable = (PDokanFCB *)RtlEnumerateGenericTableWithoutSplayingAvl(
             &Vcb->FcbTable, &restartKey)) {
      if (DokanMatchesRenamePrefix(Query, *fcbInTable) &&
          !Visitor(*fcbInTable, Context)) {
        break;
      }
    }
  }

  if (heapBuf != NULL) {
    DokanFree(heapBuf);
  }
  if (lookupKey != NULL) {
    ExFreeToLookasideListEx(&g_DokanFCBLookasideList, lookupKey);
  }
}

static BOOLEAN DokanEvictRenamePrefixRangeLocked(
    __in PDokanVCB Vcb, __in const DOKAN_RENAME_PREFIX_QUERY *Query,
    __in_opt PDokanFCB LookupKey, __in BOOLEAN MarkPosixUnlinked,
    _Outptr_opt_result_maybenull_ PDokanFCB *OutContendedFcb) {
  if (OutContendedFcb != NULL) {
    *OutContendedFcb = NULL;
  }
  if (!DokanIsValidRenamePrefixBase(Query->BaseName)) {
    return TRUE;
  }

  WCHAR stackBuf[DOKAN_RENAME_SEEK_STACK_CHARS] = {0};
  PWCHAR heapBuf = NULL;
  PDokanFCB seekKey = DokanInitRenameSeekKey(
      Query, LookupKey, stackBuf, (USHORT)sizeof(stackBuf), &heapBuf);
  BOOLEAN completed = TRUE;

  // Every GC-queued FCB resides in Vcb->FcbTable, so seeking each prefix range
  // covers both GC-queued and live entries (alternate streams, closed-handle
  // section-backed descendants, and descendants that raced open between rename
  // dispatch and completion) without walking Vcb->FcbGarbageList. Collect into
  // fixed stack batches and mutate Vcb->FcbTable only after enumeration exits;
  // fall back to an allocation-free linear scan on OOM.
  for (;;) {
    PDokanFCB batch[DOKAN_RENAME_DETACH_BATCH_SIZE];
    ULONG count =
        (seekKey != NULL)
            ? DokanCollectRenamePrefixBatchSeekLocked(
                  Vcb, Query, seekKey, batch, DOKAN_RENAME_DETACH_BATCH_SIZE)
            : DokanCollectRenamePrefixBatchLinearLocked(
                  Vcb, Query, batch, DOKAN_RENAME_DETACH_BATCH_SIZE);
    if (count == 0) {
      break;
    }
    BOOLEAN removedAny = FALSE;
    if (!DokanEvictRenameBatchLocked(Vcb, batch, count, MarkPosixUnlinked,
                                     &removedAny, OutContendedFcb)) {
      completed = FALSE;
      break;
    }
    // Vcb->Resource stays held exclusively, so a partial batch already reached
    // the end of the matching prefix range (or table).
    if (!removedAny || count < DOKAN_RENAME_DETACH_BATCH_SIZE) {
      break;
    }
  }

  if (heapBuf != NULL) {
    DokanFree(heapBuf);
  }
  return completed;
}

static BOOLEAN DokanEvictStaleRenameDescendantFcbsLocked(
    __in PDokanVCB Vcb, __in PDokanFCB SourceFcb,
    __in const UNICODE_STRING *NewFileName,
    __in BOOLEAN MarkDestAdsPosixUnlinked,
    _Outptr_opt_result_maybenull_ PDokanFCB *OutContendedFcb) {
  ASSERT(ExIsResourceAcquiredExclusiveLite(&Vcb->Resource));
  ASSERT(ExIsResourceAcquiredSharedLite(&SourceFcb->MainResource) == 0);
  if (OutContendedFcb != NULL) {
    *OutContendedFcb = NULL;
  }

  DOKAN_RENAME_EVICT_FILTER filter;
  if (!DokanInitRenameEvictFilter(Vcb, SourceFcb, NewFileName, &filter)) {
    return TRUE;
  }

  // Allocate directly from the lookaside list (without forcing a full GC pass
  // via DokanAllocateCandidateFcb); NULL falls back to a linear AVL scan.
  PDokanFCB lookupKey =
      (PDokanFCB)ExAllocateFromLookasideListEx(&g_DokanFCBLookasideList);
  if (lookupKey != NULL) {
    RtlZeroMemory(lookupKey, sizeof(DokanFCB));
  }

  BOOLEAN completed = TRUE;
  if (filter.EvictSourceDescendants) {
    DOKAN_RENAME_PREFIX_QUERY query = {&filter.SourceName, SourceFcb, L'\\',
                                       filter.CaseInsensitive};
    (VOID) DokanEvictRenamePrefixRangeLocked(Vcb, &query, lookupKey,
                                             /*MarkPosixUnlinked=*/FALSE, NULL);
  }
  if (filter.EvictSourceAds && Vcb->StreamFcbCount > 0) {
    DOKAN_RENAME_PREFIX_QUERY query = {&filter.SourceName, SourceFcb, L':',
                                       filter.CaseInsensitive};
    (VOID) DokanEvictRenamePrefixRangeLocked(Vcb, &query, lookupKey,
                                             /*MarkPosixUnlinked=*/FALSE, NULL);
  }
  if (filter.EvictDestAds && Vcb->StreamFcbCount > 0) {
    DOKAN_RENAME_PREFIX_QUERY query = {&filter.DestName, SourceFcb, L':',
                                       filter.CaseInsensitive};
    completed = DokanEvictRenamePrefixRangeLocked(
        Vcb, &query, lookupKey, MarkDestAdsPosixUnlinked, OutContendedFcb);
  }

  if (lookupKey != NULL) {
    ExFreeToLookasideListEx(&g_DokanFCBLookasideList, lookupKey);
  }
  return completed;
}

#define DOKAN_POSIX_RENAME_WAIT_SLICE_100NS (-500000LL)  // 50 ms

_IRQL_requires_max_(APC_LEVEL) NTSTATUS
    DokanWaitForPosixRenameEvent(__in PREQUEST_CONTEXT RequestContext,
                                 __in PKEVENT Event) {
  PIRP irp = RequestContext->Irp;
  PDokanVCB vcb = RequestContext->Vcb;
  PDokanDCB dcb = RequestContext->Dcb;
  LARGE_INTEGER slice;
  slice.QuadPart = DOKAN_POSIX_RENAME_WAIT_SLICE_100NS;

  for (;;) {
    if (vcb == NULL || IsUnmountPendingVcb(vcb)) {
      return STATUS_NO_SUCH_DEVICE;
    }
    if (ReadAcquire8((CHAR const volatile *)&irp->Cancel) != 0) {
      return STATUS_CANCELLED;
    }
    NTSTATUS status;
    if (KeGetCurrentIrql() == PASSIVE_LEVEL && !KeAreAllApcsDisabled() &&
        irp->Tail.Overlay.Thread == PsGetCurrentThread()) {
      status = FsRtlCancellableWaitForSingleObject(Event, &slice, irp);
    } else if (dcb != NULL) {
      PVOID objs[2] = {Event, &dcb->ReleaseEvent};
      status = KeWaitForMultipleObjects(2, objs, WaitAny, Executive, KernelMode,
                                        /*Alertable=*/FALSE, &slice, NULL);
      if (status == STATUS_WAIT_1) {
        return STATUS_NO_SUCH_DEVICE;
      }
    } else {
      status = KeWaitForSingleObject(Event, Executive, KernelMode,
                                     /*Alertable=*/FALSE, &slice);
    }
    if (status == STATUS_TIMEOUT) {
      continue;
    }
    if (status == STATUS_CANCELLED || status == STATUS_THREAD_IS_TERMINATING) {
      return STATUS_CANCELLED;
    }
    return status;
  }
}

static _Ret_maybenull_ PDOKAN_POSIX_RENAME_FENCE
DokanFindPosixRenameFenceLocked(__in PDokanVCB Vcb,
                                __in const UNICODE_STRING *Key,
                                __in BOOLEAN MatchStreams) {
  const BOOLEAN caseInsensitive =
      (BOOLEAN) !(Vcb->Dcb->MountOptions & DOKAN_EVENT_CASE_SENSITIVE);
  const BOOLEAN checkStreams =
      (BOOLEAN)(MatchStreams && Vcb->Dcb->UseAltStream != 0);
  for (PLIST_ENTRY entry = Vcb->ActivePosixRenames.Flink;
       entry != &Vcb->ActivePosixRenames; entry = entry->Flink) {
    PDOKAN_POSIX_RENAME_FENCE fence =
        CONTAINING_RECORD(entry, DOKAN_POSIX_RENAME_FENCE, ListEntry);
    if (RtlEqualUnicodeString(&fence->DestName, Key, caseInsensitive) ||
        (checkStreams &&
         DokanIsAlternateStreamName(&fence->DestName, Key, caseInsensitive))) {
      return fence;
    }
  }
  return NULL;
}

_IRQL_requires_(PASSIVE_LEVEL) _Ret_maybenull_ PDOKAN_POSIX_RENAME_FENCE
    DokanFindAndRefPosixRenameFence(__in PDokanVCB Vcb,
                                    __in const UNICODE_STRING *Key,
                                    __in BOOLEAN MatchStreams) {
  if (Vcb == NULL || Key == NULL ||
      ReadAcquire(&Vcb->ActivePosixRenameCount) == 0) {
    return NULL;
  }
  DokanResourceLockRO(&Vcb->PosixRenameResource);
  PDOKAN_POSIX_RENAME_FENCE fence =
      DokanFindPosixRenameFenceLocked(Vcb, Key, MatchStreams);
  if (fence != NULL) {
    InterlockedIncrement(&fence->RefCount);
  }
  DokanResourceUnlock(&Vcb->PosixRenameResource);
  return fence;
}

VOID DokanDereferencePosixRenameFence(__in PDOKAN_POSIX_RENAME_FENCE Fence) {
  if (InterlockedDecrement(&Fence->RefCount) == 0) {
    DokanFree(Fence);
  }
}

_IRQL_requires_(PASSIVE_LEVEL) _Success_(NT_SUCCESS(return)) NTSTATUS
    DokanAcquirePosixRenameFence(__in PREQUEST_CONTEXT RequestContext,
                                 __in const UNICODE_STRING *DestName,
                                 _Outptr_ PDOKAN_POSIX_RENAME_FENCE *OutFence) {
  *OutFence = NULL;
  PDokanVCB vcb = RequestContext->Vcb;
  if (vcb == NULL || DestName == NULL || DestName->Buffer == NULL ||
      DestName->Length == 0) {
    return STATUS_INVALID_PARAMETER;
  }

  PDOKAN_POSIX_RENAME_FENCE fence = (PDOKAN_POSIX_RENAME_FENCE)DokanAllocZero(
      sizeof(DOKAN_POSIX_RENAME_FENCE));
  if (fence == NULL) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  InitializeListHead(&fence->ListEntry);
  fence->Vcb = vcb;
  fence->DestName = *DestName;
  KeInitializeEvent(&fence->DoneEvent, NotificationEvent, FALSE);
  fence->RefCount = 1;

  for (ULONG waits = 0;; ++waits) {
    DokanResourceLockRW(&vcb->PosixRenameResource);
    if (IsUnmountPendingVcb(vcb)) {
      DokanResourceUnlock(&vcb->PosixRenameResource);
      DokanFree(fence);
      return STATUS_NO_SUCH_DEVICE;
    }
    PDOKAN_POSIX_RENAME_FENCE existing =
        DokanFindPosixRenameFenceLocked(vcb, DestName, /*MatchStreams=*/FALSE);
    if (existing == NULL) {
      if (vcb->ActivePosixRenameCount >= DOKAN_MAX_ACTIVE_POSIX_RENAMES ||
          vcb->ActivePosixRenameBytes >
              DOKAN_MAX_ACTIVE_POSIX_RENAME_BYTES - DestName->Length) {
        DokanResourceUnlock(&vcb->PosixRenameResource);
        DokanFree(fence);
        return STATUS_INSUFFICIENT_RESOURCES;
      }
      fence->Active = TRUE;
      InsertTailList(&vcb->ActivePosixRenames, &fence->ListEntry);
      vcb->ActivePosixRenameBytes += DestName->Length;
      InterlockedIncrement(&vcb->ActivePosixRenameCount);
      DokanResourceUnlock(&vcb->PosixRenameResource);
      *OutFence = fence;
      return STATUS_SUCCESS;
    }
    if (ReadAcquire8((CHAR const volatile *)&existing->TimedOut) != FALSE) {
      // Fail fast rather than stalling Windows's automatic
      // FILE_RENAME_REPLACE_IF_EXISTS retry (or a new POSIX replace) behind a
      // timed-out orphan's IrpTimeout window; IRP_MJ_CREATE stays fenced.
      DokanResourceUnlock(&vcb->PosixRenameResource);
      DokanFree(fence);
      return STATUS_INSUFFICIENT_RESOURCES;
    }
    if (waits >= DOKAN_POSIX_RENAME_FENCE_WAIT_LIMIT) {
      DokanResourceUnlock(&vcb->PosixRenameResource);
      DokanFree(fence);
      return STATUS_SHARING_VIOLATION;
    }
    InterlockedIncrement(&existing->RefCount);
    DokanResourceUnlock(&vcb->PosixRenameResource);

    NTSTATUS waitStatus =
        DokanWaitForPosixRenameEvent(RequestContext, &existing->DoneEvent);
    DokanDereferencePosixRenameFence(existing);
    if (!NT_SUCCESS(waitStatus)) {
      DokanFree(fence);
      return waitStatus;
    }
  }
}

_IRQL_requires_max_(APC_LEVEL) VOID
    DokanReleasePosixRenameFence(__in_opt PDOKAN_POSIX_RENAME_FENCE Fence) {
  if (Fence == NULL) {
    return;
  }
  NT_ASSERT(KeGetCurrentIrql() <= APC_LEVEL);
  if (Fence->Active) {
    PDokanVCB vcb = Fence->Vcb;
    BOOLEAN removed = FALSE;
    DokanResourceLockRW(&vcb->PosixRenameResource);
    if (Fence->Active) {
      RemoveEntryList(&Fence->ListEntry);
      InitializeListHead(&Fence->ListEntry);
      ASSERT(vcb->ActivePosixRenameBytes >= Fence->DestName.Length);
      if (vcb->ActivePosixRenameBytes >= Fence->DestName.Length) {
        vcb->ActivePosixRenameBytes -= Fence->DestName.Length;
      }
      LONG remaining = InterlockedDecrement(&vcb->ActivePosixRenameCount);
      ASSERT(remaining >= 0);
      UNREFERENCED_PARAMETER(remaining);
      Fence->DestName.Buffer = NULL;
      Fence->DestName.Length = 0;
      Fence->DestName.MaximumLength = 0;
      Fence->Active = FALSE;
      removed = TRUE;
    }
    DokanResourceUnlock(&vcb->PosixRenameResource);
    if (removed) {
      KeSetEvent(&Fence->DoneEvent, IO_NO_INCREMENT, FALSE);
    }
  }
  DokanDereferencePosixRenameFence(Fence);
}

static BOOLEAN DokanIsAttachedSameKeyLocked(__in_opt PDokanFCB Fcb,
                                            __in const UNICODE_STRING *FileName,
                                            __in BOOLEAN CaseInsensitive) {
  return (BOOLEAN)(Fcb != NULL && !Fcb->ReplacedByRename &&
                   RtlEqualUnicodeString(&Fcb->FileName, FileName,
                                         CaseInsensitive));
}

_Ret_maybenull_ PDokanFCB DokanFindAndPinLiveFcb(
    __in PDokanVCB Vcb, __in const UNICODE_STRING *FileName,
    __in_opt PDokanFCB ExcludeFcb, __out PBOOLEAN OutIsSameKey,
    __out PBOOLEAN OutHasResidentStreams) {
  ASSERT(Vcb != NULL);
  ASSERT(FileName != NULL);
  *OutIsSameKey = FALSE;
  *OutHasResidentStreams = FALSE;
  if (Vcb == NULL || FileName == NULL) {
    return NULL;
  }

  const BOOLEAN caseInsensitive =
      (BOOLEAN) !(Vcb->Dcb->MountOptions & DOKAN_EVENT_CASE_SENSITIVE);
  PDokanFCB pinned = NULL;

  DokanVCBLockRW(Vcb);
  *OutHasResidentStreams =
      (BOOLEAN)(Vcb->Dcb->UseAltStream != 0 && Vcb->StreamFcbCount > 0);
  if (DokanIsAttachedSameKeyLocked(ExcludeFcb, FileName, caseInsensitive)) {
    *OutIsSameKey = TRUE;
    DokanVCBUnlock(Vcb);
    return NULL;
  }
  PDokanFCB candidate = DokanLookupFcbByNameLocked(Vcb, FileName);
  if (candidate != NULL && candidate == ExcludeFcb) {
    *OutIsSameKey = TRUE;
  } else if (candidate != NULL &&
             candidate->NextGarbageCollectableFcb.Flink == NULL &&
             !DokanFCBIsDetachedOrUnlinked(candidate) &&
             DokanTryPinFcb(candidate)) {
    pinned = candidate;
  }
  DokanVCBUnlock(Vcb);
  return pinned;
}

typedef struct _DOKAN_PIN_ADS_CONTEXT {
  PDokanFCB *Fcbs;
  PDokanFCB *StackBuf;
  ULONG Count;
  ULONG Capacity;
  NTSTATUS Status;
} DOKAN_PIN_ADS_CONTEXT;

static BOOLEAN DokanPinAlternateStreamVisitor(__in PDokanFCB Candidate,
                                              __inout_opt PVOID Context) {
  DOKAN_PIN_ADS_CONTEXT *ctx = (DOKAN_PIN_ADS_CONTEXT *)Context;
  if (ctx == NULL) {
    return FALSE;
  }
  if (Candidate->NextGarbageCollectableFcb.Flink != NULL ||
      DokanFCBIsDetachedOrUnlinked(Candidate)) {
    return TRUE;
  }
  if (ctx->Count >= ctx->Capacity) {
    if (ctx->Capacity == 0 ||
        ctx->Capacity > MAXULONG / 2 / sizeof(PDokanFCB)) {
      ctx->Status = STATUS_INSUFFICIENT_RESOURCES;
      return FALSE;
    }
    const ULONG newCapacity = ctx->Capacity * 2;
    PDokanFCB *grown =
        (PDokanFCB *)DokanAllocZero(newCapacity * sizeof(PDokanFCB));
    if (grown == NULL) {
      ctx->Status = STATUS_INSUFFICIENT_RESOURCES;
      return FALSE;
    }
    RtlCopyMemory(grown, ctx->Fcbs, ctx->Count * sizeof(PDokanFCB));
    if (ctx->Fcbs != ctx->StackBuf) {
      DokanFree(ctx->Fcbs);
    }
    ctx->Fcbs = grown;
    ctx->Capacity = newCapacity;
  }
  if (DokanTryPinFcb(Candidate)) {
    ctx->Fcbs[ctx->Count++] = Candidate;
  }
  return TRUE;
}

NTSTATUS DokanCollectAndPinAlternateStreamFcbs(
    __in PDokanVCB Vcb, __in const UNICODE_STRING *BaseName,
    __in_opt PDokanFCB ExcludeFcb,
    _Inout_updates_(StackCapacity) PDokanFCB *StackBuf,
    __in ULONG StackCapacity,
    _Outptr_result_buffer_(*OutCount) PDokanFCB **OutFcbs,
    __out PULONG OutCount) {
  ASSERT(Vcb != NULL);
  ASSERT(BaseName != NULL);
  *OutFcbs = StackBuf;
  *OutCount = 0;
  if (Vcb == NULL || BaseName == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  if (Vcb->Dcb->UseAltStream == 0) {
    return STATUS_SUCCESS;
  }

  DOKAN_PIN_ADS_CONTEXT ctx = {StackBuf, StackBuf, 0, StackCapacity,
                               STATUS_SUCCESS};
  const BOOLEAN caseInsensitive =
      (BOOLEAN) !(Vcb->Dcb->MountOptions & DOKAN_EVENT_CASE_SENSITIVE);

  DokanVCBLockRW(Vcb);
  if (Vcb->StreamFcbCount > 0 &&
      !DokanIsAttachedSameKeyLocked(ExcludeFcb, BaseName, caseInsensitive)) {
    DOKAN_RENAME_PREFIX_QUERY query = {BaseName, ExcludeFcb, L':',
                                       caseInsensitive};
    DokanVisitRenamePrefixLocked(Vcb, &query, DokanPinAlternateStreamVisitor,
                                 &ctx);
  }
  DokanVCBUnlock(Vcb);

  if (!NT_SUCCESS(ctx.Status)) {
    // Unpin only after dropping Vcb->Resource because a final unpin acquires
    // Vcb->Resource exclusively.
    for (ULONG i = 0; i < ctx.Count; ++i) {
      DokanUnpinFcb(Vcb, ctx.Fcbs[i]);
    }
    if (ctx.Fcbs != StackBuf) {
      DokanFree(ctx.Fcbs);
    }
    return ctx.Status;
  }
  *OutFcbs = ctx.Fcbs;
  *OutCount = ctx.Count;
  return STATUS_SUCCESS;
}

static BOOLEAN DokanMarkOutcomeUnknownVisitor(__in PDokanFCB Candidate,
                                              __inout_opt PVOID Context) {
  UNREFERENCED_PARAMETER(Context);
  // Also mark GC-queued entries so DokanGetFCB replaces them via
  // DokanReplaceUnlinkedFcbLocked instead of reusing stale per-stream contexts
  // or cached FileSize/AllocationSize within the GC grace period.
  WriteRelease8((CHAR volatile *)&Candidate->RenameOutcomeUnknown, (CHAR)TRUE);
  return TRUE;
}

VOID DokanMarkRenameTargetOutcomeUnknownLocked(
    __in PDokanVCB Vcb, __in_opt PDokanFCB SourceFcb,
    __in const UNICODE_STRING *DestName) {
  ASSERT(ExIsResourceAcquiredExclusiveLite(&Vcb->Resource));
  const BOOLEAN caseInsensitive =
      (BOOLEAN) !(Vcb->Dcb->MountOptions & DOKAN_EVENT_CASE_SENSITIVE);
  if (DokanIsAttachedSameKeyLocked(SourceFcb, DestName, caseInsensitive)) {
    return;
  }
  PDokanFCB destFcb = DokanLookupFcbByNameLocked(Vcb, DestName);
  if (destFcb != NULL && destFcb != SourceFcb) {
    WriteRelease8((CHAR volatile *)&destFcb->RenameOutcomeUnknown, (CHAR)TRUE);
  }
  const BOOLEAN sourceIsStream =
      (BOOLEAN)(SourceFcb != NULL &&
                DokanNameContainsStreamColon(&SourceFcb->FileName));
  if (Vcb->Dcb->UseAltStream != 0 && Vcb->StreamFcbCount > 0 &&
      !sourceIsStream && !DokanNameContainsStreamColon(DestName)) {
    DOKAN_RENAME_PREFIX_QUERY query = {DestName, SourceFcb, L':',
                                       caseInsensitive};
    DokanVisitRenamePrefixLocked(Vcb, &query, DokanMarkOutcomeUnknownVisitor,
                                 /*Context=*/NULL);
  }
}

VOID DokanMarkRenameTargetOutcomeUnknown(__in PDokanVCB Vcb,
                                         __in_opt PDokanFCB SourceFcb,
                                         __in const UNICODE_STRING *DestName) {
  ASSERT(Vcb != NULL);
  ASSERT(DestName != NULL);
  if (Vcb == NULL || DestName == NULL) {
    return;
  }
  DokanVCBLockRW(Vcb);
  DokanMarkRenameTargetOutcomeUnknownLocked(Vcb, SourceFcb, DestName);
  DokanVCBUnlock(Vcb);
}

// Caller must hold Vcb->Resource shared or exclusive so DirFcb->FileName and
// Candidate->FileName remain stable without locking either FCB.
static BOOLEAN DokanIsOpenDescendantCandidateLocked(
    __in PDokanFCB DirFcb, __in PDokanFCB Candidate,
    __in BOOLEAN CaseInsensitive) {
  if (Candidate == DirFcb ||
      Candidate->NextGarbageCollectableFcb.Flink != NULL) {
    return FALSE;
  }
  // Read the single atomic HasOpenOrPendingCreate flag (maintained under
  // Candidate->MainResource RW) to avoid both a torn (0, 0) read across
  // overlapping create admission/completion/cleanup and blocking on
  // Candidate->MainResource while holding Vcb->Resource shared.
  if (ReadAcquire8((CHAR const volatile *)&Candidate->HasOpenOrPendingCreate) ==
      FALSE) {
    return FALSE;
  }
  return DokanIsProperDirectoryDescendantName(
      &DirFcb->FileName, &Candidate->FileName, CaseInsensitive);
}

BOOLEAN DokanHasOpenDescendantFcb(__in PDokanVCB Vcb, __in PDokanFCB DirFcb) {
  ASSERT(Vcb != NULL);
  ASSERT(DirFcb != NULL);
  if (Vcb == NULL || DirFcb == NULL) {
    return FALSE;
  }
  ASSERT(ExIsResourceAcquiredSharedLite(&DirFcb->MainResource) == 0);
  if (!DokanFCBFlagsIsSet(DirFcb, DOKAN_FILE_DIRECTORY)) {
    return FALSE;
  }

  BOOLEAN hasOpen = FALSE;
  const BOOLEAN caseInsensitive =
      (BOOLEAN) !(Vcb->Dcb->MountOptions & DOKAN_EVENT_CASE_SENSITIVE);

  DokanVCBLockRO(Vcb);
  PVOID restartKey = NULL;
  for (PDokanFCB *fcbInTable =
           (PDokanFCB *)RtlEnumerateGenericTableWithoutSplayingAvl(
               &Vcb->FcbTable, &restartKey);
       fcbInTable != NULL;
       fcbInTable = (PDokanFCB *)RtlEnumerateGenericTableWithoutSplayingAvl(
           &Vcb->FcbTable, &restartKey)) {
    if (DokanIsOpenDescendantCandidateLocked(DirFcb, *fcbInTable,
                                             caseInsensitive)) {
      hasOpen = TRUE;
      break;
    }
  }
  // Also check detached RenameOutcomeUnknown FCBs (excluding confirmed Unlinked
  // and ordinary rename-displaced FCBs): if user mode ultimately failed an
  // aborted rename (or moved the child within the same directory), an
  // intervening open of the old path moved the still-open original FCB onto
  // ReplacedFcbList via DokanReplaceUnlinkedFcbLocked, so it must keep blocking
  // ancestor directory renames until cleanup. If user mode instead committed a
  // cross-directory move late, this remains conservatively blocking until
  // cleanup, matching an unreplaced RenameOutcomeUnknown FCB in FcbTable.
  for (PLIST_ENTRY entry = Vcb->ReplacedFcbList.Flink;
       !hasOpen && entry != &Vcb->ReplacedFcbList; entry = entry->Flink) {
    PDokanFCB candidate = CONTAINING_RECORD(entry, DokanFCB, ReplacedFcbLinks);
    if (ReadAcquire8((CHAR const volatile *)&candidate->RenameOutcomeUnknown) ==
            FALSE ||
        ReadAcquire8((CHAR const volatile *)&candidate->Unlinked) != FALSE ||
        DokanFCBIsPosixUnlinked(candidate)) {
      continue;
    }
    if (DokanIsOpenDescendantCandidateLocked(DirFcb, candidate,
                                             caseInsensitive)) {
      hasOpen = TRUE;
    }
  }
  DokanVCBUnlock(Vcb);
  return hasOpen;
}

static _Ret_maybenull_ PDokanFCB DokanProbeContendedPosixTargetLocked(
    __in PDokanVCB Vcb, __in PDokanFCB SourceFcb,
    __in const UNICODE_STRING *NewFileName, __in BOOLEAN ForceDetachNonDir) {
  PDokanFCB target = DokanLookupFcbByNameLocked(Vcb, NewFileName);
  if (target == NULL || target == SourceFcb ||
      target->NextGarbageCollectableFcb.Flink != NULL) {
    return NULL;
  }
  if (ForceDetachNonDir && !DokanNeedsDisplacedDirNotifyCleanup(target)) {
    return NULL;
  }
  if (DokanFCBTryLockRW(target)) {
    DokanFCBUnlock(target);
    return NULL;
  }
  return DokanTryPinFcb(target) ? target : NULL;
}

static BOOLEAN DokanDetachLivePosixTargetLocked(
    __in PDokanVCB Vcb, __inout PDokanFCB ConflictingFcb,
    __in BOOLEAN ForceDetachNonDir,
    _Outptr_opt_result_maybenull_ PDokanFCB *OutContendedFcb) {
  if (OutContendedFcb != NULL) {
    *OutContendedFcb = NULL;
  }
  const BOOLEAN needsNotifyCleanup =
      DokanNeedsDisplacedDirNotifyCleanup(ConflictingFcb);
  BOOLEAN locked = DokanFCBTryLockRW(ConflictingFcb);
  if (!locked && OutContendedFcb != NULL &&
      (needsNotifyCleanup || !ForceDetachNonDir) &&
      DokanTryPinFcb(ConflictingFcb)) {
    *OutContendedFcb = ConflictingFcb;
    return FALSE;
  }
  if (!locked && needsNotifyCleanup) {
    DokanFCBLockRW(ConflictingFcb);
    locked = TRUE;
  }
  // Remove ConflictingFcb from Vcb->FcbTable now so every remaining table entry
  // stays !ReplacedByRename even if the caller subsequently defers on a
  // contended source FCB before calling DokanRenameFcb.
  if (!DokanRemoveAndDetachFcbLocked(Vcb, ConflictingFcb)) {
    MarkFcbDetachedLocked(Vcb, ConflictingFcb);
  }
  DokanMaybeMarkPosixUnlinkedLocked(ConflictingFcb);
  // Drain armed directory waiters even if RenameOutcomeUnknown skipped setting
  // PosixUnlinked, since ConflictingFcb no longer owns NewFileName.
  if (locked && needsNotifyCleanup) {
    DokanCleanupDisplacedDirNotifyWaitersLocked(Vcb, ConflictingFcb);
  }
  if (locked) {
    DokanFCBUnlock(ConflictingFcb);
  }
  return TRUE;
}

BOOLEAN DokanDetachConflictingRenameTargetLocked(
    __in PDokanVCB Vcb, __in PDokanFCB SourceFcb,
    __in const UNICODE_STRING *NewFileName,
    __in BOOLEAN MarkTargetPosixUnlinked, __in BOOLEAN ForceDetachNonDir,
    _Outptr_opt_result_maybenull_ PDokanFCB *OutContendedFcb) {
  ASSERT(ExIsResourceAcquiredExclusiveLite(&Vcb->Resource));
  ASSERT(ExIsResourceAcquiredSharedLite(&SourceFcb->MainResource) == 0);
  if (OutContendedFcb != NULL) {
    *OutContendedFcb = NULL;
  }
  // Probe a live POSIX target before evicting descendants/ADS so the common
  // contended case defers with zero Vcb->FcbTable mutation.
  if (MarkTargetPosixUnlinked && OutContendedFcb != NULL) {
    PDokanFCB contended = DokanProbeContendedPosixTargetLocked(
        Vcb, SourceFcb, NewFileName, ForceDetachNonDir);
    if (contended != NULL) {
      *OutContendedFcb = contended;
      return FALSE;
    }
  }
  // Evict stale descendants and alternate-stream FCBs before looking up or
  // marking conflictingFcb detached in place, so non-replacing renames still
  // evict and every entry in Vcb->FcbTable satisfies !ReplacedByRename during
  // the scan.
  if (!DokanEvictStaleRenameDescendantFcbsLocked(
          Vcb, SourceFcb, NewFileName, MarkTargetPosixUnlinked,
          MarkTargetPosixUnlinked ? OutContendedFcb : NULL)) {
    return FALSE;
  }
  PDokanFCB conflictingFcb = DokanLookupFcbByNameLocked(Vcb, NewFileName);
  if (conflictingFcb == NULL || conflictingFcb == SourceFcb) {
    return TRUE;
  }
  if (conflictingFcb->NextGarbageCollectableFcb.Flink != NULL) {
    // Collect GC-queued targets here while no FCB locks are held so
    // DokanRenameFcb never acquires conflictingFcb->MainResource or runs
    // FsRtlTeardownPerStreamContexts nested under SourceFcb->MainResource.
    ASSERT(!conflictingFcb->ReplacedByRename);
    GarbageCollectFCB(Vcb, conflictingFcb, /*RemoveFromTable=*/TRUE);
    return TRUE;
  }
  if (MarkTargetPosixUnlinked) {
    return DokanDetachLivePosixTargetLocked(Vcb, conflictingFcb,
                                            ForceDetachNonDir, OutContendedFcb);
  }
  DokanFCBLockRW(conflictingFcb);
  MarkFcbDetachedLocked(Vcb, conflictingFcb);
  DokanFCBUnlock(conflictingFcb);
  return TRUE;
}

VOID DokanRenameFcb(__in PREQUEST_CONTEXT RequestContext, __in PDokanFCB Fcb,
                    __in PWCH FileName, __in USHORT FileNameLength) {
  ASSERT(ExIsResourceAcquiredExclusiveLite(&RequestContext->Vcb->Resource));
  ASSERT(ExIsResourceAcquiredExclusiveLite(&Fcb->MainResource));
  ASSERT(Fcb->NextGarbageCollectableFcb.Flink == NULL);

  // Only remove Fcb from FcbTable if it is still the active entry for its old
  // name. A displaced FCB (ReplacedByRename == TRUE) retains its old FileName
  // after another FCB took its slot, so deleting by &Fcb would compare by
  // FileName and evict the replacement FCB instead.
  if (!Fcb->ReplacedByRename) {
    BOOLEAN removed =
        RtlDeleteElementGenericTableAvl(&RequestContext->Vcb->FcbTable, &Fcb);
    ASSERT(removed);
    if (removed) {
      DokanAccountFcbTableRemoveLocked(RequestContext->Vcb, &Fcb->FileName);
    }
  }

  // DirNotifyList stores uncopied &Fcb->FileName pointers read by FsRtlNotify*
  // under DirNotifyNameLock RO (without holding Vcb->Resource or this FCB's
  // MainResource). Acquire DirNotifyNameLock RW strictly around the
  // UNICODE_STRING store so readers never observe a torn (Length, Buffer) pair
  // and all in-flight readers finish before the caller frees the old buffer.
  DokanResourceLockRW(&RequestContext->Vcb->DirNotifyNameLock);
  Fcb->FileName = DokanWrapUnicodeString(FileName, FileNameLength);
  DokanResourceUnlock(&RequestContext->Vcb->DirNotifyNameLock);

  BOOLEAN newElement = FALSE;
  PDokanFCB *fcbInTable = (PDokanFCB *)RtlInsertElementGenericTableAvl(
      &RequestContext->Vcb->FcbTable, &Fcb, sizeof(PDokanFCB), &newElement);
  if (fcbInTable == NULL) {
    // AVL node allocation failed; Fcb is not in FcbTable, so keep/mark it
    // detached to prevent NULL dereference now and a bogus table delete on
    // close.
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Failed to insert renamed FCB %p into FcbTable; "
                       "detaching FCB",
                       Fcb);
    MarkFcbDetachedLocked(RequestContext->Vcb, Fcb);
    return;
  }
  if (newElement) {
    DokanAccountFcbTableInsertLocked(RequestContext->Vcb, &Fcb->FileName);
    MarkFcbAttachedLocked(RequestContext->Vcb, Fcb);
    return;
  }

  PDokanFCB conflictingFcb = *fcbInTable;
  if (conflictingFcb == Fcb) {
    // Defensive guard against an inconsistent table or failed prior delete in
    // release builds so Fcb never self-evicts.
    MarkFcbAttachedLocked(RequestContext->Vcb, Fcb);
    return;
  }

  // An Fcb with the same name already exists in the table and needs to be
  // removed to allow the new Fcb to take over.
  DokanAccountFcbTableRemoveLocked(RequestContext->Vcb,
                                   &conflictingFcb->FileName);
  if (conflictingFcb->NextGarbageCollectableFcb.Flink) {
    // DokanDetachConflictingRenameTargetLocked already evicts GC-queued targets
    // under the same unbroken Vcb->Resource RW hold before Fcb->MainResource is
    // acquired; keep this only as a defensive fallback.
    ASSERT(FALSE);
    ASSERT(!conflictingFcb->ReplacedByRename);
    GarbageCollectFCB(RequestContext->Vcb, conflictingFcb,
                      /*RemoveFromTable=*/FALSE);
  } else {
    // Callers serialize live conflicting target detachment under
    // conflictingFcb->MainResource via DokanDetachConflictingRenameTargetLocked
    // before acquiring Fcb->MainResource. Keep MarkFcbDetachedLocked as an
    // idempotent defensive guard.
    ASSERT(conflictingFcb->ReplacedByRename);
    MarkFcbDetachedLocked(RequestContext->Vcb, conflictingFcb);
  }

  // Reinsert the Fcb with the updated name.
  *fcbInTable = Fcb;
  DokanAccountFcbTableInsertLocked(RequestContext->Vcb, &Fcb->FileName);
  MarkFcbAttachedLocked(RequestContext->Vcb, Fcb);
}

#define DOKAN_DISMOUNT_PURGE_BATCH_SIZE 16

static BOOLEAN TryCollectFcbForDismountPurge(__inout PDokanFCB Fcb,
                                             _Out_writes_to_(Capacity, *Count)
                                                 PDokanFCB *Batch,
                                             __inout PULONG Count,
                                             __in ULONG Capacity) {
  if (*Count >= Capacity) {
    return FALSE;
  }
  if (ReadNoFence8((CHAR const volatile *)&Fcb->PurgedOnDismount) != FALSE) {
    return TRUE;
  }
  if (Fcb->SectionObjectPointers.DataSectionObject == NULL &&
      Fcb->SectionObjectPointers.ImageSectionObject == NULL) {
    return TRUE;
  }
  if (!DokanTryPinFcb(Fcb)) {
    return TRUE;
  }
  WriteRelease8((CHAR volatile *)&Fcb->PurgedOnDismount, (CHAR)TRUE);
  Batch[(*Count)++] = Fcb;
  return (BOOLEAN)(*Count < Capacity);
}

VOID DokanPurgeVolumeCachedSections(__in PDokanVCB Vcb) {
  ASSERT(ReadAcquire(&Vcb->Condition) == VcbDismountInProgress);
  for (;;) {
    PDokanFCB batch[DOKAN_DISMOUNT_PURGE_BATCH_SIZE];
    ULONG count = 0;

    DokanVCBLockRO(Vcb);
    PVOID restartKey = NULL;
    for (PDokanFCB *fcbInTable =
             (PDokanFCB *)RtlEnumerateGenericTableWithoutSplayingAvl(
                 &Vcb->FcbTable, &restartKey);
         fcbInTable != NULL && count < DOKAN_DISMOUNT_PURGE_BATCH_SIZE;
         fcbInTable = (PDokanFCB *)RtlEnumerateGenericTableWithoutSplayingAvl(
             &Vcb->FcbTable, &restartKey)) {
      if (!TryCollectFcbForDismountPurge(*fcbInTable, batch, &count,
                                         DOKAN_DISMOUNT_PURGE_BATCH_SIZE)) {
        break;
      }
    }
    for (PLIST_ENTRY entry = Vcb->ReplacedFcbList.Flink;
         entry != &Vcb->ReplacedFcbList &&
         count < DOKAN_DISMOUNT_PURGE_BATCH_SIZE;
         entry = entry->Flink) {
      PDokanFCB fcb = CONTAINING_RECORD(entry, DokanFCB, ReplacedFcbLinks);
      if (!TryCollectFcbForDismountPurge(fcb, batch, &count,
                                         DOKAN_DISMOUNT_PURGE_BATCH_SIZE)) {
        break;
      }
    }
    DokanVCBUnlock(Vcb);

    if (count == 0) {
      break;
    }

    for (ULONG i = 0; i < count; ++i) {
      PDokanFCB fcb = batch[i];
      if (fcb->SectionObjectPointers.ImageSectionObject != NULL) {
        MmFlushImageSection(&fcb->SectionObjectPointers, MmFlushForWrite);
      }
      if (fcb->SectionObjectPointers.DataSectionObject != NULL) {
        DokanFCBLockRW(fcb);
        DokanPagingIoLockRW(fcb);
        DokanPagingIoUnlock(fcb);
        CcPurgeCacheSection(&fcb->SectionObjectPointers, /*FileOffset=*/NULL,
                            /*Length=*/0, /*UninitializeCacheMaps=*/FALSE);
        DokanFCBUnlock(fcb);
      }
      // Call MmForceSectionClosed outside Fcb->MainResource so standby
      // sections can drop their FILE_OBJECT references cleanly.
      if (fcb->SectionObjectPointers.DataSectionObject != NULL ||
          fcb->SectionObjectPointers.ImageSectionObject != NULL) {
        MmForceSectionClosed(&fcb->SectionObjectPointers, /*DelayClose=*/TRUE);
      }
      DokanUnpinFcb(Vcb, fcb);
    }
  }
}
