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

/*
IRP_MJ_READ:
DokanDispatchRead
  DokanRegisterPendingIrp
    # add IRP_MJ_READ to PendingIrp list
    RegisterPendingIrpMain(PendingIrp)
    # put MJ_READ event into Dcb->NotifyEvent
    DokanEventNotification(Dcb, EventContext)

FSCTL_EVENT_PROCESS_N_PULL:
  DokanProcessAndPullEvents
    # Pull the previously registered event (or pend in PullIrpCsq)
    DokanEnqueueOrPullEvents -> DokanPullEventsLocked

FSCTL_EVENT_PROCESS_N_PULL:
  DokanProcessAndPullEvents
    # Complete the IRP process by userland
    DokanCompleteIrp
    # Pull the new registered event (or pend in PullIrpCsq)
    DokanEnqueueOrPullEvents -> DokanPullEventsLocked
*/

#include "core/irp_math.h"
#include "core/path_rules.h"
#include "core/wire_validate.h"
#include "dokan.h"
#include "network.h"
#include "util/fcb.h"
#include "util/irp_buffer_helper.h"

VOID SetCommonEventContext(__in PREQUEST_CONTEXT RequestContext,
                           __in PEVENT_CONTEXT EventContext,
                           __in_opt PDokanCCB Ccb) {
  PDRIVER_EVENT_CONTEXT driverEventContext =
      CONTAINING_RECORD(EventContext, DRIVER_EVENT_CONTEXT, EventContext);
  driverEventContext->RequestFlags = RequestContext->Flags;

  EventContext->MountId = RequestContext->Dcb->MountId;
  EventContext->MajorFunction = RequestContext->IrpSp->MajorFunction;
  EventContext->MinorFunction = RequestContext->IrpSp->MinorFunction;
  EventContext->Flags = RequestContext->IrpSp->Flags;

  if (Ccb) {
    EventContext->FileFlags =
        DokanCCBFlagsGet(Ccb) & DOKAN_EVENT_FILE_FLAGS_MASK;
  }

  EventContext->ProcessId = RequestContext->ProcessId;
}

_IRQL_requires_max_(DISPATCH_LEVEL) _Must_inspect_result_ BOOLEAN
    DokanCalcEventContextAllocLength(_In_ ULONG EventContextLength,
                                     _Out_ PULONG OutAlignedEventLength,
                                     _Out_ PULONG OutDriverContextLength) {
  uint32_t alignedLength = 0u;
  *OutAlignedEventLength = 0;
  *OutDriverContextLength = 0;
  if (!DokanCoreAlignEventContextLength(
          EventContextLength, (uint32_t)sizeof(EVENT_CONTEXT),
          (uint32_t)sizeof(DRIVER_EVENT_CONTEXT), &alignedLength)) {
    return FALSE;
  }
  *OutAlignedEventLength = (ULONG)alignedLength;
  *OutDriverContextLength = (ULONG)alignedLength -
                            (ULONG)sizeof(EVENT_CONTEXT) +
                            (ULONG)sizeof(DRIVER_EVENT_CONTEXT);
  return TRUE;
}

PEVENT_CONTEXT
AllocateEventContextRaw(__in ULONG EventContextLength) {
  ULONG alignedLength = 0;
  ULONG driverContextLength = 0;
  PDRIVER_EVENT_CONTEXT driverEventContext;
  PEVENT_CONTEXT eventContext;

  if (!DokanCalcEventContextAllocLength(EventContextLength, &alignedLength,
                                        &driverContextLength)) {
    DOKAN_LOG("Invalid EventContextLength requested.");
    return NULL;
  }

  driverEventContext = DokanAllocZero(driverContextLength);
  if (driverEventContext == NULL) {
    return NULL;
  }

  InitializeListHead(&driverEventContext->ListEntry);

  eventContext = &driverEventContext->EventContext;
  eventContext->Length = alignedLength;
  eventContext->HeaderSize = (USHORT)sizeof(EVENT_CONTEXT);
  eventContext->Reserved0 = 0;
  eventContext->EventFlags = 0;

  return eventContext;
}

PEVENT_CONTEXT
AllocateEventContext(__in PREQUEST_CONTEXT RequestContext,
                     __in ULONG EventContextLength, __in_opt PDokanCCB Ccb) {
  PEVENT_CONTEXT eventContext;
  eventContext = AllocateEventContextRaw(EventContextLength);
  if (eventContext == NULL) {
    return NULL;
  }
  SetCommonEventContext(RequestContext, eventContext, Ccb);
  return eventContext;
}

_IRQL_requires_max_(DISPATCH_LEVEL) VOID
    DokanFreeEventContext(__in PEVENT_CONTEXT EventContext) {
  PDRIVER_EVENT_CONTEXT driverEventContext =
      CONTAINING_RECORD(EventContext, DRIVER_EVENT_CONTEXT, EventContext);
  const SIZE_T chargedBytes = driverEventContext->ChargedStagedWriteBytes;
  PDokanDCB chargedDcb = driverEventContext->ChargedStagedWriteDcb;
  // Return the pool block before refunding the budget so a concurrent writer
  // cannot reserve and allocate a replacement before these bytes are freed.
  DokanFree(driverEventContext);
  if (chargedBytes != 0) {
    DokanReleaseStagedWriteBytes(chargedDcb, chargedBytes);
  }
}

typedef enum _DOKAN_PULL_PEEK_MODE {
  DokanPullPeekDeliver = 1,
  DokanPullPeekExpire = 2,
  DokanPullPeekCancelFileObject = 3,
} DOKAN_PULL_PEEK_MODE;

typedef struct _DOKAN_PULL_PEEK_CONTEXT {
  DOKAN_PULL_PEEK_MODE Mode;
  PDRIVER_EVENT_CONTEXT EventToEnqueue;
  PFILE_OBJECT FileObject;
  BOOLEAN EventEnqueued;
  BOOLEAN EventDropped;
  BOOLEAN Delivered;
  BOOLEAN HasMoreEvents;
  ULONGLONG Now;
  ULONGLONG MinRemainingDeadline;
} DOKAN_PULL_PEEK_CONTEXT, *PDOKAN_PULL_PEEK_CONTEXT;

typedef struct _DOKAN_PULL_INSERT_CONTEXT {
  PDokanVCB Vcb;
  ULONG OutputBufferLength;
  ULONG WaitTimeoutMs;
  BOOLEAN Delivered;
} DOKAN_PULL_INSERT_CONTEXT, *PDOKAN_PULL_INSERT_CONTEXT;

_Static_assert(sizeof(PVOID) * 2 >= sizeof(ULONGLONG),
               "Two DriverContext slots must fit a 64-bit pull deadline");
_Static_assert(DRIVER_CONTEXT_PULL_DEADLINE + 1 < DRIVER_CONTEXT_EVENT &&
                   DRIVER_CONTEXT_EVENT < DRIVER_CONTEXT_IRP_ENTRY,
               "Pull deadline slots must not overlap event or IoCsq slots");

static __inline VOID DokanSetPullIrpDeadline(__inout PIRP Irp,
                                             __in ULONGLONG Deadline) {
  RtlCopyMemory(&Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_PULL_DEADLINE],
                &Deadline, sizeof(Deadline));
}

static __inline ULONGLONG DokanGetPullIrpDeadline(__in PIRP Irp) {
  ULONGLONG deadline = 0;
  RtlCopyMemory(&deadline,
                &Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_PULL_DEADLINE],
                sizeof(deadline));
  return deadline;
}

static VOID DokanArmPullTimerLocked(__inout PDokanDCB Dcb, __in ULONGLONG Now,
                                    __in ULONGLONG Deadline) {
  ASSERT(KeGetCurrentIrql() == DISPATCH_LEVEL);
  if (ReadAcquire(&Dcb->Condition) >= DcbDeletePending || Deadline == 0) {
    return;
  }
  if (Dcb->PullTimerDeadline != 0 && Dcb->PullTimerDeadline <= Deadline) {
    return;
  }
  LARGE_INTEGER dueTime;
  dueTime.QuadPart = (LONGLONG)DokanCoreCalcRelativeDueTime100ns(Now, Deadline);
  Dcb->PullTimerDeadline = Deadline;
  KeSetTimer(&Dcb->PullTimeoutTimer, dueTime, &Dcb->PullTimeoutDpc);
}

static IO_CSQ_ACQUIRE_LOCK DokanPullCsqAcquireLock;
#pragma warning(suppress : 28167)
static VOID DokanPullCsqAcquireLock(_In_ PIO_CSQ Csq, _Out_ PKIRQL Irql) {
  PDokanDCB dcb = CONTAINING_RECORD(Csq, DokanDCB, PullIrpCsq);
  KeAcquireSpinLock(&dcb->NotifyEvent.ListLock, Irql);
}

static IO_CSQ_RELEASE_LOCK DokanPullCsqReleaseLock;
#pragma warning(suppress : 28167)
static VOID DokanPullCsqReleaseLock(_In_ PIO_CSQ Csq, _In_ KIRQL Irql) {
  PDokanDCB dcb = CONTAINING_RECORD(Csq, DokanDCB, PullIrpCsq);
  dcb->ActivePullPeek = NULL;
  KeReleaseSpinLock(&dcb->NotifyEvent.ListLock, Irql);
}

static IO_CSQ_INSERT_IRP_EX DokanPullCsqInsertIrpEx;
static NTSTATUS DokanPullCsqInsertIrpEx(_In_ PIO_CSQ Csq, _In_ PIRP Irp,
                                        _In_ PVOID InsertContext) {
  PDokanDCB dcb = CONTAINING_RECORD(Csq, DokanDCB, PullIrpCsq);
  PDOKAN_PULL_INSERT_CONTEXT ctx = (PDOKAN_PULL_INSERT_CONTEXT)InsertContext;
  // Keep pull IRPs accepted until DokanDrainPullIrpQueue publishes
  // DcbDeletePending under NotifyEvent.ListLock after DokanDeleteMountPoint
  // completes so user mode does not observe teardown before the mount point
  // symlink or drive letter is removed.
  if (ctx == NULL || ctx->Vcb == NULL ||
      ReadAcquire(&dcb->Condition) >= DcbDeletePending) {
    Irp->IoStatus.Information = 0;
    return STATUS_NO_SUCH_DEVICE;
  }
  PFILE_OBJECT fileObject = IoGetCurrentIrpStackLocation(Irp)->FileObject;
  if (fileObject != NULL &&
      (ReadNoFence((LONG const volatile *)&fileObject->Flags) &
       FO_CLEANUP_COMPLETE) != 0) {
    Irp->IoStatus.Information = 0;
    return STATUS_FILE_CLOSED;
  }
  ASSERT(ctx->OutputBufferLength >= EVENT_CONTEXT_MAX_SIZE);
  WriteRelease8((CHAR volatile *)&ctx->Vcb->HasEventWait, (CHAR)TRUE);
  if (!IsListEmpty(&dcb->NotifyEvent.ListHead)) {
    Irp->IoStatus.Information = 0;
    DokanPullEventsLocked(dcb, Irp, ctx->OutputBufferLength);
    if (Irp->IoStatus.Information > 0) {
      ctx->Delivered = TRUE;
      // Non-success tells IoCsqInsertIrpEx the IRP was not queued, skipping
      // pending marking and cancel-routine installation.
      return STATUS_MORE_PROCESSING_REQUIRED;
    }
    // Defensive fallback if a queued frame ever violates the
    // EVENT_CONTEXT_MAX_SIZE invariant.
    ASSERT(FALSE);
    return STATUS_BUFFER_TOO_SMALL;
  }
  ULONGLONG deadline = 0;
  if (ctx->WaitTimeoutMs != 0) {
    ULONGLONG now = KeQueryUnbiasedInterruptTime();
    (void)DokanCoreCalcPullDeadline(now, ctx->WaitTimeoutMs, &deadline);
    DokanArmPullTimerLocked(dcb, now, deadline);
  }
  DokanSetPullIrpDeadline(Irp, deadline);
  IoMarkIrpPending(Irp);
  InsertHeadList(&dcb->PullIrpList, &Irp->Tail.Overlay.ListEntry);
  return STATUS_SUCCESS;
}

static IO_CSQ_REMOVE_IRP DokanPullCsqRemoveIrp;
static VOID DokanPullCsqRemoveIrp(_In_ PIO_CSQ Csq, _In_ PIRP Irp) {
  PDokanDCB dcb = CONTAINING_RECORD(Csq, DokanDCB, PullIrpCsq);
  RemoveEntryList(&Irp->Tail.Overlay.ListEntry);
  if (dcb->ActivePullPeek != NULL &&
      dcb->ActivePullPeek->Mode == DokanPullPeekDeliver) {
    ULONG outLen = IoGetCurrentIrpStackLocation(Irp)
                       ->Parameters.DeviceIoControl.OutputBufferLength;
    ASSERT(outLen >= EVENT_CONTEXT_MAX_SIZE);
    Irp->IoStatus.Information = 0;
    DokanPullEventsLocked(dcb, Irp, outLen);
    dcb->ActivePullPeek->Delivered = Irp->IoStatus.Information > 0;
    dcb->ActivePullPeek->HasMoreEvents =
        !IsListEmpty(&dcb->NotifyEvent.ListHead);
  }
  if (IsListEmpty(&dcb->PullIrpList) && dcb->PullTimerDeadline != 0) {
    KeCancelTimer(&dcb->PullTimeoutTimer);
    dcb->PullTimerDeadline = 0;
  }
}

static PIRP DokanPullCsqPeekDeliver(__inout PDokanDCB Dcb, __in_opt PIRP Irp,
                                    __inout PDOKAN_PULL_PEEK_CONTEXT PeekCtx) {
  if (!PeekCtx->EventEnqueued && !PeekCtx->EventDropped) {
    const BOOLEAN isLogEvent =
        (BOOLEAN)(PeekCtx->EventToEnqueue->EventContext.MajorFunction ==
                  DOKAN_IRP_LOG_MESSAGE);
    if (ReadAcquire(&Dcb->Condition) >= DcbDeletePending ||
        (isLogEvent &&
         Dcb->QueuedLogEventCount >= DOKAN_LOG_MAX_ENTRY_CACHED)) {
      PeekCtx->EventDropped = TRUE;
      Dcb->ActivePullPeek = NULL;
      return NULL;
    }
    InsertTailList(&Dcb->NotifyEvent.ListHead,
                   &PeekCtx->EventToEnqueue->ListEntry);
    if (isLogEvent) {
      ++Dcb->QueuedLogEventCount;
    }
    PeekCtx->EventEnqueued = TRUE;
  }
  if (ReadAcquire(&Dcb->Condition) >= DcbDeletePending ||
      IsListEmpty(&Dcb->NotifyEvent.ListHead)) {
    Dcb->ActivePullPeek = NULL;
    return NULL;
  }
  PLIST_ENTRY next = (Irp == NULL) ? Dcb->PullIrpList.Flink
                                   : Irp->Tail.Overlay.ListEntry.Flink;
  if (next == &Dcb->PullIrpList) {
    Dcb->ActivePullPeek = NULL;
    return NULL;
  }
  Dcb->ActivePullPeek = PeekCtx;
  return CONTAINING_RECORD(next, IRP, Tail.Overlay.ListEntry);
}

static PIRP DokanPullCsqPeekExpire(__inout PDokanDCB Dcb, __in_opt PIRP Irp,
                                   __inout PDOKAN_PULL_PEEK_CONTEXT PeekCtx) {
  if (ReadAcquire(&Dcb->Condition) >= DcbDeletePending) {
    Dcb->PullTimerDeadline = 0;
    return NULL;
  }
  PLIST_ENTRY next = NULL;
  if (Irp == NULL) {
    PeekCtx->Now = KeQueryUnbiasedInterruptTime();
    PeekCtx->MinRemainingDeadline = 0;
    next = Dcb->PullIrpList.Flink;
  } else {
    next = Irp->Tail.Overlay.ListEntry.Flink;
  }
  while (next != &Dcb->PullIrpList) {
    PIRP candidate = CONTAINING_RECORD(next, IRP, Tail.Overlay.ListEntry);
    ULONGLONG deadline = DokanGetPullIrpDeadline(candidate);
    if (deadline != 0) {
      if (deadline <= PeekCtx->Now) {
        return candidate;
      }
      if (PeekCtx->MinRemainingDeadline == 0 ||
          deadline < PeekCtx->MinRemainingDeadline) {
        PeekCtx->MinRemainingDeadline = deadline;
      }
    }
    next = next->Flink;
  }
  Dcb->PullTimerDeadline = 0;
  if (PeekCtx->MinRemainingDeadline != 0) {
    DokanArmPullTimerLocked(Dcb, PeekCtx->Now, PeekCtx->MinRemainingDeadline);
  } else {
    KeCancelTimer(&Dcb->PullTimeoutTimer);
  }
  return NULL;
}

static PIRP DokanPullCsqPeekCancelFileObject(
    __inout PDokanDCB Dcb, __in_opt PIRP Irp,
    __in PDOKAN_PULL_PEEK_CONTEXT PeekCtx) {
  PLIST_ENTRY next = (Irp == NULL) ? Dcb->PullIrpList.Flink
                                   : Irp->Tail.Overlay.ListEntry.Flink;
  while (next != &Dcb->PullIrpList) {
    PIRP candidate = CONTAINING_RECORD(next, IRP, Tail.Overlay.ListEntry);
    if (IoGetCurrentIrpStackLocation(candidate)->FileObject ==
        PeekCtx->FileObject) {
      return candidate;
    }
    next = next->Flink;
  }
  return NULL;
}

static IO_CSQ_PEEK_NEXT_IRP DokanPullCsqPeekNextIrp;
static PIRP DokanPullCsqPeekNextIrp(_In_ PIO_CSQ Csq, _In_ PIRP Irp,
                                    _In_ PVOID PeekContext) {
  PDokanDCB dcb = CONTAINING_RECORD(Csq, DokanDCB, PullIrpCsq);
  if (PeekContext == NULL) {
    PLIST_ENTRY next = (Irp == NULL) ? dcb->PullIrpList.Flink
                                     : Irp->Tail.Overlay.ListEntry.Flink;
    return (next == &dcb->PullIrpList)
               ? NULL
               : CONTAINING_RECORD(next, IRP, Tail.Overlay.ListEntry);
  }
  PDOKAN_PULL_PEEK_CONTEXT peekCtx = (PDOKAN_PULL_PEEK_CONTEXT)PeekContext;
  switch (peekCtx->Mode) {
    case DokanPullPeekDeliver:
      return DokanPullCsqPeekDeliver(dcb, Irp, peekCtx);
    case DokanPullPeekExpire:
      return DokanPullCsqPeekExpire(dcb, Irp, peekCtx);
    case DokanPullPeekCancelFileObject:
      return DokanPullCsqPeekCancelFileObject(dcb, Irp, peekCtx);
    default:
      ASSERT(FALSE);
      return NULL;
  }
}

static IO_CSQ_COMPLETE_CANCELED_IRP DokanPullCsqCompleteCanceledIrp;
static VOID DokanPullCsqCompleteCanceledIrp(_In_ PIO_CSQ Csq, _In_ PIRP Irp) {
  UNREFERENCED_PARAMETER(Csq);
  // Never touch the owning DCB after CsqReleaseLock has dropped ListLock.
  Irp->IoStatus.Information = 0;
  DokanCompleteIrpRequest(Irp, STATUS_CANCELLED);
}

static VOID DokanCompletePullIrpList(__inout PLIST_ENTRY IrpList,
                                     __in NTSTATUS Status,
                                     __in BOOLEAN ZeroInformation) {
  while (!IsListEmpty(IrpList)) {
    PLIST_ENTRY entry = RemoveHeadList(IrpList);
    PIRP irp = CONTAINING_RECORD(entry, IRP, Tail.Overlay.ListEntry);
    if (ZeroInformation) {
      irp->IoStatus.Information = 0;
    }
    DokanCompleteIrpRequest(irp, Status);
  }
}

static KDEFERRED_ROUTINE DokanPullTimeoutDpc;
static VOID DokanPullTimeoutDpc(_In_ PKDPC Dpc, _In_opt_ PVOID DeferredContext,
                                _In_opt_ PVOID SystemArgument1,
                                _In_opt_ PVOID SystemArgument2) {
  UNREFERENCED_PARAMETER(Dpc);
  UNREFERENCED_PARAMETER(SystemArgument1);
  UNREFERENCED_PARAMETER(SystemArgument2);
  PDokanDCB dcb = (PDokanDCB)DeferredContext;
  if (dcb == NULL) {
    return;
  }

  LIST_ENTRY expiredList;
  InitializeListHead(&expiredList);
  DOKAN_PULL_PEEK_CONTEXT peekCtx;
  RtlZeroMemory(&peekCtx, sizeof(peekCtx));
  peekCtx.Mode = DokanPullPeekExpire;

  for (;;) {
    PIRP irp = IoCsqRemoveNextIrp(&dcb->PullIrpCsq, &peekCtx);
    if (irp == NULL) {
      break;
    }
    InsertTailList(&expiredList, &irp->Tail.Overlay.ListEntry);
  }

  DokanCompletePullIrpList(&expiredList, STATUS_SUCCESS,
                           /*ZeroInformation=*/TRUE);
}

NTSTATUS DokanInitPullIrpQueue(__inout PDokanDCB Dcb) {
  InitializeListHead(&Dcb->PullIrpList);
  Dcb->QueuedLogEventCount = 0;
  Dcb->PullTimerDeadline = 0;
  Dcb->ActivePullPeek = NULL;
  KeInitializeTimer(&Dcb->PullTimeoutTimer);
  KeInitializeDpc(&Dcb->PullTimeoutDpc, DokanPullTimeoutDpc, Dcb);
  return IoCsqInitializeEx(&Dcb->PullIrpCsq, DokanPullCsqInsertIrpEx,
                           DokanPullCsqRemoveIrp, DokanPullCsqPeekNextIrp,
                           DokanPullCsqAcquireLock, DokanPullCsqReleaseLock,
                           DokanPullCsqCompleteCanceledIrp);
}

VOID DokanDrainPullIrpQueue(__inout PDokanDCB Dcb) {
  ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
  KIRQL oldIrql;
  KeAcquireSpinLock(&Dcb->NotifyEvent.ListLock, &oldIrql);
  (VOID) DokanAdvanceDcbCondition(Dcb, DcbDeletePending);
  KeReleaseSpinLock(&Dcb->NotifyEvent.ListLock, oldIrql);

  PIRP pullIrp = NULL;
  while ((pullIrp = IoCsqRemoveNextIrp(&Dcb->PullIrpCsq, NULL)) != NULL) {
    pullIrp->IoStatus.Information = 0;
    DokanCompleteIrpRequest(pullIrp, STATUS_NO_SUCH_DEVICE);
  }
  KeCancelTimer(&Dcb->PullTimeoutTimer);
  KeFlushQueuedDpcs();
}

VOID DokanCancelPullIrpsForFileObject(__inout PDokanDCB Dcb,
                                      __in PFILE_OBJECT FileObject) {
  ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
  LIST_ENTRY canceledList;
  InitializeListHead(&canceledList);
  DOKAN_PULL_PEEK_CONTEXT peekCtx;
  RtlZeroMemory(&peekCtx, sizeof(peekCtx));
  peekCtx.Mode = DokanPullPeekCancelFileObject;
  peekCtx.FileObject = FileObject;

  for (;;) {
    PIRP irp = IoCsqRemoveNextIrp(&Dcb->PullIrpCsq, &peekCtx);
    if (irp == NULL) {
      break;
    }
    InsertTailList(&canceledList, &irp->Tail.Overlay.ListEntry);
  }

  DokanCompletePullIrpList(&canceledList, STATUS_CANCELLED,
                           /*ZeroInformation=*/TRUE);
}

NTSTATUS DokanEnqueueOrPullEvents(__inout PDokanDCB Dcb, __in_opt PDokanVCB Vcb,
                                  __inout PIRP Irp,
                                  __in ULONG OutputBufferLength,
                                  __in ULONG WaitTimeoutMs) {
  ASSERT(OutputBufferLength >= EVENT_CONTEXT_MAX_SIZE);
  if (OutputBufferLength < EVENT_CONTEXT_MAX_SIZE) {
    Irp->IoStatus.Information = 0;
    return STATUS_BUFFER_TOO_SMALL;
  }
  ASSERT(Irp->AssociatedIrp.SystemBuffer != NULL);
  if (Irp->AssociatedIrp.SystemBuffer == NULL) {
    Irp->IoStatus.Information = 0;
    return STATUS_INVALID_PARAMETER;
  }

  DOKAN_PULL_INSERT_CONTEXT insertCtx;
  RtlZeroMemory(&insertCtx, sizeof(insertCtx));
  insertCtx.Vcb = Vcb;
  insertCtx.OutputBufferLength = OutputBufferLength;
  insertCtx.WaitTimeoutMs = WaitTimeoutMs;

  NTSTATUS insertStatus =
      IoCsqInsertIrpEx(&Dcb->PullIrpCsq, Irp, NULL, &insertCtx);
  if (NT_SUCCESS(insertStatus)) {
    return STATUS_PENDING;
  }
  if (insertCtx.Delivered) {
    return STATUS_SUCCESS;
  }
  return insertStatus;
}

VOID DokanEventNotification(__inout PDokanDCB Dcb,
                            __in PEVENT_CONTEXT EventContext) {
  PDRIVER_EVENT_CONTEXT driverEventContext =
      CONTAINING_RECORD(EventContext, DRIVER_EVENT_CONTEXT, EventContext);

  InitializeListHead(&driverEventContext->ListEntry);
  ASSERT(KeGetCurrentIrql() <= DISPATCH_LEVEL);
  ASSERT(EventContext->Length <= EVENT_CONTEXT_MAX_SIZE);
  // NotifyEvent consumers call DokanFree directly on DRIVER_EVENT_CONTEXT;
  // staged large-write payloads must never be queued here.
  ASSERT(driverEventContext->ChargedStagedWriteBytes == 0);
  ASSERT(driverEventContext->ChargedStagedWriteDcb == NULL);

  LIST_ENTRY deliveredList;
  LIST_ENTRY undersizedList;
  InitializeListHead(&deliveredList);
  InitializeListHead(&undersizedList);

  DOKAN_PULL_PEEK_CONTEXT peekCtx;
  RtlZeroMemory(&peekCtx, sizeof(peekCtx));
  peekCtx.Mode = DokanPullPeekDeliver;
  peekCtx.EventToEnqueue = driverEventContext;

  for (;;) {
    peekCtx.Delivered = FALSE;
    peekCtx.HasMoreEvents = FALSE;
    PIRP irp = IoCsqRemoveNextIrp(&Dcb->PullIrpCsq, &peekCtx);
    if (irp == NULL) {
      break;
    }
    if (peekCtx.Delivered) {
      InsertTailList(&deliveredList, &irp->Tail.Overlay.ListEntry);
      if (!peekCtx.HasMoreEvents) {
        break;
      }
    } else {
      // Defensive fallback only: every parked IRP has OutputBufferLength >=
      // EVENT_CONTEXT_MAX_SIZE and every queued inline frame fits within it.
      // Complete the removed IRP with STATUS_BUFFER_TOO_SMALL and continue so
      // any larger parked IRP is not stranded behind a non-empty NotifyEvent.
      ASSERT(FALSE);
      InsertTailList(&undersizedList, &irp->Tail.Overlay.ListEntry);
    }
  }
  ASSERT(peekCtx.EventEnqueued || peekCtx.EventDropped);
  if (peekCtx.EventDropped) {
    ASSERT(IsListEmpty(&deliveredList) && IsListEmpty(&undersizedList));
    DokanFree(driverEventContext);
    return;
  }

  DokanCompletePullIrpList(&deliveredList, STATUS_SUCCESS,
                           /*ZeroInformation=*/FALSE);
  DokanCompletePullIrpList(&undersizedList, STATUS_BUFFER_TOO_SMALL,
                           /*ZeroInformation=*/TRUE);
}

// Moves the contents of the given Source list to Dest, discarding IRPs that
// have been canceled while waiting in the list. The IRPs that end up in Dest
// should then be acted on in some way that leads to their completion. The
// Source list is still usable and is empty after this function returns.
VOID MoveIrpList(__in PIRP_LIST Source, __out LIST_ENTRY* Dest) {
  PLIST_ENTRY listHead;
  PIRP_ENTRY irpEntry;
  KIRQL oldIrql;
  PIRP irp;

  InitializeListHead(Dest);

  ASSERT(KeGetCurrentIrql() <= DISPATCH_LEVEL);
  KeAcquireSpinLock(&Source->ListLock, &oldIrql);

  while (!IsListEmpty(&Source->ListHead)) {
    listHead = RemoveHeadList(&Source->ListHead);
    irpEntry = CONTAINING_RECORD(listHead, IRP_ENTRY, ListEntry);
    irp = irpEntry->RequestContext.Irp;
    if (irp == NULL) {
      // this IRP has already been canceled
      ASSERT(irpEntry->CancelRoutineFreeMemory == FALSE);
      DokanFreeIrpEntry(irpEntry);
      continue;
    }

    if (IoSetCancelRoutine(irp, NULL) == NULL) {
      if (irpEntry->RequestContext.ForcedCanceled) {
        // DokanCreateIrpCancelRoutine already ran and set ForcedCanceled,
        // expecting the timeout thread to call DokanCancelCreateIrp. Forward
        // this entry to the destination so the caller can complete the IRP
        // rather than leaving it permanently orphaned.
        irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_IRP_ENTRY] = NULL;
        InsertTailList(Dest, &irpEntry->ListEntry);
      } else {
        // Cancel routine will run as soon as we release the lock
        InitializeListHead(&irpEntry->ListEntry);
        irpEntry->CancelRoutineFreeMemory = TRUE;
      }
      continue;
    }
    irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_IRP_ENTRY] = NULL;
    InsertTailList(Dest, &irpEntry->ListEntry);
  }

  KeClearEvent(&Source->NotEmpty);
  KeReleaseSpinLock(&Source->ListLock, oldIrql);
}

VOID DokanCancelPendingIrp(__in PREQUEST_CONTEXT RequestContext,
                           __in NTSTATUS Status) {
  if (RequestContext->IrpSp->MajorFunction == IRP_MJ_CREATE &&
      RequestContext->IrpSp->FileObject != NULL &&
      RequestContext->IrpSp->FileObject->FsContext2 != NULL &&
      GetIdentifierType(RequestContext->IrpSp->FileObject->FsContext2) == CCB) {
    DokanCancelCreateIrp(RequestContext, Status);
  } else {
    if (RequestContext->IrpSp->MajorFunction == IRP_MJ_CLEANUP) {
      FsRtlEnterFileSystem();
      DokanExecuteCleanup(RequestContext, /*UserModeCompleted=*/FALSE);
      FsRtlExitFileSystem();
      // Windows FSDs must never fail IRP_MJ_CLEANUP once local handle state
      // has been torn down (see DokanDispatchCleanup).
      Status = STATUS_SUCCESS;
    } else if (RequestContext->IrpSp->MajorFunction == IRP_MJ_WRITE) {
      DokanFreePendingWriteEventContext(RequestContext->Irp);
    } else if (RequestContext->IrpSp->MajorFunction == IRP_MJ_SET_INFORMATION) {
      DokanReleasePendingRenameContext(RequestContext->Irp,
                                       /*MarkOutcomeUnknown=*/TRUE);
      DokanReleasePendingTruncateIfCounted(RequestContext);
    } else if (RequestContext->IrpSp->MajorFunction ==
               IRP_MJ_DIRECTORY_CONTROL) {
      DokanRewindDirectoryCursorOnCanceledRestart(RequestContext->IrpSp);
    }
    DokanFreeAllocatedMdl(RequestContext);
    RequestContext->Irp->IoStatus.Information = 0;
    DokanCompleteIrpRequest(RequestContext->Irp, Status);
  }
}

VOID ReleasePendingIrp(__in PIRP_LIST PendingIrp) {
  PLIST_ENTRY listHead;
  LIST_ENTRY completeList;
  LIST_ENTRY deferredList;
  PIRP_ENTRY irpEntry;
  REQUEST_CONTEXT requestContext;

  MoveIrpList(PendingIrp, &completeList);
  InitializeListHead(&deferredList);
  // Complete lock-free paging I/O first, then cancel remaining entries (with
  // CREATE/CLEANUP deferred to their pre-allocated CancelWorkItem) so unmount
  // never deadlocks on Fcb->MainResource behind a flush waiting on a paging
  // write that sits later in completeList.
  while (!IsListEmpty(&completeList)) {
    listHead = RemoveHeadList(&completeList);
    irpEntry = CONTAINING_RECORD(listHead, IRP_ENTRY, ListEntry);
    if (!DokanIsPagingIoIrp(irpEntry)) {
      InsertTailList(&deferredList, &irpEntry->ListEntry);
      continue;
    }
    requestContext = irpEntry->RequestContext;
    DOKAN_LOG_("[%s][%s] FileObject=%p",
               DokanGetMajorFunctionStr(requestContext.IrpSp->MajorFunction),
               DokanGetMinorFunctionStr(requestContext.IrpSp->MajorFunction,
                                        requestContext.IrpSp->MinorFunction),
               requestContext.IrpSp->FileObject);
    DokanCancelPendingIrp(&requestContext, STATUS_CANCELLED);
    DokanFreeIrpEntry(irpEntry);
  }
  while (!IsListEmpty(&deferredList)) {
    listHead = RemoveHeadList(&deferredList);
    irpEntry = CONTAINING_RECORD(listHead, IRP_ENTRY, ListEntry);
    requestContext = irpEntry->RequestContext;
    DOKAN_LOG_("[%s][%s] FileObject=%p",
               DokanGetMajorFunctionStr(requestContext.IrpSp->MajorFunction),
               DokanGetMinorFunctionStr(requestContext.IrpSp->MajorFunction,
                                        requestContext.IrpSp->MinorFunction),
               requestContext.IrpSp->FileObject);
    DokanQueueAsyncCancelPendingIrp(irpEntry, STATUS_CANCELLED);
  }
}

static VOID ReleaseNotifyEvent(__inout PDokanDCB Dcb) {
  PIRP_LIST notifyEvent = &Dcb->NotifyEvent;
  PDRIVER_EVENT_CONTEXT driverEventContext;
  PLIST_ENTRY listHead;
  KIRQL oldIrql;

  ASSERT(KeGetCurrentIrql() <= DISPATCH_LEVEL);
  KeAcquireSpinLock(&notifyEvent->ListLock, &oldIrql);

  while (!IsListEmpty(&notifyEvent->ListHead)) {
    listHead = RemoveHeadList(&notifyEvent->ListHead);
    driverEventContext =
        CONTAINING_RECORD(listHead, DRIVER_EVENT_CONTEXT, ListEntry);
    DokanFree(driverEventContext);
  }
  Dcb->QueuedLogEventCount = 0;

  KeClearEvent(&notifyEvent->NotEmpty);
  KeReleaseSpinLock(&notifyEvent->ListLock, oldIrql);
}

VOID RetryIrps(__in PIRP_LIST PendingRetryIrp) {
  PLIST_ENTRY listHead;
  LIST_ENTRY retryList;
  PIRP_ENTRY irpEntry;

  MoveIrpList(PendingRetryIrp, &retryList);
  while (!IsListEmpty(&retryList)) {
    listHead = RemoveHeadList(&retryList);
    irpEntry = CONTAINING_RECORD(listHead, IRP_ENTRY, ListEntry);
    REQUEST_CONTEXT requestContext = irpEntry->RequestContext;
    if (requestContext.ForcedCanceled ||
        ReadAcquire8((CHAR const volatile *)&requestContext.Irp->Cancel) != 0) {
      // DokanCancelPendingIrp routes IRP_MJ_CREATE with a valid CCB to
      // DokanCancelCreateIrp and completes non-create IRPs safely.
      DokanCancelPendingIrp(&requestContext, STATUS_CANCELLED);
    } else if (IsUnmountPendingVcb(requestContext.Vcb)) {
      DokanCancelPendingIrp(&requestContext, STATUS_NO_SUCH_DEVICE);
    } else {
      DokanBuildRequestForRetry(requestContext.DeviceObject,
                                requestContext.Irp);
    }
    // Keep irpEntry alive across retry/cancel so CancelWorkRundown is not
    // released before completion finishes.
    DokanFreeIrpEntry(irpEntry);
  }
}

KSTART_ROUTINE NotificationThread;
VOID NotificationThread(__in PVOID pDcb) {
  PKEVENT events[2];
  NTSTATUS status;
  PDokanDCB Dcb = pDcb;

  DOKAN_LOG("Start");

  events[0] = &Dcb->ReleaseEvent;
  events[1] = &Dcb->PendingRetryIrp.NotEmpty;
  do {
    status = KeWaitForMultipleObjects(2, events, WaitAny, Executive, KernelMode,
                                      FALSE, NULL, NULL);
    if (status == STATUS_WAIT_1) {
      RetryIrps(&Dcb->PendingRetryIrp);
    }
  } while (status != STATUS_WAIT_0);

  DOKAN_LOG("Stop");
}

NTSTATUS
DokanStartEventNotificationThread(__in PDokanDCB Dcb) {
  KeResetEvent(&Dcb->ReleaseEvent);
  return DokanStartSystemThread((PKSTART_ROUTINE)NotificationThread, Dcb,
                                &Dcb->ReleaseEvent,
                                &Dcb->EventNotificationThread);
}

VOID DokanStopEventNotificationThread(__in PDokanDCB Dcb) {
  DokanStopSystemThread(&Dcb->ReleaseEvent, &Dcb->EventNotificationThread);
}

VOID DokanCleanupAllChangeNotificationWaiters(__in PDokanVCB Vcb) {
  DokanVCBLockRW(Vcb);
  DOKAN_INIT_LOGGER(logger, Vcb->Dcb->DeviceObject->DriverObject, 0);
  DokanLogInfo(&logger, L"Cleaning up all change notification waiters.");
  DokanResourceLockRO(&Vcb->DirNotifyNameLock);
  FsRtlNotifyCleanupAll(Vcb->NotifySync, &Vcb->DirNotifyList);
  DokanResourceUnlock(&Vcb->DirNotifyNameLock);
  DokanVCBUnlock(Vcb);
}

VOID DokanStopFcbGarbageCollectorThread(__in PDokanVCB Vcb) {
  PKTHREAD gcThread = Vcb->FcbGarbageCollectorThread;
  if (gcThread != NULL) {
    KeSetEvent(&Vcb->FcbGarbageCollectorStopEvent, 0, FALSE);
    ASSERT(KeGetCurrentIrql() <= APC_LEVEL);
    KeWaitForSingleObject(gcThread, Executive, KernelMode, FALSE, NULL);
    DokanVCBLockRW(Vcb);
    DokanForceFcbGarbageCollection(Vcb);
    Vcb->FcbGarbageCollectorThread = NULL;
    DokanVCBUnlock(Vcb);
    ObDereferenceObject(gcThread);
  }
}

NTSTATUS DokanEventRelease(__in_opt PREQUEST_CONTEXT RequestContext,
                           __in PDEVICE_OBJECT DeviceObject) {
  PDokanDCB dcb;
  PDokanVCB vcb;
  NTSTATUS status = STATUS_SUCCESS;
  DOKAN_INIT_LOGGER(logger,
                    DeviceObject == NULL ? NULL
                                         : DeviceObject->DriverObject,
                    0);

  if (DeviceObject == NULL) {
    return STATUS_INVALID_PARAMETER;
  }

  DokanLogInfo(&logger, L"Entered event release.");

  vcb = DeviceObject->DeviceExtension;
  if (vcb == NULL || GetIdentifierType(vcb) != VCB) {
    return DokanLogError(&logger, STATUS_INVALID_PARAMETER,
                         L"VCB being released has wrong identifier type.");
  }
  LONG prevCondition = InterlockedCompareExchange(
      &vcb->Condition, VcbDismountInProgress, VcbGood);
  if (prevCondition != VcbGood) {
    DokanLogInfo(&logger, L"Event release skipped; VCB condition is %ld.",
                 prevCondition);
    return (prevCondition == VcbNotMounted) ? STATUS_DEVICE_BUSY
                                            : STATUS_SUCCESS;
  }
  dcb = vcb->Dcb;

  UCHAR removeLockTag = 0;
  status = IoAcquireRemoveLock(&dcb->RemoveLock, &removeLockTag);
  if (!NT_SUCCESS(status)) {
    DokanLogError(&logger, status, L"IoAcquireRemoveLock failed in release.");
    return STATUS_DEVICE_REMOVED;
  }

  (VOID) DokanAdvanceDcbCondition(dcb, DcbDismounting);

  // Wait with no locks held until DokanMountVolume and DokanEventStart finish
  // mount-point publication before clearing VPB_MOUNTED or deleting mount
  // points. DokanTryClaimVcbDeletionLocked separately gates clearing
  // Vpb->DeviceObject on VpbMountedObserved or dcb->MountTriggerSerialized in
  // case a mount trigger failed before serializing behind IopMountVolume.
  KeWaitForSingleObject(&dcb->MountAttemptDoneEvent, Executive, KernelMode,
                        FALSE, NULL);
  KeWaitForSingleObject(&dcb->MountCompletedEvent, Executive, KernelMode, FALSE,
                        NULL);

  if (vcb->Vpb != NULL) {
    KIRQL vpbIrql;
    IoAcquireVpbSpinLock(&vpbIrql);
    if (vcb->Vpb->DeviceObject == vcb->DeviceObject) {
      if (FlagOn(vcb->Vpb->Flags, VPB_MOUNTED)) {
        vcb->VpbMountedObserved = TRUE;
        ClearFlag(vcb->Vpb->Flags, VPB_MOUNTED);
      }
      SetFlag(vcb->Vpb->Flags, VPB_REMOVE_PENDING);
    }
    IoReleaseVpbSpinLock(vpbIrql);
  }

  // Delete the mount point while DcbDismounting still permits Mount Manager's
  // 3-IOCTL allowlist on the disk device.
  DokanDeleteMountPoint(RequestContext, dcb);

  DokanLogInfo(&logger, L"Starting unmount for device \"%wZ\"",
               dcb->DiskDeviceName);

  // Publishes DcbDeletePending under NotifyEvent.ListLock before draining
  // PullIrpCsq, preventing concurrent inserts, deliveries, or timer re-arms.
  DokanDrainPullIrpQueue(dcb);

  ReleasePendingIrp(&dcb->PendingIrp);
  DokanReleaseOrphanedPosixRenames(dcb);
  ReleasePendingIrp(&dcb->PendingRetryIrp);
  ReleaseNotifyEvent(dcb);
  DokanStopCheckThread(dcb);
  DokanStopEventNotificationThread(dcb);
  DokanStopFcbGarbageCollectorThread(vcb);

  // Wait for all in-flight cancel work items before draining RemoveLock.
  ExWaitForRundownProtectionRelease(&dcb->CancelWorkRundown);
  DokanCleanupAllChangeNotificationWaiters(vcb);
  IoReleaseRemoveLockAndWait(&dcb->RemoveLock, &removeLockTag);
  // MatchesCachedMountAuth runs only under RemoveLock, so releasing cached
  // token handles here at PASSIVE_LEVEL keeps ZwClose off APC_LEVEL closes.
  DokanReleaseAuthContext(&dcb->AuthContext);

  DokanMaybeDeregisterUncProvider(dcb);
  DokanRemoveMountEntryByDeviceName(dcb->Global, dcb->DiskDeviceName);
  DokanDisableDeviceInterfacesAndSymlink(dcb);

  DokanPurgeVolumeCachedSections(vcb);

  InterlockedExchange(&vcb->Condition, VcbDismounted);
  DokanCheckForDismount(vcb);

  DokanLogInfo(&logger, L"Finished event release.");

  return status;
}

ULONG GetCurrentSessionId(__in PREQUEST_CONTEXT RequestContext) {
  ULONG sessionNumber;
  NTSTATUS status;

  status = IoGetRequestorSessionId(RequestContext->Irp, &sessionNumber);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "IoGetRequestorSessionId failed %s",
                       DokanGetNTSTATUSStr(status));
    return DOKAN_GLOBAL_SESSION_ID;
  }
  DOKAN_LOG_FINE_IRP(RequestContext, "Session number: %lu", sessionNumber);
  return sessionNumber;
}

_IRQL_requires_max_(DISPATCH_LEVEL) BOOLEAN
    DokanIsInRequestorContext(_In_ const REQUEST_CONTEXT *RequestContext) {
  if (RequestContext == NULL || RequestContext->Irp == NULL) {
    return FALSE;
  }
  PIRP irp = RequestContext->Irp;
  if (irp->RequestorMode == KernelMode) {
    return TRUE;
  }
  PEPROCESS reqProc = IoGetRequestorProcess(irp);
  PEPROCESS currentProc = PsGetCurrentProcess();
  if (reqProc == NULL || currentProc == PsInitialSystemProcess ||
      currentProc != reqProc) {
    return FALSE;
  }
  PETHREAD reqThread = irp->Tail.Overlay.Thread;
  return (BOOLEAN)(reqThread != NULL && PsGetCurrentThread() == reqThread);
}

_IRQL_requires_max_(APC_LEVEL) BOOLEAN
    DokanIsMandatoryLabelSid(_In_opt_ PSID Sid) {
  static const SID_IDENTIFIER_AUTHORITY kMandatoryLabelAuthority =
      SECURITY_MANDATORY_LABEL_AUTHORITY;
  if (Sid == NULL || !RtlValidSid(Sid)) {
    return FALSE;
  }
  // RtlIdentifierAuthoritySid is declared in ntifs.h but not exported by
  // ntoskrnl.lib; read IdentifierAuthority from the validated SID_REVISION (1)
  // header directly.
  const SID *rawSid = (const SID *)Sid;
  return (BOOLEAN)(RtlCompareMemory(&rawSid->IdentifierAuthority,
                                    &kMandatoryLabelAuthority,
                                    sizeof(kMandatoryLabelAuthority)) ==
                   sizeof(kMandatoryLabelAuthority));
}

_IRQL_requires_(PASSIVE_LEVEL) BOOLEAN
    DokanQueryTokenIntegrityRid(_In_ HANDLE TokenHandle, _Out_ PULONG RidOut) {
  ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL && !KeAreAllApcsDisabled());
  *RidOut = 0;
  union {
    TOKEN_MANDATORY_LABEL Label;
    UCHAR Buffer[TOKEN_INTEGRITY_LEVEL_MAX_SIZE];
  } labelStorage;
  ULONG returnLength = 0;
  RtlZeroMemory(&labelStorage, sizeof(labelStorage));
  NTSTATUS status =
      ZwQueryInformationToken(TokenHandle, TokenIntegrityLevel, &labelStorage,
                              sizeof(labelStorage), &returnLength);
  if (!NT_SUCCESS(status) || returnLength < sizeof(TOKEN_MANDATORY_LABEL)) {
    return FALSE;
  }
  PSID sid = labelStorage.Label.Label.Sid;
  if (!DokanIsMandatoryLabelSid(sid)) {
    return FALSE;
  }
  PUCHAR subAuthorityCount = RtlSubAuthorityCountSid(sid);
  if (*subAuthorityCount == 0) {
    return FALSE;
  }
  *RidOut = *RtlSubAuthoritySid(sid, (ULONG)(*subAuthorityCount - 1));
  return TRUE;
}

// Returns TRUE (fail-closed) when the caller token is restricted,
// write-restricted, an AppContainer token, or runs below Medium integrity
// level. Because FSCTL_EVENT_RELEASE and FSCTL_SET_DEBUG_MODE use
// FILE_ANY_ACCESS on the global control device (DOKAN_GLOBAL_DEVICE_NAME, on
// which DokanApplyDefaultDeviceOwnerAndLabel via DokanCreateSecureDevice
// explicitly sets O:SY, G:SY, and S:(ML;;NW;;;ME) rather than relying on an
// implicit default), a Low/Untrusted-IL or restricted caller matching sddl
// (such as RC) can still open the control device for FILE_READ_ATTRIBUTES, and
// an AppContainer caller (omitted from sddl, so denied a direct open) could
// still issue FSCTLs on an already-open handle. Rejecting sandboxed tokens at
// dispatch time before both privilege and owner checks keeps sandboxed
// processes from invoking control FSCTLs. Compiled unconditionally here so
// both full and minimal (DOKAN_ENABLE_OPTIONAL_FSCTLS=0) builds share one
// implementation with sys/access.c.
_IRQL_requires_(PASSIVE_LEVEL) BOOLEAN
    DokanIsSandboxedToken(_In_ PACCESS_TOKEN Token, _In_ HANDLE TokenHandle) {
  ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL && !KeAreAllApcsDisabled());
  if (SeTokenIsRestricted(Token) || SeTokenIsWriteRestricted(Token)) {
    return TRUE;
  }

  ULONG isAppContainer = 0;
  ULONG returnLength = 0;
  NTSTATUS status =
      ZwQueryInformationToken(TokenHandle, TokenIsAppContainer, &isAppContainer,
                              sizeof(isAppContainer), &returnLength);
  if (!NT_SUCCESS(status) || returnLength < sizeof(isAppContainer) ||
      isAppContainer != 0) {
    return TRUE;
  }

  ULONG integrityRid = 0;
  if (!DokanQueryTokenIntegrityRid(TokenHandle, &integrityRid)) {
    return TRUE;
  }
  return (BOOLEAN)(integrityRid < SECURITY_MANDATORY_MEDIUM_RID);
}

static _IRQL_requires_(PASSIVE_LEVEL) BOOLEAN
    IsSandboxedCallerToken(_In_ PACCESS_TOKEN Token) {
  if (SeTokenIsRestricted(Token) || SeTokenIsWriteRestricted(Token)) {
    return TRUE;
  }

  HANDLE tokenHandle = NULL;
  NTSTATUS status =
      ObOpenObjectByPointer(Token, OBJ_KERNEL_HANDLE, NULL, TOKEN_QUERY,
                            *SeTokenObjectType, KernelMode, &tokenHandle);
  if (!NT_SUCCESS(status) || tokenHandle == NULL) {
    return TRUE;
  }

  BOOLEAN sandboxed = DokanIsSandboxedToken(Token, tokenHandle);
  ZwClose(tokenHandle);
  return sandboxed;
}

// Queries TokenUser and verifies the SID is valid and not marked
// SE_GROUP_USE_FOR_DENY_ONLY (returning STATUS_ACCESS_DENIED when deny-only).
// When UserOut is non-NULL and the call succeeds, the caller must free
// *UserOut with ExFreePoolWithTag(*UserOut, 0).
static _IRQL_requires_(PASSIVE_LEVEL) NTSTATUS
    QueryEnabledTokenUser(_In_ PACCESS_TOKEN Token,
                          _Outptr_opt_result_maybenull_ PTOKEN_USER *UserOut) {
  if (UserOut != NULL) {
    *UserOut = NULL;
  }
  PTOKEN_USER tokenUser = NULL;
  NTSTATUS status =
      SeQueryInformationToken(Token, TokenUser, (PVOID *)&tokenUser);
  if (!NT_SUCCESS(status) || tokenUser == NULL || tokenUser->User.Sid == NULL ||
      !RtlValidSid(tokenUser->User.Sid)) {
    if (tokenUser != NULL) {
      ExFreePoolWithTag(tokenUser, 0);
    }
    return NT_SUCCESS(status) ? STATUS_INVALID_SECURITY_DESCR : status;
  }
  if ((tokenUser->User.Attributes & SE_GROUP_USE_FOR_DENY_ONLY) != 0) {
    ExFreePoolWithTag(tokenUser, 0);
    return STATUS_ACCESS_DENIED;
  }
  if (UserOut != NULL) {
    *UserOut = tokenUser;
  } else {
    ExFreePoolWithTag(tokenUser, 0);
  }
  return STATUS_SUCCESS;
}

// Checks whether the captured caller subject context represents an unsandboxed
// administrator or holds SeLoadDriverPrivilege (with at least
// SecurityImpersonation when impersonating, and with both the primary token and
// any impersonation token unsandboxed). Optionally outputs the effective token
// so callers that perform additional owner checks avoid a second capture.
static _IRQL_requires_(PASSIVE_LEVEL) BOOLEAN IsCallerPrivilegedSubjectContext(
    _Inout_ PSECURITY_SUBJECT_CONTEXT SubjectContext,
    _In_ KPROCESSOR_MODE AccessMode, _Out_opt_ PACCESS_TOKEN *EffectiveToken) {
  if (EffectiveToken != NULL) {
    *EffectiveToken = NULL;
  }

  // Reject anonymous/identification-level impersonation tokens before
  // inspecting privileges, group membership, or token user identity.
  if (SubjectContext->ClientToken != NULL &&
      SubjectContext->ImpersonationLevel < SecurityImpersonation) {
    return FALSE;
  }

  // Check both PrimaryToken and any active ClientToken (matching
  // CaptureAndValidateCallerTokens in sys/access.c) so a sandboxed process
  // cannot invoke control operations while impersonating an unsandboxed token.
  if (SubjectContext->PrimaryToken == NULL ||
      IsSandboxedCallerToken(SubjectContext->PrimaryToken)) {
    return FALSE;
  }
  if (SubjectContext->ClientToken != NULL &&
      IsSandboxedCallerToken(SubjectContext->ClientToken)) {
    return FALSE;
  }

  PACCESS_TOKEN token = SeQuerySubjectContextToken(SubjectContext);
  if (token == NULL) {
    return FALSE;
  }

  if (EffectiveToken != NULL) {
    *EffectiveToken = token;
  }

  // Elevated administrators (and LocalSystem) have BUILTIN\Administrators
  // enabled in their effective token even when SeLoadDriverPrivilege has not
  // been explicitly enabled in user mode.
  if (SeTokenIsAdmin(token)) {
    return TRUE;
  }

  PRIVILEGE_SET privilegeSet;
  privilegeSet.PrivilegeCount = 1;
  privilegeSet.Control = PRIVILEGE_SET_ALL_NECESSARY;
  privilegeSet.Privilege[0].Luid =
      RtlConvertLongToLuid(SE_LOAD_DRIVER_PRIVILEGE);
  privilegeSet.Privilege[0].Attributes = 0;

  SeLockSubjectContext(SubjectContext);
  BOOLEAN hasLoadDriverPrivilege =
      SePrivilegeCheck(&privilegeSet, SubjectContext, AccessMode);
  SeUnlockSubjectContext(SubjectContext);
  return hasLoadDriverPrivilege;
}

_IRQL_requires_(PASSIVE_LEVEL) BOOLEAN
    DokanIsCallerPrivileged(__in PREQUEST_CONTEXT RequestContext) {
  if (RequestContext->Irp->RequestorMode == KernelMode) {
    return TRUE;
  }
  ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL && !KeAreAllApcsDisabled());
  if (!DokanIsInRequestorContext(RequestContext)) {
    return FALSE;
  }

  SECURITY_SUBJECT_CONTEXT subjectContext;
  SeCaptureSubjectContext(&subjectContext);
  BOOLEAN privileged = IsCallerPrivilegedSubjectContext(
      &subjectContext, RequestContext->Irp->RequestorMode,
      /*EffectiveToken=*/NULL);
  SeReleaseSubjectContext(&subjectContext);
  return privileged;
}

_IRQL_requires_(PASSIVE_LEVEL) BOOLEAN
    DokanIsCallerAuthorizedForRelease(__in PREQUEST_CONTEXT RequestContext,
                                      __in_opt PDokanDCB Dcb) {
  if (RequestContext->Irp->RequestorMode == KernelMode) {
    return TRUE;
  }
  ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL && !KeAreAllApcsDisabled());
  if (!DokanIsInRequestorContext(RequestContext)) {
    return FALSE;
  }

  BOOLEAN authorized = FALSE;
  SECURITY_SUBJECT_CONTEXT subjectContext;
  PACCESS_TOKEN token = NULL;
  PTOKEN_USER callerUser = NULL;

  SeCaptureSubjectContext(&subjectContext);
  __try {
    if (IsCallerPrivilegedSubjectContext(
            &subjectContext, RequestContext->Irp->RequestorMode, &token)) {
      authorized = TRUE;
      __leave;
    }

    if (token == NULL || Dcb == NULL ||
        ReadAcquire(&Dcb->AuthContext.HasOwnerSid) == 0 ||
        Dcb->AuthContext.RequiresPrivilegedCaller) {
      __leave;
    }

    // Scope non-privileged callers of CURRENT_SESSION mounts to the owning
    // session. GetCurrentSessionId returns DOKAN_GLOBAL_SESSION_ID on failure,
    // which cannot equal a non-global Dcb->SessionId, so this fails closed.
    if (Dcb->SessionId != DOKAN_GLOBAL_SESSION_ID &&
        GetCurrentSessionId(RequestContext) != Dcb->SessionId) {
      __leave;
    }

    // Compare against the immutable TokenOwner SID captured at UserMode
    // FSCTL_EVENT_START rather than querying the live device SD: named devices
    // carry an explicit O:SY owner (set via DokanCreateSecureDevice), and a
    // permissive VolumeSecurityDescriptor granting WRITE_OWNER or WRITE_DAC on
    // a disk device would otherwise allow a non-owner to replace the device
    // owner SID. RequiresPrivilegedCaller above also keeps mounts started by
    // elevated admins or SeLoadDriverPrivilege holders restricted to privileged
    // callers even when TokenOwner was set to the user SID, and
    // QueryEnabledTokenUser rejects deny-only TokenUser SIDs.
    NTSTATUS status = QueryEnabledTokenUser(token, &callerUser);
    if (NT_SUCCESS(status) && callerUser != NULL &&
        RtlEqualSid(callerUser->User.Sid, (PSID)Dcb->AuthContext.OwnerSid)) {
      authorized = TRUE;
    }
  } __finally {
    if (callerUser != NULL) {
      ExFreePoolWithTag(callerUser, 0);
    }
    SeReleaseSubjectContext(&subjectContext);
  }

  return authorized;
}

#if DOKAN_ENABLE_OPTIONAL_FSCTLS
_IRQL_requires_(PASSIVE_LEVEL) NTSTATUS
    DokanAuthorizeMountPointListCaller(__in PREQUEST_CONTEXT RequestContext,
                                       __out PBOOLEAN IsPrivileged) {
  *IsPrivileged = FALSE;
  if (RequestContext->Irp->RequestorMode == KernelMode) {
    *IsPrivileged = TRUE;
    return STATUS_SUCCESS;
  }
  ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL && !KeAreAllApcsDisabled());
  if (!DokanIsInRequestorContext(RequestContext)) {
    return STATUS_ACCESS_DENIED;
  }

  SECURITY_SUBJECT_CONTEXT subjectContext;
  PACCESS_TOKEN token = NULL;
  SeCaptureSubjectContext(&subjectContext);
  BOOLEAN privileged = IsCallerPrivilegedSubjectContext(
      &subjectContext, RequestContext->Irp->RequestorMode, &token);
  SeReleaseSubjectContext(&subjectContext);

  if (token == NULL) {
    return STATUS_ACCESS_DENIED;
  }
  *IsPrivileged = privileged;
  return STATUS_SUCCESS;
}

static _IRQL_requires_(PASSIVE_LEVEL) NTSTATUS
    CopyTokenUserSid(__in PACCESS_TOKEN Token,
                     _Out_writes_bytes_to_(BufferSize, *LengthOut)
                         PUCHAR Buffer,
                     __in ULONG BufferSize, __out PULONG LengthOut) {
  *LengthOut = 0;
  PTOKEN_USER callerUser = NULL;
  NTSTATUS status = QueryEnabledTokenUser(Token, &callerUser);
  if (!NT_SUCCESS(status) || callerUser == NULL) {
    return NT_SUCCESS(status) ? STATUS_INVALID_SECURITY_DESCR : status;
  }
  ULONG sidLength = RtlLengthSid(callerUser->User.Sid);
  if (sidLength == 0 || sidLength > BufferSize) {
    ExFreePoolWithTag(callerUser, 0);
    return STATUS_INVALID_SECURITY_DESCR;
  }
  RtlCopyMemory(Buffer, callerUser->User.Sid, sidLength);
  *LengthOut = sidLength;
  ExFreePoolWithTag(callerUser, 0);
  return STATUS_SUCCESS;
}

_IRQL_requires_(PASSIVE_LEVEL) NTSTATUS DokanCaptureSessionCleanupCaller(
    __in PREQUEST_CONTEXT RequestContext,
    __out PDOKAN_SESSION_CLEANUP_CALLER Caller) {
  RtlZeroMemory(Caller, sizeof(*Caller));
  ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL && !KeAreAllApcsDisabled());
  if (!DokanIsInRequestorContext(RequestContext)) {
    return STATUS_ACCESS_DENIED;
  }
  Caller->SessionId = GetCurrentSessionId(RequestContext);

  NTSTATUS status = STATUS_ACCESS_DENIED;
  SECURITY_SUBJECT_CONTEXT subjectContext;
  SeCaptureSubjectContext(&subjectContext);
  __try {
    if (RequestContext->Irp->RequestorMode == KernelMode) {
      PACCESS_TOKEN token = SeQuerySubjectContextToken(&subjectContext);
      LUID authId;
      if (token != NULL &&
          NT_SUCCESS(SeQueryAuthenticationIdToken(token, &authId))) {
        Caller->AuthenticationId = authId;
        Caller->IsPrivileged = TRUE;
        Caller->HasAuthenticationId = TRUE;
      }
      status = STATUS_SUCCESS;
      __leave;
    }

    PACCESS_TOKEN token = NULL;
    BOOLEAN isPrivileged = IsCallerPrivilegedSubjectContext(
        &subjectContext, RequestContext->Irp->RequestorMode, &token);
    if (token == NULL) {
      status = STATUS_ACCESS_DENIED;
      __leave;
    }

    LUID authId;
    NTSTATUS authIdStatus = SeQueryAuthenticationIdToken(token, &authId);
    if (!NT_SUCCESS(authIdStatus)) {
      status = authIdStatus;
      __leave;
    }

    if (!isPrivileged) {
      status = CopyTokenUserSid(token, Caller->UserSid, sizeof(Caller->UserSid),
                                &Caller->UserSidLength);
      if (!NT_SUCCESS(status)) {
        __leave;
      }
    }

    Caller->AuthenticationId = authId;
    Caller->IsPrivileged = isPrivileged;
    Caller->HasAuthenticationId = TRUE;
    status = STATUS_SUCCESS;
  } __finally {
    SeReleaseSubjectContext(&subjectContext);
  }

  return status;
}
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS

static __inline LONG64 LuidToInt64(__in LUID Value) {
  return (LONG64)(((ULONG64)(ULONG)Value.HighPart << 32) |
                  (ULONG64)Value.LowPart);
}

static __inline LONG64 ReadModifiedId(__in LONG64 const volatile *Target) {
#if defined(_WIN64)
  return ReadNoFence64(Target);
#else
  return InterlockedCompareExchange64((LONG64 volatile *)Target, 0, 0);
#endif
}

// Ensures the cached process primary token itself satisfies the same policy as
// DokanIsCallerAuthorizedForRelease against AuthContext (ignoring
// SeLoadDriverPrivilege, which safely falls back to the slow path, including
// when RequiresPrivilegedCaller is TRUE for a non-admin caller).
static _IRQL_requires_(PASSIVE_LEVEL) BOOLEAN
    IsPrimaryTokenAuthorizedForOwner(_In_ PACCESS_TOKEN PrimaryToken,
                                     _In_ HANDLE TokenHandle,
                                     _In_ PDOKAN_AUTH_CONTEXT AuthContext) {
  if (SeTokenIsAdmin(PrimaryToken)) {
    return TRUE;
  }
  if (ReadAcquire(&AuthContext->HasOwnerSid) == 0 ||
      AuthContext->RequiresPrivilegedCaller) {
    return FALSE;
  }
  union {
    TOKEN_USER User;
    UCHAR Buffer[TOKEN_USER_MAX_SIZE];
  } userStorage;
  RtlZeroMemory(&userStorage, sizeof(userStorage));
  ULONG returnLength = 0;
  NTSTATUS status = ZwQueryInformationToken(
      TokenHandle, TokenUser, &userStorage, sizeof(userStorage), &returnLength);
  return (
      BOOLEAN)(NT_SUCCESS(status) && returnLength >= sizeof(TOKEN_USER) &&
               userStorage.User.User.Sid != NULL &&
               (userStorage.User.User.Attributes &
                SE_GROUP_USE_FOR_DENY_ONLY) == 0 &&
               RtlValidSid(userStorage.User.User.Sid) &&
               RtlEqualSid(userStorage.User.User.Sid, AuthContext->OwnerSid));
}

// Reads TokenStatistics.ModifiedId BEFORE validating sandbox (including
// restricted and write-restricted flags) and owner/admin status so any
// concurrent in-place downgrade advances the live ModifiedId past
// *ModifiedIdOut and forces a subsequent cache miss.
static _IRQL_requires_(PASSIVE_LEVEL) BOOLEAN
    ValidateAndReadPrimaryTokenModifiedId(_In_ PACCESS_TOKEN PrimaryToken,
                                          _In_ HANDLE TokenHandle,
                                          _In_ PDOKAN_AUTH_CONTEXT AuthContext,
                                          _Out_ PLONG64 ModifiedIdOut) {
  *ModifiedIdOut = 0;
  TOKEN_STATISTICS stats;
  ULONG returnLength = 0;
  NTSTATUS statStatus = ZwQueryInformationToken(
      TokenHandle, TokenStatistics, &stats, sizeof(stats), &returnLength);
  if (!NT_SUCCESS(statStatus) || returnLength < sizeof(stats)) {
    return FALSE;
  }
  if (DokanIsSandboxedToken(PrimaryToken, TokenHandle) ||
      !IsPrimaryTokenAuthorizedForOwner(PrimaryToken, TokenHandle,
                                        AuthContext)) {
    return FALSE;
  }
  *ModifiedIdOut = LuidToInt64(stats.ModifiedId);
  return TRUE;
}

// Caches the calling process and its primary token only when the primary token
// itself is unsandboxed and authorized for AuthContext (preserving the fast
// path for elevated/SYSTEM services impersonating a user and for same-user
// mounts without widening access beyond DokanIsCallerAuthorizedForRelease).
static _IRQL_requires_(PASSIVE_LEVEL) VOID
    TryCachePrimaryTokenAuth(_Inout_ PDOKAN_AUTH_CONTEXT AuthContext) {
  PEPROCESS process = PsGetCurrentProcess();
  PACCESS_TOKEN primaryToken = PsReferencePrimaryToken(process);
  if (primaryToken == NULL) {
    return;
  }
  if (SeTokenIsRestricted(primaryToken) ||
      SeTokenIsWriteRestricted(primaryToken)) {
    PsDereferencePrimaryToken(primaryToken);
    return;
  }
  HANDLE tokenHandle = NULL;
  NTSTATUS openStatus =
      ObOpenObjectByPointer(primaryToken, OBJ_KERNEL_HANDLE, NULL, TOKEN_QUERY,
                            *SeTokenObjectType, KernelMode, &tokenHandle);
  if (!NT_SUCCESS(openStatus) || tokenHandle == NULL) {
    PsDereferencePrimaryToken(primaryToken);
    return;
  }
  LONG64 modifiedId = 0;
  if (!ValidateAndReadPrimaryTokenModifiedId(primaryToken, tokenHandle,
                                             AuthContext, &modifiedId)) {
    ZwClose(tokenHandle);
    PsDereferencePrimaryToken(primaryToken);
    return;
  }
  ObReferenceObject(process);
  AuthContext->Process = process;
  AuthContext->PrimaryToken = primaryToken;
  AuthContext->PrimaryTokenHandle = tokenHandle;
  AuthContext->PrimaryTokenModifiedId = modifiedId;
}

_IRQL_requires_(PASSIVE_LEVEL) NTSTATUS
    DokanCaptureStartAuthContext(__in PREQUEST_CONTEXT RequestContext,
                                 __out PDOKAN_AUTH_CONTEXT AuthContext) {
  RtlZeroMemory(AuthContext, sizeof(*AuthContext));
  if (RequestContext->Irp->RequestorMode == KernelMode) {
    AuthContext->RequiresPrivilegedCaller = TRUE;
    return STATUS_SUCCESS;
  }
  ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL && !KeAreAllApcsDisabled());
  if (!DokanIsInRequestorContext(RequestContext)) {
    return STATUS_ACCESS_DENIED;
  }

  NTSTATUS status = STATUS_ACCESS_DENIED;
  SECURITY_SUBJECT_CONTEXT subjectContext;
  PTOKEN_OWNER tokenOwner = NULL;

  SeCaptureSubjectContext(&subjectContext);
  __try {
    PACCESS_TOKEN effectiveToken = NULL;
    BOOLEAN isPrivileged = IsCallerPrivilegedSubjectContext(
        &subjectContext, RequestContext->Irp->RequestorMode, &effectiveToken);
    if (effectiveToken == NULL) {
      status = STATUS_ACCESS_DENIED;
      __leave;
    }

    NTSTATUS userStatus = QueryEnabledTokenUser(effectiveToken, NULL);
    if (!NT_SUCCESS(userStatus)) {
      status = userStatus;
      __leave;
    }

    NTSTATUS ownerStatus = SeQueryInformationToken(effectiveToken, TokenOwner,
                                                   (PVOID *)&tokenOwner);
    if (!NT_SUCCESS(ownerStatus) || tokenOwner == NULL ||
        tokenOwner->Owner == NULL || !RtlValidSid(tokenOwner->Owner)) {
      status =
          NT_SUCCESS(ownerStatus) ? STATUS_INVALID_SECURITY_DESCR : ownerStatus;
      __leave;
    }

    ULONG sidLength = RtlLengthSid(tokenOwner->Owner);
    if (sidLength > sizeof(AuthContext->OwnerSid)) {
      status = STATUS_INVALID_SECURITY_DESCR;
      __leave;
    }

#if DOKAN_ENABLE_OPTIONAL_FSCTLS
    LUID authId;
    NTSTATUS authIdStatus =
        SeQueryAuthenticationIdToken(effectiveToken, &authId);
    if (!NT_SUCCESS(authIdStatus)) {
      status = authIdStatus;
      __leave;
    }
    AuthContext->OwnerSidLength = sidLength;
    AuthContext->AuthenticationId = authId;
    AuthContext->HasAuthenticationId = 1;
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS

    RtlCopyMemory(AuthContext->OwnerSid, tokenOwner->Owner, sidLength);
    AuthContext->RequiresPrivilegedCaller = (BOOLEAN)(isPrivileged != FALSE);
    AuthContext->HasOwnerSid = 1;
    status = STATUS_SUCCESS;

    TryCachePrimaryTokenAuth(AuthContext);
  } __finally {
    if (tokenOwner != NULL) {
      ExFreePoolWithTag(tokenOwner, 0);
    }
    SeReleaseSubjectContext(&subjectContext);
  }

  return status;
}

VOID DokanCommitDcbAuthContext(__inout PDokanDCB Dcb,
                               __inout PDOKAN_AUTH_CONTEXT Source) {
  if (Dcb == NULL || Source == NULL) {
    ASSERT(FALSE);
    return;
  }
  ASSERT(Dcb->AuthContext.Process == NULL &&
         Dcb->AuthContext.PrimaryToken == NULL &&
         Dcb->AuthContext.PrimaryTokenHandle == NULL &&
         Dcb->AuthContext.HasOwnerSid == 0 &&
         !Dcb->AuthContext.RequiresPrivilegedCaller);
#if DOKAN_ENABLE_OPTIONAL_FSCTLS
  ASSERT(Dcb->AuthContext.HasAuthenticationId == 0);
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS
  // Publish RequiresPrivilegedCaller before WriteRelease on HasOwnerSid (and
  // Process) so readers pairing with ReadAcquire(&HasOwnerSid) observe it.
  Dcb->AuthContext.RequiresPrivilegedCaller = Source->RequiresPrivilegedCaller;
  if (Source->HasOwnerSid != 0) {
    RtlCopyMemory(Dcb->AuthContext.OwnerSid, Source->OwnerSid,
                  sizeof(Dcb->AuthContext.OwnerSid));
#if DOKAN_ENABLE_OPTIONAL_FSCTLS
    Dcb->AuthContext.OwnerSidLength = Source->OwnerSidLength;
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS
    WriteRelease(&Dcb->AuthContext.HasOwnerSid, 1);
  }
#if DOKAN_ENABLE_OPTIONAL_FSCTLS
  if (Source->HasAuthenticationId != 0) {
    Dcb->AuthContext.AuthenticationId = Source->AuthenticationId;
    WriteRelease(&Dcb->AuthContext.HasAuthenticationId, 1);
  }
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS
  WritePointerNoFence((PVOID volatile *)&Dcb->AuthContext.PrimaryToken,
                      Source->PrimaryToken);
  WritePointerNoFence((PVOID volatile *)&Dcb->AuthContext.PrimaryTokenHandle,
                      Source->PrimaryTokenHandle);
  Dcb->AuthContext.PrimaryTokenModifiedId = Source->PrimaryTokenModifiedId;
  WritePointerRelease((PVOID volatile *)&Dcb->AuthContext.Process,
                      Source->Process);
  RtlZeroMemory(Source, sizeof(*Source));
}

VOID DokanReleaseAuthContext(__inout PDOKAN_AUTH_CONTEXT AuthContext) {
  if (AuthContext == NULL) {
    return;
  }
  // Keep OwnerSid, HasOwnerSid, RequiresPrivilegedCaller, and (when optional
  // FSCTLs are enabled) OwnerSidLength, AuthenticationId, and
  // HasAuthenticationId intact so DokanGlobalEventRelease callers and
  // per-session mount point cleanup never race reads against teardown.
  PEPROCESS process = (PEPROCESS)InterlockedExchangePointer(
      (PVOID volatile *)&AuthContext->Process, NULL);
  HANDLE tokenHandle = (HANDLE)InterlockedExchangePointer(
      (PVOID volatile *)&AuthContext->PrimaryTokenHandle, NULL);
  PACCESS_TOKEN primaryToken = (PACCESS_TOKEN)InterlockedExchangePointer(
      (PVOID volatile *)&AuthContext->PrimaryToken, NULL);
  if (tokenHandle != NULL) {
    ZwClose(tokenHandle);
  }
  if (primaryToken != NULL) {
    PsDereferencePrimaryToken(primaryToken);
  }
  if (process != NULL) {
    ObDereferenceObject(process);
  }
}

// Caller must hold Dcb->RemoveLock and have verified DokanIsInRequestorContext
// (so PsGetCurrentProcess() == mountProcess also guarantees the same immutable
// EPROCESS session ID captured at FSCTL_EVENT_START).
static _IRQL_requires_(PASSIVE_LEVEL) BOOLEAN
    MatchesCachedMountAuth(__in PDokanDCB Dcb) {
  ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL && !KeAreAllApcsDisabled());
  PEPROCESS mountProcess = (PEPROCESS)ReadPointerAcquire(
      (PVOID const volatile *)&Dcb->AuthContext.Process);
  if (mountProcess == NULL || PsGetCurrentProcess() != mountProcess) {
    return FALSE;
  }
  BOOLEAN copyOnOpen = FALSE;
  BOOLEAN effectiveOnly = FALSE;
  SECURITY_IMPERSONATION_LEVEL impersonationLevel = SecurityAnonymous;
  PACCESS_TOKEN impersonationToken = PsReferenceImpersonationToken(
      PsGetCurrentThread(), &copyOnOpen, &effectiveOnly, &impersonationLevel);
  if (impersonationToken != NULL) {
    PsDereferenceImpersonationToken(impersonationToken);
    return FALSE;
  }
  PACCESS_TOKEN mountPrimaryToken = (PACCESS_TOKEN)ReadPointerNoFence(
      (PVOID const volatile *)&Dcb->AuthContext.PrimaryToken);
  HANDLE tokenHandle = (HANDLE)ReadPointerNoFence(
      (PVOID const volatile *)&Dcb->AuthContext.PrimaryTokenHandle);
  if (mountPrimaryToken == NULL || tokenHandle == NULL) {
    return FALSE;
  }
  PACCESS_TOKEN currentToken = PsReferencePrimaryToken(mountProcess);
  if (currentToken == NULL) {
    return FALSE;
  }
  if (currentToken != mountPrimaryToken) {
    PsDereferencePrimaryToken(currentToken);
    return FALSE;
  }
  BOOLEAN match = FALSE;
  TOKEN_STATISTICS stats;
  ULONG returnLength = 0;
  NTSTATUS status = ZwQueryInformationToken(
      tokenHandle, TokenStatistics, &stats, sizeof(stats), &returnLength);
  if (NT_SUCCESS(status) && returnLength >= sizeof(stats)) {
    LONG64 currentId = LuidToInt64(stats.ModifiedId);
    LONG64 refreshedId = 0;
    if (currentId == ReadModifiedId(&Dcb->AuthContext.PrimaryTokenModifiedId)) {
      match = TRUE;
    } else if (ValidateAndReadPrimaryTokenModifiedId(currentToken, tokenHandle,
                                                     &Dcb->AuthContext,
                                                     &refreshedId)) {
      InterlockedExchange64(&Dcb->AuthContext.PrimaryTokenModifiedId,
                            refreshedId);
      match = TRUE;
    }
  }
  PsDereferencePrimaryToken(currentToken);
  return match;
}

_IRQL_requires_(PASSIVE_LEVEL) NTSTATUS
    DokanAuthorizeDiskControlCaller(__in PREQUEST_CONTEXT RequestContext) {
  PDokanDCB dcb = RequestContext->Dcb;
  if (dcb == NULL) {
    return STATUS_INVALID_DEVICE_REQUEST;
  }
  if (DokanIsNetworkFileSystem(dcb->VolumeDeviceType) &&
      RequestContext->Vcb == NULL) {
    return STATUS_INVALID_DEVICE_REQUEST;
  }
  if (RequestContext->Irp->RequestorMode == KernelMode) {
    return STATUS_SUCCESS;
  }
  ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL && !KeAreAllApcsDisabled());
  if (!DokanIsInRequestorContext(RequestContext)) {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Caller context does not match IRP requestor for disk control FSCTL "
        "0x%lx",
        RequestContext->IrpSp->Parameters.FileSystemControl.FsControlCode);
    return STATUS_ACCESS_DENIED;
  }
  if (MatchesCachedMountAuth(dcb)) {
    return STATUS_SUCCESS;
  }
  if (!DokanIsCallerAuthorizedForRelease(RequestContext, dcb)) {
    DOKAN_LOG_FINE_IRP(
        RequestContext, "Caller is not authorized for disk control FSCTL 0x%lx",
        RequestContext->IrpSp->Parameters.FileSystemControl.FsControlCode);
    return STATUS_ACCESS_DENIED;
  }
  return STATUS_SUCCESS;
}

// Normalizes a global FSCTL_EVENT_RELEASE mount point into StackBuffer when it
// fits (keeping drive-letter and directory mount-point releases up to
// MAX_PATH - 1 normalized WCHARs, i.e. 247 raw WCHARs plus NUL, OOM-safe under
// low memory), falling back to a DokanAllocZero buffer returned in
// *OutHeapBuffer for longer directory mount points up to 32766 normalized
// WCHARs + NUL.
static NTSTATUS NormalizeGlobalReleaseMountPoint(
    _In_ const DOKAN_UNICODE_STRING_INTERMEDIATE *RawMountPoint,
    _Out_writes_z_(StackChars) PWCHAR StackBuffer,
    _In_ _In_range_(>=, 1) SIZE_T StackChars,
    _Out_ PUNICODE_STRING OutMountPoint,
    _Outptr_result_maybenull_ PWCHAR *OutHeapBuffer) {
  StackBuffer[0] = L'\0';
  RtlZeroMemory(OutMountPoint, sizeof(*OutMountPoint));
  *OutHeapBuffer = NULL;

  size_t normUnits = 0;
  if (!DokanCorePlanNormalizeMountPoint(
          (const uint16_t *)RawMountPoint->Buffer, RawMountPoint->Length,
          /*allow_empty=*/false,
          /*strict_dir_syntax=*/true, &normUnits, NULL)) {
    return STATUS_BUFFER_OVERFLOW;
  }

  const SIZE_T capUnits = normUnits + 1u;
  PWCHAR target = StackBuffer;
  SIZE_T targetCap = StackChars;
  if (capUnits > StackChars) {
    PWCHAR heapBuf = DokanAllocZero(capUnits * sizeof(WCHAR));
    if (heapBuf == NULL) {
      return STATUS_INSUFFICIENT_RESOURCES;
    }
    *OutHeapBuffer = heapBuf;
    target = heapBuf;
    targetCap = capUnits;
  }

  size_t writtenUnits = 0;
  if (!DokanCoreNormalizeMountPoint(
          (const uint16_t *)RawMountPoint->Buffer, RawMountPoint->Length,
          /*allow_empty=*/false,
          /*strict_dir_syntax=*/true, (uint16_t *)target, targetCap,
          &writtenUnits, NULL)) {
    if (*OutHeapBuffer != NULL) {
      DokanFree(*OutHeapBuffer);
      *OutHeapBuffer = NULL;
    }
    return STATUS_BUFFER_OVERFLOW;
  }

  OutMountPoint->Buffer = target;
  OutMountPoint->Length = (USHORT)(writtenUnits * sizeof(WCHAR));
  OutMountPoint->MaximumLength = (USHORT)((writtenUnits + 1u) * sizeof(WCHAR));
  return STATUS_SUCCESS;
}

static NTSTATUS DispatchGlobalMountRelease(
    _In_ PREQUEST_CONTEXT RequestContext, _In_opt_ PDokanDCB Dcb,
    _In_opt_ PDEVICE_OBJECT VolumeDeviceObject,
    _In_ const UNICODE_STRING *MountPoint) {
  if (!DokanIsCallerAuthorizedForRelease(RequestContext, Dcb)) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Caller is not authorized to release mount point %wZ",
                       MountPoint);
    return STATUS_ACCESS_DENIED;
  }
  if (VolumeDeviceObject == NULL) {
    if (Dcb != NULL && ReadAcquire(&Dcb->MountState) != DcbMountFailed &&
        ReadAcquire(&Dcb->Condition) < DcbDismounting) {
      DOKAN_LOG_FINE_IRP(RequestContext, "Device is still mounting");
      return STATUS_DEVICE_BUSY;
    }
    DOKAN_LOG_FINE_IRP(RequestContext, "Device is deleted");
    return STATUS_DEVICE_REMOVED;
  }

  PDokanVCB vcb = (PDokanVCB)VolumeDeviceObject->DeviceExtension;
  LONG condition = (vcb != NULL && GetIdentifierType(vcb) == VCB)
                       ? ReadAcquire(&vcb->Condition)
                       : VcbDeleted;
  if (condition == VcbNotMounted) {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Device is still not mounted, so an unmount is not possible at this "
        "point");
    return STATUS_DEVICE_BUSY;
  }
  if (condition == VcbDismountInProgress) {
    return STATUS_SUCCESS;
  }
  if (condition == VcbDismounted || condition == VcbDeleted) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Device is deleted");
    return STATUS_DEVICE_REMOVED;
  }
  return DokanEventRelease(RequestContext, VolumeDeviceObject);
}

static NTSTATUS ReleaseGlobalMountByMountPoint(
    _In_ PREQUEST_CONTEXT RequestContext,
    _In_ const UNICODE_STRING *MountPoint) {
  // FindMountEntryByMountPoint enforces session scoping for session-scoped
  // mounts (matching the caller's session or global DOKAN_GLOBAL_SESSION_ID).
  ULONG sessionId = GetCurrentSessionId(RequestContext);
  if (RequestContext->Irp->RequestorMode != KernelMode &&
      sessionId == DOKAN_GLOBAL_SESSION_ID) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Unable to resolve requestor session ID for %wZ",
                       MountPoint);
    return STATUS_ACCESS_DENIED;
  }
  PMOUNT_ENTRY mountEntry = FindMountEntryByMountPoint(
      RequestContext->DokanGlobal, MountPoint, sessionId,
      /*ExclusiveLock=*/FALSE);
  if (mountEntry == NULL) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Cannot found device associated to mount point %wZ",
                       MountPoint);
    return STATUS_BUFFER_TOO_SMALL;
  }

  // Pin DiskDeviceObject (holding inline immutable AuthContext.OwnerSid) and
  // VolumeDeviceObject before releasing mountEntry->Resource.
  PDEVICE_OBJECT volumeDeviceObject =
      mountEntry->MountControl.VolumeDeviceObject;
  PDEVICE_OBJECT diskDeviceObject = mountEntry->MountControl.DiskDeviceObject;
  if (volumeDeviceObject != NULL) {
    ObReferenceObject(volumeDeviceObject);
  }
  if (diskDeviceObject != NULL && diskDeviceObject != volumeDeviceObject) {
    ObReferenceObject(diskDeviceObject);
  }
  ExReleaseResourceLite(&mountEntry->Resource);

  PDokanDCB dcb =
      (diskDeviceObject != NULL && diskDeviceObject->DeviceExtension != NULL &&
       GetIdentifierType(diskDeviceObject->DeviceExtension) == DCB)
          ? (PDokanDCB)diskDeviceObject->DeviceExtension
          : NULL;
  NTSTATUS status = DispatchGlobalMountRelease(RequestContext, dcb,
                                               volumeDeviceObject, MountPoint);

  if (diskDeviceObject != NULL && diskDeviceObject != volumeDeviceObject) {
    ObDereferenceObject(diskDeviceObject);
  }
  if (volumeDeviceObject != NULL) {
    ObDereferenceObject(volumeDeviceObject);
  }
  return status;
}

// Pre-checks whether a global FSCTL_EVENT_RELEASE caller can possibly be
// authorized to release any mount before parsing, allocating a normalized
// mount-point buffer, or looking up the mount table.
static _IRQL_requires_(PASSIVE_LEVEL) BOOLEAN IsCallerEligibleForGlobalRelease(
    _In_ const REQUEST_CONTEXT *RequestContext) {
  if (RequestContext->Irp->RequestorMode == KernelMode) {
    return TRUE;
  }
  ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL && !KeAreAllApcsDisabled());
  if (!DokanIsInRequestorContext(RequestContext)) {
    return FALSE;
  }

  SECURITY_SUBJECT_CONTEXT subjectContext;
  PACCESS_TOKEN token = NULL;
  SeCaptureSubjectContext(&subjectContext);
  BOOLEAN isPrivileged = IsCallerPrivilegedSubjectContext(
      &subjectContext, RequestContext->Irp->RequestorMode, &token);
  BOOLEAN eligible = FALSE;
  if (token != NULL) {
    eligible = (BOOLEAN)(isPrivileged ||
                         NT_SUCCESS(QueryEnabledTokenUser(token, NULL)));
  }
  SeReleaseSubjectContext(&subjectContext);
  return eligible;
}

NTSTATUS DokanGlobalEventRelease(__in PREQUEST_CONTEXT RequestContext) {
  if (!IsCallerEligibleForGlobalRelease(RequestContext)) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Caller is not authorized for global event release");
    return STATUS_ACCESS_DENIED;
  }

  PDOKAN_UNICODE_STRING_INTERMEDIATE szMountPoint;
  UNICODE_STRING mountPoint;
  WCHAR stackMountPoint[MAX_PATH];
  PWCHAR heapMountPoint = NULL;

  GET_IRP_UNICODE_STRING_INTERMEDIATE_OR_RETURN(RequestContext->Irp,
                                                szMountPoint);

  NTSTATUS status = NormalizeGlobalReleaseMountPoint(
      szMountPoint, stackMountPoint, RTL_NUMBER_OF(stackMountPoint),
      &mountPoint, &heapMountPoint);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Mount point is malformed, exceeds maximum length, or "
                       "could not be allocated (0x%lx)",
                       (ULONG)status);
    return status;
  }

  status = ReleaseGlobalMountByMountPoint(RequestContext, &mountPoint);
  if (heapMountPoint != NULL) {
    DokanFree(heapMountPoint);
  }
  return status;
}
