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

VOID DokanExecuteCleanup(__in PREQUEST_CONTEXT RequestContext,
                         __in BOOLEAN UserModeCompleted) {
  PFILE_OBJECT fileObject;
  PDokanCCB ccb = NULL;
  PDokanFCB fcb = NULL;

  fileObject = RequestContext->IrpSp->FileObject;
  DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p", fileObject);

  // Cleanup must be success in any case
  if (!fileObject || !RequestContext->Vcb || !RequestContext->Dcb ||
      !fileObject->FsContext2) {
    return;
  }

  ccb = fileObject->FsContext2;
  ASSERT(ccb != NULL);

  if (!IsCcbAndDcbSameMount(RequestContext, ccb, RequestContext->Dcb)) {
    return;
  }

  fcb = ccb->Fcb;
  ASSERT(fcb != NULL);

  DokanFCBLockRW(fcb);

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
  // HasOpenOrPendingCreate and before DokanCheckOplock wakes any parked creates
  // so retried and subsequent opens detach this FCB instead of reusing stale
  // DOKAN_FCB_STATE_DELETE_PENDING or DOKAN_FILE_DIRECTORY flags. Only latch
  // FinalDeleteCompleted when user mode actually completed the final delete
  // cleanup (UserModeCompleted == TRUE); local OOM, canceled, unmount, and
  // failed-reply teardowns must neither emit a false removal notification nor
  // drop section identity while keeping DELETE_PENDING active until OpenCount
  // reaches 0. Latching FinalDeleteCompleted on the FCB ensures out-of-order
  // concurrent cleanup completions still notify and publish Unlinked once
  // UncleanCount reaches 0.
  //
  // Report removal before publishing Unlinked (and only while Unlinked is still
  // FALSE) so a concurrent recreate of the same path waits on Fcb->MainResource
  // instead of emitting FILE_ACTION_ADDED ahead of FILE_ACTION_REMOVED, and so
  // removal fires at most once per FCB. Skip only the notification (still
  // publishing Unlinked) when ReplacedByRename is TRUE: the FCB is already
  // detached from Vcb->FcbTable (displaced by a rename onto the same path,
  // serialized under Fcb->MainResource by
  // DokanDetachConflictingRenameTargetLocked; evicted as a stale descendant or
  // ADS; replaced after RenameOutcomeUnknown; or detached on AVL-insert OOM),
  // so it no longer owns or fences Fcb->FileName and notifying could report a
  // live replacement as removed.
  if (ccb->FinalDeleteCleanup) {
    ccb->FinalDeleteCleanup = FALSE;
    if (UserModeCompleted) {
      fcb->FinalDeleteCompleted = TRUE;
    }
  }
  if (remainingUnclean == 0 && fcb->FinalDeleteCompleted &&
      ReadAcquire8((CHAR const volatile *)&fcb->Unlinked) == FALSE) {
    if (ReadAcquire8((CHAR const volatile *)&fcb->ReplacedByRename) == FALSE) {
      ULONG notifyFilter = DokanFCBFlagsIsSet(fcb, DOKAN_FILE_DIRECTORY)
                               ? FILE_NOTIFY_CHANGE_DIR_NAME
                               : FILE_NOTIFY_CHANGE_FILE_NAME;
      DokanNotifyReportChange(RequestContext, fcb, notifyFilter,
                              FILE_ACTION_REMOVED);
    }
    WriteRelease8((CHAR volatile *)&fcb->Unlinked, (CHAR)TRUE);
  }

  // Publish HasOpenOrPendingCreate only after reporting FILE_ACTION_REMOVED and
  // publishing Unlinked so a concurrent ancestor directory rename calling
  // DokanHasOpenDescendantFcb (which reads HasOpenOrPendingCreate without
  // acquiring Fcb->MainResource) cannot overtake the child's removal report.
  DokanUpdateFcbOpenOrPendingCreateLocked(fcb);

  // From Fastfat: Cleanup operations can always cleanup immediately therefore
  // we execute it sync.
  DokanCheckOplock(fcb, RequestContext->Irp, /*Context=*/NULL,
                   /*CompletionRoutine=*/NULL,
                   /*PostIrpRoutine=*/NULL);

  DokanFCBUnlock(fcb);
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
    DokanCleanupDiskFileObject(RequestContext, fileObject);
    return STATUS_SUCCESS;
  }

  // Cleanup must be success in any case
  if (!fileObject || !RequestContext->Vcb || !RequestContext->Dcb ||
      !fileObject->FsContext2) {
    return STATUS_SUCCESS;
  }

  ccb = fileObject->FsContext2;
  ASSERT(ccb != NULL);

  if (!IsCcbAndDcbSameMount(RequestContext, ccb, RequestContext->Dcb)) {
    return STATUS_SUCCESS;
  }

  fcb = ccb->Fcb;
  ASSERT(fcb != NULL);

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
  if (DokanCCBFlagsIsSet(ccb, DOKAN_DELETE_ON_CLOSE)) {
    DokanCCBFlagsClearBit(ccb, DOKAN_DELETE_ON_CLOSE);
    if (!isPosixUnlinked) {
      // `DOKAN_FCB_STATE_DELETE_PENDING` will prevent the Fcb to be open.
      // Note: Since `UncleanCount` is set on `DokanCompleteCreate` but this
      // flag is checked during `DokanDispatchCreate`, there is still a
      // possible race condition where an inflight create will succeed.
      DokanFCBFlagsSetBit(fcb, DOKAN_FCB_STATE_DELETE_PENDING);
      DOKAN_LOG_FINE_IRP(RequestContext,
                         "Transfer DeleteOnClose from Ccb=%p to Fcb=%p", ccb,
                         fcb);
    }
  }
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
  DokanExecuteCleanup(
      RequestContext,
      /*UserModeCompleted=*/(BOOLEAN)(EventInfo->Status == STATUS_SUCCESS));

  // Windows FSDs must never fail IRP_MJ_CLEANUP after local teardown.
  RequestContext->Irp->IoStatus.Status = STATUS_SUCCESS;
}
