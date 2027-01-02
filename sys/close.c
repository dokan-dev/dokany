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

NTSTATUS
DokanDispatchClose(__in PREQUEST_CONTEXT RequestContext)

/*++

Routine Description:

        This device control dispatcher handles create & close IRPs.

Arguments:

        DeviceObject - Context for the activity.
        Irp          - The device control argument block.

Return Value:

        NTSTATUS

--*/
{
  PFILE_OBJECT fileObject;
  PDokanCCB ccb = NULL;
  PEVENT_CONTEXT eventContext;
  ULONG eventLength;
  PDokanFCB fcb = NULL;

  fileObject = RequestContext->IrpSp->FileObject;
  DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p", fileObject);

  if (fileObject == NULL || RequestContext->Vcb == NULL ||
      RequestContext->Dcb == NULL ||
      !DokanTryGetOwnedFileObjectCcb(RequestContext, fileObject, &ccb, &fcb)) {
    return STATUS_SUCCESS;
  }

  // Only silently free a verified same-mount CCB/FCB when unmount is pending;
  // foreign or cross-mount file objects already returned above.
  if (IsUnmountPendingVcb(RequestContext->Vcb)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Not mounted");
    DokanFCBLockRW(fcb);
    DokanFreeCCB(RequestContext, ccb);
    fileObject->FsContext2 = NULL;
    DokanFCBUnlock(fcb);

    DokanFreeFCB(RequestContext->Vcb, fcb);

    return STATUS_SUCCESS;
  }

  OplockDebugRecordMajorFunction(fcb, IRP_MJ_CLOSE);
  DokanFCBLockRW(fcb);

  eventLength = sizeof(EVENT_CONTEXT);
  eventContext = AllocateEventContext(RequestContext, eventLength, ccb);

  if (eventContext == NULL) {
    // status = STATUS_INSUFFICIENT_RESOURCES;
    DOKAN_LOG_FINE_IRP(RequestContext, "EventContext == NULL");
    DokanFreeCCB(RequestContext, ccb);
    fileObject->FsContext2 = NULL;
    DokanFCBUnlock(fcb);
    DokanFreeFCB(RequestContext->Vcb, fcb);
    return STATUS_SUCCESS;
  }

  eventContext->Context = ccb->UserContext;
  DOKAN_LOG_FINE_IRP(RequestContext, "UserContext:%X", (ULONG)ccb->UserContext);

  DokanFreeCCB(RequestContext, ccb);
  fileObject->FsContext2 = NULL;
  DokanFCBUnlock(fcb);
  DokanFreeFCB(RequestContext->Vcb, fcb);

  // Close can not be pending status don't register this IRP

  // inform it to user-mode
  DokanEventNotification(RequestContext->Dcb, eventContext);

  return STATUS_SUCCESS;
}
