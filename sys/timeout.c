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

#include "core/irp_math.h"
#include "dokan.h"
#include "util/irp_buffer_helper.h"
#include "util/str.h"

static IO_WORKITEM_ROUTINE_EX DokanDeferredReleaseWorkItem;
static VOID DokanDeferredReleaseWorkItem(_In_ PVOID IoObject,
                                         _In_opt_ PVOID Context,
                                         _In_ PIO_WORKITEM IoWorkItem) {
  UNREFERENCED_PARAMETER(IoObject);
  PDEVICE_OBJECT volDeviceObject = (PDEVICE_OBJECT)Context;
  IoFreeWorkItem(IoWorkItem);
  if (volDeviceObject == NULL) {
    ASSERT(FALSE);
    return;
  }
  PDOKAN_GLOBAL dokanGlobal =
      ((PDokanVCB)volDeviceObject->DeviceExtension)->Global;
  FsRtlEnterFileSystem();
  DokanEventRelease(NULL, volDeviceObject);
  FsRtlExitFileSystem();
  ObDereferenceObject(volDeviceObject);
  DokanReleaseWorkItemRef(dokanGlobal);
}

VOID DokanQueueDeferredRelease(__in PDokanDCB Dcb) {
  PDEVICE_OBJECT volDeviceObject = DokanTryReferenceVcbDevice(Dcb);
  if (volDeviceObject == NULL) {
    return;
  }
  PIO_WORKITEM workItem = (PIO_WORKITEM)InterlockedExchangePointer(
      (PVOID volatile *)&Dcb->DeferredReleaseWorkItem, NULL);
  if (workItem == NULL) {
    ObDereferenceObject(volDeviceObject);
    return;
  }
  DokanQueueTrackedWorkItem(Dcb->Global, workItem, DokanDeferredReleaseWorkItem,
                            DelayedWorkQueue, volDeviceObject);
}

VOID DokanUnmount(__in_opt PREQUEST_CONTEXT RequestContext,
                  __in PDokanDCB Dcb) {
  DOKAN_LOG("Start");
  PDEVICE_OBJECT volDeviceObject = DokanTryReferenceVcbDevice(Dcb);
  if (volDeviceObject != NULL) {
    FsRtlEnterFileSystem();
    DokanEventRelease(RequestContext, volDeviceObject);
    FsRtlExitFileSystem();
    ObDereferenceObject(volDeviceObject);
  }
  DOKAN_LOG("End");
}

static NTSTATUS DokanGetSweepCompletionStatus(__in PIRP_ENTRY IrpEntry) {
  PIO_STACK_LOCATION irpSp = IrpEntry->RequestContext.IrpSp;
  if (irpSp->MajorFunction != IRP_MJ_CREATE) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  BOOLEAN canceled = IrpEntry->RequestContext.ForcedCanceled ||
                     IrpEntry->AsyncStatus == STATUS_CANCELLED;
  PFILE_OBJECT fileObject = irpSp->FileObject;
  if (fileObject != NULL) {
    PDokanCCB ccb = fileObject->FsContext2;
    if (ccb != NULL && GetIdentifierType(ccb) == CCB) {
      OplockDebugRecordFlag(ccb->Fcb,
                            canceled ? DOKAN_OPLOCK_DEBUG_CANCELED_CREATE
                                     : DOKAN_OPLOCK_DEBUG_TIMED_OUT_CREATE);
    }
  }
  return canceled ? STATUS_CANCELLED : STATUS_INSUFFICIENT_RESOURCES;
}

static BOOLEAN DokanCollectExpiredPendingIrps(
    __in PDokanDCB Dcb, __in BOOLEAN SkipTickExpiry,
    __inout PLIST_ENTRY CompleteList, __inout PLIST_ENTRY ExpiredOrphanList) {
  KIRQL oldIrql;
  PLIST_ENTRY thisEntry, nextEntry, listHead;
  PIRP_ENTRY irpEntry;
  LARGE_INTEGER tickCount = {0};
  PIRP irp;
  BOOLEAN hasTimedOutIrp = FALSE;

  ASSERT(KeGetCurrentIrql() <= DISPATCH_LEVEL);
  KeAcquireSpinLock(&Dcb->PendingIrp.ListLock, &oldIrql);

  // when IRP queue and orphan POSIX rename list are empty, nothing to do
  if (IsListEmpty(&Dcb->PendingIrp.ListHead) &&
      IsListEmpty(&Dcb->OrphanedPosixRenames)) {
    KeReleaseSpinLock(&Dcb->PendingIrp.ListLock, oldIrql);
    DOKAN_LOG("IrpQueue is Empty");
    return FALSE;
  }

  KeQueryTickCount(&tickCount);

  // search timeout IRP through pending IRP list
  listHead = &Dcb->PendingIrp.ListHead;

  for (thisEntry = listHead->Flink; thisEntry != listHead;
       thisEntry = nextEntry) {

    nextEntry = thisEntry->Flink;

    irpEntry = CONTAINING_RECORD(thisEntry, IRP_ENTRY, ListEntry);

    const DOKAN_CORE_SWEEP_ACTION action = DokanCoreClassifyPendingEntry(
        irpEntry->AsyncStatus == STATUS_SUCCESS,
        irpEntry->RequestContext.ForcedCanceled != FALSE,
        SkipTickExpiry != FALSE, (uint64_t)tickCount.QuadPart,
        (uint64_t)irpEntry->TickCount.QuadPart);
    if (action == DokanCoreSweepKeep) {
      continue;
    }

    RemoveEntryList(thisEntry);

    DOKAN_LOG_("Timeout Irp %llu", irpEntry->SerialNumber);

    irp = irpEntry->RequestContext.Irp;

    // Create IRPs (ForcedCanceled) are special in that this routine is always
    // their place of effective cancellation. So we only care about races with
    // the cancel routine for other IRPs (which can be effectively canceled in
    // either place).
    if (!irpEntry->RequestContext.ForcedCanceled) {
      if (irp == NULL) {
        // Already canceled previously.
        ASSERT(irpEntry->CancelRoutineFreeMemory == FALSE);
        DokanFreeIrpEntry(irpEntry);
        continue;
      }
      if (IoSetCancelRoutine(irp, NULL) == NULL) {
        // Cancel routine is already destined to run. Orphan a POSIX
        // node-replacing rename while still holding PendingIrp.ListLock so a
        // reply arriving before DokanIrpCancelRoutine acquires ListLock still
        // reconciles by SerialNumber instead of being dropped.
        (VOID) DokanTryOrphanPosixRenameLocked(irpEntry, /*TimedOut=*/FALSE);
        InitializeListHead(&irpEntry->ListEntry);
        irpEntry->CancelRoutineFreeMemory = TRUE;
        continue;
      }
    } else {
      // Cleanup ForcedCanceled IRP of the attached CancelRoutine before
      // Completion.
      IoSetCancelRoutine(irp, NULL);
    }

    // Prevent possible future runs of the cancel routine from doing anything.
    irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_IRP_ENTRY] = NULL;

    if (action == DokanCoreSweepExpireTimeout) {
      hasTimedOutIrp = TRUE;
    }
    (VOID) DokanTryOrphanPosixRenameLocked(
        irpEntry, (BOOLEAN)(action == DokanCoreSweepExpireTimeout));
    InsertTailList(CompleteList, &irpEntry->ListEntry);
  }

  if (!SkipTickExpiry) {
    DokanCollectExpiredOrphanPosixRenamesLocked(Dcb, tickCount,
                                                ExpiredOrphanList);
  }

  if (IsListEmpty(&Dcb->PendingIrp.ListHead)) {
    KeClearEvent(&Dcb->PendingIrp.NotEmpty);
  }
  KeReleaseSpinLock(&Dcb->PendingIrp.ListLock, oldIrql);
  return hasTimedOutIrp;
}

NTSTATUS
ReleaseTimeoutPendingIrp(__in PDokanDCB Dcb, __in BOOLEAN SkipTickExpiry) {
  PLIST_ENTRY listHead;
  PIRP_ENTRY irpEntry;
  LIST_ENTRY completeList;
  LIST_ENTRY deferredList;
  LIST_ENTRY expiredOrphanList;
  BOOLEAN hasTimedOutIrp = FALSE;
  BOOLEAN shouldUnmount = FALSE;
  DOKAN_INIT_LOGGER(logger, Dcb->DeviceObject->DriverObject, 0);

  DOKAN_LOG("Start");
  InitializeListHead(&completeList);
  InitializeListHead(&expiredOrphanList);

  hasTimedOutIrp = DokanCollectExpiredPendingIrps(
      Dcb, SkipTickExpiry, &completeList, &expiredOrphanList);

  BOOLEAN isKeepaliveActive =
      ReadPointerAcquire((PVOID const volatile *)&Dcb->KeepAliveFileObject) !=
      NULL;
  shouldUnmount = !isKeepaliveActive && hasTimedOutIrp;
  InitializeListHead(&deferredList);
  // Drain lock-free paging I/O synchronously first, then defer CREATE/CLEANUP
  // via CancelWorkItem so the sole timeout thread never wedges on
  // Fcb->MainResource while a flusher waits for a paging write to time out.
  while (!IsListEmpty(&completeList)) {
    listHead = RemoveHeadList(&completeList);
    irpEntry = CONTAINING_RECORD(listHead, IRP_ENTRY, ListEntry);
    if (!DokanIsPagingIoIrp(irpEntry)) {
      InsertTailList(&deferredList, &irpEntry->ListEntry);
      continue;
    }
    PIO_STACK_LOCATION irpSp = irpEntry->RequestContext.IrpSp;
    DOKAN_LOG_(
        "Cancel [%s][%s] FileObject=%p",
        DokanGetMajorFunctionStr(irpSp->MajorFunction),
        DokanGetMinorFunctionStr(irpSp->MajorFunction, irpSp->MinorFunction),
        irpSp->FileObject);
    DokanCancelPendingIrp(&irpEntry->RequestContext,
                          STATUS_INSUFFICIENT_RESOURCES);
    DokanFreeIrpEntry(irpEntry);
  }
  while (!IsListEmpty(&deferredList)) {
    listHead = RemoveHeadList(&deferredList);
    irpEntry = CONTAINING_RECORD(listHead, IRP_ENTRY, ListEntry);
    PIO_STACK_LOCATION irpSp = irpEntry->RequestContext.IrpSp;
    DOKAN_LOG_(
        "Cancel [%s][%s] FileObject=%p",
        DokanGetMajorFunctionStr(irpSp->MajorFunction),
        DokanGetMinorFunctionStr(irpSp->MajorFunction, irpSp->MinorFunction),
        irpSp->FileObject);
    DokanQueueAsyncCancelPendingIrp(irpEntry,
                                    DokanGetSweepCompletionStatus(irpEntry));
  }
  DokanQueueExpiredOrphanPosixRenames(&expiredOrphanList);

  if (shouldUnmount) {
    // This avoids a race condition where the app terminates before activating
    // the keepalive handle. In that case, we unmount the file system as soon
    // as some specific operation gets timed out, which avoids repeated delays
    // in Explorer.
    DokanLogInfo(
        &logger,
        L"Unmounting due to operation timeout before keepalive handle was"
        L" activated.");
    // Defer off-thread so DokanEventRelease can join DokanTimeoutThread before
    // draining RemoveLock and deleting the DCB.
    DokanQueueDeferredRelease(Dcb);
  }

  DOKAN_LOG("End");

  return STATUS_SUCCESS;
}

#if DOKAN_ENABLE_OPTIONAL_FSCTLS
NTSTATUS
DokanResetPendingIrpTimeout(__in PREQUEST_CONTEXT RequestContext) {
  KIRQL oldIrql;
  PLIST_ENTRY thisEntry, nextEntry, listHead;
  PIRP_ENTRY irpEntry;
  PEVENT_INFORMATION eventInfo = NULL;
  ULONG timeout; // in milisecond

  eventInfo = GetValidatedEventInfoInput(RequestContext->Irp);
  if (eventInfo == NULL || eventInfo->Operation.ResetTimeout.Reserved0 != 0) {
    return STATUS_INVALID_PARAMETER;
  }

  timeout = eventInfo->Operation.ResetTimeout.Timeout;
  if (DOKAN_IRP_PENDING_TIMEOUT_RESET_MAX < timeout) {
    timeout = DOKAN_IRP_PENDING_TIMEOUT_RESET_MAX;
  }

  ASSERT(KeGetCurrentIrql() <= DISPATCH_LEVEL);
  KeAcquireSpinLock(&RequestContext->Dcb->PendingIrp.ListLock, &oldIrql);

  // search corresponding IRP through pending IRP list
  listHead = &RequestContext->Dcb->PendingIrp.ListHead;

  for (thisEntry = listHead->Flink; thisEntry != listHead;
       thisEntry = nextEntry) {

    nextEntry = thisEntry->Flink;

    irpEntry = CONTAINING_RECORD(thisEntry, IRP_ENTRY, ListEntry);

    if (irpEntry->SerialNumber != eventInfo->SerialNumber) {
      continue;
    }

    if (!irpEntry->RequestContext.ForcedCanceled &&
        irpEntry->AsyncStatus == STATUS_SUCCESS) {
      DokanUpdateTimeout(&irpEntry->TickCount, timeout);
    }
    break;
  }
  KeReleaseSpinLock(&RequestContext->Dcb->PendingIrp.ListLock, oldIrql);
  return STATUS_SUCCESS;
}
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS

KSTART_ROUTINE DokanTimeoutThread;
VOID DokanTimeoutThread(PVOID pDcb)
/*++

Routine Description:

        checks wheter pending IRP is timeout or not each DOKAN_CHECK_INTERVAL

--*/
{
  NTSTATUS status;
  KTIMER timer;
  PVOID pollevents[3];
  LARGE_INTEGER timeout = {0};
  BOOLEAN waitObj = TRUE;
  LARGE_INTEGER LastTime = {0};
  LARGE_INTEGER CurrentTime = {0};
  PDokanDCB Dcb = pDcb;
  DOKAN_INIT_LOGGER(logger, Dcb->DeviceObject->DriverObject, 0);

  DOKAN_LOG("Start");

  KeInitializeTimerEx(&timer, SynchronizationTimer);

  pollevents[0] = (PVOID)&Dcb->KillEvent;
  pollevents[1] = (PVOID)&Dcb->ForceTimeoutEvent;
  pollevents[2] = (PVOID)&timer;

  KeSetTimerEx(&timer, timeout, DOKAN_CHECK_INTERVAL, NULL);

  KeQuerySystemTime(&LastTime);

  while (waitObj) {
    status = KeWaitForMultipleObjects(3, pollevents, WaitAny, Executive,
                                      KernelMode, FALSE, NULL, NULL);

    if (!NT_SUCCESS(status) || status == STATUS_WAIT_0) {
      DOKAN_LOG("DokanTimeoutThread catched KillEvent");
      // KillEvent or something error is occurred
      waitObj = FALSE;
    } else {
      KeClearEvent(&Dcb->ForceTimeoutEvent);
      // In this case the timer was executed and we are checking if the timer
      // occurred regulary using the period DOKAN_CHECK_INTERVAL. If not, this
      // means the system was in sleep mode.
      KeQuerySystemTime(&CurrentTime);
      if ((CurrentTime.QuadPart - LastTime.QuadPart) >
          ((LONGLONG)(DOKAN_CHECK_INTERVAL + 2000) * 10000LL)) {
        DokanLogInfo(&logger, L"Wake from sleep detected.");
        // Defer tick-based expiry for one sweep after a wall-clock jump, while
        // still draining forced-canceled and async-failed entries immediately.
        ReleaseTimeoutPendingIrp(Dcb, /*SkipTickExpiry=*/TRUE);
      } else {
        ReleaseTimeoutPendingIrp(Dcb, /*SkipTickExpiry=*/FALSE);
      }
      KeQuerySystemTime(&LastTime);
    }
  }

  KeCancelTimer(&timer);

  DOKAN_LOG("Stop");

  PsTerminateSystemThread(STATUS_SUCCESS);
}

NTSTATUS
DokanStartCheckThread(__in PDokanDCB Dcb) {
  KeResetEvent(&Dcb->KillEvent);
  return DokanStartSystemThread((PKSTART_ROUTINE)DokanTimeoutThread, Dcb,
                                &Dcb->KillEvent, &Dcb->TimeoutThread);
}

VOID DokanStopCheckThread(__in PDokanDCB Dcb)
/*++

Routine Description:

        exits DokanTimeoutThread

--*/
{
  DokanStopSystemThread(&Dcb->KillEvent, &Dcb->TimeoutThread);
}

VOID DokanUpdateTimeout(__out PLARGE_INTEGER TickCount, __in ULONG Timeout) {
  LARGE_INTEGER now = {0};
  uint64_t deadline = 0;
  KeQueryTickCount(&now);
  (void)DokanCoreCalcTimeoutTicks((uint64_t)now.QuadPart, Timeout,
                                  DOKAN_IRP_PENDING_TIMEOUT_RESET_MAX,
                                  KeQueryTimeIncrement(), &deadline);
  TickCount->QuadPart = (LONGLONG)deadline;
}
