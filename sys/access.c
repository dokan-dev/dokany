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
#include "util/irp_buffer_helper.h"

#if DOKAN_ENABLE_OPTIONAL_FSCTLS
// Returns a temporarily detached pending IRP_MJ_CREATE entry back to
// PendingIrp with DokanCreateIrpCancelRoutine re-armed, or hands it off to
// DokanQueueAsyncCancelPendingIrp if unmount or cancellation raced while it was
// detached. Caller holds no spinlock and runs at PASSIVE_LEVEL.
static VOID ReleaseClaimedCreateIrpEntry(__in PDokanDCB Dcb, __in PDokanVCB Vcb,
                                         __in PIRP_ENTRY IrpEntry,
                                         __in PIRP PendingIrp) {
  KIRQL oldIrql = 0;
  BOOLEAN needsCancel = FALSE;
  KeAcquireSpinLock(&Dcb->PendingIrp.ListLock, &oldIrql);
  if (IsUnmountPendingVcb(Vcb)) {
    PendingIrp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_IRP_ENTRY] = NULL;
    needsCancel = TRUE;
  } else {
    IoSetCancelRoutine(PendingIrp, DokanCreateIrpCancelRoutine);
    if (PendingIrp->Cancel && IoSetCancelRoutine(PendingIrp, NULL) != NULL) {
      PendingIrp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_IRP_ENTRY] = NULL;
      needsCancel = TRUE;
    } else {
      // Either the IRP is still live, or DokanCreateIrpCancelRoutine already
      // fired and is waiting on ListLock with DRIVER_CONTEXT_IRP_ENTRY intact.
      // Re-insert in ascending SerialNumber order (matching
      // RegisterPendingIrpMain) so DokanCompleteIrp's single-pass sorted-batch
      // scan never skips newer IRPs. Signed difference handles 32-bit
      // wraparound while fewer than 2^31 IRPs are pending concurrently.
      PLIST_ENTRY listHead = &Dcb->PendingIrp.ListHead;
      PLIST_ENTRY insertAfter = listHead->Blink;
      while (insertAfter != listHead) {
        PIRP_ENTRY existing =
            CONTAINING_RECORD(insertAfter, IRP_ENTRY, ListEntry);
        if ((LONG)(existing->SerialNumber - IrpEntry->SerialNumber) <= 0) {
          break;
        }
        insertAfter = insertAfter->Blink;
      }
      InsertHeadList(insertAfter, &IrpEntry->ListEntry);
      if (Dcb->PendingIrp.EventEnabled) {
        KeSetEvent(&Dcb->PendingIrp.NotEmpty, 0, FALSE);
      }
    }
  }
  KeReleaseSpinLock(&Dcb->PendingIrp.ListLock, oldIrql);
  if (needsCancel) {
    DokanQueueAsyncCancelPendingIrp(IrpEntry, STATUS_CANCELLED);
  }
}

NTSTATUS
DokanGetAccessToken(__in PREQUEST_CONTEXT RequestContext) {
  KIRQL oldIrql = 0;
  PLIST_ENTRY thisEntry, nextEntry, listHead;
  PIRP_ENTRY irpEntry;
  PIRP_ENTRY claimedEntry = NULL;
  PIRP pendingIrp = NULL;
  PIO_STACK_LOCATION pendingIrpSp = NULL;
  PDokanVCB vcb = RequestContext->Vcb;
  PEVENT_INFORMATION eventInfo = NULL;
  PACCESS_TOKEN accessToken = NULL;
  NTSTATUS status = STATUS_INVALID_PARAMETER;
  HANDLE handle;
  BOOLEAN hasLock = FALSE;
  ULONG outBufferLen;

  ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);

  __try {

    if (RequestContext->Irp->RequestorMode != UserMode) {
      DOKAN_LOG_FINE_IRP(RequestContext, "Needs to be called from user-mode");
      status = STATUS_INVALID_PARAMETER;
      __leave;
    }

    if (vcb == NULL || IsUnmountPendingVcb(vcb)) {
      DOKAN_LOG_FINE_IRP(RequestContext, "Volume is not mounted");
      status = STATUS_NO_SUCH_DEVICE;
      __leave;
    }

    GET_IRP_BUFFER_OR_LEAVE(RequestContext->Irp, eventInfo);
    outBufferLen =
        RequestContext->IrpSp->Parameters.DeviceIoControl.OutputBufferLength;
    if (outBufferLen != sizeof(EVENT_INFORMATION)) {
      DOKAN_LOG_FINE_IRP(RequestContext, "Wrong output buffer length");
      status = STATUS_INVALID_PARAMETER;
      __leave;
    }

    ASSERT(KeGetCurrentIrql() <= DISPATCH_LEVEL);
    KeAcquireSpinLock(&RequestContext->Dcb->PendingIrp.ListLock, &oldIrql);
    hasLock = TRUE;

    if (!IsUnmountPendingVcb(vcb)) {
      // Search for the matching pending IRP_MJ_CREATE and detach it briefly
      // with its cancel routine cleared. ACCESS_STATE and token objects live in
      // paged pool, so we must not touch or reference them at DISPATCH_LEVEL.
      // While detached (strictly across the PASSIVE_LEVEL token reference),
      // concurrent lookups, timeout resets, or out-of-order replies for the
      // same SerialNumber will not match this entry.
      listHead = &RequestContext->Dcb->PendingIrp.ListHead;

      for (thisEntry = listHead->Flink; thisEntry != listHead;
           thisEntry = nextEntry) {
        nextEntry = thisEntry->Flink;

        irpEntry = CONTAINING_RECORD(thisEntry, IRP_ENTRY, ListEntry);

        if (irpEntry->SerialNumber != eventInfo->SerialNumber) {
          continue;
        }

        PIRP candidateIrp = irpEntry->RequestContext.Irp;
        if (candidateIrp != NULL) {
          PIO_STACK_LOCATION candidateIrpSp =
              IoGetCurrentIrpStackLocation(candidateIrp);
          if (candidateIrpSp->MajorFunction == IRP_MJ_CREATE &&
              IoSetCancelRoutine(candidateIrp, NULL) != NULL) {
            RemoveEntryList(&irpEntry->ListEntry);
            InitializeListHead(&irpEntry->ListEntry);
            if (IsListEmpty(listHead)) {
              KeClearEvent(&RequestContext->Dcb->PendingIrp.NotEmpty);
            }
            claimedEntry = irpEntry;
            pendingIrp = candidateIrp;
            pendingIrpSp = candidateIrpSp;
          }
        }
        break;
      }
    }
    KeReleaseSpinLock(&RequestContext->Dcb->PendingIrp.ListLock, oldIrql);
    hasLock = FALSE;

    if (claimedEntry != NULL) {
      if (pendingIrpSp->Parameters.Create.SecurityContext != NULL &&
          pendingIrpSp->Parameters.Create.SecurityContext->AccessState !=
              NULL) {
        PACCESS_STATE accessState =
            pendingIrpSp->Parameters.Create.SecurityContext->AccessState;
        SeLockSubjectContext(&accessState->SubjectSecurityContext);
        accessToken =
            SeQuerySubjectContextToken(&accessState->SubjectSecurityContext);
        if (accessToken != NULL) {
          ObReferenceObject(accessToken);
        }
        SeUnlockSubjectContext(&accessState->SubjectSecurityContext);
      }
      PIRP_ENTRY entryToRelease = claimedEntry;
      claimedEntry = NULL;
      ReleaseClaimedCreateIrpEntry(RequestContext->Dcb, vcb, entryToRelease,
                                   pendingIrp);
    }

    if (accessToken == NULL) {
      DOKAN_LOG_FINE_IRP(RequestContext, "Can't find pending Irp: %ld",
                         eventInfo->SerialNumber);
      __leave;
    }
    status = ObOpenObjectByPointer(accessToken, 0, NULL, GENERIC_ALL,
                                   *SeTokenObjectType, KernelMode, &handle);
    if (!NT_SUCCESS(status)) {
      DOKAN_LOG_FINE_IRP(RequestContext, "ObOpenObjectByPointer failed: 0x%x %s", status,
                       DokanGetNTSTATUSStr(status));
      __leave;
    }

    eventInfo->Operation.AccessToken.Handle = handle;
    RequestContext->Irp->IoStatus.Information = sizeof(EVENT_INFORMATION);
    status = STATUS_SUCCESS;

  } __finally {
    if (hasLock) {
      KeReleaseSpinLock(&RequestContext->Dcb->PendingIrp.ListLock, oldIrql);
    }
    if (claimedEntry != NULL) {
      ReleaseClaimedCreateIrpEntry(RequestContext->Dcb, vcb, claimedEntry,
                                   pendingIrp);
    }
    if (accessToken != NULL) {
      ObDereferenceObject(accessToken);
    }
  }
  return status;
}
#else   // !DOKAN_ENABLE_OPTIONAL_FSCTLS
// Non-empty stub prevents MSVC C4206 (empty translation unit) under /WX.
NTSTATUS
DokanGetAccessToken(__in PREQUEST_CONTEXT RequestContext) {
  UNREFERENCED_PARAMETER(RequestContext);
  return STATUS_INVALID_DEVICE_REQUEST;
}
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS
