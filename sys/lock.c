/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2020 - 2025 Google, Inc.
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

static BOOLEAN DokanLockNeedsOplockCheck(
    __in const REQUEST_CONTEXT *RequestContext, __in PDokanFCB Fcb);
static NTSTATUS DokanCheckLockPreconditions(
    __in PREQUEST_CONTEXT RequestContext, __in PFILE_OBJECT FileObject,
    __in PDokanFCB Fcb);

#ifdef ALLOC_PRAGMA
#pragma alloc_text(PAGE, DokanLockNeedsOplockCheck)
#pragma alloc_text(PAGE, DokanCheckLockPreconditions)
#pragma alloc_text(PAGE, DokanCommonLockControl)
#endif

static BOOLEAN DokanLockNeedsOplockCheck(
    __in const REQUEST_CONTEXT *RequestContext, __in PDokanFCB Fcb) {
  PAGED_CODE();

  if (RequestContext->Dcb->FileLockInUserMode) {
    // Delegated user-mode locks are opaque to the kernel FILE_LOCK package, so
    // check oplocks on every IRP_MN_LOCK regardless of AllocationSize. Unlocks
    // (including synchronous I/O-manager IRP_MN_UNLOCK_ALL on process handle
    // close) skip oplock breaks: every waiting user-mode lock already broke
    // conflicting oplocks on IRP_MN_LOCK, and DokanGetOplockRequestCount
    // declines shared file oplocks while exclusive oplocks allow no other
    // non-attribute-only open (attribute-only handles lack FILE_READ_DATA and
    // FILE_WRITE_DATA, so they cannot hold byte-range locks).
    return RequestContext->IrpSp->MinorFunction == IRP_MN_LOCK;
  }

  // Check whether we can proceed based on the state of file oplocks if doing
  // an operation that interferes with oplocks:
  //   1. Lock a range within the file's AllocationSize.
  //   2. Unlock a range when there are waiting locks on the file, since
  //      unlocking may grant a waiting lock within AllocationSize.
  if (RequestContext->IrpSp->MinorFunction == IRP_MN_LOCK) {
    return (ULONGLONG)RequestContext->IrpSp->Parameters.LockControl.ByteOffset
               .QuadPart <
           (ULONGLONG)Fcb->AdvancedFCBHeader.AllocationSize.QuadPart;
  }
  return FsRtlAreThereWaitingFileLocks(&Fcb->FileLock);
}

// Runs directory, post-cleanup, and asynchronous oplock pre-checks under
// Fcb->MainResource (exclusive for kernel locks, shared for user-mode locks).
static NTSTATUS DokanCheckLockPreconditions(
    __in PREQUEST_CONTEXT RequestContext, __in PFILE_OBJECT FileObject,
    __in PDokanFCB Fcb) {
  PAGED_CODE();

  if (DokanFCBFlagsIsSet(Fcb, DOKAN_FILE_DIRECTORY)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Not a user file open");
    return STATUS_INVALID_PARAMETER;
  }

  if (RequestContext->IrpSp->MinorFunction == IRP_MN_LOCK &&
      FlagOn(FileObject->Flags, FO_CLEANUP_COMPLETE)) {
    return STATUS_FILE_CLOSED;
  }

  if (!DokanLockNeedsOplockCheck(RequestContext, Fcb)) {
    return STATUS_SUCCESS;
  }

  // Break conflicting oplocks asynchronously so Fcb->MainResource is released
  // before waiting for the oplock holder's acknowledgement or cleanup.
  NTSTATUS status =
      DokanCheckOplock(Fcb, RequestContext->Irp, RequestContext->DeviceObject,
                       DokanRetryIrpAfterOplockBreak, DokanPrePostIrp);
  if (status == STATUS_PENDING) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "FsRtlCheckOplock returned STATUS_PENDING");
  }
  return status;
}

NTSTATUS
DokanCommonLockControl(__in PREQUEST_CONTEXT RequestContext) {
  NTSTATUS status = STATUS_SUCCESS;
  PDokanFCB fcb;
  PDokanCCB ccb;
  PFILE_OBJECT fileObject;

  PAGED_CODE();

  fileObject = RequestContext->IrpSp->FileObject;
  DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p", fileObject);

  if (fileObject == NULL || RequestContext->Dcb == NULL) {
    return STATUS_INVALID_PARAMETER;
  }

  ccb = fileObject->FsContext2;
  if (ccb == NULL || ccb->Identifier.Type != CCB) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Invalid CCB or wrong type");
    return STATUS_INVALID_PARAMETER;
  }

  fcb = ccb->Fcb;
  if (fcb == NULL || fcb->Identifier.Type != FCB) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Invalid FCB or wrong type");
    return STATUS_INVALID_PARAMETER;
  }

  status = DokanCheckLockPreconditions(RequestContext, fileObject, fcb);
  if (status == STATUS_SUCCESS) {
    // Now call the FsRtl routine to do the actual processing of the lock
    // request.
    status = FsRtlProcessFileLock(&fcb->FileLock, RequestContext->Irp, NULL);

    // FsRtlProcessFileLock relinquishes ownership of the input IRP.
    RequestContext->DoNotComplete = TRUE;
  }

  return status;
}

NTSTATUS
DokanDispatchLock(__in PREQUEST_CONTEXT RequestContext) {
  NTSTATUS status = STATUS_INVALID_PARAMETER;
  PFILE_OBJECT fileObject;
  PDokanCCB ccb;
  PDokanFCB fcb = NULL;
  PEVENT_CONTEXT eventContext = NULL;
  ULONG eventLength;
  BOOLEAN fcbLocked = FALSE;

  __try {
    fileObject = RequestContext->IrpSp->FileObject;
    DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p", fileObject);

    if (fileObject == NULL || !RequestContext->Vcb || !RequestContext->Dcb ||
        !DokanCheckCCB(RequestContext, fileObject->FsContext2)) {
      status = STATUS_INVALID_PARAMETER;
      __leave;
    }

    ccb = fileObject->FsContext2;
    if (ccb == NULL || ccb->Identifier.Type != CCB) {
      status = STATUS_INVALID_PARAMETER;
      __leave;
    }

    fcb = ccb->Fcb;
    if (fcb == NULL || fcb->Identifier.Type != FCB) {
      status = STATUS_INVALID_PARAMETER;
      __leave;
    }

    OplockDebugRecordMajorFunction(fcb, IRP_MJ_LOCK_CONTROL);

    if (!RequestContext->Dcb->FileLockInUserMode) {
      DokanFCBLockRW(fcb);
      fcbLocked = TRUE;
      status = DokanCommonLockControl(RequestContext);
      __leave;
    }

    DokanFCBLockRO(fcb);
    fcbLocked = TRUE;

    status = DokanCheckLockPreconditions(RequestContext, fileObject, fcb);
    if (status != STATUS_SUCCESS) {
      __leave;
    }

    eventLength = sizeof(EVENT_CONTEXT);
    eventContext = AllocateEventContext(RequestContext, eventLength, ccb);

    if (eventContext == NULL) {
      status = STATUS_INSUFFICIENT_RESOURCES;
      __leave;
    }

    eventContext->Context = ccb->UserContext;
    DOKAN_LOG_FINE_IRP(RequestContext, "Get Context %X", (ULONG)ccb->UserContext);

    // parameters of Lock
    eventContext->Operation.Lock.ByteOffset =
        (ULONGLONG)
            RequestContext->IrpSp->Parameters.LockControl.ByteOffset.QuadPart;
    if (RequestContext->IrpSp->Parameters.LockControl.Length != NULL) {
      eventContext->Operation.Lock.Length =
          (ULONGLONG)
              RequestContext->IrpSp->Parameters.LockControl.Length->QuadPart;
    } else {
      DOKAN_LOG_FINE_IRP(RequestContext, "LockControl.Length = NULL");
    }
    eventContext->Operation.Lock.Key =
        RequestContext->IrpSp->Parameters.LockControl.Key;
    eventContext->Operation.Lock.Reserved0 = 0;

    // Keep Fcb->MainResource shared across non-blocking registration and event
    // enqueue (matching read, write, and flush dispatch) so a concurrent
    // DokanDispatchCleanup cannot set FO_CLEANUP_COMPLETE and enqueue
    // IRP_MJ_CLEANUP ahead of an IRP_MN_LOCK that passed the precondition
    // check. DokanRegisterPendingIrp and DokanEventNotification do not wait on
    // user mode, and DokanCompleteLock acquires no FCB/VCB ERESOURCE; do not
    // touch Irp after registration returns.
    status = DokanRegisterPendingIrp(RequestContext, eventContext);
  } __finally {
    if (fcbLocked) {
      DokanFCBUnlock(fcb);
    }
  }

  return status;
}

VOID DokanCompleteLock(__in PREQUEST_CONTEXT RequestContext,
                       __in PEVENT_INFORMATION EventInfo) {
  NTSTATUS status = EventInfo->Status;
  if (NT_SUCCESS(status) && status != STATUS_SUCCESS) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Unexpected non-zero NT_SUCCESS status 0x%08lX.",
                       (ULONG)status);
    status = STATUS_INVALID_PARAMETER;
  }
  RequestContext->Irp->IoStatus.Information = 0;
  RequestContext->Irp->IoStatus.Status = status;
}
