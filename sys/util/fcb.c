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

  InitializeListHead(&Fcb->NextCCB);
  InitializeListHead(&Fcb->ReplacedFcbLinks);

  InterlockedIncrement(&RequestContext->Vcb->FcbAllocated);
  InterlockedAnd64(&RequestContext->Vcb->ValidFcbMask, (LONG64)Fcb);
  ++RequestContext->Vcb->VolumeMetrics.FcbAllocations;
  return TRUE;
}

PDokanFCB GetOrCreateUninitializedFcb(__in PREQUEST_CONTEXT RequestContext,
                                      __in PUNICODE_STRING FileName,
                                      __in PBOOLEAN NewElement) {
  PDokanFCB fcb = NULL;

  fcb = ExAllocateFromLookasideListEx(&g_DokanFCBLookasideList);
  // Try again if garbage collection frees up space. This is a no-op when
  // garbage collection is disabled.
  if (fcb == NULL && DokanForceFcbGarbageCollection(RequestContext->Vcb)) {
    fcb = ExAllocateFromLookasideListEx(&g_DokanFCBLookasideList);
  }
  if (fcb == NULL) {
    return NULL;
  }
  RtlZeroMemory(fcb, sizeof(DokanFCB));
  fcb->FileName = *FileName;

  PDokanFCB *fcbInTable = (PDokanFCB *)RtlInsertElementGenericTableAvl(
      &RequestContext->Vcb->FcbTable, &fcb, sizeof(PDokanFCB), NewElement);
  if (!fcbInTable) {
    ExFreeToLookasideListEx(&g_DokanFCBLookasideList, fcb);
    return NULL;
  }
  if (!(*NewElement)) {
    ExFreeToLookasideListEx(&g_DokanFCBLookasideList, fcb);
  } else {
    fcb->FcbId =
        (ULONG64)InterlockedIncrement64(&RequestContext->Vcb->NextFcbId);
  }
  return *fcbInTable;
}

static VOID DokanResetFcbOpenLifetimeFlags(__in PDokanFCB Fcb) {
  DokanFCBFlagsClearBit(Fcb, DOKAN_FCB_STATE_DELETE_PENDING);
  DokanFCBFlagsClearBit(Fcb, DOKAN_FILE_DIRECTORY);
  DokanFCBFlagsClearBit(Fcb, DOKAN_FILE_CHANGE_LAST_WRITE);
}

PDokanFCB DokanGetFCB(__in PREQUEST_CONTEXT RequestContext,
                      __in PWCHAR FileName, __in USHORT FileNameLength) {
  UNICODE_STRING fn = DokanWrapUnicodeString(FileName, FileNameLength);

  UNREFERENCED_PARAMETER(RequestContext);

  DokanVCBLockRW(RequestContext->Vcb);

  BOOLEAN newElement = FALSE;
  PDokanFCB fcb = GetOrCreateUninitializedFcb(RequestContext, &fn, &newElement);
  if (!fcb) {
    DokanFree(FileName);
    DOKAN_LOG_FINE_IRP(RequestContext, "Failed to find or allocate FCB for %wZ",
                       &fn);
    DokanVCBUnlock(RequestContext->Vcb);
    return NULL;
  }

  if (newElement) {
    DOKAN_LOG_FINE_IRP(RequestContext, "New FCB %p allocated for %wZ", fcb,
                       &fcb->FileName);
    if (!DokanInitializeFcb(RequestContext, fcb)) {
      BOOLEAN removed =
          RtlDeleteElementGenericTableAvl(&RequestContext->Vcb->FcbTable, &fcb);
      ASSERT(removed);
      UNREFERENCED_PARAMETER(removed);
      DOKAN_LOG_FINE_IRP(RequestContext, "Failed to init FCB %p for %wZ", fcb,
                         &fcb->FileName);
      DokanFree(FileName);
      ExFreeToLookasideListEx(&g_DokanFCBLookasideList, fcb);
      DokanVCBUnlock(RequestContext->Vcb);
      return NULL;
    }
  } else {
    DOKAN_LOG_FINE_IRP(RequestContext, "Found existing FCB %p for %wZ", fcb,
                       &fcb->FileName);
    DokanCancelFcbGarbageCollection(fcb, &fn);
    if (InterlockedCompareExchange(&fcb->OpenCount, 0, 0) == 0) {
      // No open handles remain (either the FCB is kept alive by a transient
      // kernel pin such as FlushAllCachedFcb, or its last DokanFreeFCB just
      // decremented OpenCount before acquiring Vcb->Resource). Reset
      // per-open-lifetime flags without freeing FileName.Buffer while
      // references remain active.
      DokanResetFcbOpenLifetimeFlags(fcb);
    }
  }

  InterlockedIncrement(&fcb->RefCount);
  InterlockedIncrement(&fcb->OpenCount);
  DokanVCBUnlock(RequestContext->Vcb);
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
    // We get here when garbage collection is disabled or ReplacedByRename is
    // set.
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
    return DokanLogError(&logger, STATUS_INVALID_PARAMETER,
        L"Freeing invalid FCB at %I64x:%I64x: %I64x, which does not match mask:"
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
  ASSERT(Fcb->PendingCleanupCount == 0);
  ASSERT(Fcb->OpenCount == 0);
  ASSERT(Fcb->RefCount == 0);

  if (DeleteFromTable) {
    BOOLEAN removed = RtlDeleteElementGenericTableAvl(&Vcb->FcbTable, &Fcb);
    ASSERT(removed);
    UNREFERENCED_PARAMETER(removed);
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

BOOLEAN DokanScheduleFcbForGarbageCollection(__in PDokanVCB Vcb,
                                             __in PDokanFCB Fcb) {
  DOKAN_INIT_LOGGER(logger, Vcb->Dcb->DeviceObject->DriverObject, 0);
  if (Vcb->FcbGarbageCollectorThread == NULL) {
    return FALSE;
  }
  if (Fcb->ReplacedByRename) {
    return FALSE;
  }
  if (Fcb->NextGarbageCollectableFcb.Flink != NULL) {
    // This is probably not intentional but theoretically OK.
    DokanLogInfo(&logger,
                 L"Warning: scheduled an FCB for garbage collection when it is"
                 L" already scheduled.");
    return TRUE;
  }
  Fcb->GarbageCollectionGracePeriodPassed = FALSE;
  InsertTailList(&Vcb->FcbGarbageList, &Fcb->NextGarbageCollectableFcb);
  KeSetEvent(&Vcb->FcbGarbageListNotEmpty, IO_NO_INCREMENT, FALSE);
  return TRUE;
}

VOID DokanCancelFcbGarbageCollection(__in PDokanFCB Fcb,
                                     _Inout_ PUNICODE_STRING NewFileName) {
  if (Fcb->NextGarbageCollectableFcb.Flink != NULL) {
    ++Fcb->Vcb->VolumeMetrics.FcbGarbageCollectionCancellations;
    // Update the case of the file name and clear flags. Note that there cannot
    // be concurrent use of an FCB in the GC list while we are in this function.
    ASSERT(Fcb->FileName.Length == NewFileName->Length);
    DokanFree(Fcb->FileName.Buffer);
    Fcb->FileName = *NewFileName;
    RemoveEntryList(&Fcb->NextGarbageCollectableFcb);
    Fcb->NextGarbageCollectableFcb.Flink = NULL;
    Fcb->GarbageCollectionGracePeriodPassed = FALSE;
    DokanResetFcbOpenLifetimeFlags(Fcb);
  } else {
    // It's not actually scheduled for GC, so this function is a no-op aside
    // from its obligation to clean up the string.
    DokanFree(NewFileName->Buffer);
  }
  NewFileName->Buffer = NULL;
  NewFileName->Length = 0;
}

VOID GarbageCollectFCB(__in PDokanVCB Vcb, __in PDokanFCB Fcb,
                       __in BOOLEAN RemoveFromTable) {
  RemoveEntryList(&Fcb->NextGarbageCollectableFcb);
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
  // When an FCB gets deleted by a GC cycle already in progress at the time of
  // its scheduling, there's no point in triggering a follow-up cycle for that
  // one.
  if (remainingCount == 0) {
    KeClearEvent(&Vcb->FcbGarbageListNotEmpty);
  }
  return remainingCount;
}

BOOLEAN DokanForceFcbGarbageCollection(__in PDokanVCB Vcb) {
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
  KeInitializeTimerEx(&timer, SynchronizationTimer);
  KeSetTimerEx(&timer, timeout, Vcb->Dcb->FcbGarbageCollectionIntervalMs, NULL);
  DokanLogInfo(&logger, L"Starting FCB garbage collector with %lu ms interval.",
               Vcb->Dcb->FcbGarbageCollectionIntervalMs);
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
    Fcb->ReplacedByRename = TRUE;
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
    Fcb->ReplacedByRename = FALSE;
  }
}

VOID DokanRenameFcb(__in PREQUEST_CONTEXT RequestContext, __in PDokanFCB Fcb,
                    __in PWCH FileName, __in USHORT FileNameLength) {
  // Only remove Fcb from FcbTable if it is still the active entry for its old
  // name. A displaced FCB (ReplacedByRename == TRUE) retains its old FileName
  // after another FCB took its slot, so deleting by &Fcb would compare by
  // FileName and evict the replacement FCB instead.
  if (!Fcb->ReplacedByRename) {
    BOOLEAN removed =
        RtlDeleteElementGenericTableAvl(&RequestContext->Vcb->FcbTable, &Fcb);
    ASSERT(removed);
    UNREFERENCED_PARAMETER(removed);
  }

  Fcb->FileName = DokanWrapUnicodeString(FileName, FileNameLength);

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

  ASSERT(!conflictingFcb->ReplacedByRename);
  // An Fcb with the same name already exists in the table and needs to be
  // removed to allow the new Fcb to take over.
  if (conflictingFcb->NextGarbageCollectableFcb.Flink) {
    // The Fcb is pending GC. Force its deletion now.
    GarbageCollectFCB(RequestContext->Vcb, conflictingFcb,
                      /*RemoveFromTable=*/FALSE);
  } else {
    // An existing open handle or section object still references the target FCB
    // (for example, a POSIX-semantics replace or an active data-mapped view
    // after handle cleanup). Mark it detached so close does not remove the
    // replacement entry from FcbTable.
    MarkFcbDetachedLocked(RequestContext->Vcb, conflictingFcb);
  }

  // Reinsert the Fcb with the updated name.
  *fcbInTable = Fcb;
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
