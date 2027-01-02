/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2021 - 2025 Google, Inc.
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

NTSTATUS
DokanDispatchFlush(__in PREQUEST_CONTEXT RequestContext) {
  PFILE_OBJECT fileObject;
  NTSTATUS status = STATUS_INVALID_PARAMETER;
  PDokanFCB fcb = NULL;
  PDokanCCB ccb;
  PEVENT_CONTEXT eventContext = NULL;
  ULONG eventLength;
  BOOLEAN fcbLocked = FALSE;

  __try {
    fileObject = RequestContext->IrpSp->FileObject;
    DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p", fileObject);

    // Control, disk-device, and volume opens (FsContext2 == NULL) have no
    // per-file CCB; volume-handle flush support is tracked in #1665.
    if (fileObject == NULL || RequestContext->Vcb == NULL ||
        fileObject->FsContext2 == NULL) {
      status = STATUS_SUCCESS;
      __leave;
    }

    if (!DokanCheckCCB(RequestContext, fileObject->FsContext2)) {
      status = STATUS_INVALID_DEVICE_REQUEST;
      if (IsUnmountPendingVcb(RequestContext->Vcb)) {
        status = STATUS_NO_SUCH_DEVICE;
      }
      __leave;
    }

    ccb = fileObject->FsContext2;
    fcb = ccb->Fcb;
    if (fcb == NULL) {
      ASSERT(FALSE);
      status = STATUS_INVALID_DEVICE_REQUEST;
      __leave;
    }
    OplockDebugRecordMajorFunction(fcb, IRP_MJ_FLUSH_BUFFERS);

    // Flush (and on IRP_MN_FLUSH_AND_PURGE, purge) any data section before
    // allocating the event context and strictly before DokanFCBLockRO(fcb),
    // because DokanFlushAndPurgeFcbRange acquires MainResource exclusively.
    if (!DokanFCBFlagsIsSet(fcb, DOKAN_FILE_DIRECTORY) &&
        fileObject->SectionObjectPointer != NULL) {
      BOOLEAN purge = (BOOLEAN)(RequestContext->IrpSp->MinorFunction ==
                                IRP_MN_FLUSH_AND_PURGE);
      status = DokanFlushAndPurgeFcbRange(
          RequestContext, fcb, /*FileObject=*/NULL, /*FileOffset=*/NULL,
          /*Length=*/0, purge, /*FlushImageSection=*/FALSE);
      if (!NT_SUCCESS(status)) {
        RequestContext->Irp->IoStatus.Information = 0;
        __leave;
      }
    }

    eventLength = sizeof(EVENT_CONTEXT);
    eventContext = AllocateEventContext(RequestContext, eventLength, ccb);

    if (eventContext == NULL) {
      status = STATUS_INSUFFICIENT_RESOURCES;
      __leave;
    }

    eventContext->Context = ccb->UserContext;
    DOKAN_LOG_FINE_IRP(RequestContext, "Get Context %X", (ULONG)ccb->UserContext);

    DokanFCBLockRO(fcb);
    fcbLocked = TRUE;

    // FsRtlCheckOpLock is called with non-NULL completion routine - not blocking.
    status = DokanCheckOplock(fcb, RequestContext->Irp, eventContext,
                              DokanOplockComplete,
                              DokanPrePostIrp);

    //
    //  if FsRtlCheckOplock returns STATUS_PENDING the IRP has been posted
    //  to service an oplock break and we need to leave now.
    //
    if (status == STATUS_PENDING) {
      eventContext = NULL;
      DOKAN_LOG_FINE_IRP(RequestContext,
                         "FsRtlCheckOplock returned STATUS_PENDING");
      __leave;
    }
    if (status != STATUS_SUCCESS) {
      __leave;
    }

    // DokanRegisterPendingIrp takes ownership of eventContext, including on
    // error returns.
    PEVENT_CONTEXT notifyContext = eventContext;
    eventContext = NULL;
    status = DokanRegisterPendingIrp(RequestContext, notifyContext);

  } __finally {
    if (fcbLocked) {
      DokanFCBUnlock(fcb);
    }
    if (eventContext != NULL) {
      DokanFreeEventContext(eventContext);
    }
    if (status != STATUS_PENDING &&
        (AbnormalTermination() || !NT_SUCCESS(status))) {
      RequestContext->Irp->IoStatus.Information = 0;
    }
  }

  return status;
}

VOID DokanCompleteFlush(__in PREQUEST_CONTEXT RequestContext,
                        __in PEVENT_INFORMATION EventInfo) {
  ASSERT(RequestContext->IrpSp->FileObject != NULL);
  DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p",
                     RequestContext->IrpSp->FileObject);

  RequestContext->Irp->IoStatus.Status = EventInfo->Status;
}
