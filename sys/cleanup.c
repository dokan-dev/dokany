/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2017 - 2025 Google, Inc.
  Copyright (C) 2015 - 2019 Adrien J. <liryna.stark@gmail.com> and Maxime C. <maxime@islog.com>
  Copyright (C) 2007 - 2011 Hiroki Asakawa <info@dokan-dev.net>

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

#include "dokan.h"
#include "util/fcb.h"

// Transfers a closing handle's DOKAN_DELETE_ON_CLOSE bit onto Fcb while holding
// DokanFCBLockRW(Fcb) exclusively (before incrementing PendingCleanupCount).
// Marks Ccb with DOKAN_CCB_PROVISIONAL_DELETE_PENDING when promoting
// DOKAN_FCB_STATE_DELETE_PENDING from 0 -> 1 or joining an already-provisional
// promotion, leaving already-committed delete intent untouched. Returns TRUE
// when the handle had DOKAN_DELETE_ON_CLOSE armed on a non-POSIX-unlinked FCB.
static BOOLEAN DokanTransferDeleteOnCloseLocked(
    __in PREQUEST_CONTEXT RequestContext, __inout PDokanFCB Fcb,
    __inout PDokanCCB Ccb, __in BOOLEAN IsPosixUnlinked) {
  if (!DokanCCBFlagsIsSet(Ccb, DOKAN_DELETE_ON_CLOSE)) {
    return FALSE;
  }
  DokanCCBFlagsClearBit(Ccb, DOKAN_DELETE_ON_CLOSE);
  if (IsPosixUnlinked) {
    return FALSE;
  }
  // `DOKAN_FCB_STATE_DELETE_PENDING` will prevent the Fcb from being opened.
  // Note: Since `UncleanCount` is set on `DokanCompleteCreate` but this flag is
  // checked during `DokanDispatchCreate`, there is still a possible race
  // condition where an inflight create will succeed.
  if (!DokanFCBIsPendingDeletion(Fcb)) {
    DokanFCBFlagsSetBit(Fcb, DOKAN_FCB_STATE_DELETE_PENDING);
    DokanCCBFlagsSetBit(Ccb, DOKAN_CCB_PROVISIONAL_DELETE_PENDING);
  } else if (DokanHasProvisionalDeletePendingLocked(Fcb)) {
    DokanCCBFlagsSetBit(Ccb, DOKAN_CCB_PROVISIONAL_DELETE_PENDING);
  }
  DOKAN_LOG_FINE_IRP(RequestContext,
                     "Transfer DeleteOnClose from Ccb=%p to Fcb=%p", Ccb, Fcb);
  return TRUE;
}

// Applies a completed final-delete cleanup's Outcome under DokanFCBLockRW(Fcb)
// after clearing Ccb->FinalDeleteCleanup and Ccb's provisional bit.
static VOID DokanApplyFinalDeleteOutcomeLocked(__inout PDokanFCB Fcb,
                                               __inout PFILE_OBJECT FileObject,
                                               __in BOOLEAN WasProvisional,
                                               __in BOOLEAN HasLiveSibling,
                                               __in BOOLEAN IsUnlinked,
                                               __in ULONG Outcome) {
  const BOOLEAN hasOtherFinal = DokanHasPendingFinalDeleteCleanupLocked(Fcb);
  if (!hasOtherFinal || Outcome != DOKAN_CLEANUP_OUTCOME_DECLINED) {
    DokanClearProvisionalDeletePendingLocked(Fcb);
  }
  if (Outcome == DOKAN_CLEANUP_OUTCOME_REMOVED ||
      Outcome == DOKAN_CLEANUP_OUTCOME_UNKNOWN) {
    Fcb->FinalDeleteCompleted = TRUE;
    return;
  }
  if (Outcome == DOKAN_CLEANUP_OUTCOME_DECLINED && !Fcb->FinalDeleteCompleted &&
      !IsUnlinked && !hasOtherFinal && (!HasLiveSibling || WasProvisional)) {
    // User mode declined the final delete (for example, a non-empty directory
    // with FILE_DELETE_ON_CLOSE): clear DELETE_PENDING and suppress
    // FILE_ACTION_REMOVED so the FCB remains reopenable. If an in-flight create
    // completed and committed an explicit SetDisposition(TRUE) while this
    // cleanup was pending, HasLiveSibling is TRUE and WasProvisional was
    // cleared, preserving that committed intent.
    DokanFCBFlagsClearBit(Fcb, DOKAN_FCB_STATE_DELETE_PENDING);
    FileObject->DeletePending = FALSE;
  }
  // ACCEPTED_PENDING keeps DELETE_PENDING committed without latching
  // FinalDeleteCompleted or emitting FILE_ACTION_REMOVED.
}

// Applies the validated EVENT_INFORMATION.Operation.Cleanup.Outcome to FCB
// delete-pending and FinalDeleteCompleted state while holding
// DokanFCBLockRW(Fcb) exclusively, after decrementing UncleanCount and
// PendingCleanupCount.
static VOID DokanApplyCleanupDeleteOutcomeLocked(
    __in PREQUEST_CONTEXT RequestContext, __inout PDokanFCB Fcb,
    __inout PDokanCCB Ccb, __inout PFILE_OBJECT FileObject,
    __in LONG RemainingUnclean, __in BOOLEAN UserModeCompleted,
    __in ULONG Outcome) {
  const BOOLEAN wasFinalDelete = Ccb->FinalDeleteCleanup;
  Ccb->FinalDeleteCleanup = FALSE;
  const BOOLEAN wasProvisional =
      (BOOLEAN)(DokanCCBFlagsIsSet(Ccb, DOKAN_CCB_PROVISIONAL_DELETE_PENDING) !=
                0);
  if (wasProvisional) {
    DokanCCBFlagsClearBit(Ccb, DOKAN_CCB_PROVISIONAL_DELETE_PENDING);
  }

  if (!UserModeCompleted) {
    // User mode did not confirm whether a provisional delete-on-close was
    // declined; conservatively commit DELETE_PENDING and revoke sibling
    // provisional rollback rights.
    if (wasProvisional || wasFinalDelete) {
      DokanClearProvisionalDeletePendingLocked(Fcb);
    }
    return;
  }

  const BOOLEAN isUnlinked =
      (BOOLEAN)(ReadAcquire8((CHAR const volatile *)&Fcb->Unlinked) != FALSE);
  const BOOLEAN hasLiveSibling =
      (BOOLEAN)(RemainingUnclean > Fcb->PendingCleanupCount);
  if (wasFinalDelete) {
    DokanApplyFinalDeleteOutcomeLocked(Fcb, FileObject, wasProvisional,
                                       hasLiveSibling, isUnlinked, Outcome);
    return;
  }

  if (Outcome == DOKAN_CLEANUP_OUTCOME_REMOVED) {
    // POSIX unlink on a non-final cleanup is not active in 3.0.0; do not latch
    // FinalDeleteCompleted from a non-final cleanup reply.
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Ignoring DOKAN_CLEANUP_OUTCOME_REMOVED on non-final cleanup Fcb=%p",
        Fcb);
  }

  if (!wasProvisional) {
    // Either this handle was not a provisional DOC contributor, or an
    // intervening ACCEPTED_PENDING/UNKNOWN/failed DOC cleanup, final delete
    // cleanup, or completed SetDisposition(TRUE/FALSE) already committed or
    // cleared DELETE_PENDING; never roll back or resurrect it here.
    return;
  }

  if (Outcome == DOKAN_CLEANUP_OUTCOME_DECLINED) {
    // Roll back DELETE_PENDING only when this was the last provisional
    // contributor, at least one sibling has not entered cleanup dispatch, and
    // no final delete cleanup is already in flight (guarding against an
    // in-flight create completing after a final delete cleanup was dispatched).
    if (hasLiveSibling && !Fcb->FinalDeleteCompleted && !isUnlinked &&
        !DokanHasProvisionalDeletePendingLocked(Fcb) &&
        !DokanHasPendingFinalDeleteCleanupLocked(Fcb)) {
      DokanFCBFlagsClearBit(Fcb, DOKAN_FCB_STATE_DELETE_PENDING);
      FileObject->DeletePending = FALSE;
    }
    return;
  }

  // ACCEPTED_PENDING, UNKNOWN, or ignored non-final REMOVED from a provisional
  // DOC contributor commits DELETE_PENDING (still set because any intervening
  // clear would have cleared wasProvisional) and revokes sibling provisional
  // rollback rights.
  DokanClearProvisionalDeletePendingLocked(Fcb);
}

static VOID DokanExecuteCleanupWithOutcome(__in PREQUEST_CONTEXT RequestContext,
                                           __in BOOLEAN UserModeCompleted,
                                           __in ULONG Outcome) {
  PFILE_OBJECT fileObject;
  PDokanCCB ccb = NULL;
  PDokanFCB fcb = NULL;

  fileObject = RequestContext->IrpSp->FileObject;
  DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p", fileObject);

  // Cleanup must be success in any case
  if (fileObject == NULL || RequestContext->Vcb == NULL ||
      RequestContext->Dcb == NULL ||
      !DokanTryGetOwnedFileObjectCcb(RequestContext, fileObject, &ccb, &fcb)) {
    return;
  }

  DokanFCBLockRW(fcb);
  __try {
    DokanReleaseAttributeOnlyIfCounted(ccb);
    LONG remainingUnclean = InterlockedDecrement(&fcb->UncleanCount);
    ASSERT(fcb->PendingCleanupCount > 0);
    --fcb->PendingCleanupCount;

    DokanRemoveShareAccessIfAdded(RequestContext->IrpSp->FileObject, ccb);

    // Unlock all outstanding byte-range locks under Fcb->MainResource before
    // DokanCheckOplock so in-flight DokanDispatchLock calls serialize behind
    // cleanup and any parked non-paging read or write resumed inline by
    // DokanOplockComplete when this handle closes does not observe stale locks.
    (VOID) FsRtlFastUnlockAll(&fcb->FileLock, fileObject,
                              IoGetRequestorProcess(RequestContext->Irp), NULL);

    // Emit FILE_ACTION_REMOVED and publish Unlinked before clearing
    // HasOpenOrPendingCreate and before DokanCheckOplock wakes any parked
    // creates so retried and subsequent opens detach this FCB instead of
    // reusing stale DOKAN_FCB_STATE_DELETE_PENDING or DOKAN_FILE_DIRECTORY
    // flags. Only latch FinalDeleteCompleted when user mode actually completed
    // the final delete cleanup (UserModeCompleted == TRUE) with Outcome REMOVED
    // or UNKNOWN; DECLINED suppresses removal and clears DELETE_PENDING (when
    // no other committed intent or pending final delete retains it),
    // ACCEPTED_PENDING keeps DELETE_PENDING without latching, and local OOM,
    // canceled, unmount, and failed-reply teardowns neither emit a false
    // removal notification nor drop section identity while keeping
    // DELETE_PENDING active until OpenCount reaches 0. Latching
    // FinalDeleteCompleted on the FCB ensures out-of-order concurrent cleanup
    // completions still notify and publish Unlinked once UncleanCount reaches
    // 0.
    //
    // Report removal before publishing Unlinked (and only while Unlinked is
    // still FALSE) so a concurrent recreate of the same path waits on
    // Fcb->MainResource instead of emitting FILE_ACTION_ADDED ahead of
    // FILE_ACTION_REMOVED, and so removal fires at most once per FCB. Skip only
    // the notification (still publishing Unlinked) when ReplacedByRename is
    // TRUE: the FCB is already detached from Vcb->FcbTable (displaced by a
    // rename onto the same path, serialized under Fcb->MainResource by
    // DokanDetachConflictingRenameTargetLocked; evicted as a stale descendant
    // or ADS; replaced after RenameOutcomeUnknown; or detached on AVL-insert
    // OOM), so it no longer owns or fences Fcb->FileName and notifying could
    // report a live replacement as removed.
    DokanApplyCleanupDeleteOutcomeLocked(RequestContext, fcb, ccb, fileObject,
                                         remainingUnclean, UserModeCompleted,
                                         Outcome);
    if (remainingUnclean == 0 && fcb->FinalDeleteCompleted &&
        ReadAcquire8((CHAR const volatile *)&fcb->Unlinked) == FALSE) {
      if (ReadAcquire8((CHAR const volatile *)&fcb->ReplacedByRename) ==
          FALSE) {
        ULONG notifyFilter = DokanFCBFlagsIsSet(fcb, DOKAN_FILE_DIRECTORY)
                                 ? FILE_NOTIFY_CHANGE_DIR_NAME
                                 : FILE_NOTIFY_CHANGE_FILE_NAME;
        DokanNotifyReportChange(RequestContext, fcb, notifyFilter,
                                FILE_ACTION_REMOVED);
      }
      WriteRelease8((CHAR volatile *)&fcb->Unlinked, (CHAR)TRUE);
    }

    // Publish HasOpenOrPendingCreate only after reporting FILE_ACTION_REMOVED
    // and publishing Unlinked so a concurrent ancestor directory rename calling
    // DokanHasOpenDescendantFcb (which reads HasOpenOrPendingCreate without
    // acquiring Fcb->MainResource) cannot overtake the child's removal report.
    DokanUpdateFcbOpenOrPendingCreateLocked(fcb);

    // From Fastfat: Cleanup operations can always cleanup immediately therefore
    // we execute it sync.
    const NTSTATUS oplockStatus =
        DokanCheckOplock(fcb, RequestContext->Irp, /*Context=*/NULL,
                         /*CompletionRoutine=*/NULL,
                         /*PostIrpRoutine=*/NULL);
    if (!NT_SUCCESS(oplockStatus)) {
      DOKAN_LOG_FINE_IRP(
          RequestContext, "DokanCheckOplock during cleanup returned 0x%08lx %s",
          (ULONG)oplockStatus, DokanGetNTSTATUSStr(oplockStatus));
    }
  } __finally {
    DokanFCBUnlock(fcb);
  }
}

VOID DokanExecuteCleanup(__in PREQUEST_CONTEXT RequestContext,
                         __in BOOLEAN UserModeCompleted) {
  DokanExecuteCleanupWithOutcome(RequestContext, UserModeCompleted,
                                 DOKAN_CLEANUP_OUTCOME_UNKNOWN);
}

static VOID DokanCleanupDiskFileObject(__in PREQUEST_CONTEXT RequestContext,
                                       __in PFILE_OBJECT FileObject) {
  DOKAN_INIT_LOGGER(logger, RequestContext->DeviceObject->DriverObject,
                    IRP_MJ_CLEANUP);
  KIRQL oldIrql;
  KeAcquireSpinLock(&RequestContext->Dcb->KeepAliveLock, &oldIrql);
  InterlockedOr((LONG volatile *)&FileObject->Flags, FO_CLEANUP_COMPLETE);
  BOOLEAN isKeepalive =
      (RequestContext->Dcb->KeepAliveFileObject == FileObject);
  if (isKeepalive) {
    WritePointerRelease(
        (PVOID volatile *)&RequestContext->Dcb->KeepAliveFileObject,
        DOKAN_KEEPALIVE_FILE_OBJECT_RETIRED);
  }
  KeReleaseSpinLock(&RequestContext->Dcb->KeepAliveLock, oldIrql);
  DokanCancelPullIrpsForFileObject(RequestContext->Dcb, FileObject);
  if (!isKeepalive) {
    return;
  }
  PDEVICE_OBJECT volDeviceObject =
      DokanTryReferenceVcbDevice(RequestContext->Dcb);
  if (volDeviceObject != NULL &&
      !IsUnmountPendingVcb(volDeviceObject->DeviceExtension)) {
    DokanLogInfo(&logger, L"Unmounting due to keepalive close.");
    FsRtlEnterFileSystem();
    DokanEventRelease(RequestContext, volDeviceObject);
    FsRtlExitFileSystem();
  } else {
    DokanLogInfo(&logger,
                 L"Ignoring keepalive close because unmount is already in"
                 L" progress.");
  }
  if (volDeviceObject != NULL) {
    ObDereferenceObject(volDeviceObject);
  }
}

NTSTATUS
DokanDispatchCleanup(__in PREQUEST_CONTEXT RequestContext)

/*++

Routine Description:

        This device control dispatcher handles Cleanup IRP.

Arguments:

        DeviceObject - Context for the activity.
        Irp          - The device control argument block.

Return Value:

        NTSTATUS

--*/
{
  PFILE_OBJECT fileObject;
  PDokanCCB ccb = NULL;
  PDokanFCB fcb = NULL;
  PEVENT_CONTEXT eventContext;
  ULONG eventLength;

  fileObject = RequestContext->IrpSp->FileObject;
  DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p", fileObject);

  if (fileObject != NULL && RequestContext->Dcb != NULL &&
      fileObject->FsContext2 == NULL) {
    // On a VCB, only owned VolumeFileHeader/PreStartFileHeader handles hold a
    // Vcb->OpenFileCount reference keeping Vcb->Dcb alive (and can arm
    // keepalive or park pull IRPs); direct DCB opens have Vcb == NULL.
    if (RequestContext->Vcb == NULL ||
        DokanIsOwnedVcbHeaderFileObject(RequestContext->Vcb, fileObject)) {
      DokanCleanupDiskFileObject(RequestContext, fileObject);
    }
    return STATUS_SUCCESS;
  }

  // Cleanup must be success in any case
  if (fileObject == NULL || RequestContext->Vcb == NULL ||
      RequestContext->Dcb == NULL ||
      !DokanTryGetOwnedFileObjectCcb(RequestContext, fileObject, &ccb, &fcb)) {
    return STATUS_SUCCESS;
  }

  DokanFCBLockRW(fcb);
  // Publish FO_CLEANUP_COMPLETE atomically under Fcb->MainResource RW before
  // FsRtlNotifyCleanup so concurrent DokanNotifyChangeDirectory and
  // DokanDispatchLock calls cannot register notify waiters or kernel byte-range
  // locks after cleanup has drained this handle, and overlapped writes cannot
  // clobber FileObject->Flags.
  const LONG prevFlags =
      InterlockedOr((LONG volatile *)&fileObject->Flags, FO_CLEANUP_COMPLETE);
  // Report-only: snapshot FO_FILE_OPEN_CANCELLED if already set at cleanup
  // dispatch without suppressing FILE_DELETE_ON_CLOSE or close-time
  // notifications, matching observed NTFS and FastFAT behavior (verified on
  // Windows 11 build 26300).
  const BOOLEAN openCancelled =
      BooleanFlagOn((ULONG)prevFlags, FO_FILE_OPEN_CANCELLED);
  if (DokanFCBFlagsIsSet(fcb, DOKAN_FILE_CHANGE_LAST_WRITE)) {
    DokanNotifyReportChange(RequestContext, fcb, FILE_NOTIFY_CHANGE_LAST_WRITE,
                            FILE_ACTION_MODIFIED);
  }
  // DeleteOnClose is set during CreateFile but is only executed by the last
  // handle on the object is closed. We transfer the marker to the Fcb and will
  // see below if there is any outstanding open handle that will delay the
  // deletion execution.
  const BOOLEAN isPosixUnlinked = DokanFCBIsPosixUnlinked(fcb);
  const BOOLEAN handleDeleteOnClose = DokanTransferDeleteOnCloseLocked(
      RequestContext, fcb, ccb, isPosixUnlinked);
  // The Fcb is marked for deletion due to DeleteOnClose or through
  // FileDisposition, the last handle will execute the deletion.
  // `UncleanCount` only drops in `DokanExecuteCleanup`, after user mode has
  // answered, so cleanups that overlap that round trip cannot tell from it
  // which of them is the last. Counting cleanups in flight under the exclusive
  // Fcb lock lets exactly one of them see that every handle is closing.
  // Once PosixUnlinked is published by a successful MoveFile reply, suppress
  // DOKAN_DELETE_ON_CLOSE for the displaced FCB (a Cleanup dispatched earlier,
  // or after a canceled/timed-out rename, can still carry it, so user mode
  // must delete by DOKAN_FILE_INFO.Context rather than by path).
  ++fcb->PendingCleanupCount;
  ASSERT(fcb->PendingCleanupCount <= fcb->UncleanCount);
  BOOLEAN isLastHandle = fcb->PendingCleanupCount == fcb->UncleanCount;
  BOOLEAN deletePending =
      isLastHandle && !isPosixUnlinked && DokanFCBIsPendingDeletion(fcb);
  BOOLEAN isDirectory = DokanFCBFlagsIsSet(fcb, DOKAN_FILE_DIRECTORY);
  if (deletePending) {
    // Defer FILE_ACTION_REMOVED to DokanExecuteCleanup so watchers only observe
    // removal after user mode confirms the final delete cleanup and
    // UncleanCount reaches 0.
    ccb->FinalDeleteCleanup = TRUE;
  }
  if (isDirectory) {
    DokanResourceLockRO(&RequestContext->Vcb->DirNotifyNameLock);
    FsRtlNotifyCleanup(RequestContext->Vcb->NotifySync,
                       &RequestContext->Vcb->DirNotifyList, ccb);
    DokanResourceUnlock(&RequestContext->Vcb->DirNotifyNameLock);
  }
  DokanFCBUnlock(fcb);

  BOOLEAN isUnmountPending = IsUnmountPendingVcb(RequestContext->Vcb);

  OplockDebugRecordMajorFunction(fcb, IRP_MJ_CLEANUP);
  if (isUnmountPending) {
    // Request will not reach Userland and therefore `DokanCompleteCleanup`
    // will not run, releasing the resources now.
    DokanFlushAndPurgeFcb(RequestContext, fcb, fileObject,
                          /*FileOffset=*/NULL, /*Length=*/0, /*Purge=*/TRUE,
                          /*FlushImageSection=*/TRUE);
    DokanExecuteCleanup(RequestContext, /*UserModeCompleted=*/FALSE);
    return STATUS_SUCCESS;
  }

  DokanFlushAndPurgeFcb(RequestContext, fcb, fileObject, /*FileOffset=*/NULL,
                        /*Length=*/0, /*Purge=*/TRUE,
                        /*FlushImageSection=*/TRUE);

  eventLength = sizeof(EVENT_CONTEXT);
  eventContext = AllocateEventContext(RequestContext, eventLength, ccb);

  if (eventContext == NULL) {
    DokanExecuteCleanup(RequestContext, /*UserModeCompleted=*/FALSE);
    return STATUS_SUCCESS;
  }

  eventContext->Context = ccb->UserContext;
  eventContext->FileFlags = deletePending ? DOKAN_DELETE_ON_CLOSE : 0u;
  if (handleDeleteOnClose && !isLastHandle) {
    eventContext->Operation.Cleanup.Flags |=
        DOKAN_CLEANUP_FLAG_HANDLE_DELETE_ON_CLOSE;
  }
  if (openCancelled) {
    eventContext->Operation.Cleanup.Flags |= DOKAN_CLEANUP_FLAG_OPEN_CANCELLED;
  }

  // Register this IRP to the pending IRP list. If synchronous registration
  // fails (e.g. unmount, cancellation, or OOM), tear down local handle state
  // now so UncleanCount/PendingCleanupCount/ShareAccess never leak and
  // IRP_MJ_CLEANUP still completes with STATUS_SUCCESS.
  NTSTATUS registerStatus =
      DokanRegisterPendingIrp(RequestContext, eventContext);
  if (registerStatus != STATUS_PENDING) {
    DokanExecuteCleanup(RequestContext, /*UserModeCompleted=*/FALSE);
    return STATUS_SUCCESS;
  }
  return STATUS_PENDING;
}

VOID DokanCompleteCleanup(__in PREQUEST_CONTEXT RequestContext,
                          __in PEVENT_INFORMATION EventInfo) {
  DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p",
                     RequestContext->IrpSp->FileObject);

  // Only a STATUS_SUCCESS reply confirms user-mode Cleanup actually ran; DLL
  // fallback OOM / missing-filename replies preserve their non-success status
  // and malformed STATUS_PENDING replies are rewritten to
  // STATUS_INVALID_PARAMETER in DokanDispatchCompletion.
  const BOOLEAN userModeCompleted =
      (BOOLEAN)(EventInfo->Status == STATUS_SUCCESS);
  ULONG outcome = DOKAN_CLEANUP_OUTCOME_UNKNOWN;
  if (EventInfo->Operation.Cleanup.Flags != 0u ||
      EventInfo->Operation.Cleanup.Outcome > DOKAN_CLEANUP_OUTCOME_REMOVED) {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Invalid cleanup reply Flags=0x%08lx Outcome=%lu; treating as UNKNOWN",
        EventInfo->Operation.Cleanup.Flags,
        EventInfo->Operation.Cleanup.Outcome);
  } else if (userModeCompleted) {
    outcome = EventInfo->Operation.Cleanup.Outcome;
  }
  DokanExecuteCleanupWithOutcome(RequestContext, userModeCompleted, outcome);

  // Windows FSDs must never fail IRP_MJ_CLEANUP after local teardown.
  RequestContext->Irp->IoStatus.Status = STATUS_SUCCESS;
}
