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

#include "core/create_rules.h"
#include "core/path_rules.h"
#include "core/wire_validate.h"
#include "dokan.h"
#include "network.h"
#include "util/fcb.h"
#include "util/irp_buffer_helper.h"
#include "util/mountmgr.h"
#include "util/str.h"

static _Ret_maybenull_ PDOKAN_GLOBAL
DokanGetRequestGlobal(__in const REQUEST_CONTEXT *RequestContext) {
#if DOKAN_ENABLE_OPTIONAL_FSCTLS
  if (RequestContext->Vcb != NULL) {
    return RequestContext->Vcb->Global;
  }
  if (RequestContext->Dcb != NULL) {
    return RequestContext->Dcb->Global;
  }
  return RequestContext->DokanGlobal;
#else
  UNREFERENCED_PARAMETER(RequestContext);
  return NULL;
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS
}

static _Ret_maybenull_ PDOKAN_GLOBAL DokanGetDcbGlobal(__in_opt PDokanDCB Dcb) {
#if DOKAN_ENABLE_OPTIONAL_FSCTLS
  return Dcb != NULL ? Dcb->Global : NULL;
#else
  UNREFERENCED_PARAMETER(Dcb);
  return NULL;
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS
}

VOID DokanFreeIrpEntry(__in PIRP_ENTRY IrpEntry) {
  if (IrpEntry->CancelWorkItem != NULL) {
    IoFreeWorkItem(IrpEntry->CancelWorkItem);
    IrpEntry->CancelWorkItem = NULL;
  }
  PEX_RUNDOWN_REF cancelWorkRundown = NULL;
  if (IrpEntry->CancelRundownAcquired) {
    IrpEntry->CancelRundownAcquired = FALSE;
    cancelWorkRundown = &IrpEntry->RequestContext.Dcb->CancelWorkRundown;
  }
  ExFreeToLookasideListEx(&DokanIrpEntryLookasideList, IrpEntry);
  if (cancelWorkRundown != NULL) {
    ExReleaseRundownProtection(cancelWorkRundown);
  }
}

// Completes a canceled or failed IRP_MJ_CREATE at PASSIVE_LEVEL without holding
// any FCB/VCB locks. Owns both IoWorkItem and irpEntry (whose DokanFreeIrpEntry
// releases CancelWorkRundown after completion).
static IO_WORKITEM_ROUTINE_EX DokanCancelCreateIrpWorkItem;
static VOID DokanCancelCreateIrpWorkItem(_In_ PVOID IoObject,
                                         _In_opt_ PVOID Context,
                                         _In_ PIO_WORKITEM IoWorkItem) {
  UNREFERENCED_PARAMETER(IoObject);
  PIRP_ENTRY irpEntry = (PIRP_ENTRY)Context;
  ASSERT(irpEntry != NULL);
  PDOKAN_GLOBAL dokanGlobal = DokanGetRequestGlobal(&irpEntry->RequestContext);
  IoFreeWorkItem(IoWorkItem);
  // DokanCancelCreateIrp enters and exits the file system critical region
  // internally.
  DokanCancelCreateIrp(&irpEntry->RequestContext, irpEntry->AsyncStatus);
  DokanFreeIrpEntry(irpEntry);
  DokanReleaseWorkItemRef(dokanGlobal);
}

// Runs DokanCancelPendingIrp for a canceled or timed-out IRP_MJ_CLEANUP or
// POSIX node-replacing IRP_MJ_SET_INFORMATION rename on a PASSIVE_LEVEL system
// worker thread rather than on an arbitrary IoCancelIrp caller context or drain
// loop. Owns both IoWorkItem and irpEntry.
static IO_WORKITEM_ROUTINE_EX DokanCancelPendingIrpWorkItem;
static VOID DokanCancelPendingIrpWorkItem(_In_ PVOID IoObject,
                                          _In_opt_ PVOID Context,
                                          _In_ PIO_WORKITEM IoWorkItem) {
  UNREFERENCED_PARAMETER(IoObject);
  IoFreeWorkItem(IoWorkItem);
  PIRP_ENTRY irpEntry = (PIRP_ENTRY)Context;
  if (irpEntry == NULL) {
    ASSERT(FALSE);
    return;
  }
  PDOKAN_GLOBAL dokanGlobal = DokanGetRequestGlobal(&irpEntry->RequestContext);
  DokanCancelPendingIrp(&irpEntry->RequestContext, irpEntry->AsyncStatus);
  DokanFreeIrpEntry(irpEntry);
  DokanReleaseWorkItemRef(dokanGlobal);
}

BOOLEAN DokanIsPagingIoIrp(__in const IRP_ENTRY *IrpEntry) {
  ASSERT(IrpEntry != NULL);
  const PIRP irp = IrpEntry->RequestContext.Irp;
  if (irp == NULL || (irp->Flags & IRP_PAGING_IO) == 0) {
    return FALSE;
  }
  const UCHAR major = IrpEntry->RequestContext.IrpSp->MajorFunction;
  return major == IRP_MJ_READ || major == IRP_MJ_WRITE ||
         major == IRP_MJ_SET_INFORMATION;
}

VOID DokanQueueAsyncCancelPendingIrp(__in PIRP_ENTRY IrpEntry,
                                     __in NTSTATUS Status) {
  ASSERT(IrpEntry != NULL);
  if (IrpEntry == NULL) {
    return;
  }
  // Never let an asynchronously canceled entry retain a pointer into the
  // caller's METHOD_BUFFERED SystemBuffer.
  IrpEntry->EventInfo = NULL;
  const PREQUEST_CONTEXT requestContext = &IrpEntry->RequestContext;
  const UCHAR major = requestContext->IrpSp->MajorFunction;
  if (IrpEntry->CancelWorkItem != NULL) {
    if (major == IRP_MJ_CREATE && requestContext->IrpSp->FileObject != NULL &&
        requestContext->IrpSp->FileObject->FsContext2 != NULL &&
        GetIdentifierType(requestContext->IrpSp->FileObject->FsContext2) ==
            CCB) {
      PIO_WORKITEM workItem = IrpEntry->CancelWorkItem;
      IrpEntry->CancelWorkItem = NULL;
      IrpEntry->AsyncStatus = Status;
      DokanQueueTrackedWorkItem(DokanGetRequestGlobal(requestContext), workItem,
                                DokanCancelCreateIrpWorkItem, DelayedWorkQueue,
                                IrpEntry);
      return;
    }
    if (major == IRP_MJ_CLEANUP || major == IRP_MJ_SET_INFORMATION) {
      PIO_WORKITEM workItem = IrpEntry->CancelWorkItem;
      IrpEntry->CancelWorkItem = NULL;
      IrpEntry->AsyncStatus = Status;
      DokanQueueTrackedWorkItem(DokanGetRequestGlobal(requestContext), workItem,
                                DokanCancelPendingIrpWorkItem, DelayedWorkQueue,
                                IrpEntry);
      return;
    }
  }
  DokanCancelPendingIrp(requestContext, Status);
  DokanFreeIrpEntry(IrpEntry);
}

PIRP_ENTRY DokanAllocateCreateCancelEntry(__in PDEVICE_OBJECT DeviceObject) {
  PIRP_ENTRY irpEntry = DokanAllocateIrpEntry();
  if (irpEntry == NULL) {
    return NULL;
  }
  RtlZeroMemory(irpEntry, sizeof(IRP_ENTRY));
  InitializeListHead(&irpEntry->ListEntry);
  irpEntry->RequestContext.DeviceObject = DeviceObject;
  irpEntry->CancelWorkItem = IoAllocateWorkItem(DeviceObject);
  if (irpEntry->CancelWorkItem == NULL) {
    DokanFreeIrpEntry(irpEntry);
    return NULL;
  }
  return irpEntry;
}

static _IRQL_requires_max_(DISPATCH_LEVEL) _Must_inspect_result_ BOOLEAN
    DokanTryReserveBudget64(_Inout_ volatile LONG64 *Counter, _In_ LONG64 Bytes,
                            _In_ LONG64 Limit) {
  ASSERT(Bytes > 0);
  ASSERT(Limit >= 0);
  if (Bytes <= 0 || Bytes > Limit) {
    return FALSE;
  }
  LONG64 current = ReadAcquire64(Counter);
  for (;;) {
    ASSERT(current >= 0);
    // Subtracting Bytes from Limit avoids signed overflow even when paging I/O
    // has already pushed current above a non-paging caller's lower Limit.
    if (current < 0 || current > Limit - Bytes) {
      return FALSE;
    }
    const LONG64 observed =
        InterlockedCompareExchange64(Counter, current + Bytes, current);
    if (observed == current) {
      return TRUE;
    }
    current = observed;
  }
}

_IRQL_requires_max_(DISPATCH_LEVEL) _Must_inspect_result_ BOOLEAN
    DokanReserveStagedWriteBytes(_Inout_opt_ PDokanDCB Dcb, _In_ SIZE_T Bytes,
                                 _In_ BOOLEAN IsPagingIo) {
  ASSERT(Dcb != NULL && Dcb->Global != NULL);
  if (Dcb == NULL || Dcb->Global == NULL || Bytes == 0 ||
      (ULONGLONG)Bytes > (ULONGLONG)MAXLONGLONG) {
    return FALSE;
  }
  if (!IsPagingIo &&
      (ULONGLONG)Bytes > (ULONGLONG)(DOKAN_MAX_STAGED_WRITE_IRP_BYTES)) {
    return FALSE;
  }

  const LONG64 reserve =
      IsPagingIo ? 0 : (LONG64)(DOKAN_STAGED_WRITE_PAGING_RESERVE_BYTES);
  const LONG64 dcbLimit = (LONG64)(DOKAN_MAX_STAGED_WRITE_DCB_BYTES)-reserve;
  const LONG64 globalLimit =
      (LONG64)(DOKAN_MAX_STAGED_WRITE_GLOBAL_BYTES)-reserve;
  const LONG64 charge = (LONG64)Bytes;

  // Reserve per-DCB before global so a saturated mount does not contend on the
  // shared global counter.
  if (!DokanTryReserveBudget64(&Dcb->StagedWriteBytes, charge, dcbLimit)) {
    return FALSE;
  }
  if (!DokanTryReserveBudget64(&Dcb->Global->StagedWriteBytes, charge,
                               globalLimit)) {
    const LONG64 prevDcb =
        InterlockedExchangeAdd64(&Dcb->StagedWriteBytes, -charge);
    ASSERT(prevDcb >= charge);
    UNREFERENCED_PARAMETER(prevDcb);
    return FALSE;
  }
  return TRUE;
}

_IRQL_requires_max_(DISPATCH_LEVEL) VOID
    DokanReleaseStagedWriteBytes(_Inout_opt_ PDokanDCB Dcb, _In_ SIZE_T Bytes) {
  if (Bytes == 0) {
    return;
  }
  ASSERT(Dcb != NULL && Dcb->Global != NULL);
  ASSERT((ULONGLONG)Bytes <= (ULONGLONG)MAXLONGLONG);
  if (Dcb == NULL || (ULONGLONG)Bytes > (ULONGLONG)MAXLONGLONG) {
    return;
  }
  const LONG64 charge = (LONG64)Bytes;
  // Release in reverse (global then per-DCB) order so a writer observing newly
  // freed per-DCB headroom also observes the corresponding global refund.
  if (Dcb->Global != NULL) {
    const LONG64 prevGlobal =
        InterlockedExchangeAdd64(&Dcb->Global->StagedWriteBytes, -charge);
    ASSERT(prevGlobal >= charge);
    UNREFERENCED_PARAMETER(prevGlobal);
  }
  const LONG64 prevDcb =
      InterlockedExchangeAdd64(&Dcb->StagedWriteBytes, -charge);
  ASSERT(prevDcb >= charge);
  UNREFERENCED_PARAMETER(prevDcb);
}

_IRQL_requires_max_(DISPATCH_LEVEL) VOID
    DokanFreePendingWriteEventContext(__in PIRP Irp) {
  if (Irp == NULL) {
    return;
  }
  PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
  if (irpSp == NULL || irpSp->MajorFunction != IRP_MJ_WRITE) {
    return;
  }
  PEVENT_CONTEXT writeEventContext =
      (PEVENT_CONTEXT)Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT];
  if (writeEventContext != NULL) {
    Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT] = NULL;
    DokanFreeEventContext(writeEventContext);
  }
}

static _IRQL_requires_max_(DISPATCH_LEVEL) _Ret_maybenull_ PDOKAN_PENDING_RENAME
    DokanPopPendingRenameContext(
        __inout_opt PIRP Irp,
        _Outptr_result_maybenull_ PIO_STACK_LOCATION *OutIrpSp) {
  *OutIrpSp = NULL;
  if (Irp == NULL) {
    return NULL;
  }
  PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
  if (irpSp == NULL || irpSp->MajorFunction != IRP_MJ_SET_INFORMATION) {
    return NULL;
  }
  PVOID volatile *slot =
      (PVOID volatile *)&Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT];
  if (ReadPointerAcquire((PVOID const volatile *)slot) == NULL) {
    return NULL;
  }
  PDOKAN_PENDING_RENAME pendingRename =
      (PDOKAN_PENDING_RENAME)InterlockedExchangePointer(slot, NULL);
  if (pendingRename != NULL) {
    *OutIrpSp = irpSp;
  }
  return pendingRename;
}

static _IRQL_requires_max_(DISPATCH_LEVEL) _Ret_maybenull_ PDokanFCB
    DokanLatchSourceRenameOutcomeUnknown(__in const IO_STACK_LOCATION *IrpSp) {
  // FILE_OBJECT, DokanCCB, and DokanFCB all reside in non-paged pool and stay
  // pinned until this IRP completes; publish without acquiring any ERESOURCE.
  PFILE_OBJECT fileObject = IrpSp->FileObject;
  if (fileObject == NULL || fileObject->FsContext2 == NULL ||
      GetIdentifierType(fileObject->FsContext2) != CCB) {
    return NULL;
  }
  PDokanFCB fcb = ((PDokanCCB)fileObject->FsContext2)->Fcb;
  if (fcb != NULL && fcb->Identifier.Type == FCB) {
    WriteRelease8((CHAR volatile *)&fcb->RenameOutcomeUnknown, (CHAR)TRUE);
    return fcb;
  }
  return NULL;
}

static BOOLEAN DokanHasPendingPosixReplaceRename(
    __in const REQUEST_CONTEXT *RequestContext) {
  if (RequestContext->Irp == NULL ||
      RequestContext->IrpSp->MajorFunction != IRP_MJ_SET_INFORMATION) {
    return FALSE;
  }
  const DOKAN_PENDING_RENAME *pendingRename =
      (const DOKAN_PENDING_RENAME *)ReadPointerAcquire(
          (PVOID const volatile *)&RequestContext->Irp->Tail.Overlay
              .DriverContext[DRIVER_CONTEXT_EVENT]);
  return (BOOLEAN)(pendingRename != NULL && pendingRename->IsPosixNodeReplace);
}

_IRQL_requires_max_(APC_LEVEL) VOID
    DokanDestroyPendingRename(__in_opt PDOKAN_PENDING_RENAME PendingRename) {
  if (PendingRename == NULL) {
    return;
  }
  NT_ASSERT(PendingRename->ContendedFcb == NULL);
  // Release the fence before freeing Buffer because Fence->DestName borrows
  // Buffer while active.
  if (PendingRename->Fence != NULL) {
    PDOKAN_POSIX_RENAME_FENCE fence = PendingRename->Fence;
    PendingRename->Fence = NULL;
    DokanReleasePosixRenameFence(fence);
  }
  if (PendingRename->Buffer != NULL) {
    DokanFree(PendingRename->Buffer);
    PendingRename->Buffer = NULL;
  }
  if (PendingRename->WorkItem != NULL) {
    IoFreeWorkItem(PendingRename->WorkItem);
    PendingRename->WorkItem = NULL;
  }
  PEX_RUNDOWN_REF cancelWorkRundown = NULL;
  if (PendingRename->CancelRundownAcquired && PendingRename->Dcb != NULL) {
    PendingRename->CancelRundownAcquired = FALSE;
    cancelWorkRundown = &PendingRename->Dcb->CancelWorkRundown;
  }
  DokanFree(PendingRename);
  if (cancelWorkRundown != NULL) {
    ExReleaseRundownProtection(cancelWorkRundown);
  }
}

_IRQL_requires_max_(DISPATCH_LEVEL) VOID
    DokanFreePendingRenameContext(__inout PIRP Irp,
                                  __in BOOLEAN MarkOutcomeUnknown) {
  PIO_STACK_LOCATION irpSp = NULL;
  PDOKAN_PENDING_RENAME pendingRename =
      DokanPopPendingRenameContext(Irp, &irpSp);
  if (pendingRename == NULL) {
    return;
  }
  NT_ASSERT(pendingRename->Fence == NULL);
  NT_ASSERT(pendingRename->WorkItem == NULL);
  NT_ASSERT(!pendingRename->CancelRundownAcquired);
  NT_ASSERT(pendingRename->ContendedFcb == NULL);
  if (pendingRename->Buffer != NULL) {
    DokanFree(pendingRename->Buffer);
  }
  DokanFree(pendingRename);

  if (MarkOutcomeUnknown && irpSp != NULL) {
    (VOID) DokanLatchSourceRenameOutcomeUnknown(irpSp);
  }
}

_IRQL_requires_max_(APC_LEVEL) VOID
    DokanReleasePendingRenameContext(__inout PIRP Irp,
                                     __in BOOLEAN MarkOutcomeUnknown) {
  PIO_STACK_LOCATION irpSp = NULL;
  PDOKAN_PENDING_RENAME pendingRename =
      DokanPopPendingRenameContext(Irp, &irpSp);
  if (pendingRename == NULL) {
    return;
  }
  if (MarkOutcomeUnknown && irpSp != NULL) {
    (VOID) DokanLatchSourceRenameOutcomeUnknown(irpSp);
  }
  DokanDestroyPendingRename(pendingRename);
}

static VOID DokanMarkOrphanRenameTargetIfMounted(
    __in_opt PDokanDCB Dcb, __in_opt PDokanVCB Vcb,
    __in const DOKAN_PENDING_RENAME *Orphan) {
  if (Dcb == NULL || Vcb == NULL || Orphan->Buffer == NULL ||
      Orphan->Length == 0 || ReadAcquire(&Dcb->Condition) >= DcbDeletePending ||
      IsUnmountPendingVcb(Vcb)) {
    return;
  }
  NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
  UNICODE_STRING destName =
      DokanWrapUnicodeString(Orphan->Buffer, Orphan->Length);
  DokanMarkRenameTargetOutcomeUnknown(Vcb, /*SourceFcb=*/NULL, &destName);
}

static _IRQL_requires_max_(DISPATCH_LEVEL) VOID
    DokanTransferCancelWorkToPendingRenameLocked(__inout PIRP_ENTRY IrpEntry,
                                                 __inout PDOKAN_PENDING_RENAME
                                                     PendingRename) {
  PendingRename->SerialNumber = IrpEntry->SerialNumber;
  PendingRename->Dcb = IrpEntry->RequestContext.Dcb;
  PendingRename->Vcb = IrpEntry->RequestContext.Vcb;
  PendingRename->WorkItem = IrpEntry->CancelWorkItem;
  IrpEntry->CancelWorkItem = NULL;
  PendingRename->CancelRundownAcquired = IrpEntry->CancelRundownAcquired;
  IrpEntry->CancelRundownAcquired = FALSE;
}

_IRQL_requires_max_(DISPATCH_LEVEL) BOOLEAN
    DokanTryOrphanPosixRenameLocked(__inout PIRP_ENTRY IrpEntry,
                                    __in BOOLEAN TimedOut) {
  PREQUEST_CONTEXT ctx = &IrpEntry->RequestContext;
  if (ctx->Irp == NULL || ctx->IrpSp == NULL ||
      ctx->IrpSp->MajorFunction != IRP_MJ_SET_INFORMATION) {
    return FALSE;
  }
  PDokanDCB dcb = ctx->Dcb;
  PDokanVCB vcb = ctx->Vcb;
  if (dcb == NULL || vcb == NULL || IrpEntry->IrpList != &dcb->PendingIrp ||
      IrpEntry->SerialNumber == 0 ||
      ReadAcquire(&dcb->Condition) >= DcbDeletePending ||
      IsUnmountPendingVcb(vcb) || !DokanHasPendingPosixReplaceRename(ctx)) {
    return FALSE;
  }

  PIO_STACK_LOCATION irpSp = NULL;
  PDOKAN_PENDING_RENAME pendingRename =
      DokanPopPendingRenameContext(ctx->Irp, &irpSp);
  if (pendingRename == NULL) {
    return FALSE;
  }
  if (irpSp != NULL) {
    (VOID) DokanLatchSourceRenameOutcomeUnknown(irpSp);
  }
  DokanTransferCancelWorkToPendingRenameLocked(IrpEntry, pendingRename);
  if (TimedOut && pendingRename->Fence != NULL) {
    WriteRelease8((CHAR volatile *)&pendingRename->Fence->TimedOut, (CHAR)TRUE);
  }
  const ULONG orphanTimeout =
      dcb->IrpTimeout > 0 ? dcb->IrpTimeout : DOKAN_IRP_PENDING_TIMEOUT;
  DokanUpdateTimeout(&pendingRename->ExpireTickCount, orphanTimeout);
  InsertTailList(&dcb->OrphanedPosixRenames, &pendingRename->ListEntry);
  return TRUE;
}

_IRQL_requires_max_(DISPATCH_LEVEL) VOID
    DokanCollectExpiredOrphanPosixRenamesLocked(
        __inout PDokanDCB Dcb, __in LARGE_INTEGER NowTicks,
        __inout PLIST_ENTRY ExpiredList) {
  PLIST_ENTRY entry = Dcb->OrphanedPosixRenames.Flink;
  while (entry != &Dcb->OrphanedPosixRenames) {
    PLIST_ENTRY next = entry->Flink;
    PDOKAN_PENDING_RENAME orphan =
        CONTAINING_RECORD(entry, DOKAN_PENDING_RENAME, ListEntry);
    if ((uint64_t)NowTicks.QuadPart >=
        (uint64_t)orphan->ExpireTickCount.QuadPart) {
      RemoveEntryList(entry);
      InsertTailList(ExpiredList, entry);
    }
    entry = next;
  }
}

static IO_WORKITEM_ROUTINE_EX DokanExpireOrphanPosixRenameWorkItem;
static VOID DokanExpireOrphanPosixRenameWorkItem(_In_ PVOID IoObject,
                                                 _In_opt_ PVOID Context,
                                                 _In_ PIO_WORKITEM IoWorkItem) {
  UNREFERENCED_PARAMETER(IoObject);
  IoFreeWorkItem(IoWorkItem);
  PDOKAN_PENDING_RENAME orphan = (PDOKAN_PENDING_RENAME)Context;
  if (orphan == NULL) {
    ASSERT(FALSE);
    return;
  }
  PDOKAN_GLOBAL dokanGlobal = DokanGetDcbGlobal(orphan->Dcb);
  FsRtlEnterFileSystem();
  DokanMarkOrphanRenameTargetIfMounted(orphan->Dcb, orphan->Vcb, orphan);
  DokanDestroyPendingRename(orphan);
  FsRtlExitFileSystem();
  DokanReleaseWorkItemRef(dokanGlobal);
}

_IRQL_requires_max_(APC_LEVEL) VOID
    DokanQueueExpiredOrphanPosixRenames(__inout PLIST_ENTRY ExpiredList) {
  while (!IsListEmpty(ExpiredList)) {
    PLIST_ENTRY entry = RemoveHeadList(ExpiredList);
    PDOKAN_PENDING_RENAME orphan =
        CONTAINING_RECORD(entry, DOKAN_PENDING_RENAME, ListEntry);
    InitializeListHead(&orphan->ListEntry);
    PIO_WORKITEM workItem = orphan->WorkItem;
    orphan->WorkItem = NULL;
    if (workItem != NULL) {
      DokanQueueTrackedWorkItem(DokanGetDcbGlobal(orphan->Dcb), workItem,
                                DokanExpireOrphanPosixRenameWorkItem,
                                DelayedWorkQueue, orphan);
    } else {
      FsRtlEnterFileSystem();
      DokanMarkOrphanRenameTargetIfMounted(orphan->Dcb, orphan->Vcb, orphan);
      DokanDestroyPendingRename(orphan);
      FsRtlExitFileSystem();
    }
  }
}

static _IRQL_requires_max_(APC_LEVEL) VOID
    DokanDiscardOrphanPosixRenameList(__inout PLIST_ENTRY List) {
  while (!IsListEmpty(List)) {
    PLIST_ENTRY entry = RemoveHeadList(List);
    PDOKAN_PENDING_RENAME orphan =
        CONTAINING_RECORD(entry, DOKAN_PENDING_RENAME, ListEntry);
    InitializeListHead(&orphan->ListEntry);
    DokanDestroyPendingRename(orphan);
  }
}

_IRQL_requires_max_(APC_LEVEL) VOID
    DokanReleaseOrphanedPosixRenames(__inout PDokanDCB Dcb) {
  LIST_ENTRY drainList;
  InitializeListHead(&drainList);
  KIRQL oldIrql;
  KeAcquireSpinLock(&Dcb->PendingIrp.ListLock, &oldIrql);
  while (!IsListEmpty(&Dcb->OrphanedPosixRenames)) {
    PLIST_ENTRY entry = RemoveHeadList(&Dcb->OrphanedPosixRenames);
    InsertTailList(&drainList, entry);
  }
  KeReleaseSpinLock(&Dcb->PendingIrp.ListLock, oldIrql);
  DokanDiscardOrphanPosixRenameList(&drainList);
}

static VOID DokanFreeStagedIrpContext(__inout PIRP Irp,
                                      __in UCHAR MajorFunction) {
  if (MajorFunction == IRP_MJ_WRITE) {
    DokanFreePendingWriteEventContext(Irp);
  } else if (MajorFunction == IRP_MJ_SET_INFORMATION) {
    if (KeGetCurrentIrql() <= APC_LEVEL) {
      DokanReleasePendingRenameContext(Irp, /*MarkOutcomeUnknown=*/FALSE);
    } else {
      DokanFreePendingRenameContext(Irp, /*MarkOutcomeUnknown=*/FALSE);
    }
  }
}

// Defers DokanCancelCreateIrp to a PASSIVE_LEVEL system worker thread using
// the pre-allocated CancelEntry (zero failure-time allocations). Always takes
// ownership of CancelEntry. If CancelWorkRundown has already finished during
// volume teardown, still queues the work item with CancelRundownAcquired=FALSE
// and STATUS_NO_SUCH_DEVICE so CCB/FCB/ShareAccess cleanup always runs while
// IoQueueWorkItemEx and the pending IRP keep VolumeDeviceObject alive until
// DokanDeleteVcb deletes it.
static VOID DokanQueueAsyncCancelCreateIrp(__in PREQUEST_CONTEXT RequestContext,
                                           __in PIRP_ENTRY CancelEntry,
                                           __in NTSTATUS Status) {
  ASSERT(CancelEntry != NULL);
  if (RequestContext->IrpSp->MajorFunction != IRP_MJ_CREATE ||
      RequestContext->IrpSp->FileObject == NULL ||
      RequestContext->IrpSp->FileObject->FsContext2 == NULL) {
    DokanFreeIrpEntry(CancelEntry);
    RequestContext->Irp->IoStatus.Information = 0;
    DokanCompleteIrpRequest(RequestContext->Irp, Status);
    return;
  }

  NTSTATUS cancelStatus = Status;
  if (RequestContext->Dcb != NULL) {
    if (ExAcquireRundownProtection(&RequestContext->Dcb->CancelWorkRundown)) {
      CancelEntry->CancelRundownAcquired = TRUE;
    } else {
      cancelStatus = STATUS_NO_SUCH_DEVICE;
    }
  }

  PIO_WORKITEM workItem = CancelEntry->CancelWorkItem;
  CancelEntry->CancelWorkItem = NULL;
  ASSERT(workItem != NULL);
  CancelEntry->RequestContext = *RequestContext;
  CancelEntry->AsyncStatus = cancelStatus;
  DokanQueueTrackedWorkItem(DokanGetRequestGlobal(&CancelEntry->RequestContext),
                            workItem, DokanCancelCreateIrpWorkItem,
                            DelayedWorkQueue, CancelEntry);
}

VOID DokanCreateIrpCancelRoutine(_Inout_ PDEVICE_OBJECT DeviceObject,
                                 _Inout_ _IRQL_uses_cancel_ PIRP Irp) {
  // Cancellation of a Create is handled like a timeout. The whole effect of
  // this routine is normally to set the IRP entry's tick count so as to trigger
  // a timeout, and then force the timeout thread to wake up. This simplifies
  // the complex cleanup that needs to be done and can't be done on the unknown
  // context where the cancel routine runs. Synchronize with IrpList->ListLock
  // so DokanCompleteIrp / MoveIrpList cannot observe IoSetCancelRoutine == NULL
  // with ForcedCanceled == FALSE and orphan the entry.
  IoReleaseCancelSpinLock(Irp->CancelIrql);
  PIRP_ENTRY irpEntry =
      Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_IRP_ENTRY];
  if (irpEntry == NULL) {
    return;
  }

  PKSPIN_LOCK lock = &irpEntry->IrpList->ListLock;
  KIRQL oldIrql;
  ASSERT(KeGetCurrentIrql() <= DISPATCH_LEVEL);
  KeAcquireSpinLock(lock, &oldIrql);

  PDokanVCB vcb = DeviceObject->DeviceExtension;
  PDokanDCB dcb = vcb->Dcb;
  Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT] = NULL;
  Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_IRP_ENTRY] = NULL;

  if (irpEntry->CancelRoutineFreeMemory) {
    // DokanCompleteIrp, MoveIrpList, or ReleaseTimeoutPendingIrp already
    // unlinked irpEntry and transferred ownership to this cancel routine.
    // Always defer to the pre-allocated CancelWorkItem so DokanCancelCreateIrp
    // never runs on an arbitrary IoCancelIrp caller context (which may hold
    // filter locks or a guarded region even at PASSIVE_LEVEL).
    PDOKAN_GLOBAL dokanGlobal =
        DokanGetRequestGlobal(&irpEntry->RequestContext);
    PIO_WORKITEM workItem = irpEntry->CancelWorkItem;
    irpEntry->CancelWorkItem = NULL;
    irpEntry->AsyncStatus = STATUS_CANCELLED;
    DokanAcquireWorkItemRef(dokanGlobal);
    KeReleaseSpinLock(lock, oldIrql);
    ASSERT(workItem != NULL);
    IoQueueWorkItemEx(workItem, DokanCancelCreateIrpWorkItem, DelayedWorkQueue,
                      irpEntry);
    return;
  }

  InterlockedAnd64(&irpEntry->TickCount.QuadPart, 0);
  irpEntry->AsyncStatus = STATUS_CANCELLED;
  irpEntry->RequestContext.ForcedCanceled = TRUE;
  KeSetEvent(&dcb->ForceTimeoutEvent, 0, FALSE);
  KeReleaseSpinLock(lock, oldIrql);
}

// Only used for non-Create IRPs.
VOID DokanIrpCancelRoutine(_Inout_ PDEVICE_OBJECT DeviceObject,
                           _Inout_ _IRQL_uses_cancel_ PIRP Irp) {
  KIRQL oldIrql;
  PIRP_ENTRY irpEntry;
  PIRP_ENTRY deferredIrpEntry = NULL;
  PIO_WORKITEM deferredWorkItem = NULL;
  BOOLEAN freeMdl = FALSE;
  BOOLEAN releaseTruncate = FALSE;
  PDOKAN_PENDING_TRUNCATE pendingTruncate = NULL;
  REQUEST_CONTEXT requestContext;
  NTSTATUS status;

  // Release the cancel spinlock
  IoReleaseCancelSpinLock(Irp->CancelIrql);

  status = DokanBuildRequestContext(DeviceObject, Irp, /*IsTopLevelIrp=*/FALSE,
                                    &requestContext);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_("Failed to build request context for IRP=%p Status=%s", Irp,
               DokanGetNTSTATUSStr(status));
    return;
  }

  irpEntry = Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_IRP_ENTRY];

  if (irpEntry != NULL) {
    PKSPIN_LOCK lock = &irpEntry->IrpList->ListLock;

    // Acquire the queue spinlock
    ASSERT(KeGetCurrentIrql() <= DISPATCH_LEVEL);
    KeAcquireSpinLock(lock, &oldIrql);

    DOKAN_LOG_FINE_IRP((&requestContext), "Start cancel");

    RemoveEntryList(&irpEntry->ListEntry);
    InitializeListHead(&irpEntry->ListEntry);

    DOKAN_LOG_("Cancel [%s][%s] FileObject=%p",
               DokanGetMajorFunctionStr(requestContext.IrpSp->MajorFunction),
               DokanGetMinorFunctionStr(requestContext.IrpSp->MajorFunction,
                                        requestContext.IrpSp->MinorFunction),
               requestContext.IrpSp->FileObject);

    if (IsListEmpty(&irpEntry->IrpList->ListHead)) {
      KeClearEvent(&irpEntry->IrpList->NotEmpty);
    }

    Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_IRP_ENTRY] = NULL;
    const UCHAR major = requestContext.IrpSp->MajorFunction;
    if (major == IRP_MJ_SET_INFORMATION) {
      // Retain a live POSIX node-replacing rename for late-reply reconciliation
      // so caller-initiated cancellation cannot split an unauthorized target
      // FCB and a late STATUS_SUCCESS still invalidates the destination.
      (VOID) DokanTryOrphanPosixRenameLocked(irpEntry, /*TimedOut=*/FALSE);
    }
    const BOOLEAN deferSetInfo =
        (BOOLEAN)(major == IRP_MJ_SET_INFORMATION &&
                  DokanHasPendingPosixReplaceRename(&irpEntry->RequestContext));
    if (irpEntry->CancelWorkItem != NULL &&
        (major == IRP_MJ_CLEANUP || deferSetInfo)) {
      // Cannot call DokanExecuteCleanup or release a POSIX rename fence
      // (ERESOURCE) under a spinlock or on an arbitrary IoCancelIrp caller
      // context (which may be > PASSIVE_LEVEL or hold filter locks / a guarded
      // region). Keep irpEntry alive for the pre-allocated CancelWorkItem.
      irpEntry->AsyncStatus = STATUS_CANCELLED;
      deferredWorkItem = irpEntry->CancelWorkItem;
      irpEntry->CancelWorkItem = NULL;
      deferredIrpEntry = irpEntry;
      DokanAcquireWorkItemRef(
          DokanGetRequestGlobal(&deferredIrpEntry->RequestContext));
    } else {
      freeMdl =
          BooleanFlagOn(irpEntry->RequestContext.Flags, DOKAN_MDL_ALLOCATED);
      releaseTruncate = BooleanFlagOn(irpEntry->RequestContext.Flags,
                                      DOKAN_PENDING_TRUNCATE_COUNTED);
      if (releaseTruncate) {
        pendingTruncate = irpEntry->RequestContext.PendingTruncate;
        irpEntry->RequestContext.PendingTruncate = NULL;
        irpEntry->RequestContext.Flags &= ~DOKAN_PENDING_TRUNCATE_COUNTED;
      }
      // If Write is canceled before completion and buffer that saves writing
      // content is not freed, free it here.
      if (major == IRP_MJ_WRITE) {
        DokanFreePendingWriteEventContext(Irp);
      }
      DokanFreeIrpEntry(irpEntry);
      irpEntry = NULL;
    }

    KeReleaseSpinLock(lock, oldIrql);
    DOKAN_LOG_FINE_IRP((&requestContext), "Canceled");

    if (deferredWorkItem != NULL) {
      IoQueueWorkItemEx(deferredWorkItem, DokanCancelPendingIrpWorkItem,
                        DelayedWorkQueue, deferredIrpEntry);
      return;
    }
  }

  if (requestContext.IrpSp->MajorFunction == IRP_MJ_SET_INFORMATION) {
    DokanFreePendingRenameContext(Irp, /*MarkOutcomeUnknown=*/TRUE);
  } else if (requestContext.IrpSp->MajorFunction == IRP_MJ_DIRECTORY_CONTROL) {
    DokanRewindDirectoryCursorOnCanceledRestart(requestContext.IrpSp);
  }
  if (releaseTruncate) {
    // Release after dropping IrpList->ListLock (no nested spinlocks) and before
    // DokanCompleteIrpRequest (which keeps FileObject/CCB/FCB pinned).
    DokanReleasePendingTruncateForFileObject(requestContext.IrpSp->FileObject,
                                             pendingTruncate);
  }
  if (freeMdl) {
    DokanFreeMdl(Irp);
  }
  Irp->IoStatus.Information = 0;
  DokanCompleteIrpRequest(Irp, STATUS_CANCELLED);
}

static VOID DokanCompleteFailedOplockIrp(__in_opt PVOID Context, __in PIRP Irp,
                                         __in UCHAR MajorFunction,
                                         __in BOOLEAN MdlAllocated,
                                         __in NTSTATUS Status) {
  if (Context != NULL) {
    DokanFreeEventContext((PEVENT_CONTEXT)Context);
  }
  DokanFreeStagedIrpContext(Irp, MajorFunction);
  if (MdlAllocated) {
    DokanFreeMdl(Irp);
  }
  Irp->IoStatus.Information = 0;
  DokanCompleteIrpRequest(Irp, Status);
}

// Rechecks kernel byte-range locks when a non-paging IRP_MJ_READ or
// IRP_MJ_WRITE resumes from an oplock break (dispatch skipped the lock check
// when DokanCheckOplock returned STATUS_PENDING). No FCB ERESOURCE is acquired
// here because STATUS_SUCCESS resumes run inline under the ACK or cleanup
// thread's FCB lock at <= APC_LEVEL (only non-success cancel completions
// arrive at elevated IRQL and exit before this helper).
static NTSTATUS DokanCheckResumedOplockIoLock(
    __in const REQUEST_CONTEXT *RequestContext, __in PIRP Irp,
    __in_opt const EVENT_CONTEXT *EventContext) {
  const UCHAR major = RequestContext->IrpSp->MajorFunction;
  if ((major != IRP_MJ_READ && major != IRP_MJ_WRITE) ||
      FlagOn(Irp->Flags, IRP_PAGING_IO) || RequestContext->Dcb == NULL ||
      RequestContext->Dcb->FileLockInUserMode) {
    return STATUS_SUCCESS;
  }

  PFILE_OBJECT fileObject = RequestContext->IrpSp->FileObject;
  if (fileObject == NULL || fileObject->FsContext2 == NULL ||
      GetIdentifierType(fileObject->FsContext2) != CCB) {
    return STATUS_INVALID_DEVICE_REQUEST;
  }

  PDokanCCB ccb = (PDokanCCB)fileObject->FsContext2;
  PDokanFCB fcb = ccb->Fcb;
  if (fcb == NULL || fcb->Identifier.Type != FCB) {
    return STATUS_INVALID_DEVICE_REQUEST;
  }

  ASSERT(KeGetCurrentIrql() <= APC_LEVEL);
  if (major == IRP_MJ_READ) {
    if (!FsRtlCheckLockForReadAccess(&fcb->FileLock, Irp)) {
      return STATUS_FILE_LOCK_CONFLICT;
    }
    return STATUS_SUCCESS;
  }

  if (EventContext == NULL) {
    ASSERT(FALSE);
    return STATUS_INVALID_PARAMETER;
  }
  const BOOLEAN writeToEof =
      BooleanFlagOn(EventContext->FileFlags, DOKAN_WRITE_TO_END_OF_FILE);
  if (!DokanCheckWriteByteRangeLock(RequestContext, fcb,
                                    EventContext->Operation.Write.ByteOffset,
                                    writeToEof)) {
    return STATUS_FILE_LOCK_CONFLICT;
  }
  return STATUS_SUCCESS;
}

VOID DokanOplockComplete(IN PVOID Context, IN PIRP Irp)
/*++
Routine Description:
This routine is called by the oplock package when an oplock break has
completed, allowing an Irp to resume execution. Intentionally non-paged so
elevated-IRQL cancel completions do not fault. If Irp->IoStatus.Status is
STATUS_SUCCESS and any resumed non-paging read or write passes the kernel
byte-range lock check, the Irp is queued to the Fsp queue; otherwise it is
completed with the error or lock-conflict status.
Arguments:
Context - Pointer to the EventContext to be queued to the Fsp
Irp - I/O Request Packet.
Return Value:
None.
--*/
{
  if (Irp == NULL) {
    DOKAN_LOG("NULL Irp received");
    if (Context != NULL) {
      DokanFreeEventContext((PEVENT_CONTEXT)Context);
    }
    return;
  }
  PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
  BOOLEAN mdlAllocated = FALSE;
  if (Context != NULL) {
    PDRIVER_EVENT_CONTEXT driverEventContext =
        CONTAINING_RECORD(Context, DRIVER_EVENT_CONTEXT, EventContext);
    mdlAllocated =
        BooleanFlagOn(driverEventContext->RequestFlags, DOKAN_MDL_ALLOCATED);
  }

  REQUEST_CONTEXT requestContext;
  NTSTATUS status = DokanBuildRequestContext(
      irpSp->DeviceObject, Irp, /*IsTopLevelIrp=*/FALSE, &requestContext);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_("Failed to build request context for IRP=%p Status=%s", Irp,
               DokanGetNTSTATUSStr(status));
    DokanCompleteFailedOplockIrp(Context, Irp, irpSp->MajorFunction,
                                 mdlAllocated, status);
    return;
  }

  DOKAN_LOG_FINE_IRP((&requestContext),
                     "Oplock break completed FileObject=%p %s",
                     requestContext.IrpSp->FileObject,
                     DokanGetNTSTATUSStr(Irp->IoStatus.Status));

  //
  //  Check on the return value in the Irp.
  //
  if (Irp->IoStatus.Status != STATUS_SUCCESS) {
    DokanCompleteFailedOplockIrp(Context, Irp,
                                 requestContext.IrpSp->MajorFunction,
                                 mdlAllocated, Irp->IoStatus.Status);
    return;
  }

  status = DokanCheckResumedOplockIoLock(&requestContext, Irp,
                                         (const EVENT_CONTEXT *)Context);
  if (!NT_SUCCESS(status)) {
    DokanCompleteFailedOplockIrp(Context, Irp,
                                 requestContext.IrpSp->MajorFunction,
                                 mdlAllocated, status);
    return;
  }

  if (mdlAllocated) {
    requestContext.Flags |= DOKAN_MDL_ALLOCATED;
  }
  status = DokanRegisterPendingIrp(&requestContext, (PEVENT_CONTEXT)Context);
  if (status != STATUS_PENDING) {
    Irp->IoStatus.Information = 0;
    DokanCompleteIrpRequest(Irp, status);
  }
}

// Routine for kernel oplock functions to invoke if they are going to wait for
// e.g. an oplock break acknowledgement and return STATUS_PENDING. This enables
// us to mark the IRP pending without there being a race condition where it
// gets acted on by the acknowledging thread before we do this.
// do the right thing here with conservative impact.
VOID DokanPrePostIrp(IN PVOID Context, IN PIRP Irp)
{
  UNREFERENCED_PARAMETER(Context);
  PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
  REQUEST_CONTEXT requestContext;
  DokanBuildRequestContext(irpSp->DeviceObject, Irp, /*IsTopLevelIrp=*/FALSE,
                           &requestContext);
  DOKAN_LOG_FINE_IRP((&requestContext), "Mark Irp pending");
  DokanMarkIrpPending(Irp);
}

NTSTATUS
RegisterPendingIrpMain(__in PREQUEST_CONTEXT RequestContext,
                       __in_opt PEVENT_CONTEXT EventContext,
                       __in PIRP_LIST IrpList, __in ULONG CheckMount,
                       __in NTSTATUS CurrentStatus) {
  PIRP_ENTRY irpEntry;
  KIRQL oldIrql;

  if (RequestContext->Vcb && CheckMount &&
      IsUnmountPendingVcb(RequestContext->Vcb)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Device is not mounted");
    return STATUS_NO_SUCH_DEVICE;
  }

  // Allocate a record and save all the event context.
  irpEntry = DokanAllocateIrpEntry();

  if (NULL == irpEntry) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Can't allocate IRP_ENTRY");
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  RtlZeroMemory(irpEntry, sizeof(IRP_ENTRY));

  InitializeListHead(&irpEntry->ListEntry);

  irpEntry->SerialNumber = 0;
  irpEntry->RequestContext = *RequestContext;
  irpEntry->IrpList = IrpList;
  irpEntry->AsyncStatus = CurrentStatus;

  if (RequestContext->Dcb != NULL &&
      (RequestContext->IrpSp->MajorFunction == IRP_MJ_CREATE ||
       RequestContext->IrpSp->MajorFunction == IRP_MJ_CLEANUP ||
       DokanHasPendingPosixReplaceRename(RequestContext))) {
    irpEntry->CancelWorkItem = IoAllocateWorkItem(RequestContext->DeviceObject);
    if (irpEntry->CancelWorkItem == NULL) {
      DokanFreeIrpEntry(irpEntry);
      return STATUS_INSUFFICIENT_RESOURCES;
    }
    if (!ExAcquireRundownProtection(&RequestContext->Dcb->CancelWorkRundown)) {
      DokanFreeIrpEntry(irpEntry);
      return STATUS_NO_SUCH_DEVICE;
    }
    irpEntry->CancelRundownAcquired = TRUE;
  }

  // Dcb->IrpTimeout is immutable after DokanEventStart, so no lock is needed.
  ULONG irpTimeout = DOKAN_IRP_PENDING_TIMEOUT;
  if (RequestContext->Vcb) {
    irpTimeout = RequestContext->Dcb->IrpTimeout;
  }
  DokanUpdateTimeout(&irpEntry->TickCount, irpTimeout);

  ASSERT(KeGetCurrentIrql() <= DISPATCH_LEVEL);
  KeAcquireSpinLock(&IrpList->ListLock, &oldIrql);

  // Second unmount check with list lock acquired to ensure the device is
  // not being unmount. Once DokanEventRelease has set the unmount-pending flag
  // and canceled all IRPs, any IRP added to those list will never be completed
  // and canceled.
  if (RequestContext->Vcb && CheckMount &&
      IsUnmountPendingVcb(RequestContext->Vcb)) {
    KeReleaseSpinLock(&IrpList->ListLock, oldIrql);
    DokanFreeIrpEntry(irpEntry);
    return STATUS_NO_SUCH_DEVICE;
  }

  if (EventContext) {
    ULONG64 serialNumber =
        (ULONG64)InterlockedIncrement64(&RequestContext->Dcb->SerialNumber);
    if (serialNumber == 0) {
      serialNumber =
          (ULONG64)InterlockedIncrement64(&RequestContext->Dcb->SerialNumber);
    }
    EventContext->SerialNumber = serialNumber;
    irpEntry->SerialNumber = serialNumber;
  }

  // WDM Best Practice: Initialize IRP state and link structures BEFORE setting
  // the cancel routine, to ensure that if the cancel routine fires immediately,
  // it has valid pointers to work with (e.g., irpEntry).
  irpEntry->CancelRoutineFreeMemory = FALSE;
  RequestContext->Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_IRP_ENTRY] =
      irpEntry;

  if (RequestContext->IrpSp->MajorFunction == IRP_MJ_CREATE) {
    IoSetCancelRoutine(RequestContext->Irp, DokanCreateIrpCancelRoutine);
  } else {
    IoSetCancelRoutine(RequestContext->Irp, DokanIrpCancelRoutine);
  }

  // If the IRP was canceled just before or during our setup, try to back out
  // before calling DokanMarkIrpPending so returning STATUS_CANCELLED never
  // leaves SL_PENDING_RETURNED set (which triggers Driver Verifier 0xC9).
  if (RequestContext->Irp->Cancel) {
    if (IoSetCancelRoutine(RequestContext->Irp, NULL) != NULL) {
      // We successfully unregistered the cancel routine before the OS fired it.
      // We can safely abort the pending registration and return immediately.
      RequestContext->Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_IRP_ENTRY] = NULL;
      KeReleaseSpinLock(&IrpList->ListLock, oldIrql);
      DokanFreeIrpEntry(irpEntry);
      return STATUS_CANCELLED;
    }
    // If IoSetCancelRoutine returned NULL here, the OS has already taken the
    // cancel routine. Because we still hold IrpList->ListLock, the cancel
    // routine blocks on ListLock until we mark the IRP pending, insert it, and
    // release the lock.
  }

  DokanMarkIrpPending(RequestContext->Irp);
  InsertTailList(&IrpList->ListHead, &irpEntry->ListEntry);

  if (IrpList->EventEnabled) {
    KeSetEvent(&IrpList->NotEmpty, IO_NO_INCREMENT, FALSE);
  }

  KeReleaseSpinLock(&IrpList->ListLock, oldIrql);

  return STATUS_PENDING;
}

NTSTATUS
DokanRegisterPendingIrp(__in PREQUEST_CONTEXT RequestContext,
                        __in PEVENT_CONTEXT EventContext) {
  NTSTATUS status;
  DOKAN_INIT_LOGGER(logger, RequestContext->DeviceObject->DriverObject, 0);

  DOKAN_LOG_FINE_IRP(RequestContext, "Register the IRP pending");

  if (!RequestContext->Vcb) {
    DOKAN_LOG_FINE_IRP(RequestContext, "IdentifierType is not VCB");
    DokanFreeEventContext(EventContext);
    DokanFreeStagedIrpContext(RequestContext->Irp,
                              RequestContext->IrpSp->MajorFunction);
    DokanReleasePendingTruncateIfCounted(RequestContext);
    DokanFreeAllocatedMdl(RequestContext);
    return STATUS_INVALID_PARAMETER;
  }

  PDokanDCB dcb = RequestContext->Dcb;
  UCHAR removeLockTag = 0;
  BOOLEAN removeLockHeld = FALSE;

  // Verify the inline notification frame fits in a pull buffer before
  // registering the IRP as pending. Large IRP_MJ_WRITE requests pass their
  // fixed-size sizeof(EVENT_CONTEXT) stub here and stage the full payload in
  // DRIVER_CONTEXT_EVENT for FSCTL_EVENT_WRITE.
  if (EventContext->Length > EVENT_CONTEXT_MAX_SIZE) {
    InterlockedIncrement64((LONG64*)&RequestContext->Vcb->VolumeMetrics
                               .LargeIRPRegistrationCanceled);
    status = DokanLogError(&logger, STATUS_INVALID_PARAMETER,
                           L"Received a too large buffer to handle for Major "
                           L"IRP %xh, canceling it.",
                           RequestContext->IrpSp->MajorFunction);
  } else {
    // Pin Dcb->RemoveLock before RegisterPendingIrpMain drops
    // PendingIrp.ListLock: once queued, a racing cancel or unmount can complete
    // the IRP and close the last handle, so hold RemoveLock to keep
    // DokanEventRelease from advancing to VcbDismounted and deleting VCB/DCB
    // until DokanEventNotification and the trailing log return.
    NTSTATUS lockStatus = IoAcquireRemoveLock(&dcb->RemoveLock, &removeLockTag);
    if (!NT_SUCCESS(lockStatus)) {
      status = STATUS_NO_SUCH_DEVICE;
    } else {
      removeLockHeld = TRUE;
      status =
          RegisterPendingIrpMain(RequestContext, EventContext, &dcb->PendingIrp,
                                 /*CheckMount=*/TRUE,
                                 /*CurrentStatus=*/STATUS_SUCCESS);
    }
  }

  if (status == STATUS_PENDING) {
    DokanEventNotification(dcb, EventContext);
  } else {
    DokanFreeEventContext(EventContext);
    DokanFreeStagedIrpContext(RequestContext->Irp,
                              RequestContext->IrpSp->MajorFunction);
    DokanReleasePendingTruncateIfCounted(RequestContext);
    DokanFreeAllocatedMdl(RequestContext);
  }

  DOKAN_LOG_FINE_IRP(RequestContext, "Pending Registration: %s", DokanGetNTSTATUSStr(status));
  if (removeLockHeld) {
    IoReleaseRemoveLock(&dcb->RemoveLock, &removeLockTag);
  }
  return status;
}

VOID DokanRegisterPendingRetryIrp(__in PREQUEST_CONTEXT RequestContext,
                                  __in_opt PIRP_ENTRY FallbackCancelEntry) {
  if (!RequestContext->Vcb) {
    if (FallbackCancelEntry != NULL) {
      DokanFreeIrpEntry(FallbackCancelEntry);
    }
    RequestContext->Irp->IoStatus.Information = 0;
    DokanCompleteIrpRequest(RequestContext->Irp, STATUS_INVALID_DEVICE_REQUEST);
    return;
  }
  if (RequestContext->IrpSp->MajorFunction == IRP_MJ_CREATE) {
    // You can't just re-dispatch a create, since the part before the pending
    // retry has side-effects. DokanDispatchCreate uses this flag to identify
    // retries.
    PDokanCCB ccb = RequestContext->IrpSp->FileObject->FsContext2;
    ASSERT(ccb != NULL);
    DokanCCBFlagsSetBit(ccb, DOKAN_RETRY_CREATE);
    OplockDebugRecordFlag(ccb->Fcb, DOKAN_OPLOCK_DEBUG_CREATE_RETRY_QUEUED);
  }
  NTSTATUS status = RegisterPendingIrpMain(
      RequestContext, /*EventContext=*/NULL,
      &RequestContext->Dcb->PendingRetryIrp, /*CheckMount=*/TRUE,
      /*CurrentStatus=*/STATUS_SUCCESS);
  if (status == STATUS_PENDING) {
    if (FallbackCancelEntry != NULL) {
      DokanFreeIrpEntry(FallbackCancelEntry);
    }
  } else if (RequestContext->IrpSp->MajorFunction == IRP_MJ_CREATE &&
             FallbackCancelEntry != NULL) {
    // Never invoke DokanCancelCreateIrp inline here: our caller
    // DokanRetryCreateAfterOplockBreak runs under FsRtl oplock completion with
    // FCB locks held (or at elevated IRQL). Reuse FallbackCancelEntry so no
    // failure-time allocation is needed.
    DokanQueueAsyncCancelCreateIrp(RequestContext, FallbackCancelEntry, status);
  } else {
    if (FallbackCancelEntry != NULL) {
      DokanFreeIrpEntry(FallbackCancelEntry);
    }
    RequestContext->Irp->IoStatus.Information = 0;
    DokanCompleteIrpRequest(RequestContext->Irp, status);
  }
}

// Intentionally non-paged: FsRtl may invoke this routine at <= DISPATCH_LEVEL
// on cancellation, and on STATUS_SUCCESS it runs inline under the acknowledging
// or cleanup thread's FCB lock, so it must never acquire Fcb->MainResource or
// Vcb->Resource here.
VOID DokanRetryIrpAfterOplockBreak(__in PVOID Context, __in PIRP Irp) {
  if (Irp == NULL) {
    DOKAN_LOG("NULL Irp received");
    return;
  }

  PDEVICE_OBJECT deviceObject = (PDEVICE_OBJECT)Context;
  if (deviceObject == NULL) {
    DOKAN_LOG_("Missing DeviceObject for oplock retry IRP=%p", Irp);
    Irp->IoStatus.Information = 0;
    DokanCompleteIrpRequest(Irp, STATUS_INVALID_DEVICE_REQUEST);
    return;
  }

  REQUEST_CONTEXT requestContext;
  NTSTATUS status = DokanBuildRequestContext(
      deviceObject, Irp, /*IsTopLevelIrp=*/FALSE, &requestContext);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_("Failed to build request context for IRP=%p Status=%s", Irp,
               DokanGetNTSTATUSStr(status));
    Irp->IoStatus.Information = 0;
    DokanCompleteIrpRequest(Irp, status);
    return;
  }

  NTSTATUS completionStatus = Irp->IoStatus.Status;
  if (completionStatus == STATUS_SUCCESS) {
    DokanRegisterPendingRetryIrp(&requestContext, /*FallbackCancelEntry=*/NULL);
    return;
  }

  if (completionStatus == STATUS_PENDING) {
    completionStatus = STATUS_DRIVER_INTERNAL_ERROR;
  }
  Irp->IoStatus.Information = 0;
  DokanCompleteIrpRequest(Irp, completionStatus);
}

VOID DokanRegisterAsyncCreateFailure(__in PREQUEST_CONTEXT RequestContext,
                                     __in PIRP_ENTRY CancelEntry,
                                     __in NTSTATUS Status) {
  if (!RequestContext->Vcb) {
    DokanFreeIrpEntry(CancelEntry);
    RequestContext->Irp->IoStatus.Information = 0;
    DokanCompleteIrpRequest(
        RequestContext->Irp,
        NT_SUCCESS(Status) ? STATUS_INVALID_DEVICE_REQUEST : Status);
    return;
  }
  // Always defer DokanCancelCreateIrp to a PASSIVE_LEVEL system worker thread:
  // DokanRetryCreateAfterOplockBreak may run with FCB locks held or at
  // DISPATCH_LEVEL when an oplock-queued Create IRP is canceled.
  DokanQueueAsyncCancelCreateIrp(RequestContext, CancelEntry, Status);
}

#define DOKAN_DEFERRED_RENAME_LOCK_ATTEMPTS 8u

// Completes a POSIX node-replacing rename whose source, live target, or watched
// directory-index alias MainResource was contended on the IPC pull thread.
// Waits on the pinned contended FCB with NO Vcb->Resource held so batched or
// single-threaded FileStandardInformation (and failed-create) completions can
// make progress without deadlock.
static IO_WORKITEM_ROUTINE_EX DokanCompletePosixRenameWorkItem;
static VOID DokanCompletePosixRenameWorkItem(_In_ PVOID IoObject,
                                             _In_opt_ PVOID Context,
                                             _In_ PIO_WORKITEM IoWorkItem) {
  UNREFERENCED_PARAMETER(IoObject);
  IoFreeWorkItem(IoWorkItem);
  PIRP_ENTRY irpEntry = (PIRP_ENTRY)Context;
  if (irpEntry == NULL) {
    ASSERT(FALSE);
    return;
  }
  PREQUEST_CONTEXT reqCtx = &irpEntry->RequestContext;
  PDOKAN_GLOBAL dokanGlobal = DokanGetRequestGlobal(reqCtx);
  PDokanDCB dcb = reqCtx->Dcb;
  PDokanVCB vcb = reqCtx->Vcb;
  PDOKAN_PENDING_RENAME pending = (PDOKAN_PENDING_RENAME)ReadPointerAcquire(
      (PVOID const volatile *)&reqCtx->Irp->Tail.Overlay
          .DriverContext[DRIVER_CONTEXT_EVENT]);
  PDokanFCB contendedFcb = NULL;
  ULONG deferredSetFileFlags = 0;
  ULONG deferredSetFileOutcome = 0;
  if (pending != NULL) {
    contendedFcb = pending->ContendedFcb;
    pending->ContendedFcb = NULL;
    deferredSetFileFlags = pending->DeferredSetFileFlags;
    deferredSetFileOutcome = pending->DeferredSetFileOutcome;
  }

  FsRtlEnterFileSystem();
  for (ULONG attempt = 0;;) {
    if (dcb == NULL || ReadAcquire(&dcb->Condition) >= DcbDeletePending) {
      if (contendedFcb != NULL) {
        DokanUnpinFcb(vcb, contendedFcb);
        contendedFcb = NULL;
      }
      DokanCancelPendingIrp(reqCtx, STATUS_NO_SUCH_DEVICE);
      break;
    }
    if (contendedFcb != NULL) {
      DokanFCBLockRW(contendedFcb);
      DokanFCBUnlock(contendedFcb);
      DokanUnpinFcb(vcb, contendedFcb);
      contendedFcb = NULL;
      continue;
    }
    EVENT_INFORMATION synth = {0};
    synth.Status = STATUS_SUCCESS;
    synth.Operation.SetFile.Flags = deferredSetFileFlags;
    synth.Operation.SetFile.Outcome = deferredSetFileOutcome;
    const BOOLEAN forceNonDir =
        (BOOLEAN)(attempt >= DOKAN_DEFERRED_RENAME_LOCK_ATTEMPTS);
    ++attempt;
    BOOLEAN done = DokanTryCompleteSetInformation(reqCtx, &synth, forceNonDir,
                                                  &contendedFcb);
    if (!done && contendedFcb == NULL) {
      ASSERT(FALSE);
      DokanCompleteSetInformation(reqCtx, &synth);
      done = TRUE;
    }
    if (done) {
      NTSTATUS finalStatus = reqCtx->Irp->IoStatus.Status;
      if (finalStatus == STATUS_PENDING) {
        finalStatus = STATUS_DRIVER_INTERNAL_ERROR;
        reqCtx->Irp->IoStatus.Status = finalStatus;
        reqCtx->Irp->IoStatus.Information = 0;
      }
      DOKAN_LOG_END_MJ(reqCtx, finalStatus);
      break;
    }
  }
  FsRtlExitFileSystem();
  DokanFreeIrpEntry(irpEntry);
  DokanReleaseWorkItemRef(dokanGlobal);
}

// Returns TRUE if completion finished synchronously (caller frees IrpEntry), or
// FALSE if a contended POSIX node-replacing rename was deferred onto
// IrpEntry->CancelWorkItem (which now owns IrpEntry).
static BOOLEAN DokanDispatchSetInfoCompletion(
    __inout PIRP_ENTRY IrpEntry, __in PEVENT_INFORMATION EventInfo) {
  PREQUEST_CONTEXT reqCtx = &IrpEntry->RequestContext;
  if (IrpEntry->CancelWorkItem == NULL || EventInfo->Status != STATUS_SUCCESS ||
      !DokanHasPendingPosixReplaceRename(reqCtx)) {
    DokanCompleteSetInformation(reqCtx, EventInfo);
    return TRUE;
  }
  PDokanFCB contendedFcb = NULL;
  if (DokanTryCompleteSetInformation(reqCtx, EventInfo,
                                     /*ForceDetachNonDir=*/FALSE,
                                     &contendedFcb)) {
    return TRUE;
  }
  PDOKAN_PENDING_RENAME pending = (PDOKAN_PENDING_RENAME)ReadPointerAcquire(
      (PVOID const volatile *)&reqCtx->Irp->Tail.Overlay
          .DriverContext[DRIVER_CONTEXT_EVENT]);
  if (pending == NULL) {
    ASSERT(FALSE);
    if (contendedFcb != NULL) {
      DokanUnpinFcb(reqCtx->Vcb, contendedFcb);
    }
    DokanCompleteSetInformation(reqCtx, EventInfo);
    return TRUE;
  }
  pending->ContendedFcb = contendedFcb;
  pending->DeferredSetFileFlags = EventInfo->Operation.SetFile.Flags;
  pending->DeferredSetFileOutcome = EventInfo->Operation.SetFile.Outcome;
  IrpEntry->EventInfo = NULL;
  PIO_WORKITEM workItem = IrpEntry->CancelWorkItem;
  IrpEntry->CancelWorkItem = NULL;
  DokanQueueTrackedWorkItem(DokanGetRequestGlobal(reqCtx), workItem,
                            DokanCompletePosixRenameWorkItem, DelayedWorkQueue,
                            IrpEntry);
  return FALSE;
}

// Pops the next coalesced deferred write from Fcb->DeferredWriteList, or clears
// Fcb->DeferredWriteWorkerActive and returns NULL when the list is empty.
static _IRQL_requires_max_(DISPATCH_LEVEL) _IRQL_requires_same_ _Ret_maybenull_
    PIRP_ENTRY DokanPopNextDeferredWrite(__inout PDokanFCB Fcb) {
  KIRQL oldIrql;
  PIRP_ENTRY nextEntry = NULL;
  KeAcquireSpinLock(&Fcb->DeferredWriteLock, &oldIrql);
  if (IsListEmpty(&Fcb->DeferredWriteList)) {
    Fcb->DeferredWriteWorkerActive = FALSE;
  } else {
    PLIST_ENTRY link = RemoveHeadList(&Fcb->DeferredWriteList);
    nextEntry = CONTAINING_RECORD(link, IRP_ENTRY, ListEntry);
  }
  KeReleaseSpinLock(&Fcb->DeferredWriteLock, oldIrql);
  return nextEntry;
}

// Drains non-paging IRP_MJ_WRITE completions coalesced onto
// Fcb->DeferredWriteList (at most one active work item per contended FCB). Owns
// IoWorkItem and every popped IRP_ENTRY (whose DokanFreeIrpEntry releases
// Dcb->CancelWorkRundown after completion). Never reads IrpEntry->EventInfo
// (cleared to NULL before enqueueing).
static IO_WORKITEM_ROUTINE_EX DokanCompleteWriteWorkItem;
static VOID DokanCompleteWriteWorkItem(_In_ PVOID IoObject,
                                       _In_opt_ PVOID Context,
                                       _In_ PIO_WORKITEM IoWorkItem) {
  UNREFERENCED_PARAMETER(IoObject);
  IoFreeWorkItem(IoWorkItem);
  PDokanFCB fcb = (PDokanFCB)Context;
  if (fcb == NULL) {
    ASSERT(FALSE);
    return;
  }
  // At least one uncompleted IRP_ENTRY is queued before this work item starts,
  // keeping fcb, fcb->Vcb, and Dcb->CancelWorkRundown alive until that entry's
  // IRP is completed and freed. Cache dokanGlobal before completing any entry.
  PDOKAN_GLOBAL dokanGlobal =
      DokanGetDcbGlobal(fcb->Vcb != NULL ? fcb->Vcb->Dcb : NULL);
  PIRP_ENTRY irpEntry = DokanPopNextDeferredWrite(fcb);
  ASSERT(irpEntry != NULL);

  while (irpEntry != NULL) {
    PREQUEST_CONTEXT reqCtx = &irpEntry->RequestContext;
    FsRtlEnterFileSystem();
    // Preserve the backend's already-reported IoStatus even if unmount started
    // while queued: DokanEventRelease drains pending IRPs before waiting on
    // CancelWorkRundown (unblocking any MainResource RW holder waiting on user
    // mode) and cleans up change-notification waiters only afterward.
    DokanFinishDeferredWrite(reqCtx, &irpEntry->DeferredWriteResult);
    NTSTATUS finalStatus = reqCtx->Irp->IoStatus.Status;
    if (finalStatus == STATUS_PENDING) {
      finalStatus = STATUS_DRIVER_INTERNAL_ERROR;
      reqCtx->Irp->IoStatus.Status = finalStatus;
      reqCtx->Irp->IoStatus.Information = 0;
    }
    // Pop the next entry (or clear DeferredWriteWorkerActive) strictly before
    // completing and freeing irpEntry: irpEntry's uncompleted IRP keeps fcb
    // alive across this lock acquisition, and once nextEntry is NULL this
    // worker must never touch fcb again.
    PIRP_ENTRY nextEntry = DokanPopNextDeferredWrite(fcb);
    DOKAN_LOG_END_MJ(reqCtx, finalStatus);
    FsRtlExitFileSystem();

    DokanFreeIrpEntry(irpEntry);
    irpEntry = nextEntry;
  }

  DokanReleaseWorkItemRef(dokanGlobal);
}

// Enqueues IrpEntry onto Fcb->DeferredWriteList, starting a single tracked
// DokanCompleteWriteWorkItem on the FALSE -> TRUE transition of
// Fcb->DeferredWriteWorkerActive. Returns TRUE if the worker now owns IrpEntry
// (caller must not touch IrpEntry afterward), or FALSE on rundown or
// IoAllocateWorkItem failure (IrpEntry stays caller-owned with
// CancelRundownAcquired == FALSE).
static _IRQL_requires_max_(APC_LEVEL)
    _IRQL_requires_same_ _Check_return_ BOOLEAN DokanTryEnqueueDeferredWrite(
        __inout PDokanDCB Dcb, __in PDEVICE_OBJECT DeviceObject,
        __inout PDokanFCB Fcb, __inout PIRP_ENTRY IrpEntry,
        __in const DOKAN_DEFERRED_WRITE_RESULT *DeferredWrite) {
  if (!ExAcquireRundownProtection(&Dcb->CancelWorkRundown)) {
    return FALSE;
  }
  // Prepare IrpEntry before publishing it under DeferredWriteLock. The
  // FSCTL_EVENT_PROCESS_N_PULL input buffer is transient and may be
  // overwritten or freed once DokanCompleteIrp returns.
  IrpEntry->CancelRundownAcquired = TRUE;
  IrpEntry->DeferredWriteResult = *DeferredWrite;
  IrpEntry->EventInfo = NULL;

  KIRQL oldIrql;
  KeAcquireSpinLock(&Fcb->DeferredWriteLock, &oldIrql);
  if (Fcb->DeferredWriteWorkerActive) {
    InsertTailList(&Fcb->DeferredWriteList, &IrpEntry->ListEntry);
    KeReleaseSpinLock(&Fcb->DeferredWriteLock, oldIrql);
    return TRUE;
  }
  KeReleaseSpinLock(&Fcb->DeferredWriteLock, oldIrql);

  // Allocate outside the leaf spinlock; even on OOM, re-check under the lock so
  // this entry can still coalesce onto a worker started concurrently.
  PIO_WORKITEM workItem = IoAllocateWorkItem(DeviceObject);
  BOOLEAN coalesced = FALSE;
  BOOLEAN queueWorker = FALSE;
  KeAcquireSpinLock(&Fcb->DeferredWriteLock, &oldIrql);
  if (Fcb->DeferredWriteWorkerActive) {
    InsertTailList(&Fcb->DeferredWriteList, &IrpEntry->ListEntry);
    coalesced = TRUE;
  } else if (workItem != NULL) {
    InsertTailList(&Fcb->DeferredWriteList, &IrpEntry->ListEntry);
    Fcb->DeferredWriteWorkerActive = TRUE;
    queueWorker = TRUE;
  }
  KeReleaseSpinLock(&Fcb->DeferredWriteLock, oldIrql);

  if (queueWorker) {
    DokanQueueTrackedWorkItem(DokanGetDcbGlobal(Dcb), workItem,
                              DokanCompleteWriteWorkItem, DelayedWorkQueue,
                              Fcb);
    return TRUE;
  }
  if (workItem != NULL) {
    IoFreeWorkItem(workItem);
  }
  if (coalesced) {
    return TRUE;
  }
  IrpEntry->CancelRundownAcquired = FALSE;
  ExReleaseRundownProtection(&Dcb->CancelWorkRundown);
  return FALSE;
}

// Returns TRUE if write completion finished synchronously (caller completes the
// IRP and frees IrpEntry), or FALSE if a contended non-paging write was
// coalesced onto the FCB's tracked PASSIVE_LEVEL drain work item (which now
// owns IrpEntry and completes the IRP).
static _IRQL_requires_max_(APC_LEVEL) _Check_return_ BOOLEAN
    DokanDispatchWriteCompletion(__inout PIRP_ENTRY IrpEntry,
                                 __in const EVENT_INFORMATION *EventInfo) {
  PREQUEST_CONTEXT reqCtx = &IrpEntry->RequestContext;
  DOKAN_DEFERRED_WRITE_RESULT deferredWrite = {0};
  if (DokanTryCompleteWrite(reqCtx, EventInfo, &deferredWrite)) {
    return TRUE;
  }

  ASSERT(IrpEntry->CancelWorkItem == NULL);
  ASSERT(!IrpEntry->CancelRundownAcquired);
  PFILE_OBJECT fileObject = reqCtx->IrpSp->FileObject;
  const DokanCCB *ccb =
      fileObject != NULL ? (const DokanCCB *)fileObject->FsContext2 : NULL;
  PDokanFCB fcb = ccb != NULL ? ccb->Fcb : NULL;
  PDokanDCB dcb = reqCtx->Dcb;
  if (dcb != NULL && reqCtx->DeviceObject != NULL && fcb != NULL &&
      fcb->Vcb != NULL && fcb->Vcb->Dcb == dcb &&
      ReadAcquire(&dcb->Condition) < DcbDeletePending &&
      DokanTryEnqueueDeferredWrite(dcb, reqCtx->DeviceObject, fcb, IrpEntry,
                                   &deferredWrite)) {
    return FALSE;
  }

  // Fall back synchronously on teardown, rundown, or IoAllocateWorkItem OOM so
  // the uncontended write hot path avoids pre-allocating a work item per IRP.
  DokanFinishDeferredWrite(reqCtx, &deferredWrite);
  return TRUE;
}

_Static_assert(DOKAN_EVENT_INFO_HEADER_SIZE >= DOKAN_EVENT_CONTEXT_V3_0_SIZE,
               "In-place 0x21 rewrite requires reply header >= 128 bytes");
_Static_assert(FIELD_OFFSET(EVENT_CONTEXT, Operation.OrphanCreate) +
                       sizeof(ORPHAN_CREATE_CONTEXT) <=
                   DOKAN_EVENT_CONTEXT_V3_0_SIZE,
               "ORPHAN_CREATE_CONTEXT must fit in pinned v3.0 EVENT_CONTEXT");

static NTSTATUS OrphanCancelReason(__in NTSTATUS OrigStatus) {
  return (OrigStatus == STATUS_PENDING) ? STATUS_INVALID_PARAMETER
                                        : STATUS_CANCELLED;
}

// Marks a validated kernel-private SystemBuffer CREATE_REPLY frame in place for
// rewrite into a pinned 128-byte DOKAN_IRP_ORPHAN_CREATE (0x21) frame once all
// batch completions finish reading input frames. ValidateReplyBatch proves
// Reserved0 == 0 and Reserved[0..5] == 0 on entry, so callers cannot spoof this
// marker.
static VOID MaybeMarkOrphanCreateFrame(__inout PEVENT_INFORMATION EventInfo,
                                       __in NTSTATUS OrigStatus,
                                       __in NTSTATUS Reason,
                                       __inout PULONG OrphanCreateCount) {
  if ((EventInfo->Flags & DOKAN_EVENT_INFO_CREATE_REPLY) == 0u ||
      !NT_SUCCESS(OrigStatus)) {
    return;
  }
  ASSERT(EventInfo->Reserved0 == 0u);
  if (EventInfo->Reserved0 != 0u) {
    return;
  }
  EventInfo->Reserved0 = 1u;
  EventInfo->Reserved[0] = (ULONG64)(ULONG)Reason;
  ++(*OrphanCreateCount);
}

static BOOLEAN DokanDispatchCompletion(__in PDEVICE_OBJECT DeviceObject,
                                       __in PIRP_ENTRY irpEntry,
                                       __inout PEVENT_INFORMATION eventInfo,
                                       __inout PULONG OrphanCreateCount) {
  DOKAN_INIT_LOGGER(logger, DeviceObject->DriverObject, 0);
  DOKAN_LOG_BEGIN_MJ((&irpEntry->RequestContext));

  UCHAR majorFunction = irpEntry->RequestContext.IrpSp->MajorFunction;
  // Save raw Status before the STATUS_PENDING rewrite because
  // NT_SUCCESS(STATUS_PENDING) is TRUE and counts toward inline 0x21 emission.
  const NTSTATUS origStatus = eventInfo->Status;
  // User mode must never reply STATUS_PENDING: DOKAN_LOG_END_MJ skips
  // IoCompleteRequest when finalStatus == STATUS_PENDING, which would orphan
  // the detached IRP. Rewrite to STATUS_INVALID_PARAMETER for every IRP
  // (including IRP_MJ_CLEANUP so DokanCompleteCleanup does not treat a
  // malformed STATUS_PENDING reply as confirmed callback execution before
  // completing the outward IRP_MJ_CLEANUP with STATUS_SUCCESS).
  if (eventInfo->Status == STATUS_PENDING) {
    DokanLogError(&logger, /*Status=*/0,
                  L"DLL returned STATUS_PENDING for IRP of type %d. "
                  L"It should never return STATUS_PENDING for any IRP.",
                  majorFunction);
    eventInfo->Status = STATUS_INVALID_PARAMETER;
    eventInfo->BufferLength = 0;
    if (majorFunction == IRP_MJ_CREATE) {
      eventInfo->Operation.Create.Information = 0;
    }
  }

  ASSERT(!irpEntry->RequestContext.DoNotComplete);

  switch (irpEntry->RequestContext.IrpSp->MajorFunction) {
  case IRP_MJ_DIRECTORY_CONTROL:
    DokanCompleteDirectoryControl(&irpEntry->RequestContext, eventInfo);
    break;
  case IRP_MJ_READ:
    DokanCompleteRead(&irpEntry->RequestContext, eventInfo);
    break;
  case IRP_MJ_WRITE:
    if (!DokanDispatchWriteCompletion(irpEntry, eventInfo)) {
      return FALSE;
    }
    break;
  case IRP_MJ_QUERY_INFORMATION:
    DokanCompleteQueryInformation(&irpEntry->RequestContext, eventInfo);
    break;
  case IRP_MJ_QUERY_VOLUME_INFORMATION:
    DokanCompleteQueryVolumeInformation(&irpEntry->RequestContext, eventInfo);
    break;
  case IRP_MJ_CREATE:
    DokanCompleteCreate(&irpEntry->RequestContext, eventInfo);
    break;
  case IRP_MJ_CLEANUP:
    DokanCompleteCleanup(&irpEntry->RequestContext, eventInfo);
    break;
  case IRP_MJ_LOCK_CONTROL:
    DokanCompleteLock(&irpEntry->RequestContext, eventInfo);
    break;
  case IRP_MJ_SET_INFORMATION:
    if (!DokanDispatchSetInfoCompletion(irpEntry, eventInfo)) {
      return FALSE;
    }
    break;
  case IRP_MJ_FLUSH_BUFFERS:
    DokanCompleteFlush(&irpEntry->RequestContext, eventInfo);
    break;
  case IRP_MJ_QUERY_SECURITY:
    DokanCompleteQuerySecurity(&irpEntry->RequestContext, eventInfo);
    break;
  case IRP_MJ_SET_SECURITY:
    DokanCompleteSetSecurity(&irpEntry->RequestContext, eventInfo);
    break;
  }

  PDokanVCB vcb = irpEntry->RequestContext.Vcb;
  NTSTATUS finalStatus = irpEntry->RequestContext.Irp->IoStatus.Status;
  // Defensive invariant guard: never hand STATUS_PENDING to DOKAN_LOG_END_MJ
  // after a completion handler, even if a handler left IoStatus.Status unset.
  if (finalStatus == STATUS_PENDING) {
    DokanLogError(&logger, /*Status=*/0,
                  L"Completion handler left STATUS_PENDING for IRP of type %d.",
                  majorFunction);
    if (majorFunction == IRP_MJ_CLEANUP) {
      finalStatus = STATUS_SUCCESS;
    } else {
      finalStatus = STATUS_DRIVER_INTERNAL_ERROR;
    }
    irpEntry->RequestContext.Irp->IoStatus.Status = finalStatus;
    irpEntry->RequestContext.Irp->IoStatus.Information = 0;
  }

  DOKAN_LOG_END_MJ((&irpEntry->RequestContext), finalStatus);

  if (majorFunction == IRP_MJ_CREATE && !NT_SUCCESS(finalStatus)) {
    MaybeMarkOrphanCreateFrame(eventInfo, origStatus, finalStatus,
                               OrphanCreateCount);
    if (vcb != NULL) {
      DokanReleaseVcbOpenRef(vcb);
    }
  }
  return TRUE;
}

typedef struct _PENDING_IRP_SCAN {
  PLIST_ENTRY Cursor;
} PENDING_IRP_SCAN, *PPENDING_IRP_SCAN;

// PendingIrp.ListHead is ordered strictly ascending by monotonic non-zero
// 64-bit SerialNumber, so a single forward cursor matches a strictly increasing
// reply batch in O(frames + pending) time under PendingIrp.ListLock.
static VOID InitPendingIrpScanLocked(__in PLIST_ENTRY ListHead,
                                     __out PPENDING_IRP_SCAN Scan) {
  Scan->Cursor = ListHead->Flink;
}

static PIRP_ENTRY FindPendingIrpBySerialLocked(__in PLIST_ENTRY ListHead,
                                               __inout PPENDING_IRP_SCAN Scan,
                                               __in ULONG64 SerialNumber) {
  while (Scan->Cursor != ListHead) {
    PIRP_ENTRY candidate =
        CONTAINING_RECORD(Scan->Cursor, IRP_ENTRY, ListEntry);
    if (candidate->SerialNumber == SerialNumber) {
      return candidate;
    }
    if (candidate->SerialNumber > SerialNumber) {
      return NULL;
    }
    Scan->Cursor = Scan->Cursor->Flink;
  }
  return NULL;
}

typedef struct _DOKAN_REPLY_BATCH_LISTS {
  LIST_ENTRY PagingList;
  LIST_ENTRY LockFreeQueryList;
  LIST_ENTRY CompleteList;
  LIST_ENTRY ForceCancelList;
  LIST_ENTRY OrphanCommitList;
  LIST_ENTRY OrphanDiscardList;
  BOOLEAN HasSizePublishingQuery;
  ULONG OrphanCreateCount;
  ULONG64 LastSizeQuerySerial;
} DOKAN_REPLY_BATCH_LISTS, *PDOKAN_REPLY_BATCH_LISTS;

// Matches DokanConsumePendingRenameContext and dokan/setfile.c: only exact
// STATUS_SUCCESS commits a rename (non-zero NT_SUCCESS is rejected without
// mutating Vcb->FcbTable or FileNameTable).
static VOID DokanRouteOrphanPosixRenameLocked(
    __inout PDOKAN_PENDING_RENAME PendingRename, __in NTSTATUS ReplyStatus,
    __inout PDOKAN_REPLY_BATCH_LISTS Lists) {
  if (ReplyStatus == STATUS_SUCCESS) {
    InsertTailList(&Lists->OrphanCommitList, &PendingRename->ListEntry);
  } else {
    InsertTailList(&Lists->OrphanDiscardList, &PendingRename->ListEntry);
  }
}

static VOID DokanMatchOrphanPosixRenameLocked(
    __inout PDokanDCB Dcb, __in const EVENT_INFORMATION *EventInfo,
    __inout PDOKAN_REPLY_BATCH_LISTS Lists) {
  for (PLIST_ENTRY entry = Dcb->OrphanedPosixRenames.Flink;
       entry != &Dcb->OrphanedPosixRenames; entry = entry->Flink) {
    PDOKAN_PENDING_RENAME orphan =
        CONTAINING_RECORD(entry, DOKAN_PENDING_RENAME, ListEntry);
    if (orphan->SerialNumber == EventInfo->SerialNumber) {
      RemoveEntryList(entry);
      DokanRouteOrphanPosixRenameLocked(orphan, EventInfo->Status, Lists);
      return;
    }
  }
}

static VOID DokanReconcileCancelingPosixRenameLocked(
    __in PIRP_ENTRY IrpEntry, __in const EVENT_INFORMATION *EventInfo,
    __inout PDOKAN_REPLY_BATCH_LISTS Lists) {
  if (!DokanHasPendingPosixReplaceRename(&IrpEntry->RequestContext)) {
    return;
  }
  PIO_STACK_LOCATION irpSp = NULL;
  PDOKAN_PENDING_RENAME pending =
      DokanPopPendingRenameContext(IrpEntry->RequestContext.Irp, &irpSp);
  if (pending == NULL) {
    return;
  }
  if (EventInfo->Status == STATUS_SUCCESS) {
    if (irpSp != NULL) {
      (VOID) DokanLatchSourceRenameOutcomeUnknown(irpSp);
    }
    // Transfer CancelWorkItem and CancelRundownAcquired so DokanCompleteIrp can
    // dispatch the Vcb->Resource-acquiring target latch off the pull thread.
    // DokanIrpCancelRoutine completes inline once pending is popped.
    DokanTransferCancelWorkToPendingRenameLocked(IrpEntry, pending);
  }
  DokanRouteOrphanPosixRenameLocked(pending, EventInfo->Status, Lists);
}

// Returns TRUE for matched IRP_MJ_QUERY_INFORMATION replies whose completion
// and DokanCancelPendingIrp paths acquire no FCB/VCB ERESOURCE, so
// DokanCompleteIrp can drain them in LockFreeQueryList (strictly after
// PagingList, and before ForceCancelList and CompleteList) -- for example,
// FileStandardInformation issued by NtCreateSection -> FsRtlGetFileSize while
// holding Fcb->MainResource exclusively. Keeping PagingList separate ensures a
// synchronous non-paging post-operation callback from an upper filter cannot
// stall a later paging I/O reply in the same batch. FileStandardInformation and
// FileNetworkOpenInformation acquire only leaf Fcb->SizeLock (plus leaf
// g_DokanLogEntryList.Resource when driver log caching is enabled, matching
// paging I/O).
//
// Keep this an explicit allowlist of the user-mode-served query classes
// verified in DokanCompleteQueryInformation (sys/fileinfo.c). Never add
// FileAllInformation (which acquires Fcb->MainResource via DokanFCBLockRO) or
// any class whose completion or cancellation acquires an FCB/VCB ERESOURCE.
static BOOLEAN DokanIsLockFreeQueryInfoIrp(
    __in const IO_STACK_LOCATION *IrpSp) {
  if (IrpSp->MajorFunction != IRP_MJ_QUERY_INFORMATION) {
    return FALSE;
  }
  switch (IrpSp->Parameters.QueryFile.FileInformationClass) {
    case FileBasicInformation:
    case FileStandardInformation:
    case FileInternalInformation:
    case FileEaInformation:
    case FileStreamInformation:
    case FileNetworkOpenInformation:
    case FileAttributeTagInformation:
    case FileStandardLinkInformation:
    case FileIdInformation:
    case FileStatInformation:
    case FileStatLxInformation:
      return TRUE;
    default:
      return FALSE;
  }
}

static BOOLEAN DokanIsSizePublishingQueryReply(
    __in FILE_INFORMATION_CLASS InfoClass,
    __in const EVENT_INFORMATION *EventInfo) {
  if (EventInfo->Status != STATUS_SUCCESS) {
    return FALSE;
  }
  return (BOOLEAN)(InfoClass == FileStandardInformation ||
                   InfoClass == FileNetworkOpenInformation);
}

// Tracks the highest serial number of a promoted, successful query reply whose
// completion invokes DokanPublishQueryFileSizes (sys/fileinfo.c). Because
// CollectReplyBatchLocked walks frames in strictly increasing unsigned
// SerialNumber order, overwriting LastSizeQuerySerial records the batch
// maximum.
static VOID RecordSizePublishingQueryLocked(
    __in FILE_INFORMATION_CLASS InfoClass, __in ULONG64 SerialNumber,
    __in const EVENT_INFORMATION *EventInfo,
    __inout PDOKAN_REPLY_BATCH_LISTS Lists) {
  if (DokanIsSizePublishingQueryReply(InfoClass, EventInfo)) {
    ASSERT(!Lists->HasSizePublishingQuery ||
           SerialNumber > Lists->LastSizeQuerySerial);
    Lists->HasSizePublishingQuery = TRUE;
    Lists->LastSizeQuerySerial = SerialNumber;
  }
}

static VOID DetachMatchedIrpLocked(__in PIRP_ENTRY IrpEntry,
                                   __inout PEVENT_INFORMATION EventInfo,
                                   __inout PDOKAN_REPLY_BATCH_LISTS Lists) {
  const BOOLEAN hasCreateReply =
      (BOOLEAN)((EventInfo->Flags & DOKAN_EVENT_INFO_CREATE_REPLY) != 0u);
  RemoveEntryList(&IrpEntry->ListEntry);
  if (IrpEntry->RequestContext.Irp == NULL) {
    // This IRP is already canceled; just discard it.
    ASSERT(IrpEntry->CancelRoutineFreeMemory == FALSE);
    MaybeMarkOrphanCreateFrame(EventInfo, EventInfo->Status,
                               OrphanCancelReason(EventInfo->Status),
                               &Lists->OrphanCreateCount);
    DokanFreeIrpEntry(IrpEntry);
  } else if (IrpEntry->RequestContext.ForcedCanceled) {
    // DokanCreateIrpCancelRoutine already ran and set ForcedCanceled, expecting
    // the timeout thread to call DokanCancelCreateIrp. After unlinking from
    // PendingIrp.ListHead, defer cancellation off the pull thread here. Mark
    // EventInfo directly because ForceCancelList leaves IrpEntry->EventInfo
    // unset.
    MaybeMarkOrphanCreateFrame(EventInfo, EventInfo->Status,
                               OrphanCancelReason(EventInfo->Status),
                               &Lists->OrphanCreateCount);
    IrpEntry->RequestContext.Irp->Tail.Overlay
        .DriverContext[DRIVER_CONTEXT_IRP_ENTRY] = NULL;
    InsertTailList(&Lists->ForceCancelList, &IrpEntry->ListEntry);
  } else if (IoSetCancelRoutine(IrpEntry->RequestContext.Irp, NULL) == NULL) {
    // Cancellation is already in progress and will acquire ListLock next. For a
    // POSIX node-replacing rename, reconcile the real reply now because this
    // SerialNumber will not arrive again after the cancel routine runs.
    if (hasCreateReply) {
      MaybeMarkOrphanCreateFrame(EventInfo, EventInfo->Status,
                                 OrphanCancelReason(EventInfo->Status),
                                 &Lists->OrphanCreateCount);
    } else {
      DokanReconcileCancelingPosixRenameLocked(IrpEntry, EventInfo, Lists);
    }
    InitializeListHead(&IrpEntry->ListEntry);
    IrpEntry->CancelRoutineFreeMemory = TRUE;
  } else {
    // Clear DRIVER_CONTEXT_IRP_ENTRY so CancelRoutine cannot double-complete.
    IrpEntry->RequestContext.Irp->Tail.Overlay
        .DriverContext[DRIVER_CONTEXT_IRP_ENTRY] = NULL;
    IrpEntry->EventInfo = EventInfo;
    const IO_STACK_LOCATION *irpSp = IrpEntry->RequestContext.IrpSp;
    if (irpSp != NULL && DokanIsPagingIoIrp(IrpEntry)) {
      InsertTailList(&Lists->PagingList, &IrpEntry->ListEntry);
    } else if (irpSp != NULL && DokanIsLockFreeQueryInfoIrp(irpSp)) {
      InsertTailList(&Lists->LockFreeQueryList, &IrpEntry->ListEntry);
      RecordSizePublishingQueryLocked(
          irpSp->Parameters.QueryFile.FileInformationClass,
          IrpEntry->SerialNumber, EventInfo, Lists);
    } else {
      InsertTailList(&Lists->CompleteList, &IrpEntry->ListEntry);
    }
  }
}

typedef enum _DOKAN_REPLY_BATCH_ERROR {
  DokanReplyBatchErrorNone = 0,
  DokanReplyBatchErrorTruncated,
  DokanReplyBatchErrorInvalidSize,
  DokanReplyBatchErrorBatchDisabled,
  DokanReplyBatchErrorInvalidSerial,
  DokanReplyBatchErrorInvalidHeader,
  DokanReplyBatchErrorInvalidEntry,
  DokanReplyBatchErrorPayloadTooLarge,
  DokanReplyBatchErrorInvalidContext,
  DokanReplyBatchErrorCreateReplyMismatch,
} DOKAN_REPLY_BATCH_ERROR,
    *PDOKAN_REPLY_BATCH_ERROR;

static DOKAN_REPLY_BATCH_ERROR MapReplyStepError(
    __in DOKAN_CORE_REPLY_STEP_STATUS StepStatus) {
  switch (StepStatus) {
    case DokanCoreReplyStepTruncated:
      return DokanReplyBatchErrorTruncated;
    case DokanCoreReplyStepInvalidSize:
      return DokanReplyBatchErrorInvalidSize;
    case DokanCoreReplyStepBatchDisabled:
      return DokanReplyBatchErrorBatchDisabled;
    case DokanCoreReplyStepInvalidSerial:
      return DokanReplyBatchErrorInvalidSerial;
    default:
      return DokanReplyBatchErrorInvalidEntry;
  }
}

static VOID LogReplyBatchError(__in PDOKAN_LOGGER Logger,
                               __in DOKAN_REPLY_BATCH_ERROR BatchError) {
  switch (BatchError) {
    case DokanReplyBatchErrorNone:
      return;
    case DokanReplyBatchErrorTruncated:
      DokanLogError(Logger, STATUS_INVALID_PARAMETER,
                    L"Truncated EVENT_INFORMATION entry in batch.");
      return;
    case DokanReplyBatchErrorInvalidSize:
      DokanLogError(Logger, STATUS_INVALID_PARAMETER,
                    L"Invalid EVENT_INFORMATION Length in batch.");
      return;
    case DokanReplyBatchErrorBatchDisabled:
      DokanLogError(Logger, STATUS_INVALID_PARAMETER,
                    L"Unexpected batch reply with batching flagged off.");
      return;
    case DokanReplyBatchErrorInvalidSerial:
      DokanLogError(Logger, STATUS_INVALID_PARAMETER,
                    L"Reply batch has zero, duplicate, or unsorted serial "
                    L"number.");
      return;
    case DokanReplyBatchErrorInvalidHeader:
      DokanLogError(Logger, STATUS_INVALID_PARAMETER,
                    L"Invalid EVENT_INFORMATION flags or reserved fields.");
      return;
    case DokanReplyBatchErrorInvalidEntry:
      DokanLogError(Logger, STATUS_INVALID_PARAMETER,
                    L"Invalid EVENT_INFORMATION entry in batch.");
      return;
    case DokanReplyBatchErrorPayloadTooLarge:
      DokanLogError(
          Logger, STATUS_INVALID_PARAMETER,
          L"Full EVENT_INFORMATION size too large for passed-in buffer.");
      return;
    case DokanReplyBatchErrorInvalidContext:
      DokanLogError(Logger, STATUS_INVALID_PARAMETER,
                    L"Non-zero EVENT_INFORMATION.Context on non-create or "
                    L"failed create reply.");
      return;
    case DokanReplyBatchErrorCreateReplyMismatch:
      DokanLogError(Logger, STATUS_INVALID_PARAMETER,
                    L"DOKAN_EVENT_INFO_CREATE_REPLY does not match pending IRP "
                    L"major function.");
      return;
    default:
      ASSERT(FALSE);
      return;
  }
}

static VOID DokanQueueBadUsageRelease(__in PDOKAN_LOGGER Logger,
                                      __in PDokanDCB Dcb) {
  // This path should only run if there is a coding error in the caller.
  DokanLogInfo(Logger,
               L"Unmounting to avoid hanging requests due to incorrect usage.");
  // Defer off-thread because DokanDiskUserFsRequest holds Dcb->RemoveLock
  // across DokanCompleteIrp.
  DokanQueueDeferredRelease(Dcb);
}

// Validates framing, strictly increasing non-zero SerialNumber order, allowed
// Flags, trailing-frame PullEventTimeoutMs == 0, must-be-zero
// reserved/metadata fields, create-only Context, and unconditional inline
// BufferLength bounds for every frame in the kernel-private METHOD_BUFFERED
// SystemBuffer at PASSIVE_LEVEL before acquiring PendingIrp.ListLock or
// detaching any IRP. Writes the total frame count to *FrameCount and the count
// of CREATE_REPLY frames with NT_SUCCESS(raw Status) (including Context == 0
// and STATUS_PENDING) to *CreateSuccessCount.
static NTSTATUS ValidateReplyBatch(__in const DokanDCB *Dcb,
                                   __in const CHAR *Buffer,
                                   __in ULONG BufferLength,
                                   __in ULONG MinHeaderSize,
                                   __out PULONG FrameCount,
                                   __out PULONG CreateSuccessCount,
                                   __out PDOKAN_REPLY_BATCH_ERROR BatchError) {
  ULONG offset = 0;
  ULONG64 lastSerialNumber = 0;
  ULONG frameCount = 0;
  ULONG createSuccessCount = 0;
  *FrameCount = 0;
  *CreateSuccessCount = 0;
  *BatchError = DokanReplyBatchErrorNone;

  while (offset < BufferLength) {
    const ULONG remaining = BufferLength - offset;
    if (remaining < MinHeaderSize) {
      *BatchError = DokanReplyBatchErrorTruncated;
      return STATUS_INVALID_PARAMETER;
    }
    const EVENT_INFORMATION *eventInfo =
        (const EVENT_INFORMATION *)(Buffer + offset);
    uint32_t nextOffset = offset;
    const DOKAN_CORE_REPLY_STEP_STATUS stepStatus = DokanCoreStepReplyBatch(
        BufferLength, offset, MinHeaderSize, eventInfo->Length,
        eventInfo->SerialNumber, lastSerialNumber, Dcb->AllowIpcBatching != 0,
        /*allow_zero_sentinel=*/false, &nextOffset);
    if (stepStatus != DokanCoreReplyStepOk) {
      *BatchError = MapReplyStepError(stepStatus);
      return STATUS_INVALID_PARAMETER;
    }
    const BOOLEAN isFirstFrame = (BOOLEAN)(offset == 0);
    const ULONG validFlags = isFirstFrame ? DOKAN_EVENT_INFO_VALID_FLAGS
                                          : DOKAN_EVENT_INFO_CREATE_REPLY;
    if ((!isFirstFrame && eventInfo->PullEventTimeoutMs != 0) ||
        !DokanValidateEventInfoReserved(eventInfo, validFlags)) {
      *BatchError = DokanReplyBatchErrorInvalidHeader;
      return STATUS_INVALID_PARAMETER;
    }
    if (!DokanCoreValidateReplyPayload(eventInfo->Length, MinHeaderSize,
                                       eventInfo->BufferLength)) {
      *BatchError = DokanReplyBatchErrorPayloadTooLarge;
      return STATUS_INVALID_PARAMETER;
    }
    const BOOLEAN hasCreateReply =
        (BOOLEAN)((eventInfo->Flags & DOKAN_EVENT_INFO_CREATE_REPLY) != 0u);
    const BOOLEAN isSuccessCreateReply =
        (BOOLEAN)(hasCreateReply && NT_SUCCESS(eventInfo->Status));
    if (eventInfo->Context != 0 && !isSuccessCreateReply) {
      *BatchError = DokanReplyBatchErrorInvalidContext;
      return STATUS_INVALID_PARAMETER;
    }
    if (isSuccessCreateReply) {
      ++createSuccessCount;
    }
    ++frameCount;
    lastSerialNumber = eventInfo->SerialNumber;
    offset = nextOffset;
  }
  *FrameCount = frameCount;
  *CreateSuccessCount = createSuccessCount;
  return STATUS_SUCCESS;
}

// Returns TRUE when a matched pending IRP has a live Irp/IrpSp whose
// IRP_MJ_CREATE major function disagrees with DOKAN_EVENT_INFO_CREATE_REPLY.
// Caller must hold Dcb->PendingIrp.ListLock; both cancel routines acquire it
// before completing an IRP, so reading IrpSp->MajorFunction is safe at
// DISPATCH_LEVEL.
static BOOLEAN HasCreateReplyParityMismatch(
    __in const IRP_ENTRY *IrpEntry, __in const EVENT_INFORMATION *EventInfo) {
  const IO_STACK_LOCATION *irpSp = IrpEntry->RequestContext.IrpSp;
  if (IrpEntry->RequestContext.Irp == NULL || irpSp == NULL) {
    return FALSE;
  }
  const BOOLEAN isCreate = (BOOLEAN)(irpSp->MajorFunction == IRP_MJ_CREATE);
  const BOOLEAN hasCreateReply =
      (BOOLEAN)((EventInfo->Flags & DOKAN_EVENT_INFO_CREATE_REPLY) != 0u);
  return (BOOLEAN)(isCreate != hasCreateReply);
}

// Read-only CREATE_REPLY parity check under Dcb->PendingIrp.ListLock for
// multi-frame batches before CollectReplyBatchLocked detaches any IRP or marks
// any orphan frame.
static NTSTATUS ValidateReplyBatchParityLocked(
    __in PDokanDCB Dcb, __in const CHAR *Buffer, __in ULONG BufferLength,
    __in ULONG MinHeaderSize, __out PDOKAN_REPLY_BATCH_ERROR BatchError) {
  PLIST_ENTRY listHead = &Dcb->PendingIrp.ListHead;
  PENDING_IRP_SCAN scan;
  InitPendingIrpScanLocked(listHead, &scan);
  ULONG offset = 0;
  *BatchError = DokanReplyBatchErrorNone;

  while (offset < BufferLength) {
    const ULONG remaining = BufferLength - offset;
    if (remaining < MinHeaderSize) {
      ASSERT(FALSE);
      *BatchError = DokanReplyBatchErrorTruncated;
      return STATUS_INVALID_PARAMETER;
    }
    const EVENT_INFORMATION *eventInfo =
        (const EVENT_INFORMATION *)(Buffer + offset);
    uint32_t advance = 0u;
    if (!DokanCoreValidateReplyFrame(eventInfo->Length, MinHeaderSize,
                                     remaining, &advance)) {
      ASSERT(FALSE);
      *BatchError = DokanReplyBatchErrorInvalidSize;
      return STATUS_INVALID_PARAMETER;
    }
    const IRP_ENTRY *irpEntry =
        FindPendingIrpBySerialLocked(listHead, &scan, eventInfo->SerialNumber);
    if (irpEntry != NULL) {
      scan.Cursor = irpEntry->ListEntry.Flink;
      if (HasCreateReplyParityMismatch(irpEntry, eventInfo)) {
        *BatchError = DokanReplyBatchErrorCreateReplyMismatch;
        return STATUS_INVALID_PARAMETER;
      }
    }
    offset += (ULONG)advance;
  }
  return STATUS_SUCCESS;
}

// Caller must have validated the kernel-private METHOD_BUFFERED reply batch via
// ValidateReplyBatch before acquiring Dcb->PendingIrp.ListLock, and must run
// ValidateReplyBatchParityLocked first for multi-frame batches. Single-frame
// batches check CREATE_REPLY parity inline before detaching so
// PendingIrp.ListHead is scanned only once.
static NTSTATUS CollectReplyBatchLocked(
    __in PDokanDCB Dcb, __in PCHAR Buffer, __in ULONG BufferLength,
    __in ULONG MinHeaderSize, __inout PDOKAN_REPLY_BATCH_LISTS Lists,
    __out PBOOLEAN BadUsageByCaller,
    __out PDOKAN_REPLY_BATCH_ERROR BatchError) {
  PLIST_ENTRY listHead = &Dcb->PendingIrp.ListHead;
  PENDING_IRP_SCAN scan;
  InitPendingIrpScanLocked(listHead, &scan);
  ULONG offset = 0;
  *BadUsageByCaller = FALSE;
  *BatchError = DokanReplyBatchErrorNone;

  while (offset < BufferLength) {
    const ULONG remaining = BufferLength - offset;
    if (remaining < MinHeaderSize) {
      ASSERT(FALSE);
      *BadUsageByCaller = TRUE;
      *BatchError = DokanReplyBatchErrorTruncated;
      return STATUS_INVALID_PARAMETER;
    }
    PEVENT_INFORMATION eventInfo = (PEVENT_INFORMATION)(Buffer + offset);
    uint32_t advance = 0u;
    if (!DokanCoreValidateReplyFrame(eventInfo->Length, MinHeaderSize,
                                     remaining, &advance)) {
      ASSERT(FALSE);
      *BadUsageByCaller = TRUE;
      *BatchError = DokanReplyBatchErrorInvalidSize;
      return STATUS_INVALID_PARAMETER;
    }

    PIRP_ENTRY irpEntry =
        FindPendingIrpBySerialLocked(listHead, &scan, eventInfo->SerialNumber);
    if (irpEntry != NULL) {
      if (HasCreateReplyParityMismatch(irpEntry, eventInfo)) {
        // Multi-frame batches already passed ValidateReplyBatchParityLocked, so
        // this fires only on the single-frame fast path before any detach/mark.
        ASSERT(offset == 0u);
        *BadUsageByCaller = TRUE;
        *BatchError = DokanReplyBatchErrorCreateReplyMismatch;
        return STATUS_INVALID_PARAMETER;
      }
      scan.Cursor = irpEntry->ListEntry.Flink;
      DetachMatchedIrpLocked(irpEntry, eventInfo, Lists);
    } else if ((eventInfo->Flags & DOKAN_EVENT_INFO_CREATE_REPLY) != 0u) {
      MaybeMarkOrphanCreateFrame(eventInfo, eventInfo->Status,
                                 OrphanCancelReason(eventInfo->Status),
                                 &Lists->OrphanCreateCount);
    } else if (!IsListEmpty(&Dcb->OrphanedPosixRenames)) {
      DokanMatchOrphanPosixRenameLocked(Dcb, eventInfo, Lists);
    }
    offset += (ULONG)advance;
  }
  return STATUS_SUCCESS;
}

static VOID DrainLockFreeReplyList(__in PREQUEST_CONTEXT RequestContext,
                                   __inout PLIST_ENTRY ListHead,
                                   __inout PULONG OrphanCreateCount,
                                   __inout PNTSTATUS Result) {
  while (!IsListEmpty(ListHead)) {
    PLIST_ENTRY entry = RemoveHeadList(ListHead);
    PIRP_ENTRY irpEntry = CONTAINING_RECORD(entry, IRP_ENTRY, ListEntry);
    if (ReadAcquire(&RequestContext->Dcb->Condition) >= DcbDeletePending) {
      DOKAN_LOG_FINE_IRP(RequestContext, "Volume is not mounted second check");
      DokanCancelPendingIrp(&irpEntry->RequestContext, STATUS_NO_SUCH_DEVICE);
      DokanFreeIrpEntry(irpEntry);
      *Result = STATUS_NO_SUCH_DEVICE;
    } else if (DokanDispatchCompletion(RequestContext->DeviceObject, irpEntry,
                                       irpEntry->EventInfo,
                                       OrphanCreateCount)) {
      DokanFreeIrpEntry(irpEntry);
    }
  }
}

static VOID DrainCompleteReplyList(__in PREQUEST_CONTEXT RequestContext,
                                   __inout PLIST_ENTRY ListHead,
                                   __inout PULONG OrphanCreateCount,
                                   __inout PNTSTATUS Result) {
  while (!IsListEmpty(ListHead)) {
    PLIST_ENTRY entry = RemoveHeadList(ListHead);
    PIRP_ENTRY irpEntry = CONTAINING_RECORD(entry, IRP_ENTRY, ListEntry);
    if (ReadAcquire(&RequestContext->Dcb->Condition) >= DcbDeletePending) {
      DOKAN_LOG_FINE_IRP(RequestContext, "Volume is not mounted second check");
      // These IRPs were already removed from PendingIrp with their cancel
      // routines cleared; ReleasePendingIrp cannot see them, so unwind and
      // cancel every entry (deferring CREATE/CLEANUP/POSIX-rename off-thread)
      // before returning.
      DokanQueueAsyncCancelPendingIrp(irpEntry, STATUS_NO_SUCH_DEVICE);
      *Result = STATUS_NO_SUCH_DEVICE;
    } else if (DokanDispatchCompletion(RequestContext->DeviceObject, irpEntry,
                                       irpEntry->EventInfo,
                                       OrphanCreateCount)) {
      DokanFreeIrpEntry(irpEntry);
    }
  }
}

// Rewrites marked orphan CREATE_REPLY frames in place into contiguous pinned
// 128-byte DOKAN_IRP_ORPHAN_CREATE (0x21) EVENT_CONTEXT frames at the start of
// the METHOD_BUFFERED SystemBuffer with zero pool allocations. Every input
// frame advances by >= 128 bytes (via 8-byte-aligned
// DokanCoreValidateReplyFrame), so for frame i and written count k <= i,
// (k + 1) * 128 <= offset_i + 128 <= nextOffset.
static ULONG RewriteOrphanCreateFramesInPlace(
    __in ULONG MountId, _Inout_updates_bytes_(BufferLength) PCHAR Buffer,
    __in ULONG BufferLength, __in ULONG OutputBufferLength,
    __in ULONG MinHeaderSize, __in ULONG ExpectedCount) {
  const ULONG frameSize = DOKAN_EVENT_CONTEXT_V3_0_SIZE;
  const ULONG maxByInput = BufferLength / frameSize;
  const ULONG maxByOutput = OutputBufferLength / frameSize;
  const ULONG maxFrames = (maxByInput < maxByOutput) ? maxByInput : maxByOutput;
  ULONG offset = 0;
  ULONG written = 0;

  while (offset < BufferLength && written < ExpectedCount) {
    const ULONG remaining = BufferLength - offset;
    if (remaining < MinHeaderSize) {
      ASSERT(FALSE);
      break;
    }
    const EVENT_INFORMATION *src = (const EVENT_INFORMATION *)(Buffer + offset);
    uint32_t advance = 0u;
    if (!DokanCoreValidateReplyFrame(src->Length, MinHeaderSize, remaining,
                                     &advance)) {
      ASSERT(FALSE);
      break;
    }
    const ULONG nextOffset = offset + (ULONG)advance;
    const BOOLEAN isOrphan = (BOOLEAN)(src->Reserved0 != 0u);
    const ULONG64 origSerial = src->SerialNumber;
    const ULONG64 origContext = src->Context;
    const NTSTATUS reason = (NTSTATUS)(ULONG)src->Reserved[0];
    offset = nextOffset;
    if (!isOrphan) {
      continue;
    }
    if (written >= maxFrames || (written + 1u) * frameSize > nextOffset) {
      ASSERT(FALSE);
      break;
    }
    PEVENT_CONTEXT dst = (PEVENT_CONTEXT)(Buffer + written * frameSize);
    RtlZeroMemory(dst, frameSize);
    dst->Length = frameSize;
    dst->MountId = MountId;
    dst->SerialNumber = 0;
    dst->MajorFunction = DOKAN_IRP_ORPHAN_CREATE;
    dst->HeaderSize = (USHORT)frameSize;
    dst->Context = origContext;
    dst->Operation.OrphanCreate.OriginalSerialNumber = origSerial;
    dst->Operation.OrphanCreate.Reason = reason;
    dst->Operation.OrphanCreate.Reserved0 = 0;
    ++written;
  }
  ASSERT(written == ExpectedCount);
  return written * frameSize;
}

#define DOKAN_SIZE_BARRIER_STACK_SLOTS 32u
#define DOKAN_SIZE_BARRIER_STACK_MAX (DOKAN_SIZE_BARRIER_STACK_SLOTS / 2u)
// 512K slots * 24 bytes = 12 MiB cap for the grown size-barrier hash table.
#define DOKAN_SIZE_BARRIER_MAX_CAPACITY (1u << 19)
// Each reply frame in a ULONG-sized InputBufferLength occupies at least
// DOKAN_EVENT_INFO_HEADER_SIZE (128) bytes, so a single batch can release at
// most UINT32_MAX / 128 reservations. Bits 30 and 31 of OverwriteState record
// earlier successful IRP_MJ_CREATE transitions in the same batch that mark an
// FCB as a live regular file or set DOKAN_FILE_DIRECTORY (sys/create.c).
#define DOKAN_SIZE_BARRIER_RELEASE_MASK 0x3FFFFFFFu
#define DOKAN_SIZE_BARRIER_FILE_FLAG 0x40000000u
#define DOKAN_SIZE_BARRIER_DIR_FLAG 0x80000000u
_Static_assert((UINT32_MAX / DOKAN_EVENT_INFO_HEADER_SIZE) <=
                   DOKAN_SIZE_BARRIER_RELEASE_MASK,
               "Release counter must cover the maximum frames in one batch");

#define DOKAN_SIZE_EFFECT_NONE 0u
#define DOKAN_SIZE_EFFECT_RELEASE_OVERWRITE 1u
#define DOKAN_SIZE_EFFECT_MARK_DIR 2u
#define DOKAN_SIZE_EFFECT_BARRIER 4u
#define DOKAN_SIZE_EFFECT_MARK_FILE 8u

typedef struct _DOKAN_SIZE_BARRIER_SLOT {
  const DokanFCB *Fcb;
  // 0 means no SizeEpoch-bumping barrier seen yet (valid batch serials are
  // strictly non-zero per DokanCoreStepReplyBatch).
  ULONG64 MinSerial;
  ULONG OverwriteState;
} DOKAN_SIZE_BARRIER_SLOT, *PDOKAN_SIZE_BARRIER_SLOT;

_Static_assert(sizeof(DOKAN_SIZE_BARRIER_SLOT) == 24u,
               "DOKAN_SIZE_BARRIER_SLOT must stay 24 bytes on 64-bit targets");

static const DokanCCB *DokanGetIrpEntryCcb(__in const IRP_ENTRY *IrpEntry) {
  const IO_STACK_LOCATION *irpSp = IrpEntry->RequestContext.IrpSp;
  const FILE_OBJECT *fileObject = irpSp != NULL ? irpSp->FileObject : NULL;
  return fileObject != NULL ? (const DokanCCB *)fileObject->FsContext2 : NULL;
}

// Mirrors DokanCompleteQueryInformation / DokanCompleteFileAllInformation /
// DokanPublishQueryFileSizes (sys/fileinfo.c) to detect an earlier
// FileAllInformation reply that will change cached sizes and bump SizeEpoch
// (for example, [FileAll_A(4096), W_A(8192), Q_A(8192)] when cached FileSize is
// 16384, or [FileAll_A(1024), W_A(2048), Q_A(2048)] on the initial 4096
// placeholder). Caller has already verified non-NULL Irp, IrpSp, EventInfo, and
// Status == STATUS_SUCCESS.
static BOOLEAN DokanFileAllReplyMayBumpSizeEpoch(__in const IRP_ENTRY *IrpEntry,
                                                 __in const DokanFCB *Fcb) {
  const IRP *irp = IrpEntry->RequestContext.Irp;
  const IO_STACK_LOCATION *irpSp = IrpEntry->RequestContext.IrpSp;
  const EVENT_INFORMATION *eventInfo = IrpEntry->EventInfo;
  const ULONG headerBytes =
      (ULONG)FIELD_OFFSET(FILE_ALL_INFORMATION, NameInformation.FileName);
  if (irpSp->Parameters.QueryFile.FileInformationClass != FileAllInformation ||
      irp->AssociatedIrp.SystemBuffer == NULL ||
      irpSp->Parameters.QueryFile.Length < eventInfo->BufferLength ||
      eventInfo->BufferLength < headerBytes) {
    return FALSE;
  }
  if (IrpEntry->RequestContext.QuerySizeEpoch != DokanReadFcbSizeEpoch(Fcb)) {
    return FALSE;
  }
  // ValidateReplyBatch already verified BufferLength fits within
  // Length - FIELD_OFFSET(EVENT_INFORMATION, Buffer).
  FILE_STANDARD_INFORMATION stdInfo;
  const UCHAR *replyPayload =
      (const UCHAR *)eventInfo + FIELD_OFFSET(EVENT_INFORMATION, Buffer);
  RtlCopyMemory(
      &stdInfo,
      replyPayload + FIELD_OFFSET(FILE_ALL_INFORMATION, StandardInformation),
      sizeof(stdInfo));
  if (stdInfo.AllocationSize.QuadPart < 0 || stdInfo.EndOfFile.QuadPart < 0) {
    return FALSE;
  }
  const LONG64 cachedAlloc =
      ReadAcquire64(&Fcb->AdvancedFCBHeader.AllocationSize.QuadPart);
  return (BOOLEAN)(cachedAlloc != stdInfo.AllocationSize.QuadPart ||
                   DokanReadFcbFileSize(Fcb) != stdInfo.EndOfFile.QuadPart);
}

// Returns TRUE when a DOKAN_CREATE_REPLY_HAS_SIZES reply carries an EndOfFile
// or (EOF-clamped) AllocationSize differing from the cached FCB values on a
// non-directory open. Caller must already have validated Flags, Reserved0,
// EndOfFile, and AllocationSize via DokanCoreValidateCreateReplyFlags with
// is_success == true. Conservatively marks a size-epoch barrier whether or not
// DokanCompleteCreate applies the reported sizes; keep in sync with
// DokanCompleteCreate and DokanHandleCreateCompletionMetadataAndNotify
// (sys/create.c).
static BOOLEAN DokanCreateReplyHasSizeChange(
    __in const EVENT_INFORMATION *EventInfo, __in const DokanFCB *Fcb) {
  if ((EventInfo->Operation.Create.Flags & DOKAN_CREATE_REPLY_HAS_SIZES) ==
      0u) {
    return FALSE;
  }
  const LONG64 endOfFile = EventInfo->Operation.Create.EndOfFile.QuadPart;
  const LONG64 allocSize = EventInfo->Operation.Create.AllocationSize.QuadPart;
  const LONG64 clampedAlloc = allocSize < endOfFile ? endOfFile : allocSize;
  return (BOOLEAN)(DokanReadFcbFileSize(Fcb) != endOfFile ||
                   DokanReadFcbAllocationSize(Fcb) != clampedAlloc);
}

// Reads Fcb's live open-handle and section indicators without holding
// Fcb->MainResource. Callers must invoke this before
// DokanFCBFlagsIsSet(Fcb, DOKAN_FILE_DIRECTORY): DokanFinalizeSuccessfulCreate
// sets DOKAN_FILE_DIRECTORY before incrementing UncleanCount (both with
// interlocked barriers), so reading UncleanCount first avoids treating a
// concurrently completing directory create as a known regular file.
static BOOLEAN DokanFcbHasLiveOpenOrSection(__in const DokanFCB *Fcb) {
  return (BOOLEAN)(ReadAcquire((LONG const volatile *)&Fcb->UncleanCount) > 0 ||
                   ReadPointerAcquire(
                       (PVOID const volatile *)&Fcb->SectionObjectPointers
                           .DataSectionObject) != NULL ||
                   ReadPointerAcquire(
                       (PVOID const volatile *)&Fcb->SectionObjectPointers
                           .ImageSectionObject) != NULL);
}

// Mirrors the status, Information, Flags/Reserved0/sizes, and SeAssignSecurity
// checks that DokanCompleteCreate executes before directory-flag validation.
static BOOLEAN DokanValidateCreateReplyForSizeEffect(
    __in const IO_STACK_LOCATION *IrpSp,
    __in const EVENT_INFORMATION *EventInfo, __in const DokanCCB *Ccb,
    __in ULONG OrigDisposition, __in BOOLEAN OpenTargetDir,
    __out ULONG *EffectiveDispositionOut, __out uint64_t *NormalizedInfoOut) {
  *EffectiveDispositionOut = OrigDisposition;
  *NormalizedInfoOut = 0u;
  const BOOLEAN isReadOnly =
      (BOOLEAN)(IrpSp->DeviceObject != NULL &&
                IS_DEVICE_READ_ONLY(IrpSp->DeviceObject) != 0);
  uint32_t normalizedStatus = 0u;
  uint64_t normalizedInfo = 0u;
  if (!DokanCoreNormalizeCreateReply(
          (uint32_t)EventInfo->Status,
          (uint64_t)EventInfo->Operation.Create.Information,
          isReadOnly != FALSE, OrigDisposition, OpenTargetDir != FALSE,
          &normalizedStatus, &normalizedInfo) ||
      normalizedStatus != DOKAN_CORE_STATUS_SUCCESS) {
    return FALSE;
  }
  if (!DokanCoreValidateCreateReplyFlags(
          (uint32_t)EventInfo->Operation.Create.Flags,
          (uint32_t)EventInfo->Operation.Create.Reserved0, /*is_success=*/true,
          (int64_t)EventInfo->Operation.Create.EndOfFile.QuadPart,
          (int64_t)EventInfo->Operation.Create.AllocationSize.QuadPart)) {
    return FALSE;
  }
  // DokanCompleteCreate rejects FILE_CREATED replies when SeAssignSecurity
  // failed at dispatch (Ccb->SdAssignFailed is written before
  // DokanRegisterPendingIrp and stays immutable while the IRP is pending).
  if (Ccb->SdAssignFailed && normalizedInfo == FILE_CREATED) {
    return FALSE;
  }
  *EffectiveDispositionOut =
      (DokanCoreEffectiveCreateOptions(
           isReadOnly != FALSE, (uint32_t)IrpSp->Parameters.Create.Options,
           OpenTargetDir != FALSE) >>
       24u) &
      0xFFu;
  *NormalizedInfoOut = normalizedInfo;
  return TRUE;
}

// Returns TRUE only when DokanValidateAndApplyCreateReplyAccess (sys/create.c)
// is guaranteed to return STATUS_SUCCESS without invoking privilege or
// share-access reconciliation. Used to gate 0 -> 1 DOKAN_SIZE_EFFECT_MARK_DIR
// so a directory reply later rejected on access checks cannot suppress a
// subsequent overwrite or size-change barrier in the same batch. Called from
// DokanSuppressOvertakingSizeQueries after PendingIrp.ListLock is released
// (<= APC_LEVEL), so reading paged ACCESS_STATE is safe. Keep in sync with
// DokanValidateAndApplyCreateReplyAccess.
static BOOLEAN DokanCreateReplyCannotFailAccess(
    __in const IO_STACK_LOCATION *IrpSp,
    __in const EVENT_INFORMATION *EventInfo) {
  const IO_SECURITY_CONTEXT *secCtx = IrpSp->Parameters.Create.SecurityContext;
  if (secCtx == NULL || BooleanFlagOn(EventInfo->Operation.Create.Flags,
                                      DOKAN_CREATE_REPLY_HAS_GRANTED_ACCESS)) {
    return FALSE;
  }
  const ACCESS_STATE *accessState = secCtx->AccessState;
  const ACCESS_MASK remaining = (accessState != NULL)
                                    ? accessState->RemainingDesiredAccess
                                    : secCtx->DesiredAccess;
  const ACCESS_MASK prev =
      (accessState != NULL) ? accessState->PreviouslyGrantedAccess : 0u;
  // RtlMapGenericMask with IoGetFileObjectGenericMapping() maps only GENERIC_*
  // bits to FILE_GENERIC_* and never sets or clears MAXIMUM_ALLOWED.
  return (BOOLEAN)(DokanCoreValidateCreateGrantedAccess(
                       /*has_granted_access=*/false,
                       (uint32_t)EventInfo->Operation.Create.GrantedAccess,
                       (uint32_t)remaining, (uint32_t)prev,
                       /*require_on_max_allowed=*/true) ==
                   DOKAN_CORE_STATUS_SUCCESS);
}

// Mirrors DokanCompleteCreate, DokanCoreNormalizeCreateReply,
// DokanCoreValidateCreateReplyFlags, DokanCoreValidateCreateReplyDirectory,
// DokanValidateAndApplyCreateReplyAccess (conservatively for MARK_DIR; rejected
// non-directory replies may still emit a conservative BARRIER or MARK_FILE),
// DokanFinalizeSuccessfulCreate, and
// DokanHandleCreateCompletionMetadataAndNotify (sys/create.c,
// sys/core/create_rules.c); keep in sync with those functions. Only exact
// STATUS_SUCCESS with a disposition-valid Operation.Create.Information survives
// DokanCoreNormalizeCreateReply as NT_SUCCESS. Reading
// Ccb->PendingOverwriteCounted is race-free here because the IRP is detached
// from PendingIrp with its cancel routine cleared and !ForcedCanceled, so only
// our subsequent DokanCompleteCreate call can clear it.
static ULONG DokanClassifyCreateSizeEffect(
    __in const IO_STACK_LOCATION *IrpSp,
    __in const EVENT_INFORMATION *EventInfo, __in const DokanCCB *Ccb,
    __in const DokanFCB *Fcb, __in ULONG OverwriteState) {
  const ULONG releaseFlag = Ccb->PendingOverwriteCounted
                                ? DOKAN_SIZE_EFFECT_RELEASE_OVERWRITE
                                : DOKAN_SIZE_EFFECT_NONE;
  if (EventInfo->Status != STATUS_SUCCESS) {
    return releaseFlag;
  }
  const ULONG options = IrpSp->Parameters.Create.Options;
  const ULONG origDisposition = (options >> 24) & 0xFFu;
  const BOOLEAN openTargetDir =
      BooleanFlagOn(IrpSp->Flags, SL_OPEN_TARGET_DIRECTORY);
  ULONG effectiveDisposition = origDisposition;
  uint64_t normalizedInfo = 0u;
  if (!DokanValidateCreateReplyForSizeEffect(
          IrpSp, EventInfo, Ccb, origDisposition, openTargetDir,
          &effectiveDisposition, &normalizedInfo)) {
    return releaseFlag;
  }
  const BOOLEAN markedFile =
      (BOOLEAN)((OverwriteState & DOKAN_SIZE_BARRIER_FILE_FLAG) != 0);
  const BOOLEAN hasLiveFileState =
      (BOOLEAN)(markedFile || DokanFcbHasLiveOpenOrSection(Fcb));
  const BOOLEAN wasDir =
      (BOOLEAN)((OverwriteState & DOKAN_SIZE_BARRIER_DIR_FLAG) != 0 ||
                DokanFCBFlagsIsSet(Fcb, DOKAN_FILE_DIRECTORY) != 0);
  const BOOLEAN knownFile = (BOOLEAN)(!wasDir && hasLiveFileState);
  const BOOLEAN replyIsDir = BooleanFlagOn(EventInfo->Operation.Create.Flags,
                                           DOKAN_CREATE_REPLY_DIRECTORY);
  if (!DokanCoreValidateCreateReplyDirectory(
          (uint32_t)options, (uint32_t)effectiveDisposition,
          openTargetDir != FALSE, wasDir != FALSE, knownFile != FALSE,
          replyIsDir != FALSE)) {
    return releaseFlag;
  }
  // DokanCoreValidateCreateReplyDirectory guarantees replyIsDir is TRUE
  // whenever wasDir, FILE_DIRECTORY_FILE, or SL_OPEN_TARGET_DIRECTORY is set.
  // Only record a 0 -> 1 transition when the reply cannot later be rejected by
  // DokanValidateAndApplyCreateReplyAccess, and skip already-known directories
  // so they do not occupy a barrier-table slot.
  if (replyIsDir) {
    const BOOLEAN markDir =
        (BOOLEAN)(!wasDir &&
                  DokanCreateReplyCannotFailAccess(IrpSp, EventInfo));
    return releaseFlag | (markDir ? DOKAN_SIZE_EFFECT_MARK_DIR : 0u);
  }
  const BOOLEAN isOverwritten =
      (BOOLEAN)((origDisposition == FILE_OVERWRITE ||
                 origDisposition == FILE_OVERWRITE_IF) &&
                normalizedInfo == FILE_OVERWRITTEN);
  const BOOLEAN isSuperseded = (BOOLEAN)(origDisposition == FILE_SUPERSEDE &&
                                         normalizedInfo == FILE_SUPERSEDED);
  if (isOverwritten || isSuperseded ||
      DokanCreateReplyHasSizeChange(EventInfo, Fcb)) {
    return DOKAN_SIZE_EFFECT_BARRIER;
  }
  // Latch a same-batch regular-file marker whenever another open or pending
  // IRP shares Fcb (OpenCount > 1), gated on !markedFile rather than
  // !knownFile: a live UncleanCount or section pointer observed here can drop
  // to zero/NULL (via Mm section teardown or concurrent cleanup) before a
  // later directory reply in the same scan, while this create will still
  // increment UncleanCount ahead of it in DrainCompleteReplyList. Solitary
  // first opens (OpenCount == 1) still do not occupy a barrier-table slot.
  const BOOLEAN markFile =
      (BOOLEAN)(!markedFile &&
                ReadAcquire((LONG const volatile *)&Fcb->OpenCount) > 1);
  return releaseFlag | (markFile ? DOKAN_SIZE_EFFECT_MARK_FILE : 0u);
}

// Mirrors DokanTryCompleteWrite / DokanAdvanceFcbSizesMax (sys/write.c) via
// DokanValidateIrpIoReply and DokanWriteResultNeedsFcbUpdate; keep in sync with
// sys/write.c.
static ULONG DokanClassifyWriteSizeEffect(
    __in const IRP *Irp, __in const IO_STACK_LOCATION *IrpSp,
    __in const EVENT_INFORMATION *EventInfo, __in const DokanFCB *Fcb,
    __in ULONG OverwriteState) {
  if ((Irp->Flags & IRP_PAGING_IO) != 0 || IrpSp->FileObject == NULL) {
    return DOKAN_SIZE_EFFECT_NONE;
  }
  DOKAN_CORE_IO_REPLY_PLAN plan = {0};
  const DOKAN_CORE_IO_REPLY_ACTION action = DokanValidateIrpIoReply(
      IrpSp->FileObject, IrpSp->Parameters.Write.ByteOffset,
      IrpSp->Parameters.Write.Length, EventInfo, /*IsWrite=*/TRUE,
      /*IsPagingIo=*/FALSE, &plan);
  if (action != DokanCoreIoReplyOk || plan.bytes_transferred == 0) {
    return DOKAN_SIZE_EFFECT_NONE;
  }
  const LONG pending = ReadAcquire(&Fcb->PendingOverwriteCount);
  const ULONG released = OverwriteState & DOKAN_SIZE_BARRIER_RELEASE_MASK;
  const BOOLEAN hasRemainingOverwrite =
      (BOOLEAN)(pending > 0 && (ULONG)pending > released);
  DOKAN_DEFERRED_WRITE_RESULT writeResult = {0};
  DokanInitDeferredWriteResult(EventInfo, (BOOLEAN)plan.has_valid_end_offset,
                               (LONG64)plan.end_offset, &writeResult);
  return DokanWriteResultNeedsFcbUpdate(Fcb, &writeResult,
                                        hasRemainingOverwrite)
             ? DOKAN_SIZE_EFFECT_BARRIER
             : DOKAN_SIZE_EFFECT_NONE;
}

// Classifies a matched CompleteList entry (with non-NULL Irp, IrpSp, EventInfo,
// Ccb, and Fcb) across all four DokanBumpFcbSizeEpochLocked call sites in sys/
// (sys/create.c DokanHandleCreateCompletionMetadataAndNotify, sys/fileinfo.c
// DokanPublishQueryFileSizes and DokanApplyCompletedSetFileSize, and
// sys/write.c DokanAdvanceFcbSizesMax) and both PendingOverwriteCount holders
// (DOKAN_PENDING_TRUNCATE_COUNTED and Ccb->PendingOverwriteCounted); keep in
// sync with those call sites. OverwriteState carries earlier non-bumping
// reservation releases and 0 -> 1 regular-file / DOKAN_FILE_DIRECTORY
// transitions on Fcb from earlier entries in the same batch, so a covered write
// after a failed resize/overwrite is not misclassified as bumping SizeEpoch.
static ULONG DokanClassifySizeEpochEffect(__in const IRP_ENTRY *IrpEntry,
                                          __in const DokanCCB *Ccb,
                                          __in const DokanFCB *Fcb,
                                          __in ULONG OverwriteState) {
  const IRP *irp = IrpEntry->RequestContext.Irp;
  const IO_STACK_LOCATION *irpSp = IrpEntry->RequestContext.IrpSp;
  const EVENT_INFORMATION *eventInfo = IrpEntry->EventInfo;
  const NTSTATUS status = eventInfo->Status;
  const BOOLEAN succeeded =
      (BOOLEAN)(NT_SUCCESS(status) && status != STATUS_PENDING);
  switch (irpSp->MajorFunction) {
    case IRP_MJ_CREATE:
      return DokanClassifyCreateSizeEffect(irpSp, eventInfo, Ccb, Fcb,
                                           OverwriteState);
    case IRP_MJ_SET_INFORMATION: {
      const FILE_INFORMATION_CLASS infoClass =
          irpSp->Parameters.SetFile.FileInformationClass;
      if (succeeded && (irp->Flags & IRP_PAGING_IO) == 0 &&
          (infoClass == FileEndOfFileInformation ||
           infoClass == FileAllocationInformation) &&
          DokanValidateSetFileReply(infoClass, eventInfo)) {
        return DOKAN_SIZE_EFFECT_BARRIER;
      }
      return BooleanFlagOn(IrpEntry->RequestContext.Flags,
                           DOKAN_PENDING_TRUNCATE_COUNTED)
                 ? DOKAN_SIZE_EFFECT_RELEASE_OVERWRITE
                 : DOKAN_SIZE_EFFECT_NONE;
    }
    case IRP_MJ_WRITE:
      return succeeded ? DokanClassifyWriteSizeEffect(irp, irpSp, eventInfo,
                                                      Fcb, OverwriteState)
                       : DOKAN_SIZE_EFFECT_NONE;
    case IRP_MJ_QUERY_INFORMATION:
      if (status == STATUS_SUCCESS &&
          DokanFileAllReplyMayBumpSizeEpoch(IrpEntry, Fcb)) {
        return DOKAN_SIZE_EFFECT_BARRIER;
      }
      return DOKAN_SIZE_EFFECT_NONE;
    default:
      return DOKAN_SIZE_EFFECT_NONE;
  }
}

static ULONG DokanAdvanceOverwriteState(__in ULONG State, __in ULONG Effect) {
  ULONG released = State & DOKAN_SIZE_BARRIER_RELEASE_MASK;
  if ((Effect & DOKAN_SIZE_EFFECT_RELEASE_OVERWRITE) != 0 &&
      released < DOKAN_SIZE_BARRIER_RELEASE_MASK) {
    ++released;
  }
  ULONG flags =
      State & (DOKAN_SIZE_BARRIER_DIR_FLAG | DOKAN_SIZE_BARRIER_FILE_FLAG);
  if ((Effect & DOKAN_SIZE_EFFECT_MARK_DIR) != 0) {
    flags |= DOKAN_SIZE_BARRIER_DIR_FLAG;
  }
  if ((Effect & DOKAN_SIZE_EFFECT_MARK_FILE) != 0) {
    flags |= DOKAN_SIZE_BARRIER_FILE_FLAG;
  }
  return flags | released;
}

static ULONG DokanHashFcbSlot(__in const DokanFCB *Fcb, __in ULONG Mask) {
  ULONG64 v = (ULONG64)(ULONG_PTR)Fcb >> 4;
  v *= 0x9E3779B97F4A7C15ULL;
  return (ULONG)(v >> 32) & Mask;
}

static PDOKAN_SIZE_BARRIER_SLOT DokanFindSizeBarrierSlot(
    _In_reads_(Capacity) PDOKAN_SIZE_BARRIER_SLOT Slots, __in ULONG Capacity,
    __in const DokanFCB *Fcb) {
  const ULONG mask = Capacity - 1u;
  const ULONG start = DokanHashFcbSlot(Fcb, mask);
  for (ULONG i = 0; i < Capacity; ++i) {
    const ULONG idx = (start + i) & mask;
    if (Slots[idx].Fcb == NULL) {
      return NULL;
    }
    if (Slots[idx].Fcb == Fcb) {
      return &Slots[idx];
    }
  }
  return NULL;
}

// Caller passes a power-of-two Capacity, guarantees Entry->Fcb is absent, and
// keeps load factor <= 50% so linear probing always finds an empty slot in
// expected O(1).
static PDOKAN_SIZE_BARRIER_SLOT DokanInsertNewSizeBarrierSlot(
    _Inout_updates_(Capacity) PDOKAN_SIZE_BARRIER_SLOT Slots,
    __in ULONG Capacity, __in const DOKAN_SIZE_BARRIER_SLOT *Entry,
    __inout PULONG UsedCount) {
  const ULONG mask = Capacity - 1u;
  const ULONG start = DokanHashFcbSlot(Entry->Fcb, mask);
  for (ULONG i = 0; i < Capacity; ++i) {
    const ULONG idx = (start + i) & mask;
    if (Slots[idx].Fcb == NULL) {
      Slots[idx] = *Entry;
      ++(*UsedCount);
      return &Slots[idx];
    }
  }
  ASSERT(FALSE);
  return NULL;
}

// Applies one CompleteList entry (walked in strictly increasing unsigned
// SerialNumber order) to Slots. Returns FALSE without mutating Slots when a new
// distinct FCB would exceed MaxUsed.
static BOOLEAN DokanApplySizeBarrierEntry(__in const IRP_ENTRY *IrpEntry,
                                          _Inout_updates_(Capacity)
                                              PDOKAN_SIZE_BARRIER_SLOT Slots,
                                          __in ULONG Capacity,
                                          __in ULONG MaxUsed,
                                          __inout PULONG UsedCount) {
  if (IrpEntry->RequestContext.Irp == NULL ||
      IrpEntry->RequestContext.IrpSp == NULL || IrpEntry->EventInfo == NULL) {
    return TRUE;
  }
  const DokanCCB *ccb = DokanGetIrpEntryCcb(IrpEntry);
  if (ccb == NULL || ccb->Fcb == NULL) {
    return TRUE;
  }
  const DokanFCB *fcb = ccb->Fcb;
  PDOKAN_SIZE_BARRIER_SLOT slot =
      DokanFindSizeBarrierSlot(Slots, Capacity, fcb);
  if (slot != NULL && slot->MinSerial != 0) {
    // CompleteList is ordered by strictly increasing unsigned SerialNumber, so
    // the first recorded barrier on this FCB already holds its minimum serial.
    return TRUE;
  }
  const ULONG prevState = slot != NULL ? slot->OverwriteState : 0u;
  const ULONG effect =
      DokanClassifySizeEpochEffect(IrpEntry, ccb, fcb, prevState);
  if (effect == DOKAN_SIZE_EFFECT_NONE) {
    return TRUE;
  }
  if (slot == NULL) {
    if (*UsedCount >= MaxUsed) {
      return FALSE;
    }
    const DOKAN_SIZE_BARRIER_SLOT fresh = {fcb, 0ULL, 0u};
    slot = DokanInsertNewSizeBarrierSlot(Slots, Capacity, &fresh, UsedCount);
    if (slot == NULL) {
      return FALSE;
    }
  }
  if ((effect & DOKAN_SIZE_EFFECT_BARRIER) != 0) {
    ASSERT(IrpEntry->SerialNumber != 0);
    slot->MinSerial = IrpEntry->SerialNumber;
  } else {
    slot->OverwriteState =
        DokanAdvanceOverwriteState(slot->OverwriteState, effect);
  }
  return TRUE;
}

static PLIST_ENTRY DokanCollectStackSizeBarriers(
    __in const LIST_ENTRY *CompleteList, __in ULONG64 LastSizeQuerySerial,
    _Inout_updates_(DOKAN_SIZE_BARRIER_STACK_SLOTS)
        PDOKAN_SIZE_BARRIER_SLOT StackSlots,
    __out PULONG UsedCount) {
  *UsedCount = 0;
  for (PLIST_ENTRY entry = CompleteList->Flink; entry != CompleteList;
       entry = entry->Flink) {
    const IRP_ENTRY *irpEntry = CONTAINING_RECORD(entry, IRP_ENTRY, ListEntry);
    if (irpEntry->SerialNumber >= LastSizeQuerySerial) {
      break;
    }
    if (!DokanApplySizeBarrierEntry(irpEntry, StackSlots,
                                    DOKAN_SIZE_BARRIER_STACK_SLOTS,
                                    DOKAN_SIZE_BARRIER_STACK_MAX, UsedCount)) {
      return entry;
    }
  }
  return NULL;
}

// Promotes a full stack barrier table into a pool-backed power-of-two table
// sized from the immutable count of remaining CompleteList entries before
// LastSizeQuerySerial, guaranteeing load factor <= 50% even if concurrent
// threads change cached FCB sizes. Copies MinSerial == 0 slots along with their
// OverwriteState so earlier non-bumping releases remain accounted for. Returns
// NULL on cap or allocation failure (caller falls back to a lock-free
// PASSIVE_LEVEL scan).
static PDOKAN_SIZE_BARRIER_SLOT DokanGrowSizeBarrierTable(
    __in const LIST_ENTRY *CompleteList, __in PLIST_ENTRY OverflowEntry,
    __in ULONG64 LastSizeQuerySerial,
    _In_reads_(DOKAN_SIZE_BARRIER_STACK_SLOTS)
        const DOKAN_SIZE_BARRIER_SLOT *StackSlots,
    __out PULONG CapacityOut) {
  *CapacityOut = 0;
  const ULONG maxRemaining =
      (DOKAN_SIZE_BARRIER_MAX_CAPACITY / 2u) - DOKAN_SIZE_BARRIER_STACK_MAX;
  ULONG remaining = 0;
  for (PLIST_ENTRY entry = OverflowEntry; entry != CompleteList;
       entry = entry->Flink) {
    const IRP_ENTRY *irpEntry = CONTAINING_RECORD(entry, IRP_ENTRY, ListEntry);
    if (irpEntry->SerialNumber >= LastSizeQuerySerial) {
      break;
    }
    if (remaining >= maxRemaining) {
      return NULL;
    }
    ++remaining;
  }
  const ULONG maxDistinct = DOKAN_SIZE_BARRIER_STACK_MAX + remaining;
  ULONG capacity = DOKAN_SIZE_BARRIER_STACK_SLOTS * 2u;
  while ((capacity / 2u) < maxDistinct) {
    capacity <<= 1;
  }
  PDOKAN_SIZE_BARRIER_SLOT heapSlots = (PDOKAN_SIZE_BARRIER_SLOT)DokanAllocZero(
      (SIZE_T)capacity * sizeof(DOKAN_SIZE_BARRIER_SLOT));
  if (heapSlots == NULL) {
    return NULL;
  }
  ULONG used = 0;
  for (ULONG i = 0; i < DOKAN_SIZE_BARRIER_STACK_SLOTS; ++i) {
    if (StackSlots[i].Fcb != NULL) {
      (VOID) DokanInsertNewSizeBarrierSlot(heapSlots, capacity, &StackSlots[i],
                                           &used);
    }
  }
  for (PLIST_ENTRY entry = OverflowEntry; entry != CompleteList;
       entry = entry->Flink) {
    const IRP_ENTRY *irpEntry = CONTAINING_RECORD(entry, IRP_ENTRY, ListEntry);
    if (irpEntry->SerialNumber >= LastSizeQuerySerial) {
      break;
    }
    if (!DokanApplySizeBarrierEntry(irpEntry, heapSlots, capacity,
                                    capacity / 2u, &used)) {
      ASSERT(FALSE);
      DokanFree(heapSlots);
      return NULL;
    }
  }
  ASSERT(used <= capacity / 2u);
  *CapacityOut = capacity;
  return heapSlots;
}

static BOOLEAN DokanHasEarlierSizeBarrierScan(
    __in const LIST_ENTRY *CompleteList, __in const DokanFCB *TargetFcb,
    __in ULONG64 QuerySerial) {
  ULONG overwriteState = 0u;
  for (PLIST_ENTRY entry = CompleteList->Flink; entry != CompleteList;
       entry = entry->Flink) {
    const IRP_ENTRY *irpEntry = CONTAINING_RECORD(entry, IRP_ENTRY, ListEntry);
    if (irpEntry->SerialNumber >= QuerySerial) {
      break;
    }
    if (irpEntry->RequestContext.Irp == NULL ||
        irpEntry->RequestContext.IrpSp == NULL || irpEntry->EventInfo == NULL) {
      continue;
    }
    const DokanCCB *ccb = DokanGetIrpEntryCcb(irpEntry);
    if (ccb == NULL || ccb->Fcb != TargetFcb) {
      continue;
    }
    const ULONG effect =
        DokanClassifySizeEpochEffect(irpEntry, ccb, TargetFcb, overwriteState);
    if ((effect & DOKAN_SIZE_EFFECT_BARRIER) != 0) {
      return TRUE;
    }
    overwriteState = DokanAdvanceOverwriteState(overwriteState, effect);
  }
  return FALSE;
}

// Suppresses cache publication (never the returned SystemBuffer payload) only
// for each promoted size-publishing query Q in LockFreeQueryList that overtakes
// an earlier SizeEpoch-bumping entry E in CompleteList on the same FCB
// (serial(E) < serial(Q)). Decrementing Q's own QuerySizeEpoch via unsigned
// subtraction (matching DokanBumpFcbSizeEpochLocked; Fcb->SizeEpoch starts at 0
// and only increments by 1) makes DokanPublishQueryFileSizes skip caching Q
// without mutating Fcb->SizeEpoch or acquiring Fcb->SizeLock. Earlier queries
// (such as Q1_A or FileAll_A in [Q1_A(16384), W_A(8192), Q2_B]) and unrelated
// FCBs still publish normally, while [W_A(8192), Q_A(8192)] still advances
// FileSize and emits FILE_NOTIFY_CHANGE_SIZE. Separate cross-IOCTL races remain
// outside single-batch ordering.
static DECLSPEC_NOINLINE VOID
DokanSuppressOvertakingSizeQueries(__in const LIST_ENTRY *CompleteList,
                                   __in const LIST_ENTRY *LockFreeQueryList,
                                   __in ULONG64 LastSizeQuerySerial) {
  DOKAN_SIZE_BARRIER_SLOT stackSlots[DOKAN_SIZE_BARRIER_STACK_SLOTS];
  RtlZeroMemory(stackSlots, sizeof(stackSlots));
  ULONG stackUsed = 0;
  PLIST_ENTRY overflowEntry = DokanCollectStackSizeBarriers(
      CompleteList, LastSizeQuerySerial, stackSlots, &stackUsed);
  if (stackUsed == 0) {
    return;
  }

  PDOKAN_SIZE_BARRIER_SLOT slots = stackSlots;
  ULONG capacity = DOKAN_SIZE_BARRIER_STACK_SLOTS;
  PDOKAN_SIZE_BARRIER_SLOT heapSlots = NULL;
  if (overflowEntry != NULL) {
    heapSlots =
        DokanGrowSizeBarrierTable(CompleteList, overflowEntry,
                                  LastSizeQuerySerial, stackSlots, &capacity);
    slots = heapSlots;
  }

  for (PLIST_ENTRY entry = LockFreeQueryList->Flink; entry != LockFreeQueryList;
       entry = entry->Flink) {
    PIRP_ENTRY qEntry = CONTAINING_RECORD(entry, IRP_ENTRY, ListEntry);
    const IO_STACK_LOCATION *irpSp = qEntry->RequestContext.IrpSp;
    if (irpSp == NULL || qEntry->EventInfo == NULL ||
        !DokanIsSizePublishingQueryReply(
            irpSp->Parameters.QueryFile.FileInformationClass,
            qEntry->EventInfo)) {
      continue;
    }
    const DokanCCB *ccb = DokanGetIrpEntryCcb(qEntry);
    if (ccb == NULL || ccb->Fcb == NULL) {
      continue;
    }
    const DokanFCB *fcb = ccb->Fcb;
    BOOLEAN suppress = FALSE;
    if (slots != NULL) {
      const DOKAN_SIZE_BARRIER_SLOT *slot =
          DokanFindSizeBarrierSlot(slots, capacity, fcb);
      suppress = (BOOLEAN)(slot != NULL && slot->MinSerial != 0 &&
                           slot->MinSerial < qEntry->SerialNumber);
    } else {
      suppress = DokanHasEarlierSizeBarrierScan(CompleteList, fcb,
                                                qEntry->SerialNumber);
    }
    if (suppress) {
      qEntry->RequestContext.QuerySizeEpoch =
          (LONG64)((ULONG64)qEntry->RequestContext.QuerySizeEpoch - 1u);
    }
  }

  if (heapSlots != NULL) {
    DokanFree(heapSlots);
  }
}

// When user-mode file system application returns EventInformation,
// search corresponding pending IRP and complete it
NTSTATUS
DokanCompleteIrp(__in PREQUEST_CONTEXT RequestContext) {
  DOKAN_INIT_LOGGER(logger, RequestContext->DeviceObject->DriverObject, 0);
  KIRQL oldIrql;
  NTSTATUS result = STATUS_SUCCESS;
  PLIST_ENTRY listHead;
  PIRP_ENTRY irpEntry;
  DOKAN_REPLY_BATCH_LISTS lists;
  DOKAN_REPLY_BATCH_ERROR batchError = DokanReplyBatchErrorNone;
  BOOLEAN badUsageByCaller = FALSE;
  ULONG bufferLength = 0;
  ULONG frameCount = 0;
  ULONG createSuccessCount = 0;
  PCHAR buffer = NULL;

  RequestContext->Irp->IoStatus.Information = 0;

  // Keep user-mode replies flowing until DokanDrainPullIrpQueue publishes
  // DcbDeletePending after DokanDeleteMountPoint completes so pull loops do
  // not exit before the mount point is removed.
  if (RequestContext->Vcb == NULL ||
      ReadAcquire(&RequestContext->Dcb->Condition) >= DcbDeletePending) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Volume is not mounted");
    return STATUS_NO_SUCH_DEVICE;
  }

  const ULONG minHeaderSize = DOKAN_EVENT_INFO_HEADER_SIZE;
  bufferLength =
      RequestContext->IrpSp->Parameters.DeviceIoControl.InputBufferLength;
  buffer = (PCHAR)RequestContext->Irp->AssociatedIrp.SystemBuffer;
  if (bufferLength < minHeaderSize || buffer == NULL) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Wrong input buffer length");
    return STATUS_INVALID_PARAMETER;
  }

  ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
  result = ValidateReplyBatch(RequestContext->Dcb, buffer, bufferLength,
                              minHeaderSize, &frameCount, &createSuccessCount,
                              &batchError);
  if (!NT_SUCCESS(result)) {
    LogReplyBatchError(&logger, batchError);
    DokanQueueBadUsageRelease(&logger, RequestContext->Dcb);
    return result;
  }

  const ULONG outputBufferLength =
      RequestContext->IrpSp->Parameters.DeviceIoControl.OutputBufferLength;
  if (createSuccessCount > outputBufferLength / DOKAN_EVENT_CONTEXT_V3_0_SIZE) {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Output buffer (%lu) too small for %lu successful create replies",
        outputBufferLength, createSuccessCount);
    return STATUS_BUFFER_TOO_SMALL;
  }

  InitializeListHead(&lists.PagingList);
  InitializeListHead(&lists.LockFreeQueryList);
  InitializeListHead(&lists.CompleteList);
  InitializeListHead(&lists.ForceCancelList);
  InitializeListHead(&lists.OrphanCommitList);
  InitializeListHead(&lists.OrphanDiscardList);
  lists.HasSizePublishingQuery = FALSE;
  lists.OrphanCreateCount = 0;
  lists.LastSizeQuerySerial = 0;

  KeAcquireSpinLock(&RequestContext->Dcb->PendingIrp.ListLock, &oldIrql);
  // Single-frame batches check CREATE_REPLY parity inline inside
  // CollectReplyBatchLocked before detaching so PendingIrp.ListHead is walked
  // once under ListLock; multi-frame batches run the read-only pre-pass first.
  if (frameCount > 1u) {
    result = ValidateReplyBatchParityLocked(
        RequestContext->Dcb, buffer, bufferLength, minHeaderSize, &batchError);
  }
  if (NT_SUCCESS(result)) {
    result = CollectReplyBatchLocked(RequestContext->Dcb, buffer, bufferLength,
                                     minHeaderSize, &lists, &badUsageByCaller,
                                     &batchError);
  }
  KeReleaseSpinLock(&RequestContext->Dcb->PendingIrp.ListLock, oldIrql);
  // Emit any batch-validation error after releasing ListLock so
  // DokanPrintToSysLog runs at PASSIVE_LEVEL instead of dropping it at
  // DISPATCH_LEVEL.
  LogReplyBatchError(&logger, batchError);

  const BOOLEAN hadMatched = !IsListEmpty(&lists.PagingList) ||
                             !IsListEmpty(&lists.LockFreeQueryList) ||
                             !IsListEmpty(&lists.CompleteList) ||
                             !IsListEmpty(&lists.ForceCancelList) ||
                             !IsListEmpty(&lists.OrphanCommitList) ||
                             !IsListEmpty(&lists.OrphanDiscardList);
  if (!NT_SUCCESS(result) && !hadMatched) {
    DokanQueueBadUsageRelease(&logger, RequestContext->Dcb);
    return result;
  }
  // Drain paging I/O strictly first so neither a MainResource-acquiring reply
  // nor a synchronous upper-filter post-op on a non-paging query can trap a
  // batched paging write (e.g., during CcFlushCache).
  DrainLockFreeReplyList(RequestContext, &lists.PagingList,
                         &lists.OrphanCreateCount, &result);

  // Suppress cache publication only for promoted size-publishing queries that
  // overtake an earlier SizeEpoch-bumping entry on the same FCB in
  // CompleteList, then drain allowlisted FCB/VCB-ERESOURCE-free
  // IRP_MJ_QUERY_INFORMATION replies ahead of ForceCancelList and CompleteList
  // so a section-creation size query cannot stall behind an earlier
  // MainResource-acquiring reply or cancellation.
  if (lists.HasSizePublishingQuery && !IsListEmpty(&lists.CompleteList) &&
      ReadAcquire(&RequestContext->Dcb->Condition) < DcbDeletePending) {
    DokanSuppressOvertakingSizeQueries(&lists.CompleteList,
                                       &lists.LockFreeQueryList,
                                       lists.LastSizeQuerySerial);
  }
  DrainLockFreeReplyList(RequestContext, &lists.LockFreeQueryList,
                         &lists.OrphanCreateCount, &result);

  // Complete any Create IRPs that were ForcedCanceled before user-mode replied.
  // The cancel routine set ForcedCanceled and expected the timeout thread to
  // call DokanCancelCreateIrp, but we removed these entries from the list so
  // the timeout thread cannot find them. Discard the user-mode reply and defer
  // cancellation off the pull thread with STATUS_CANCELLED.
  while (!IsListEmpty(&lists.ForceCancelList)) {
    listHead = RemoveHeadList(&lists.ForceCancelList);
    irpEntry = CONTAINING_RECORD(listHead, IRP_ENTRY, ListEntry);
    DokanQueueAsyncCancelPendingIrp(irpEntry, STATUS_CANCELLED);
  }

  // Reconcile late replies for canceled or timed-out POSIX node-replacing
  // renames without acquiring Vcb->Resource on the pull thread (so remaining
  // replies in CompleteList and subsequent pulls cannot stall behind a
  // concurrent rename holding Vcb->Resource RW). Each committed orphan retains
  // its destination fence until DokanExpireOrphanPosixRenameWorkItem finishes
  // latching RenameOutcomeUnknown; discards only take leaf PosixRenameResource.
  if (ReadAcquire(&RequestContext->Dcb->Condition) >= DcbDeletePending) {
    DokanDiscardOrphanPosixRenameList(&lists.OrphanCommitList);
  } else {
    DokanQueueExpiredOrphanPosixRenames(&lists.OrphanCommitList);
  }
  DokanDiscardOrphanPosixRenameList(&lists.OrphanDiscardList);

  // Skip the Event Log warning when an unmatched late create reply is being
  // retired inline as 0x21; DokanLogInfo allocates nonpaged pool and an error
  // log packet, which would violate the zero-allocation orphan path.
  if (!hadMatched && lists.OrphanCreateCount == 0u) {
    DokanLogInfo(&logger, L"Warning: no matching IRPs found for reply.");
  }
  DrainCompleteReplyList(RequestContext, &lists.CompleteList,
                         &lists.OrphanCreateCount, &result);
  // Skip the in-place rewrite on mid-batch failure (such as
  // STATUS_NO_SUCH_DEVICE after DcbDeletePending): METHOD_BUFFERED does not
  // copy SystemBuffer back on NT_ERROR, so keep IoStatus.Information == 0.
  if (NT_SUCCESS(result) && lists.OrphanCreateCount > 0u) {
    RequestContext->Irp->IoStatus.Information =
        RewriteOrphanCreateFramesInPlace(
            RequestContext->Dcb->MountId, buffer, bufferLength,
            outputBufferLength, minHeaderSize, lists.OrphanCreateCount);
  }
  if (badUsageByCaller && result != STATUS_NO_SUCH_DEVICE) {
    DokanQueueBadUsageRelease(&logger, RequestContext->Dcb);
  }
  return result;
}

// Compares the immutable TokenOwner SIDs and RequiresPrivilegedCaller flags
// captured at UserMode FSCTL_EVENT_START so a permissive
// VolumeSecurityDescriptor granting WRITE_OWNER or WRITE_DAC cannot let a
// non-owner replace an existing mount via DOKAN_EVENT_MOUNT_MANAGER on an
// occupied mount point, and a non-privileged caller cannot replace a mount
// started by a privileged caller (even when TokenOwner is the user SID). Fails
// closed when either mount lacks a captured owner SID (for example KernelMode
// mounts).
static BOOLEAN HasSameMountOwner(__in PDOKAN_LOGGER Logger,
                                 __in_opt const DOKAN_AUTH_CONTEXT *NewAuth,
                                 __in_opt const DOKAN_AUTH_CONTEXT *OldAuth) {
  if (NewAuth == NULL || OldAuth == NULL ||
      ReadAcquire(&NewAuth->HasOwnerSid) == 0 ||
      ReadAcquire(&OldAuth->HasOwnerSid) == 0) {
    DokanLogInfo(Logger, L"Missing captured owner SID for drive replacement.");
    return FALSE;
  }
  if (OldAuth->RequiresPrivilegedCaller && !NewAuth->RequiresPrivilegedCaller) {
    DokanLogInfo(
        Logger,
        L"Not replacing privileged mount from a non-privileged caller.");
    return FALSE;
  }
  if (!RtlEqualSid((PSID)NewAuth->OwnerSid, (PSID)OldAuth->OwnerSid)) {
    DokanLogInfo(Logger, L"Captured mount owners do not match.");
    return FALSE;
  }
  return TRUE;
}

// Unmounts OldDcb so the caller can replace it at MountPoint. Caller must
// pin OldDcb->DeviceObject and must not hold DokanGlobal->Resource or its
// critical region. Returns FALSE if ownership or privilege requirements are not
// met, if a non-privileged caller targets a CURRENT_SESSION mount from a
// different session, or if the mount entry is still present after unmount.
BOOLEAN MaybeUnmountOldDrive(__in PREQUEST_CONTEXT RequestContext,
                             __in PDOKAN_LOGGER Logger,
                             __in PDOKAN_GLOBAL DokanGlobal,
                             __in const DOKAN_AUTH_CONTEXT *NewAuth,
                             __in PDokanDCB OldDcb,
                             __in const UNICODE_STRING *MountPoint,
                             __in ULONG SessionId) {
  DokanLogInfo(Logger,
               L"Mount point exists and"
               L" DOKAN_EVENT_REPLACE_DOKAN_DRIVE_IF_EXISTS is set: %wZ",
               DokanSafeLogUnicodeString(MountPoint));
  if (!HasSameMountOwner(Logger, NewAuth, &OldDcb->AuthContext)) {
    DokanLogInfo(Logger,
                 L"Not replacing existing drive with different owner.");
    return FALSE;
  }
  // Match DokanIsCallerAuthorizedForRelease: non-privileged callers may only
  // replace a CURRENT_SESSION mount from the same session (failing closed if
  // GetCurrentSessionId returns DOKAN_GLOBAL_SESSION_ID).
  if (!NewAuth->RequiresPrivilegedCaller &&
      OldDcb->SessionId != DOKAN_GLOBAL_SESSION_ID &&
      GetCurrentSessionId(RequestContext) != OldDcb->SessionId) {
    DokanLogInfo(
        Logger,
        L"Not replacing existing per-session drive from a different session.");
    return FALSE;
  }
  DokanLogInfo(Logger, L"Unmounting the existing drive.");
  DokanUnmount(RequestContext, OldDcb);
  KeEnterCriticalRegion();
  PMOUNT_ENTRY entryAfterUnmount = FindMountEntryByMountPoint(
      DokanGlobal, MountPoint, SessionId, /*ExclusiveLock=*/FALSE);
  if (entryAfterUnmount != NULL) {
    DokanLogInfo(
        Logger,
        L"Warning: old mount entry was not removed by unmount attempt.");
    ExReleaseResourceLite(&entryAfterUnmount->Resource);
    KeLeaveCriticalRegion();
    return FALSE;
  }
  KeLeaveCriticalRegion();
  DokanLogInfo(Logger, L"The existing mount entry is now gone.");
  return TRUE;
}

static BOOLEAN IsDcbMountPointDetermined(__in PDokanDCB Dcb) {
  KeEnterCriticalRegion();
  ExAcquireResourceSharedLite(&Dcb->Resource, TRUE);
  BOOLEAN determined = Dcb->MountPointDetermined;
  ExReleaseResourceLite(&Dcb->Resource);
  KeLeaveCriticalRegion();
  return determined;
}

static VOID EnsureDriveLetterMountPoint(__in PDokanDCB Dcb,
                                        __inout PEVENT_DRIVER_INFO DriverInfo,
                                        __in PDOKAN_LOGGER Logger) {
  if (IsDcbMountPointDetermined(Dcb)) {
    return;
  }
  // Getting into this block is considered very rare, and we are not even sure
  // how to achieve it naturally. It can be triggered artificially by adding an
  // applicable deleted volume record under HKLM\System\MountedDevices.
  DokanLogInfo(Logger, L"Warning: mount point creation is being forced.");
  DriverInfo->Flags |= DOKAN_DRIVER_INFO_MOUNT_FORCED;
  NTSTATUS createStatus = DokanCreateMountPoint(Dcb);
  if (!NT_SUCCESS(createStatus)) {
    DokanLogError(Logger, createStatus,
                  L"Forced DokanCreateMountPoint failed.");
  }
  if (!IsDcbMountPointDetermined(Dcb)) {
    // If MountPointDetermined is still clear after forcing, fail the mount via
    // Tier 2 DOKAN_START_FAILED so DokanEventStart unwinds the volume (only the
    // FSCTL_EVENT_START IRP transport status remains STATUS_SUCCESS).
    DokanLogError(Logger, 0,
                  L"Mount point was still not assigned after forcing.");
    DriverInfo->Status = DOKAN_START_FAILED;
    DriverInfo->Flags |= DOKAN_DRIVER_INFO_NO_MOUNT_POINT_ASSIGNED;
    DriverInfo->DetailStatus =
        NT_SUCCESS(createStatus) ? STATUS_UNSUCCESSFUL : createStatus;
  }
}

static NTSTATUS PrepareDirectoryReparseSnapshot(
    _In_ PREQUEST_CONTEXT RequestContext, _In_ PDokanDCB Dcb,
    _Out_ PBOOLEAN HasPersistentLink,
    _Outptr_result_maybenull_ PCHAR *OutReparseInput,
    _Out_ PULONG OutReparseInputLength,
    _Outptr_result_maybenull_ PUNICODE_STRING *OutMountPoint,
    _Outptr_result_maybenull_ PUNICODE_STRING *OutTarget) {
  *HasPersistentLink = FALSE;
  *OutReparseInput = NULL;
  *OutReparseInputLength = 0;
  *OutMountPoint = NULL;
  *OutTarget = NULL;

  NTSTATUS status = STATUS_SUCCESS;
  // Snapshot the reparse request and pre-allocate the teardown mount-point and
  // target copies under Dcb->Resource so external directory and Mount Manager
  // I/O run unlocked and unmount never needs to allocate these strings.
  KeEnterCriticalRegion();
  ExAcquireResourceSharedLite(&Dcb->Resource, TRUE);
  if (Dcb->PersistentSymbolicLinkName != NULL) {
    *HasPersistentLink = TRUE;
    if (Dcb->PersistentSymbolicLinkName->Buffer == NULL ||
        Dcb->PersistentSymbolicLinkName->Length == 0 ||
        Dcb->MountPoint == NULL || Dcb->MountPoint->Buffer == NULL ||
        Dcb->MountPoint->Length == 0) {
      status = STATUS_INVALID_PARAMETER;
    } else {
      *OutReparseInput = CreateSetReparsePointRequest(
          RequestContext, Dcb->PersistentSymbolicLinkName,
          OutReparseInputLength);
      *OutMountPoint = DokanAllocDuplicateString(Dcb->MountPoint);
      *OutTarget = DokanAllocDuplicateString(Dcb->PersistentSymbolicLinkName);
      if (*OutReparseInput == NULL || *OutMountPoint == NULL ||
          *OutTarget == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
      }
    }
  }
  ExReleaseResourceLite(&Dcb->Resource);
  KeLeaveCriticalRegion();

  if (!NT_SUCCESS(status)) {
    if (*OutReparseInput != NULL) {
      DokanFree(*OutReparseInput);
      *OutReparseInput = NULL;
    }
    *OutReparseInputLength = 0;
    DokanFreeUnicodeString(*OutMountPoint);
    *OutMountPoint = NULL;
    DokanFreeUnicodeString(*OutTarget);
    *OutTarget = NULL;
  }
  return status;
}

static VOID SetupDirectoryReparseMountPoint(
    __in PREQUEST_CONTEXT RequestContext, __in PDokanDCB Dcb,
    __inout PEVENT_DRIVER_INFO DriverInfo, __in PDOKAN_LOGGER Logger) {
  BOOLEAN hasPersistentLink = FALSE;
  ULONG setReparseInputLength = 0;
  PCHAR setReparseInput = NULL;
  PUNICODE_STRING mountPointCopy = NULL;
  PUNICODE_STRING teardownTarget = NULL;
  NTSTATUS snapshotStatus = PrepareDirectoryReparseSnapshot(
      RequestContext, Dcb, &hasPersistentLink, &setReparseInput,
      &setReparseInputLength, &mountPointCopy, &teardownTarget);

  if (!hasPersistentLink) {
    DokanLogError(Logger, STATUS_UNSUCCESSFUL,
                  L"Mount Manager did not assign a persistent volume link for "
                  L"directory mount point.");
    DriverInfo->Status = DOKAN_START_FAILED;
    DriverInfo->Flags |= DOKAN_DRIVER_INFO_NO_MOUNT_POINT_ASSIGNED |
                         DOKAN_DRIVER_INFO_SET_REPARSE_POINT_FAILED;
    DriverInfo->DetailStatus = STATUS_UNSUCCESSFUL;
    return;
  }
  if (!NT_SUCCESS(snapshotStatus) || setReparseInput == NULL ||
      mountPointCopy == NULL || teardownTarget == NULL) {
    NTSTATUS failStatus = NT_SUCCESS(snapshotStatus)
                              ? STATUS_INSUFFICIENT_RESOURCES
                              : snapshotStatus;
    DokanLogError(Logger, failStatus,
                  L"Failed to prepare directory reparse mount point request.");
    DriverInfo->Status = DOKAN_START_FAILED;
    DriverInfo->Flags |= DOKAN_DRIVER_INFO_NO_MOUNT_POINT_ASSIGNED |
                         DOKAN_DRIVER_INFO_SET_REPARSE_POINT_FAILED;
    DriverInfo->DetailStatus = failStatus;
    if (setReparseInput != NULL) {
      DokanFree(setReparseInput);
    }
    DokanFreeUnicodeString(mountPointCopy);
    DokanFreeUnicodeString(teardownTarget);
    return;
  }

  // Set our existing directory path as reparse point outside the mount trigger
  // and DokanMountVolume because MountManager also invokes IoVerifyVolume on
  // the device, which would deadlock on the MountManager DB.
  NTSTATUS status = SetDirectoryReparsePoint(
      RequestContext->DeviceObject->DriverObject, RequestContext,
      mountPointCopy, setReparseInput, setReparseInputLength);
  DokanFree(setReparseInput);
  if (NT_SUCCESS(status)) {
    // Notify Mount Manager while mountPointCopy is still locally owned so no
    // DCB-owned pointer is borrowed across an external IOCTL; DokanEventRelease
    // waits on MountCompletedEvent (signaled after FinalizePostMountPointSetup
    // returns) before reading DirectoryReparsePointCreated or ReparseTeardown*.
    NotifyDirectoryMountPointCreated(Dcb, mountPointCopy);
    KeEnterCriticalRegion();
    ExAcquireResourceExclusiveLite(&Dcb->Resource, TRUE);
    PUNICODE_STRING oldMountPoint = Dcb->ReparseTeardownMountPoint;
    PUNICODE_STRING oldTarget = Dcb->ReparseTeardownTarget;
    Dcb->ReparseTeardownMountPoint = mountPointCopy;
    Dcb->ReparseTeardownTarget = teardownTarget;
    WriteRelease8((CHAR volatile *)&Dcb->DirectoryReparsePointCreated,
                  (CHAR)TRUE);
    ExReleaseResourceLite(&Dcb->Resource);
    KeLeaveCriticalRegion();
    mountPointCopy = NULL;
    teardownTarget = NULL;
    ASSERT(oldMountPoint == NULL && oldTarget == NULL);
    DokanFreeUnicodeString(oldMountPoint);
    DokanFreeUnicodeString(oldTarget);
  } else {
    DokanLogError(Logger, status,
                  L"Failed to set reparse point on MountPoint \"%wZ\"",
                  mountPointCopy);
    DriverInfo->Status = DOKAN_START_FAILED;
    DriverInfo->Flags |= DOKAN_DRIVER_INFO_NO_MOUNT_POINT_ASSIGNED |
                         DOKAN_DRIVER_INFO_SET_REPARSE_POINT_FAILED;
    DriverInfo->DetailStatus = status;
  }
  DokanFreeUnicodeString(mountPointCopy);
  DokanFreeUnicodeString(teardownTarget);
}

static VOID FinalizePostMountPointSetup(__in PREQUEST_CONTEXT RequestContext,
                                        __in PDokanDCB Dcb,
                                        __in BOOLEAN IsMountPointDriveLetter,
                                        __in BOOLEAN IsDirectoryMountPoint,
                                        __inout PEVENT_DRIVER_INFO DriverInfo,
                                        __in PDOKAN_LOGGER Logger) {
  BOOLEAN effectiveUseMountManager =
      (BOOLEAN)(ReadAcquire8((CHAR const volatile *)&Dcb->UseMountManager) !=
                FALSE);
  if (effectiveUseMountManager) {
    // Run forced drive-letter creation and directory reparse setup before
    // acquiring mountEntry->Resource so re-entrant
    // IOCTL_MOUNTDEV_LINK_CREATED cannot deadlock acquiring
    // mountEntry->Resource exclusively.
    if (IsMountPointDriveLetter) {
      EnsureDriveLetterMountPoint(Dcb, DriverInfo, Logger);
    } else if (IsDirectoryMountPoint) {
      SetupDirectoryReparseMountPoint(RequestContext, Dcb, DriverInfo, Logger);
    }
    return;
  }

  const BOOLEAN isNetworkFs = DokanIsNetworkFileSystem(Dcb->VolumeDeviceType);
  if (isNetworkFs) {
    // Callers enter only after Dcb->Vcb is published (claimedMount == TRUE in
    // DokanMountVolume), so MountAttemptDoneEvent is guaranteed to signal once
    // DokanPublishMountPoint and DokanMaybeRegisterUncProvider finish without
    // waiting on MountCompletedEvent.
    KeWaitForSingleObject(&Dcb->MountAttemptDoneEvent, Executive, KernelMode,
                          FALSE, NULL);
  }

  if (IsMountPointDriveLetter &&
      ReadAcquire8((CHAR const volatile *)&Dcb->MountPointLinkCreated) ==
          FALSE) {
    DokanLogError(
        Logger, STATUS_UNSUCCESSFUL,
        L"Mount point symbolic link was not created for legacy drive mount.");
    DriverInfo->Status = DOKAN_START_FAILED;
    DriverInfo->Flags |= DOKAN_DRIVER_INFO_NO_MOUNT_POINT_ASSIGNED;
    DriverInfo->DetailStatus = STATUS_UNSUCCESSFUL;
  }

  if (isNetworkFs) {
    NTSTATUS mupStatus =
        (NTSTATUS)ReadAcquire((LONG const volatile *)&Dcb->MupRegisterStatus);
    if (!NT_SUCCESS(mupStatus)) {
      // Leave DOKAN_DRIVER_INFO_NO_MOUNT_POINT_ASSIGNED untouched because
      // drive-letter assignment is tracked independently above; DokanEventStart
      // unwinds the published volume on DOKAN_START_FAILED.
      DokanLogError(Logger, mupStatus,
                    L"UNC provider registration failed; unwinding mount.");
      DriverInfo->Status = DOKAN_START_FAILED;
      DriverInfo->Flags |= DOKAN_DRIVER_INFO_UNC_REGISTER_FAILED;
      DriverInfo->DetailStatus = mupStatus;
    }
  }
}

typedef struct _PARSED_EVENT_START {
  EVENT_START Header;
  DOKAN_CORE_EVENT_START_CHECK HeaderCheck;
  PWCHAR MountPoint;
  PWCHAR UNCName;
  PWCHAR NormalizedMountPoint;
  SIZE_T NormalizedMountPointChars;
  PSECURITY_DESCRIPTOR VolumeSecurityDescriptor;
  ULONG ResolvedAllocationUnitSize;
  USHORT ResolvedSectorSize;
  BOOLEAN CapacityExceeded;
} PARSED_EVENT_START, *PPARSED_EVENT_START;

static VOID FreeParsedEventStart(__inout PPARSED_EVENT_START Parsed) {
  if (Parsed->MountPoint != NULL) {
    DokanFree(Parsed->MountPoint);
    Parsed->MountPoint = NULL;
  }
  if (Parsed->UNCName != NULL) {
    DokanFree(Parsed->UNCName);
    Parsed->UNCName = NULL;
  }
  if (Parsed->NormalizedMountPoint != NULL) {
    DokanFree(Parsed->NormalizedMountPoint);
    Parsed->NormalizedMountPoint = NULL;
  }
  Parsed->NormalizedMountPointChars = 0;
  if (Parsed->VolumeSecurityDescriptor != NULL) {
    DokanFree(Parsed->VolumeSecurityDescriptor);
    Parsed->VolumeSecurityDescriptor = NULL;
  }
}

static BOOLEAN IsZeroGuid(__in const GUID *Guid) {
  static const GUID kZeroGuid = {0};
  return RtlCompareMemory(Guid, &kZeroGuid, sizeof(GUID)) == sizeof(GUID);
}

static ULONG GetEventDriverInfoPrefixSize(_In_ ULONG OutputBufferLength) {
  _Static_assert(sizeof(EVENT_DRIVER_INFO) == DOKAN_EVENT_DRIVER_INFO_V3_0_SIZE,
                 "Update GetEventDriverInfoPrefixSize for new "
                 "EVENT_DRIVER_INFO version");
  // Round down to the largest complete known EVENT_DRIVER_INFO version prefix.
  if (OutputBufferLength >= DOKAN_EVENT_DRIVER_INFO_V3_0_SIZE) {
    return DOKAN_EVENT_DRIVER_INFO_V3_0_SIZE;
  }
  return 0u;
}

static ULONG FillEventDriverInfoHeader(
    _Out_writes_bytes_to_(OutBufferLen, return) PEVENT_DRIVER_INFO DriverInfo,
    _In_ ULONG OutBufferLen, _In_ ULONG Status, _In_ NTSTATUS DetailStatus) {
  const ULONG copyLen = GetEventDriverInfoPrefixSize(OutBufferLen);
  if (copyLen == 0u) {
    return 0u;
  }
  EVENT_DRIVER_INFO header;
  RtlZeroMemory(&header, sizeof(header));
  header.StructSize = copyLen;
  header.DriverVersion = DOKAN_DRIVER_VERSION;
  header.MinorVersion = DOKAN_DRIVER_MINOR_VERSION;
  header.Status = Status;
  header.SupportedFeatures = DokanGetSupportedFeatures();
  header.ActiveFeatures = 0ULL;
  header.DetailStatus = DetailStatus;
  header.Reserved1 = 0u;
  RtlCopyMemory(DriverInfo, &header, copyLen);
  return copyLen;
}

static NTSTATUS CompleteEventStartFailed(__in PREQUEST_CONTEXT RequestContext,
                                         __in NTSTATUS DetailStatus,
                                         __in ULONG OutBufferLen) {
  PEVENT_DRIVER_INFO driverInfo =
      (PEVENT_DRIVER_INFO)RequestContext->Irp->AssociatedIrp.SystemBuffer;
  const ULONG copyLen = FillEventDriverInfoHeader(
      driverInfo, OutBufferLen, DOKAN_START_FAILED, DetailStatus);
  RequestContext->Irp->IoStatus.Status = STATUS_SUCCESS;
  RequestContext->Irp->IoStatus.Information = copyLen;
  return STATUS_SUCCESS;
}

static NTSTATUS CopyValidatedStartWideSlice(
    __in_bcount(TotalBytes) const UCHAR *Raw, __in ULONG HeaderSize,
    __in ULONG TotalBytes, __in ULONG Offset, __in ULONG Length,
    __in ULONG MaxCapacityBytes, __deref_out_opt PWCHAR *OutString,
    __inout PBOOLEAN CapacityExceeded) {
  *OutString = NULL;
  if (!DokanCoreValidateTrailingSlice(HeaderSize, TotalBytes, Offset, Length,
                                      TotalBytes)) {
    return STATUS_INVALID_PARAMETER;
  }
  if ((Length % sizeof(WCHAR)) != 0) {
    return STATUS_INVALID_PARAMETER;
  }
  if (!DokanCoreValidateCountedUtf16LE(Length > 0 ? Raw + Offset : NULL, Length,
                                       /*allow_empty=*/true)) {
    return STATUS_INVALID_PARAMETER;
  }
  if (Length > MaxCapacityBytes) {
    *CapacityExceeded = TRUE;
    return STATUS_SUCCESS;
  }
  PWCHAR buf = DokanAllocZero((SIZE_T)Length + sizeof(WCHAR));
  if (buf == NULL) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  if (Length > 0) {
    RtlCopyMemory(buf, Raw + Offset, Length);
  }
  *OutString = buf;
  return STATUS_SUCCESS;
}

static NTSTATUS CopyValidatedStartSecurityDescriptor(
    __in_bcount(TotalBytes) const UCHAR *Raw, __in ULONG HeaderSize,
    __in ULONG TotalBytes, __in ULONG Offset, __in ULONG Length,
    __deref_out_opt PSECURITY_DESCRIPTOR *OutSd) {
  *OutSd = NULL;
  if (!DokanCoreValidateTrailingSlice(HeaderSize, TotalBytes, Offset, Length,
                                      TotalBytes)) {
    return STATUS_INVALID_PARAMETER;
  }
  if (Length == 0) {
    return STATUS_SUCCESS;
  }
  if (Length < sizeof(SECURITY_DESCRIPTOR_RELATIVE) ||
      Length > VOLUME_SECURITY_DESCRIPTOR_MAX_SIZE) {
    return STATUS_INVALID_SECURITY_DESCR;
  }
  PVOID sd = DokanAllocZero(Length);
  if (sd == NULL) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  RtlCopyMemory(sd, Raw + Offset, Length);
  if (!RtlValidRelativeSecurityDescriptor(sd, Length,
                                          DACL_SECURITY_INFORMATION)) {
    DokanFree(sd);
    return STATUS_INVALID_SECURITY_DESCR;
  }
  // Reject both !SE_DACL_PRESENT and a NULL DACL (Dacl == 0) directly as a
  // Tier 1 IRP failure; Owner, Group, and SACL remain accepted and ignored by
  // DokanSetVolumeSecurity.
  BOOLEAN daclPresent = FALSE;
  BOOLEAN daclDefaulted = FALSE;
  PACL dacl = NULL;
  NTSTATUS daclStatus =
      RtlGetDaclSecurityDescriptor(sd, &daclPresent, &dacl, &daclDefaulted);
  if (!NT_SUCCESS(daclStatus) || !daclPresent || dacl == NULL) {
    DokanFree(sd);
    return STATUS_INVALID_SECURITY_DESCR;
  }
  *OutSd = sd;
  return STATUS_SUCCESS;
}

static BOOLEAN ValidateEventStartSliceLayout(_In_ const EVENT_START *Header,
                                             _In_ ULONG InBufferLen) {
  const ULONG hdrSize = Header->StructSize;
  if (!DokanCoreValidateTrailingSlice(hdrSize, InBufferLen,
                                      Header->MountPointOffset,
                                      Header->MountPointLength, InBufferLen) ||
      !DokanCoreValidateTrailingSlice(hdrSize, InBufferLen,
                                      Header->UNCNameOffset,
                                      Header->UNCNameLength, InBufferLen) ||
      !DokanCoreValidateTrailingSlice(
          hdrSize, InBufferLen, Header->VolumeSecurityDescriptorOffset,
          Header->VolumeSecurityDescriptorLength, InBufferLen)) {
    return FALSE;
  }
  return (BOOLEAN)(!DokanCoreSlicesOverlap(
                       Header->MountPointOffset, Header->MountPointLength,
                       Header->UNCNameOffset, Header->UNCNameLength) &&
                   !DokanCoreSlicesOverlap(
                       Header->MountPointOffset, Header->MountPointLength,
                       Header->VolumeSecurityDescriptorOffset,
                       Header->VolumeSecurityDescriptorLength) &&
                   !DokanCoreSlicesOverlap(
                       Header->UNCNameOffset, Header->UNCNameLength,
                       Header->VolumeSecurityDescriptorOffset,
                       Header->VolumeSecurityDescriptorLength));
}

static NTSTATUS ParseEventStartRequest(__in PREQUEST_CONTEXT RequestContext,
                                       __out PPARSED_EVENT_START Parsed) {
  // Bound MountPoint and UNCName so NUL-terminated UNICODE_STRING storage fits
  // in USHORT MaximumLength (<= 65534 bytes, 32766 WCHARs + NUL) without silent
  // truncation. Reserve headroom for the "\DosDevices\" prefix on MountPoint so
  // 32755..32766-WCHAR directory mount points report STATUS_NAME_TOO_LONG.
  const ULONG maxMountPointBytes = DOKAN_CORE_MAX_RAW_MOUNT_POINT_BYTES;
  const ULONG maxUncNameBytes = DOKAN_CORE_MAX_NUL_TERM_UTF16_BYTES;
  RtlZeroMemory(Parsed, sizeof(*Parsed));
  ULONG inBufferLen = GetProvidedInputSize(RequestContext->Irp);
  const UCHAR *raw =
      (const UCHAR *)RequestContext->Irp->AssociatedIrp.SystemBuffer;
  if (raw == NULL || inBufferLen < DOKAN_EVENT_START_V3_0_SIZE) {
    return STATUS_INVALID_PARAMETER;
  }
  // Copy the guaranteed 3.0 prefix first so StructSize and the 3.0 flag/feature
  // masks are read strictly within inBufferLen.
  RtlCopyMemory(&Parsed->Header, raw, DOKAN_EVENT_START_V3_0_SIZE);
  DOKAN_CORE_EVENT_START_PARAMS hdrParams;
  hdrParams.struct_size = Parsed->Header.StructSize;
  hdrParams.v3_0_size = DOKAN_EVENT_START_V3_0_SIZE;
  hdrParams.known_size = (uint32_t)sizeof(EVENT_START);
  hdrParams.flags = Parsed->Header.Flags;
  hdrParams.valid_std_flags = DOKAN_EVENT_VALID_STANDARD_MASK;
  hdrParams.requested_features = Parsed->Header.RequestedFeatures;
  hdrParams.required_features = Parsed->Header.RequiredFeatures;
  hdrParams.supported_features = DokanGetSupportedFeatures();

  const DOKAN_CORE_EVENT_START_STATUS hdrStatus =
      DokanCoreValidateEventStartHeader(raw, inBufferLen, &hdrParams,
                                        &Parsed->HeaderCheck);
  if (hdrStatus == DokanCoreEventStartInvalidArg ||
      hdrStatus == DokanCoreEventStartInvalidStructSize) {
    return STATUS_INVALID_PARAMETER;
  }
  const ULONG copySize = Parsed->HeaderCheck.copy_size;
  ASSERT(copySize >= DOKAN_EVENT_START_V3_0_SIZE &&
         copySize <= sizeof(EVENT_START) && copySize <= inBufferLen);
  RtlCopyMemory(&Parsed->Header, raw, copySize);

  if (!ValidateEventStartSliceLayout(&Parsed->Header, inBufferLen)) {
    return STATUS_INVALID_PARAMETER;
  }

  NTSTATUS status = CopyValidatedStartWideSlice(
      raw, Parsed->Header.StructSize, inBufferLen,
      Parsed->Header.MountPointOffset, Parsed->Header.MountPointLength,
      maxMountPointBytes, &Parsed->MountPoint, &Parsed->CapacityExceeded);
  if (NT_SUCCESS(status)) {
    status = CopyValidatedStartWideSlice(
        raw, Parsed->Header.StructSize, inBufferLen,
        Parsed->Header.UNCNameOffset, Parsed->Header.UNCNameLength,
        maxUncNameBytes, &Parsed->UNCName, &Parsed->CapacityExceeded);
  }
  if (NT_SUCCESS(status)) {
    status = CopyValidatedStartSecurityDescriptor(
        raw, Parsed->Header.StructSize, inBufferLen,
        Parsed->Header.VolumeSecurityDescriptorOffset,
        Parsed->Header.VolumeSecurityDescriptorLength,
        &Parsed->VolumeSecurityDescriptor);
  }
  if (NT_SUCCESS(status) && !Parsed->CapacityExceeded) {
    NTSTATUS normStatus = DokanAllocNormalizedMountPointCounted(
        Parsed->MountPoint, Parsed->Header.MountPointLength,
        /*AllowEmpty=*/TRUE, &Parsed->NormalizedMountPoint,
        &Parsed->NormalizedMountPointChars);
    // Defer malformed-syntax rejection to ValidateEventStartNegotiation so it
    // preserves Tier 2 ordering (DOKAN_START_FAILED + DetailStatus); only
    // allocation failure is a Tier 1 IRP error.
    if (normStatus == STATUS_INSUFFICIENT_RESOURCES) {
      status = normStatus;
    }
  }
  if (!NT_SUCCESS(status)) {
    FreeParsedEventStart(Parsed);
  }
  return status;
}

static NTSTATUS ResolveBaseVolumeGuid(__in BOOLEAN CallerIsPrivileged,
                                      __in const GUID *RequestedGuid,
                                      __in BOOLEAN IsDriveLetter,
                                      __out GUID *OutGuid) {
  if (IsZeroGuid(RequestedGuid)) {
    static const GUID kDriveBaseGuid = DOKAN_BASE_GUID;
    static const GUID kDirBaseGuid = DOKAN_DIRECTORY_MOUNTING_BASE_GUID;
    *OutGuid = IsDriveLetter ? kDriveBaseGuid : kDirBaseGuid;
    return STATUS_SUCCESS;
  }
  if (!CallerIsPrivileged) {
    return STATUS_ACCESS_DENIED;
  }
  *OutGuid = *RequestedGuid;
  return STATUS_SUCCESS;
}

#define DOKAN_MOUNT_TRIGGER_STACK_SIZE (40 * 1024)

typedef struct _DOKAN_TRIGGER_MOUNT_PARAMS {
  PDokanDCB Dcb;
  BOOLEAN IsNetworkFileSystem;
  NTSTATUS TriggerStatus;
} DOKAN_TRIGGER_MOUNT_PARAMS, *PDOKAN_TRIGGER_MOUNT_PARAMS;

// Builds "<DiskDeviceName>\" into StackBuffer when it fits, falling back to a
// DokanAllocZero buffer returned in *OutHeapBuffer for longer device names.
static NTSTATUS BuildDiskRootPath(
    _In_opt_ const UNICODE_STRING *DiskDeviceName,
    _Out_writes_z_(DOKAN_DEVICE_NAME_STACK_CHARS) PWCHAR StackBuffer,
    _Out_ PUNICODE_STRING OutRootPath,
    _Outptr_result_maybenull_ PWCHAR *OutHeapBuffer) {
  StackBuffer[0] = L'\0';
  RtlZeroMemory(OutRootPath, sizeof(*OutRootPath));
  *OutHeapBuffer = NULL;

  // Reserve room for both the trailing backslash and NUL terminator within
  // USHORT MaximumLength (<= 65534 bytes).
  if (DiskDeviceName == NULL || DiskDeviceName->Buffer == NULL ||
      DiskDeviceName->Length == 0 ||
      (DiskDeviceName->Length % sizeof(WCHAR)) != 0 ||
      DiskDeviceName->Length > DiskDeviceName->MaximumLength ||
      DiskDeviceName->Length >
          DOKAN_CORE_MAX_NUL_TERM_UTF16_BYTES - sizeof(WCHAR)) {
    return STATUS_NAME_TOO_LONG;
  }

  const SIZE_T nameChars = DiskDeviceName->Length / sizeof(WCHAR);
  const SIZE_T copyBytes = nameChars * sizeof(WCHAR);
  const SIZE_T allocBytes = (nameChars + 2u) * sizeof(WCHAR);
  PWCHAR buf = NULL;
  if (nameChars <= DOKAN_DEVICE_NAME_STACK_CHARS - 2u) {
    RtlCopyMemory(StackBuffer, DiskDeviceName->Buffer,
                  nameChars * sizeof(WCHAR));
    StackBuffer[nameChars] = L'\\';
    StackBuffer[nameChars + 1u] = L'\0';
    buf = StackBuffer;
  } else {
    PWCHAR heapBuf = DokanAllocZero(allocBytes);
    if (heapBuf == NULL) {
      return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlCopyMemory(heapBuf, DiskDeviceName->Buffer, copyBytes);
    heapBuf[nameChars] = L'\\';
    heapBuf[nameChars + 1u] = L'\0';
    *OutHeapBuffer = heapBuf;
    buf = heapBuf;
  }
  OutRootPath->Buffer = buf;
  OutRootPath->Length = (USHORT)(copyBytes + sizeof(WCHAR));
  OutRootPath->MaximumLength = (USHORT)allocBytes;
  return STATUS_SUCCESS;
}

// Triggers IopMountVolume on a newly created disk device using the standard
// Windows mount path instead of calling IoVerifyVolume on an unmounted disk
// (IoVerifyVolume allocates a replacement VPB when VPB_MOUNTED is clear,
// leaking the initial VPB allocated by IoCreateDevice). For local disk mounts,
// opening the named FILE_DEVICE_DISK object with FILE_READ_DATA routes through
// IopParseDevice -> IopCheckVpbMounted -> IopMountVolume on the initial VPB.
// Network mounts currently use an unnamed dummy FILE_DEVICE_DISK (so they
// cannot be opened by name here) and remain on IoVerifyVolume until replaced by
// a direct network redirector.
static EXPAND_STACK_CALLOUT DokanTriggerVolumeMountCallout;
static VOID NTAPI DokanTriggerVolumeMountCallout(_In_opt_ PVOID Parameter) {
  if (Parameter == NULL) {
    return;
  }
  PDOKAN_TRIGGER_MOUNT_PARAMS params = (PDOKAN_TRIGGER_MOUNT_PARAMS)Parameter;
  PDokanDCB dcb = params->Dcb;
  if (ReadAcquire(&dcb->Condition) >= DcbDismounting) {
    params->TriggerStatus = STATUS_DEVICE_REMOVED;
    return;
  }

  if (!params->IsNetworkFileSystem) {
    // Append a trailing backslash so RemainingName is non-empty and
    // IopCheckVpbMounted does not fall back to a RAW mount if DokanMountVolume
    // fails.
    WCHAR stackRootBuf[DOKAN_DEVICE_NAME_STACK_CHARS];
    PWCHAR heapRootBuf = NULL;
    UNICODE_STRING rootPath;
    NTSTATUS pathStatus = BuildDiskRootPath(dcb->DiskDeviceName, stackRootBuf,
                                            &rootPath, &heapRootBuf);
    if (!NT_SUCCESS(pathStatus)) {
      params->TriggerStatus = pathStatus;
      return;
    }

    // Clear DO_DEVICE_INITIALIZING only here, after dcb initialization,
    // InsertMountEntry, DokanStartEventNotificationThread, RemoveLock, and
    // stack expansion have all succeeded.
    ClearLongFlag(dcb->DeviceObject->Flags, DO_DEVICE_INITIALIZING);

    NTSTATUS status = STATUS_UNSUCCESSFUL;
    HANDLE volumeHandle = NULL;
    PIRP topLevelIrp = IoGetTopLevelIrp();

    __try {
      if (topLevelIrp != NULL) {
        IoSetTopLevelIrp(NULL);
      }

      IO_STATUS_BLOCK ioStatusBlock;
      OBJECT_ATTRIBUTES objectAttributes;
      InitializeObjectAttributes(&objectAttributes, &rootPath,
                                 OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL,
                                 NULL);
      status =
          ZwCreateFile(&volumeHandle, FILE_READ_DATA | SYNCHRONIZE,
                       &objectAttributes, &ioStatusBlock, NULL, 0,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    } __finally {
      if (volumeHandle != NULL) {
        ZwClose(volumeHandle);
      }
      if (topLevelIrp != NULL) {
        IoSetTopLevelIrp(topLevelIrp);
      }
      if (heapRootBuf != NULL) {
        DokanFree(heapRootBuf);
      }
    }

    params->TriggerStatus = status;
    if (NT_SUCCESS(status)) {
      WriteRelease8((CHAR volatile *)&dcb->MountTriggerSerialized, (CHAR)TRUE);
    }
    if (!NT_SUCCESS(status) ||
        ReadPointerAcquire((PVOID const volatile *)&dcb->Vcb) == NULL) {
      DOKAN_LOG_("ZwCreateFile volume mount trigger did not mount (0x%x %s)",
                 status, DokanGetNTSTATUSStr(status));
    }
    return;
  }

  ClearLongFlag(dcb->DeviceObject->Flags, DO_DEVICE_INITIALIZING);
  params->TriggerStatus = IoVerifyVolume(dcb->DeviceObject, FALSE);
  WriteRelease8((CHAR volatile *)&dcb->MountTriggerSerialized, (CHAR)TRUE);
}

static NTSTATUS DokanTriggerVolumeMount(_In_ PDokanDCB Dcb,
                                        _In_ BOOLEAN IsNetworkFileSystem,
                                        _Out_ NTSTATUS *OutTriggerStatus) {
  DOKAN_TRIGGER_MOUNT_PARAMS params;
  params.Dcb = Dcb;
  params.IsNetworkFileSystem = IsNetworkFileSystem;
  params.TriggerStatus = STATUS_SUCCESS;
  *OutTriggerStatus = STATUS_SUCCESS;

  // Expand onto a fresh kernel stack segment in the caller's thread/session
  // context so re-entrant ZwCreateFile -> IopMountVolume -> filter stack stays
  // safely within stack bounds while preserving per-session \DosDevices\
  // visibility for DOKAN_EVENT_CURRENT_SESSION mounts. Never fall back to the
  // unexpanded stack on expansion failure.
  SIZE_T expandSize =
      ((SIZE_T)DOKAN_MOUNT_TRIGGER_STACK_SIZE < (SIZE_T)MAXIMUM_EXPANSION_SIZE)
          ? (SIZE_T)DOKAN_MOUNT_TRIGGER_STACK_SIZE
          : (SIZE_T)MAXIMUM_EXPANSION_SIZE;
  NTSTATUS expandStatus = KeExpandKernelStackAndCalloutEx(
      DokanTriggerVolumeMountCallout, &params, expandSize,
      /*Wait=*/TRUE, /*Context=*/NULL);
  if (!NT_SUCCESS(expandStatus)) {
    DOKAN_LOG_("KeExpandKernelStackAndCalloutEx failed (0x%x %s)", expandStatus,
               DokanGetNTSTATUSStr(expandStatus));
    return expandStatus;
  }
  *OutTriggerStatus = params.TriggerStatus;
  return STATUS_SUCCESS;
}

static NTSTATUS ResolvePrePublishMountFailureStatus(
    _In_ NTSTATUS ExpandStatus, _In_ NTSTATUS MountAttemptStatus,
    _In_ NTSTATUS TriggerStatus) {
  if (!NT_SUCCESS(ExpandStatus)) {
    return ExpandStatus;
  }
  if (!NT_SUCCESS(MountAttemptStatus)) {
    return MountAttemptStatus;
  }
  if (TriggerStatus == STATUS_INSUFFICIENT_RESOURCES ||
      TriggerStatus == STATUS_NO_MEMORY ||
      TriggerStatus == STATUS_DEVICE_REMOVED ||
      TriggerStatus == STATUS_NAME_TOO_LONG) {
    return TriggerStatus;
  }
  return STATUS_SUCCESS;
}

// Validates Tier 2 EVENT_START version, unknown header tail, string capacity,
// device type, standard flag/feature negotiation, per-mount geometry fields,
// and mount-point normalization after capturing caller authorization context.
static NTSTATUS ValidateEventStartNegotiation(
    _Inout_ PPARSED_EVENT_START Parsed, _Out_ DEVICE_TYPE *OutDeviceType,
    _Out_ PULONG OutDeviceCharacteristics, _In_ PDOKAN_LOGGER Logger) {
  *OutDeviceType = FILE_DEVICE_DISK_FILE_SYSTEM;
  *OutDeviceCharacteristics = 0;

  if (Parsed->Header.UserVersion != (ULONG)DOKAN_DRIVER_VERSION) {
    DokanLogInfo(Logger, L"Driver version check in event start failed.");
    return STATUS_REVISION_MISMATCH;
  }
  if (Parsed->HeaderCheck.has_nonzero_tail) {
    DokanLogInfo(Logger,
                 L"Non-zero unknown EVENT_START header tail in event start.");
    return STATUS_NOT_SUPPORTED;
  }
  if (Parsed->CapacityExceeded) {
    DokanLogInfo(Logger,
                 L"MountPoint or UNCName exceeded internal storage capacity.");
    return STATUS_NAME_TOO_LONG;
  }
  if (!DokanValidateNetworkMountRequest(&Parsed->Header, Logger)) {
    return STATUS_NOT_SUPPORTED;
  }
  switch (Parsed->Header.DeviceType) {
    case DOKAN_DISK_FILE_SYSTEM:
      *OutDeviceType = FILE_DEVICE_DISK_FILE_SYSTEM;
      break;
#if DOKAN_ENABLE_NETWORK_FS
    case DOKAN_NETWORK_FILE_SYSTEM:
      *OutDeviceType = FILE_DEVICE_NETWORK_FILE_SYSTEM;
      *OutDeviceCharacteristics |= FILE_REMOTE_DEVICE;
      break;
#endif  // DOKAN_ENABLE_NETWORK_FS
    default:
      DokanLogInfo(Logger, L"Unknown EVENT_START DeviceType: %lu.",
                   Parsed->Header.DeviceType);
      return STATUS_INVALID_PARAMETER;
  }
  if (Parsed->HeaderCheck.has_unknown_flags) {
    DokanLogInfo(Logger, L"Unknown standard EVENT_START.Flags bit set.");
    return STATUS_NOT_SUPPORTED;
  }
  if (Parsed->HeaderCheck.required_not_requested) {
    DokanLogInfo(Logger,
                 L"EVENT_START.RequiredFeatures is not a subset of "
                 L"RequestedFeatures.");
    return STATUS_INVALID_PARAMETER;
  }
  if (Parsed->HeaderCheck.has_unsupported_feature) {
    DokanLogInfo(Logger,
                 L"EVENT_START.RequiredFeatures requests unsupported feature.");
    return STATUS_NOT_SUPPORTED;
  }
  uint32_t resolvedSectorSize = 0u;
  uint32_t resolvedAllocUnitSize = 0u;
  if (!DokanCoreResolveMountGeometry(
          (uint32_t)Parsed->Header.SectorSize,
          (uint32_t)Parsed->Header.AllocationUnitSize, &resolvedSectorSize,
          &resolvedAllocUnitSize)) {
    DokanLogInfo(Logger,
                 L"Invalid EVENT_START geometry: SectorSize=%lu "
                 L"AllocationUnitSize=%lu.",
                 Parsed->Header.SectorSize, Parsed->Header.AllocationUnitSize);
    return STATUS_INVALID_PARAMETER;
  }
  Parsed->ResolvedSectorSize = (USHORT)resolvedSectorSize;
  Parsed->ResolvedAllocationUnitSize = (ULONG)resolvedAllocUnitSize;
  if (Parsed->NormalizedMountPoint == NULL) {
    DokanLogInfo(Logger, L"MountPoint normalization failed in event start.");
    return STATUS_INVALID_PARAMETER;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS ResolveEventStartMountScope(
    _In_ PREQUEST_CONTEXT RequestContext, _In_ const PARSED_EVENT_START *Parsed,
    _In_ DEVICE_TYPE DeviceType, _In_ BOOLEAN UseMountManager,
    _Out_ PBOOLEAN OutMountGlobally, _Out_ PULONG OutSessionId,
    _In_ PDOKAN_LOGGER Logger) {
  *OutMountGlobally = TRUE;
  *OutSessionId = DOKAN_GLOBAL_SESSION_ID;
  const BOOLEAN isNetwork = DokanIsNetworkFileSystem(DeviceType);
  if (isNetwork && UseMountManager) {
    DokanLogInfo(Logger,
                 L"Mount Manager cannot be used with a network file system.");
    return STATUS_INVALID_PARAMETER;
  }
  if (!isNetwork && Parsed->UNCName != NULL && Parsed->UNCName[0] != L'\0') {
    DokanLogInfo(Logger,
                 L"UNCName cannot be specified for a non-network file system.");
    return STATUS_INVALID_PARAMETER;
  }
  if ((Parsed->Header.Flags & DOKAN_EVENT_CURRENT_SESSION) == 0ULL) {
    return STATUS_SUCCESS;
  }
  if (UseMountManager) {
    DokanLogInfo(Logger,
                 L"DOKAN_EVENT_CURRENT_SESSION cannot be combined with "
                 L"DOKAN_EVENT_MOUNT_MANAGER.");
    return STATUS_INVALID_PARAMETER;
  }
  ULONG callerSessionId = GetCurrentSessionId(RequestContext);
  if (callerSessionId == DOKAN_GLOBAL_SESSION_ID) {
    DokanLogInfo(Logger, L"Failed to resolve caller session ID.");
    return STATUS_UNSUCCESSFUL;
  }
  DOKAN_LOG_FINE_IRP(RequestContext, "Mounting on current session only");
  *OutMountGlobally = FALSE;
  *OutSessionId = callerSessionId;
  return STATUS_SUCCESS;
}

// Releases the newly created DCB and temporary buffers on DokanEventStart
// failures after DokanCreateDiskDevice succeeds. When DokanGlobalLocked is
// non-NULL, pins Dcb->DeviceObject before dropping DokanGlobalLocked->Resource
// and its critical region; otherwise the caller must keep Dcb->DeviceObject
// pinned across the call.
static VOID CleanupFailedEventStartAfterDcb(
    __in_opt PDOKAN_GLOBAL DokanGlobalLocked, __in PDokanDCB Dcb,
    __inout PARSED_EVENT_START *Parsed, __in PWCHAR BaseGuidString,
    __in PDOKAN_CONTROL DokanControl) {
  PDEVICE_OBJECT pinnedDiskDevice = NULL;
  if (DokanGlobalLocked != NULL) {
    pinnedDiskDevice = Dcb->DeviceObject;
    ObReferenceObject(pinnedDiskDevice);
    ExReleaseResourceLite(&DokanGlobalLocked->Resource);
    KeLeaveCriticalRegion();
  }
  DokanReleaseUnmountedDcb(Dcb);
  if (pinnedDiskDevice != NULL) {
    ObDereferenceObject(pinnedDiskDevice);
  }
  FreeParsedEventStart(Parsed);
  DokanFree(BaseGuidString);
  DokanFreeControlStrings(DokanControl);
  DokanFree(DokanControl);
}

// Sanitizes EVENT_START.FcbGarbageCollectionIntervalMs. Non-zero values below
// MIN_FCB_GARBAGE_COLLECTION_INTERVAL disable GC (returning 0, matching
// sys/public.h); values above MAX_FCB_GARBAGE_COLLECTION_INTERVAL are clamped
// so the timer period stays bounded and fits in KeSetTimerEx's signed LONG.
static ULONG DokanSanitizeFcbGcIntervalMs(__in PDOKAN_LOGGER Logger,
                                          __in ULONG IntervalMs) {
  if (IntervalMs == 0) {
    return 0;
  }
  if (IntervalMs < MIN_FCB_GARBAGE_COLLECTION_INTERVAL) {
    DokanLogInfo(Logger,
                 L"Not using FCB garbage collection because the"
                 L" specified interval of %lu is too low to be useful.",
                 IntervalMs);
    return 0;
  }
  if (IntervalMs > MAX_FCB_GARBAGE_COLLECTION_INTERVAL) {
    DokanLogInfo(Logger,
                 L"Clamping FCB garbage collection interval from %lu ms to "
                 L"%lu ms.",
                 IntervalMs, (ULONG)MAX_FCB_GARBAGE_COLLECTION_INTERVAL);
    return MAX_FCB_GARBAGE_COLLECTION_INTERVAL;
  }
  return IntervalMs;
}

// start event dispatching
NTSTATUS
DokanEventStart(__in PREQUEST_CONTEXT RequestContext) {
  ULONG inBufferLen;
  ULONG outBufferLen;
  PARSED_EVENT_START parsed;
  PEVENT_DRIVER_INFO driverInfo = NULL;
  PDokanDCB dcb = NULL;
  NTSTATUS status;
  DEVICE_TYPE deviceType;
  ULONG deviceCharacteristics = 0;
  WCHAR *baseGuidString = NULL;
  GUID baseGuid = DOKAN_BASE_GUID;
  UNICODE_STRING unicodeGuid;
  ULONG deviceNamePos;
  BOOLEAN useMountManager = FALSE;
  BOOLEAN mountGlobally = TRUE;
  BOOLEAN fileLockUserMode = FALSE;
  ULONG sessionId = DOKAN_GLOBAL_SESSION_ID;
  PSECURITY_DESCRIPTOR volumeSecurityDescriptor = NULL;
  BOOLEAN isMountPointDriveLetter = FALSE;

  DOKAN_INIT_LOGGER(logger, RequestContext->DeviceObject->DriverObject, 0);

  DOKAN_LOG_FINE_IRP(RequestContext, "Event start");

  // Authorize and snapshot caller credentials before buffer-size checks,
  // parsing, allocating, or emitting Tier 2 EVENT_DRIVER_INFO / Event Log
  // entries (matching DokanGlobalEventRelease and FSCTL_SET_DEBUG_MODE).
  // Subsequent direct privilege checks in DokanEventStart reuse
  // authContext.RequiresPrivilegedCaller so they stay consistent with the
  // snapshot committed to the DCB (directory reparse setup in
  // OpenDirectoryReparseHandle still checks the live token alongside
  // OBJ_FORCE_ACCESS_CHECK when requesting FILE_OPEN_FOR_BACKUP_INTENT).
  DOKAN_AUTH_CONTEXT authContext;
  status = DokanCaptureStartAuthContext(RequestContext, &authContext);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Caller is not authorized to start a mount: 0x%lx",
                       (ULONG)status);
    return status;
  }

  DokanLogInfo(&logger, L"Entered event start.");

  // DokanBuildRequestContext zeroes Irp->IoStatus.Information on entry, and
  // nothing sets it non-zero until CompleteEventStartFailed or final
  // STATUS_SUCCESS completion, so all Tier 1 error returns keep Information ==
  // 0.
  inBufferLen = GetProvidedInputSize(RequestContext->Irp);
  outBufferLen = GetProvidedOutputSize(RequestContext->Irp);
  const ULONG driverInfoCopyLen = GetEventDriverInfoPrefixSize(outBufferLen);
  if (inBufferLen < DOKAN_EVENT_START_V3_0_SIZE || driverInfoCopyLen == 0u) {
    DokanReleaseAuthContext(&authContext);
    return DokanLogError(
        &logger, STATUS_BUFFER_TOO_SMALL,
        L"Buffer IN/OUT received do not match the expected size.");
  }
  if (RequestContext->Irp->AssociatedIrp.SystemBuffer == NULL) {
    DokanReleaseAuthContext(&authContext);
    return DokanLogError(&logger, STATUS_INVALID_PARAMETER,
                         L"Missing SystemBuffer in event start.");
  }

  status = ParseEventStartRequest(RequestContext, &parsed);
  if (!NT_SUCCESS(status)) {
    DokanReleaseAuthContext(&authContext);
    return DokanLogError(&logger, status,
                         L"Invalid EVENT_START payload in event start.");
  }

  status = ValidateEventStartNegotiation(&parsed, &deviceType,
                                         &deviceCharacteristics, &logger);
  if (!NT_SUCCESS(status)) {
    DokanReleaseAuthContext(&authContext);
    FreeParsedEventStart(&parsed);
    return CompleteEventStartFailed(RequestContext, status, outBufferLen);
  }
  const ULONG64 activeFeatures = parsed.HeaderCheck.active_features;

  baseGuidString = DokanAllocZero(64 * sizeof(WCHAR));
  if (baseGuidString == NULL) {
    DokanReleaseAuthContext(&authContext);
    FreeParsedEventStart(&parsed);
    return DokanLogError(&logger, STATUS_INSUFFICIENT_RESOURCES,
                         L"Failed to allocate buffers in event start.");
  }

  UNICODE_STRING normalizedMountUnicode;
  normalizedMountUnicode.Buffer = parsed.NormalizedMountPoint;
  normalizedMountUnicode.Length =
      (USHORT)(parsed.NormalizedMountPointChars * sizeof(WCHAR));
  normalizedMountUnicode.MaximumLength =
      (USHORT)((parsed.NormalizedMountPointChars + 1u) * sizeof(WCHAR));
  isMountPointDriveLetter = IsMountPointDriveLetter(&normalizedMountUnicode);
  BOOLEAN isDirectoryMountPoint =
      (BOOLEAN)(normalizedMountUnicode.Length > 0 && !isMountPointDriveLetter);

  status = ResolveBaseVolumeGuid(authContext.RequiresPrivilegedCaller,
                                 &parsed.Header.BaseVolumeGuid,
                                 isMountPointDriveLetter, &baseGuid);
  if (!NT_SUCCESS(status)) {
    DokanReleaseAuthContext(&authContext);
    FreeParsedEventStart(&parsed);
    DokanFree(baseGuidString);
    return DokanLogError(
        &logger, status,
        L"Caller is not authorized to supply a custom BaseVolumeGuid.");
  }

  if ((parsed.Header.Flags &
       (DOKAN_EVENT_DEBUG_LOCK | DOKAN_EVENT_DEBUG_OPLOCKS |
        DOKAN_EVENT_DISPATCH_DRIVER_LOGS)) != 0 &&
      !authContext.RequiresPrivilegedCaller) {
    DokanReleaseAuthContext(&authContext);
    FreeParsedEventStart(&parsed);
    DokanFree(baseGuidString);
    return DokanLogError(
        &logger, STATUS_ACCESS_DENIED,
        L"Caller is not authorized to enable mount debug or driver log flags.");
  }

  parsed.Header.Flags &= ~DOKAN_EVENT_PRIVATE_MASK;

  if (parsed.Header.Flags & DOKAN_EVENT_REMOVABLE) {
    DOKAN_LOG_FINE_IRP(RequestContext, "DeviceCharacteristics |= FILE_REMOVABLE_MEDIA");
    deviceCharacteristics |= FILE_REMOVABLE_MEDIA;
  }

  if (parsed.Header.Flags & DOKAN_EVENT_WRITE_PROTECT) {
    DOKAN_LOG_FINE_IRP(RequestContext, "DeviceCharacteristics |= FILE_READ_ONLY_DEVICE");
    deviceCharacteristics |= FILE_READ_ONLY_DEVICE;
  }

  if (parsed.Header.Flags & DOKAN_EVENT_MOUNT_MANAGER) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Using Mount Manager");
    useMountManager = TRUE;
  }

  // Reject contradictory mount-option combinations before deriving
  // mountGlobally and the global-mount / UNC-provider privilege requirements.
  status = ResolveEventStartMountScope(RequestContext, &parsed, deviceType,
                                       useMountManager, &mountGlobally,
                                       &sessionId, &logger);
  if (!NT_SUCCESS(status)) {
    DokanReleaseAuthContext(&authContext);
    FreeParsedEventStart(&parsed);
    DokanFree(baseGuidString);
    return CompleteEventStartFailed(RequestContext, status, outBufferLen);
  }

  BOOLEAN requiresGlobalMountPrivilege =
      (BOOLEAN)(!useMountManager && mountGlobally);
  // FsRtlRegisterUncProvider registers a machine-global MUP provider in the
  // system process, so a network mount with a non-empty UNCName requires a
  // privileged caller even when DOKAN_EVENT_CURRENT_SESSION is set.
  BOOLEAN registersUncProvider =
      (BOOLEAN)(DokanIsNetworkFileSystem(deviceType) &&
                parsed.UNCName != NULL && parsed.UNCName[0] != L'\0');
  if ((requiresGlobalMountPrivilege || registersUncProvider) &&
      !authContext.RequiresPrivilegedCaller) {
    DokanReleaseAuthContext(&authContext);
    FreeParsedEventStart(&parsed);
    DokanFree(baseGuidString);
    if (requiresGlobalMountPrivilege) {
      return DokanLogError(
          &logger, STATUS_ACCESS_DENIED,
          L"Caller is not authorized to create a global non-MountManager "
          L"mount.");
    }
    return DokanLogError(
        &logger, STATUS_ACCESS_DENIED,
        L"Caller is not authorized to register a global UNC provider.");
  }

  // Empty MountPoint is rejected for both disk and network mounts until
  // DRIVELESS_UNC (feature bit 14, #879) ships. Check after the privilege gate
  // above so unauthorized global/UNC mount attempts still fail with
  // STATUS_ACCESS_DENIED, and before allocating DOKAN_CONTROL or taking
  // DokanGlobal->Resource.
  if (normalizedMountUnicode.Length == 0) {
    DokanLogInfo(&logger, L"Empty MountPoint is not supported in event start.");
    DokanReleaseAuthContext(&authContext);
    FreeParsedEventStart(&parsed);
    DokanFree(baseGuidString);
    return CompleteEventStartFailed(RequestContext, STATUS_INVALID_PARAMETER,
                                    outBufferLen);
  }

  if (parsed.Header.Flags & DOKAN_EVENT_FILELOCK_USER_MODE) {
    DOKAN_LOG_FINE_IRP(RequestContext, "FileLock in User Mode");
    fileLockUserMode = TRUE;
  }

  if (parsed.Header.Flags & DOKAN_EVENT_CASE_SENSITIVE) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Case sensitive enabled");
  }

  if (parsed.Header.Flags & DOKAN_EVENT_ENABLE_NETWORK_UNMOUNT) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Network unmount enabled");
  }

  PDOKAN_CONTROL dokanControl = DokanAllocZero(sizeof(DOKAN_CONTROL));
  if (dokanControl == NULL) {
    DokanReleaseAuthContext(&authContext);
    FreeParsedEventStart(&parsed);
    DokanFree(baseGuidString);
    return DokanLogError(&logger, STATUS_INSUFFICIENT_RESOURCES,
                         L"Failed to allocate mount control buffer.");
  }

  DokanScanForDismountedVcb(RequestContext->DokanGlobal);

  KeEnterCriticalRegion();
  ExAcquireResourceExclusiveLite(&RequestContext->DokanGlobal->Resource, TRUE);
#if DOKAN_ENABLE_OPTIONAL_FSCTLS
  if (ReadAcquire(&RequestContext->DokanGlobal->UnloadState) != DglUnloadNone) {
    ExReleaseResourceLite(&RequestContext->DokanGlobal->Resource);
    KeLeaveCriticalRegion();
    DokanReleaseAuthContext(&authContext);
    FreeParsedEventStart(&parsed);
    DokanFree(baseGuidString);
    DokanFree(dokanControl);
    return STATUS_DELETE_PENDING;
  }
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS

  DOKAN_LOG_FINE_IRP(RequestContext, "Checking for MountPoint %wZ",
                     &normalizedMountUnicode);
  PMOUNT_ENTRY foundPrevEntry = FindMountEntryByMountPoint(
      RequestContext->DokanGlobal, &normalizedMountUnicode, sessionId,
      /*ExclusiveLock=*/FALSE);
  if (foundPrevEntry != NULL && !useMountManager) {
    // Legacy behavior: fail on existing mount entry with the same mount point.
    // Note: there are edge cases where this entry (which is internal to dokan)
    // may be left around despite the drive being technically unmounted. In such
    // a case, the code outside this driver can't know that. Therefore, it's
    // advisable to set the flag and avoid this branch.
    ExReleaseResourceLite(&foundPrevEntry->Resource);
    ExReleaseResourceLite(&RequestContext->DokanGlobal->Resource);
    KeLeaveCriticalRegion();
    DokanReleaseAuthContext(&authContext);
    FreeParsedEventStart(&parsed);
    DokanFree(baseGuidString);
    DokanFree(dokanControl);
    return CompleteEventStartFailed(RequestContext,
                                    STATUS_OBJECT_NAME_COLLISION, outBufferLen);
  }

  // This has 2 effects that differ from legacy behavior: (1) try to get rid of
  // the occupied drive, if it's a dokan drive owned by the same user; (2) have
  // the mount manager avoid using the occupied drive, if it's not one we're
  // willing to get rid of. By having the mount manager take care of that, we
  // avoid having to figure out a new suitable mount point ourselves. Because of
  // various explicit mount manager IOCTLs that dokan historically issues, we
  // need a stricter flag to avoid clobbering dokan drives than to avoid
  // clobbering real ones.
  //
  // Unmount any conflicting Mount Manager drive outside DokanGlobal->Resource
  // (and its critical region) before deriving the MountId-based GUID and
  // creating the new disk device so GUID derivation and MountId increment stay
  // in a single lock hold and Mount Manager / NTFS IOCTLs never run under the
  // global lock.
  BOOLEAN oldDriveAttempted = FALSE;
  BOOLEAN oldDriveUnmounted = FALSE;
  if (foundPrevEntry != NULL) {
    PDEVICE_OBJECT oldDevice = foundPrevEntry->MountControl.DiskDeviceObject;
    PDokanDCB oldDcb = foundPrevEntry->MountControl.Dcb;
    ObReferenceObject(oldDevice);
    ExReleaseResourceLite(&foundPrevEntry->Resource);
    foundPrevEntry = NULL;
    ExReleaseResourceLite(&RequestContext->DokanGlobal->Resource);
    KeLeaveCriticalRegion();

    oldDriveAttempted = TRUE;
    oldDriveUnmounted = MaybeUnmountOldDrive(
        RequestContext, &logger, RequestContext->DokanGlobal, &authContext,
        oldDcb, &normalizedMountUnicode, sessionId);
    ObDereferenceObject(oldDevice);

    KeEnterCriticalRegion();
    ExAcquireResourceExclusiveLite(&RequestContext->DokanGlobal->Resource,
                                   TRUE);
#if DOKAN_ENABLE_OPTIONAL_FSCTLS
    if (ReadAcquire(&RequestContext->DokanGlobal->UnloadState) !=
        DglUnloadNone) {
      ExReleaseResourceLite(&RequestContext->DokanGlobal->Resource);
      KeLeaveCriticalRegion();
      DokanReleaseAuthContext(&authContext);
      FreeParsedEventStart(&parsed);
      DokanFree(baseGuidString);
      DokanFree(dokanControl);
      return STATUS_DELETE_PENDING;
    }
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS
    PMOUNT_ENTRY concurrentEntry = FindMountEntryByMountPoint(
        RequestContext->DokanGlobal, &normalizedMountUnicode, sessionId,
        /*ExclusiveLock=*/FALSE);
    if (concurrentEntry != NULL) {
      ExReleaseResourceLite(&concurrentEntry->Resource);
      oldDriveUnmounted = FALSE;
    }
  }

  baseGuid.Data2 =
      (USHORT)(RequestContext->DokanGlobal->MountId & 0xFFFF) ^ baseGuid.Data2;
  baseGuid.Data3 =
      (USHORT)(RequestContext->DokanGlobal->MountId >> 16) ^ baseGuid.Data3;

  status = RtlStringFromGUID(&baseGuid, &unicodeGuid);
  if (!NT_SUCCESS(status)) {
    ExReleaseResourceLite(&RequestContext->DokanGlobal->Resource);
    KeLeaveCriticalRegion();
    DokanReleaseAuthContext(&authContext);
    FreeParsedEventStart(&parsed);
    DokanFree(baseGuidString);
    DokanFree(dokanControl);
    return DokanLogError(&logger, status, L"Failed to convert GUID to string.");
  }

  RtlStringCchCopyW(baseGuidString, 64, unicodeGuid.Buffer);
  RtlFreeUnicodeString(&unicodeGuid);

  InterlockedIncrement((LONG *)&RequestContext->DokanGlobal->MountId);

  if (parsed.Header.VolumeSecurityDescriptorLength != 0) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Using volume security descriptor of length %lu",
                       parsed.Header.VolumeSecurityDescriptorLength);
    deviceCharacteristics |= FILE_DEVICE_SECURE_OPEN;
    volumeSecurityDescriptor = parsed.VolumeSecurityDescriptor;
  }

  status = DokanCreateDiskDevice(
      RequestContext->DeviceObject->DriverObject,
      RequestContext->DokanGlobal->MountId, parsed.MountPoint, parsed.UNCName,
      volumeSecurityDescriptor, sessionId, baseGuidString,
      RequestContext->DokanGlobal, deviceType, deviceCharacteristics,
      mountGlobally, useMountManager, dokanControl);

  if (!NT_SUCCESS(status)) {
    ExReleaseResourceLite(&RequestContext->DokanGlobal->Resource);
    KeLeaveCriticalRegion();
    DokanReleaseAuthContext(&authContext);
    FreeParsedEventStart(&parsed);
    DokanFree(baseGuidString);
    DokanFreeControlStrings(dokanControl);
    DokanFree(dokanControl);
    return DokanLogError(&logger, status, L"Disk device creation failed.");
  }

  driverInfo =
      (PEVENT_DRIVER_INFO)RequestContext->Irp->AssociatedIrp.SystemBuffer;
  (VOID) FillEventDriverInfoHeader(driverInfo, outBufferLen, DOKAN_START_FAILED,
                                   STATUS_SUCCESS);

  dcb = dokanControl->Dcb;
  DokanCommitDcbAuthContext(dcb, &authContext);
  if (DokanIsNetworkFileSystem(deviceType) &&
      parsed.VolumeSecurityDescriptor != NULL) {
    dcb->VolumeSecurityDescriptor = parsed.VolumeSecurityDescriptor;
    parsed.VolumeSecurityDescriptor = NULL;
  }
  dokanControl->MountOptions = parsed.Header.Flags;
  dcb->MountOptions = parsed.Header.Flags;
  dcb->SectorSize = parsed.ResolvedSectorSize;
  dcb->AllocationUnitSize = parsed.ResolvedAllocationUnitSize;
  DokanSetDeviceSectorSize(dcb->DeviceObject, dcb->SectorSize);
  dcb->PosixUnlinkRename =
      (parsed.Header.Flags & DOKAN_EVENT_POSIX_UNLINK_RENAME) != 0;
  dcb->DispatchDriverLogs =
      (parsed.Header.Flags & DOKAN_EVENT_DISPATCH_DRIVER_LOGS) != 0;
  dcb->AllowIpcBatching =
      (parsed.Header.Flags & DOKAN_EVENT_ALLOW_IPC_BATCHING) != 0;
  ULONG debugSnapshot = DokanGetDebugMode();
  dcb->LockDebugEnabled = (parsed.Header.Flags & DOKAN_EVENT_DEBUG_LOCK) != 0 ||
                          (debugSnapshot & DOKAN_DEBUG_LOCK) != 0;
  dcb->LogOplocks = (parsed.Header.Flags & DOKAN_EVENT_DEBUG_OPLOCKS) != 0 ||
                    (debugSnapshot & DOKAN_DEBUG_OPLOCKS) != 0;

  if (dcb->DispatchDriverLogs) {
    IncrementVcbLogCacheCount();
    InterlockedExchange(&dcb->LogCacheCounted, 1);
  }

  if (oldDriveAttempted) {
    if (oldDriveUnmounted) {
      driverInfo->Flags |= DOKAN_DRIVER_INFO_OLD_DRIVE_UNMOUNTED;
    } else {
      driverInfo->Flags |= DOKAN_DRIVER_INFO_OLD_DRIVE_LEFT_MOUNTED;
      dcb->ForceDriveLetterAutoAssignment = TRUE;
    }
  } else if (parsed.Header.Flags & DOKAN_EVENT_DRIVE_LETTER_IN_USE) {
    // The drive letter is perceived as being in use in user mode, and this
    // driver doesn't own it. In this case we explicitly ask not to use it.
    // Although we ask the mount manager to avoid clobbering existing links
    // in device.c, that only works for persistent ones and not e.g. if you
    // do something like "subst g: c:\temp".
    DokanLogInfo(
        &logger,
        L"Forcing auto-assignment because the drive letter is in use by"
        L" another driver.");
    dcb->ForceDriveLetterAutoAssignment = TRUE;
  }
  if (!isMountPointDriveLetter) {
    dcb->ForceDriveLetterAutoAssignment = FALSE;
  }
  if (dcb->ForceDriveLetterAutoAssignment) {
    driverInfo->Flags |= DOKAN_DRIVER_INFO_AUTO_ASSIGN_REQUESTED;
  }
  if (!InsertMountEntry(RequestContext->DokanGlobal, dokanControl)) {
    CleanupFailedEventStartAfterDcb(RequestContext->DokanGlobal, dcb, &parsed,
                                    baseGuidString, dokanControl);
    return DokanLogError(&logger, STATUS_INSUFFICIENT_RESOURCES,
                         L"Failed to allocate new mount entry.");
  }
  DokanLogInfo(&logger, L"Inserted new mount entry.");

  dcb->FileLockInUserMode = fileLockUserMode;
  driverInfo->DeviceNumber = RequestContext->DokanGlobal->MountId;
  driverInfo->MountId = RequestContext->DokanGlobal->MountId;
  driverInfo->Status = DOKAN_MOUNTED;
  driverInfo->DriverVersion = DOKAN_DRIVER_VERSION;

  // SymbolicName is
  // \\DosDevices\\Global\\Volume{D6CC17C5-1734-4085-BCE7-964F1E9F5DE9}
  // Finds the last '\' and copy into DeviceName.
  // DeviceName is \Volume{D6CC17C5-1734-4085-BCE7-964F1E9F5DE9}
  const size_t symLinkChars = dcb->SymbolicLinkName->Length / sizeof(WCHAR);
  deviceNamePos = (ULONG)DokanCoreFindLastUtf16Char(
      (const uint16_t *)dcb->SymbolicLinkName->Buffer,
      dcb->SymbolicLinkName->Length, (uint16_t)'\\',
      symLinkChars > 0u ? symLinkChars - 1u : 0u, /*after_match=*/false);

  status = RtlStringCchCopyW(driverInfo->DeviceName,
                             sizeof(driverInfo->DeviceName) / sizeof(WCHAR),
                             &(dcb->SymbolicLinkName->Buffer[deviceNamePos]));
  if (!NT_SUCCESS(status)) {
    DokanLogError(&logger, status,
                  L"Symbolic link suffix exceeds "
                  L"EVENT_DRIVER_INFO.DeviceName capacity.");
    CleanupFailedEventStartAfterDcb(RequestContext->DokanGlobal, dcb, &parsed,
                                    baseGuidString, dokanControl);
    return CompleteEventStartFailed(RequestContext, STATUS_NAME_TOO_LONG,
                                    outBufferLen);
  }

  // Set the irp timeout in milliseconds.
  // If the IrpTimeout is 0, we assume that the value was not changed.
  dcb->IrpTimeout = DOKAN_IRP_PENDING_TIMEOUT;
  if (parsed.Header.IrpTimeout > 0) {
    if (parsed.Header.IrpTimeout > DOKAN_IRP_PENDING_TIMEOUT_RESET_MAX) {
      parsed.Header.IrpTimeout = DOKAN_IRP_PENDING_TIMEOUT_RESET_MAX;
    }

    if (parsed.Header.IrpTimeout < DOKAN_IRP_PENDING_TIMEOUT) {
      parsed.Header.IrpTimeout = DOKAN_IRP_PENDING_TIMEOUT;
    }
    dcb->IrpTimeout = parsed.Header.IrpTimeout;
  }
  dcb->FcbGarbageCollectionIntervalMs = DokanSanitizeFcbGcIntervalMs(
      &logger, parsed.Header.FcbGarbageCollectionIntervalMs);

  DokanLogInfo(&logger, L"Event start using mount ID: %d; device name: %s.",
               dcb->MountId, driverInfo->DeviceName);

  dcb->UseAltStream = 0;
  if (parsed.Header.Flags & DOKAN_EVENT_ALTERNATIVE_STREAM_ON) {
    DOKAN_LOG_FINE_IRP(RequestContext, "ALT_STREAM_ON");
    dcb->UseAltStream = 1;
  }

  status = DokanStartEventNotificationThread(dcb);
  if (!NT_SUCCESS(status)) {
    CleanupFailedEventStartAfterDcb(RequestContext->DokanGlobal, dcb, &parsed,
                                    baseGuidString, dokanControl);
    return DokanLogError(&logger, status,
                         L"Failed to start event notification thread.");
  }

  // Pin diskDeviceObject across the remainder of DokanEventStart (including any
  // fallback DokanReleaseUnmountedDcb) and hold dcb->RemoveLock across the
  // post-unlock mount trigger and Mount Manager / directory reparse handoff.
  PDEVICE_OBJECT diskDeviceObject = dcb->DeviceObject;
  ObReferenceObject(diskDeviceObject);
  NTSTATUS removeLockStatus =
      IoAcquireRemoveLock(&dcb->RemoveLock, RequestContext);
  ASSERT(NT_SUCCESS(removeLockStatus));

  ExReleaseResourceLite(&RequestContext->DokanGlobal->Resource);
  KeLeaveCriticalRegion();

  BOOLEAN unmountPending = !NT_SUCCESS(removeLockStatus);
  NTSTATUS expandStatus = STATUS_SUCCESS;
  NTSTATUS triggerStatus = STATUS_SUCCESS;
  if (NT_SUCCESS(removeLockStatus)) {
    expandStatus = DokanTriggerVolumeMount(
        dcb, DokanIsNetworkFileSystem(deviceType), &triggerStatus);
    unmountPending = IsUnmountPending(diskDeviceObject);
    if (!unmountPending &&
        ReadPointerAcquire((PVOID const volatile *)&dcb->Vcb) != NULL) {
      FinalizePostMountPointSetup(RequestContext, dcb, isMountPointDriveLetter,
                                  isDirectoryMountPoint, driverInfo, &logger);
    }
    unmountPending = unmountPending || IsUnmountPending(diskDeviceObject);
    // Signal MountCompletedEvent strictly before releasing RemoveLock so any
    // waiting DokanEventRelease wakes only once post-mount setup completes.
    KeSetEvent(&dcb->MountCompletedEvent, 0, FALSE);
    IoReleaseRemoveLock(&dcb->RemoveLock, RequestContext);
  } else {
    KeSetEvent(&dcb->MountCompletedEvent, 0, FALSE);
  }

  if (unmountPending) {
    CleanupFailedEventStartAfterDcb(/*DokanGlobalLocked=*/NULL, dcb, &parsed,
                                    baseGuidString, dokanControl);
    ObDereferenceObject(diskDeviceObject);
    return DokanLogError(&logger, STATUS_INSUFFICIENT_RESOURCES,
                         L"The device is unmounting before DokanEventStart "
                         L"completed.");
  }

  // Look up by immutable heap-allocated DeviceName (resetting MountPoint
  // in-place to reuse dokanControl without a second copy): Mount Manager may
  // have auto-assigned a different drive letter during the mount trigger, and
  // avoiding FindMountEntryByName avoids touching dcb after RemoveLock release.
  DokanResetUnicodeString(&dokanControl->MountPoint);
  PMOUNT_ENTRY mountEntry = FindMountEntry(
      RequestContext->DokanGlobal, dokanControl, /*ExclusiveLock=*/FALSE);
  if (!mountEntry) {
    CleanupFailedEventStartAfterDcb(/*DokanGlobalLocked=*/NULL, dcb, &parsed,
                                    baseGuidString, dokanControl);
    ObDereferenceObject(diskDeviceObject);
    return DokanLogError(
        &logger, STATUS_INSUFFICIENT_RESOURCES,
        L"Unable to find mount entry after insert and volume mount trigger. "
        L"The device must have been removed.");
  }

  if (useMountManager && isMountPointDriveLetter) {
    // The mount entry now has the actual mount point, because the mount trigger
    // re-entrantly invokes DokanMountVolume, which publishes the volume to
    // Mount Manager (re-entrantly issuing IOCTL_MOUNTDEV_LINK_CREATED and
    // updating the mount entry). We now copy the actual drive letter to the
    // returned info. We expect it to be in the form \DosDevices\G:. If it's a
    // directory mount point, this value is unused by the library.
    const UNICODE_STRING *actualMp = &mountEntry->MountControl.MountPoint;
    if (actualMp->Buffer != NULL &&
        actualMp->Length >=
            (DOKAN_CORE_DOS_DEVICES_PREFIX_CHARS + 2u) * sizeof(WCHAR) &&
        IsMountPointDriveLetter(actualMp)) {
      driverInfo->ActualDriveLetter =
          actualMp->Buffer[DOKAN_CORE_DOS_DEVICES_PREFIX_CHARS];
      DokanLogInfo(&logger, L"Returning actual mount point %c",
                   driverInfo->ActualDriveLetter);
    } else {
      DokanLogInfo(&logger,
                   L"Warning: actual mount point %wZ does not have expected "
                   L"drive-letter form.",
                   DokanSafeLogUnicodeString(actualMp));
    }
  }

  PDEVICE_OBJECT volumeDeviceObject =
      mountEntry->MountControl.VolumeDeviceObject;
  if (volumeDeviceObject != NULL) {
    ObReferenceObject(volumeDeviceObject);
  }
  ExReleaseResourceLite(&mountEntry->Resource);

  FreeParsedEventStart(&parsed);
  DokanFree(baseGuidString);
  DokanFreeControlStrings(dokanControl);
  DokanFree(dokanControl);

  if (volumeDeviceObject == NULL) {
    DokanReleaseUnmountedDcb(dcb);
    // diskDeviceObject remains pinned until ObDereferenceObject below;
    // DokanReleaseUnmountedDcb waits on MountAttemptDoneEvent for any claimed
    // DokanMountVolume in flight, and DokanDeleteDcb keeps MountAttemptStatus
    // intact (same lifetime invariant as its ActiveRefCount decrement).
    const NTSTATUS mountAttemptStatus =
        (NTSTATUS)ReadAcquire((LONG const volatile *)&dcb->MountAttemptStatus);
    const NTSTATUS prePublishStatus = ResolvePrePublishMountFailureStatus(
        expandStatus, mountAttemptStatus, triggerStatus);
    if (!NT_SUCCESS(prePublishStatus)) {
      ObDereferenceObject(diskDeviceObject);
      return DokanLogError(&logger, prePublishStatus,
                           L"Volume mount failed before VCB publication.");
    }
    const NTSTATUS fallbackDetail =
        NT_SUCCESS(triggerStatus) ? STATUS_UNSUCCESSFUL : triggerStatus;
    (VOID) FillEventDriverInfoHeader(driverInfo, outBufferLen,
                                     DOKAN_START_FAILED, fallbackDetail);
  } else if ((driverInfo->Flags & DOKAN_DRIVER_INFO_NO_MOUNT_POINT_ASSIGNED) ||
             driverInfo->Status == DOKAN_START_FAILED) {
    DokanEventRelease(RequestContext, volumeDeviceObject);
    driverInfo->Status = DOKAN_START_FAILED;
    driverInfo->DeviceNumber = 0;
    driverInfo->MountId = 0;
    driverInfo->ActualDriveLetter = L'\0';
    driverInfo->ActiveFeatures = 0ULL;
    RtlZeroMemory(driverInfo->DeviceName, sizeof(driverInfo->DeviceName));
    if (NT_SUCCESS(driverInfo->DetailStatus)) {
      driverInfo->DetailStatus = STATUS_UNSUCCESSFUL;
    }
  } else {
    driverInfo->ActiveFeatures = activeFeatures;
    driverInfo->DetailStatus = STATUS_SUCCESS;
  }

  RequestContext->Irp->IoStatus.Status = STATUS_SUCCESS;
  RequestContext->Irp->IoStatus.Information = driverInfoCopyLen;

  if (volumeDeviceObject != NULL) {
    ObDereferenceObject(volumeDeviceObject);
  }
  ObDereferenceObject(diskDeviceObject);

  DokanLogInfo(&logger, L"Finished event start with status %d and flags: %I32x",
               driverInfo->Status, driverInfo->Flags);
  DOKAN_LOG_FINE_IRP(RequestContext,
                     "Finished event start with status %d and flags: %I32x",
                     driverInfo->Status, driverInfo->Flags);
  return RequestContext->Irp->IoStatus.Status;
}

// Re-arms DokanIrpCancelRoutine on a pending IRP_MJ_WRITE while the caller
// holds PendingIrp.ListLock. Returns TRUE if the IRP was canceled while its
// cancel routine was cleared and this caller reclaimed ownership (unlinked
// IrpEntry and cleared DRIVER_CONTEXT_IRP_ENTRY); the caller must then free
// any remaining DRIVER_CONTEXT_EVENT payload, free IrpEntry, and complete
// WriteIrp with STATUS_CANCELLED after releasing the spinlock.
static BOOLEAN ReclaimWriteIrpIfCanceledLocked(__in PIRP_ENTRY IrpEntry,
                                               __in PIRP WriteIrp) {
  IoSetCancelRoutine(WriteIrp, DokanIrpCancelRoutine);
  if (WriteIrp->Cancel && IoSetCancelRoutine(WriteIrp, NULL) != NULL) {
    RemoveEntryList(&IrpEntry->ListEntry);
    InitializeListHead(&IrpEntry->ListEntry);
    if (IsListEmpty(&IrpEntry->IrpList->ListHead)) {
      KeClearEvent(&IrpEntry->IrpList->NotEmpty);
    }
    WriteIrp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_IRP_ENTRY] = NULL;
    return TRUE;
  }
  return FALSE;
}

// Opportunistically maps a METHOD_OUT_DIRECT FSCTL_EVENT_WRITE output MDL
// before acquiring PendingIrp.ListLock so system PTE mapping runs outside the
// spinlock at the caller's IRQL (normally PASSIVE_LEVEL). Returns NULL without
// failing the request when the output buffer or MDL cannot hold an
// EVENT_CONTEXT header, the MDL is chained, or mapping fails; DokanEventWrite
// enforces the exact status precedence under PendingIrp.ListLock.
static _IRQL_requires_max_(DISPATCH_LEVEL) _Ret_maybenull_ PVOID
    TryMapEventWriteOutputMdl(_In_opt_ PMDL OutputMdl,
                              _In_ ULONG OutputBufferLength) {
  if (OutputBufferLength < sizeof(EVENT_CONTEXT)) {
    return NULL;
  }
  PVOID mapped = NULL;
  if (!NT_SUCCESS(DokanMapSingleMdl(OutputMdl, (ULONG)sizeof(EVENT_CONTEXT),
                                    &mapped))) {
    return NULL;
  }
  return mapped;
}

// Validates that a staged large-write payload exists and fits within the
// caller's FSCTL_EVENT_WRITE output length and single output MDL, preserving
// the exact status precedence ahead of the caller's mapped-buffer check. Caller
// must hold PendingIrp.ListLock with the write IRP's cancel routine cleared.
static _IRQL_requires_(DISPATCH_LEVEL) _Must_inspect_result_ NTSTATUS
    ValidatePendingWriteEventOutput(_In_ PREQUEST_CONTEXT RequestContext,
                                    _In_opt_ const EVENT_CONTEXT *EventContext,
                                    _In_ ULONG OutputBufferLength,
                                    _In_opt_ const MDL *OutputMdl) {
  if (EventContext == NULL) {
    // Duplicate FSCTL_EVENT_WRITE after the payload was already transferred
    // (or a write IRP with no stashed large-write context).
    DOKAN_LOG_FINE_IRP(RequestContext, "EventWrite: Missing event context");
    return STATUS_INVALID_PARAMETER;
  }

  ASSERT(EventContext->Length >= sizeof(EVENT_CONTEXT));
  if (OutputBufferLength < EventContext->Length) {
    DOKAN_LOG_FINE_IRP(RequestContext, "EventWrite: Buffer too small");
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  // FSCTL_EVENT_WRITE uses METHOD_OUT_DIRECT; reject a missing, chained, or
  // undersized output MDL instead of falling back to SystemBuffer (which holds
  // the input struct).
  if (OutputMdl == NULL) {
    DOKAN_LOG_FINE_IRP(RequestContext, "EventWrite: Missing output MDL");
    return STATUS_INVALID_PARAMETER;
  }
  if (!DokanHasSingleMdlSpan(OutputMdl, EventContext->Length)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "EventWrite: Invalid output MDL span");
    return STATUS_INVALID_PARAMETER;
  }

  return STATUS_SUCCESS;
}

// Copies a staged large-write EVENT_CONTEXT into the caller-supplied buffer.
NTSTATUS
DokanEventWrite(__in PREQUEST_CONTEXT RequestContext) {
  const EVENT_INFORMATION *eventInfo =
      GetValidatedEventInfoInput(RequestContext->Irp);
  if (eventInfo == NULL) {
    return STATUS_INVALID_PARAMETER;
  }

  DOKAN_LOG_FINE_IRP(RequestContext, "EventInfo #%llX",
                     eventInfo->SerialNumber);

  // Map the output MDL before taking PendingIrp.ListLock; do not return early
  // when outputMdl or mappedBuffer is NULL so unmatched serials, non-write
  // IRPs, duplicate fetches, short output lengths, and invalid MDLs keep their
  // existing status precedence. The I/O Manager unmaps the IRP-owned MDL on
  // completion even if the request fails.
  ASSERT(KeGetCurrentIrql() <= DISPATCH_LEVEL);
  const ULONG outputBufferLength = GetProvidedOutputSize(RequestContext->Irp);
  PMDL outputMdl = RequestContext->Irp->MdlAddress;
  PVOID mappedBuffer = TryMapEventWriteOutputMdl(outputMdl, outputBufferLength);

  KIRQL oldIrql;
  KeAcquireSpinLock(&RequestContext->Dcb->PendingIrp.ListLock, &oldIrql);

  // PendingIrp.ListHead is ordered strictly ascending by SerialNumber.
  PLIST_ENTRY listHead = &RequestContext->Dcb->PendingIrp.ListHead;
  PENDING_IRP_SCAN scan;
  InitPendingIrpScanLocked(listHead, &scan);
  PIRP_ENTRY irpEntry =
      FindPendingIrpBySerialLocked(listHead, &scan, eventInfo->SerialNumber);
  if (irpEntry != NULL && irpEntry->RequestContext.Irp == NULL) {
    // This IRP has already been canceled.
    ASSERT(irpEntry->CancelRoutineFreeMemory == FALSE);
    RemoveEntryList(&irpEntry->ListEntry);
    DokanFreeIrpEntry(irpEntry);
    irpEntry = NULL;
  }
  if (irpEntry == NULL) {
    KeReleaseSpinLock(&RequestContext->Dcb->PendingIrp.ListLock, oldIrql);
    // If the corresponding IRP is not found, the caller has already canceled
    // the operation (or it completed or timed out) and the IRP was removed.
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "EventWrite : Cannot found corresponding IRP. User should "
        "already canceled the operation. Return STATUS_CANCELLED.");
    return STATUS_CANCELLED;
  }

  PIRP writeIrp = irpEntry->RequestContext.Irp;
  const IO_STACK_LOCATION *writeIrpSp = irpEntry->RequestContext.IrpSp;
  ASSERT(writeIrpSp != NULL);
  if (writeIrpSp == NULL || writeIrpSp->MajorFunction != IRP_MJ_WRITE) {
    KeReleaseSpinLock(&RequestContext->Dcb->PendingIrp.ListLock, oldIrql);
    RequestContext->Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
    RequestContext->Irp->IoStatus.Information = 0;
    return STATUS_INVALID_PARAMETER;
  }

  if (IoSetCancelRoutine(writeIrp, NULL) == NULL) {
    // Cancel routine has already claimed writeIrp and will run as soon as we
    // release PendingIrp.ListLock; leave writeIrp untouched.
    RemoveEntryList(&irpEntry->ListEntry);
    InitializeListHead(&irpEntry->ListEntry);
    irpEntry->CancelRoutineFreeMemory = TRUE;
    KeReleaseSpinLock(&RequestContext->Dcb->PendingIrp.ListLock, oldIrql);
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "EventWrite: Write IRP is already canceling. Return STATUS_CANCELLED.");
    return STATUS_CANCELLED;
  }

  PEVENT_CONTEXT eventContext =
      (PEVENT_CONTEXT)
          writeIrp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT];
  PEVENT_CONTEXT detachedEventContext = NULL;
  const ULONG64 serialNumber = irpEntry->SerialNumber;
  NTSTATUS status = ValidatePendingWriteEventOutput(
      RequestContext, eventContext, outputBufferLength, outputMdl);
  if (NT_SUCCESS(status)) {
    if (mappedBuffer == NULL) {
      DOKAN_LOG_FINE_IRP(RequestContext, "EventWrite: Failed to map buffer");
      status = STATUS_INSUFFICIENT_RESOURCES;
    } else {
      // Only detach the staged payload once output validation and mapping
      // succeed so recoverable transfer failures can be retried; otherwise
      // DokanTryCompleteWrite, cancel, or timeout owns cleanup.
      detachedEventContext = eventContext;
      writeIrp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT] = NULL;
    }
  }

  const BOOLEAN writeCanceled =
      ReclaimWriteIrpIfCanceledLocked(irpEntry, writeIrp);
  KeReleaseSpinLock(&RequestContext->Dcb->PendingIrp.ListLock, oldIrql);

  // Do not inspect writeIrp or irpEntry below unless writeCanceled is TRUE:
  // once PendingIrp.ListLock is released, a concurrent reply, cancel, timeout,
  // or unmount may complete and free them. detachedEventContext is exclusively
  // owned by this call, so copy and free it outside the spinlock.
  ULONG info = 0;
  if (detachedEventContext != NULL) {
    if (!writeCanceled) {
      // The staged event context was not queued on NotifyEvent, so assign the
      // serial number from the initial header stub sent to user mode.
      detachedEventContext->SerialNumber = serialNumber;
      RtlCopyMemory(mappedBuffer, detachedEventContext,
                    detachedEventContext->Length);
      info = detachedEventContext->Length;
    }
    // Also refunds the staged-write budget; DokanDiskUserFsRequest holds
    // Dcb->RemoveLock across DokanEventWrite so Dcb and Dcb->Global stay alive
    // even if writeIrp already completed and closed after unlocking.
    DokanFreeEventContext(detachedEventContext);
  }

  if (writeCanceled) {
    DokanFreePendingWriteEventContext(writeIrp);
    DokanFreeIrpEntry(irpEntry);
    writeIrp->IoStatus.Information = 0;
    DokanCompleteIrpRequest(writeIrp, STATUS_CANCELLED);
    status = STATUS_CANCELLED;
    info = 0;
  }

  RequestContext->Irp->IoStatus.Status = status;
  RequestContext->Irp->IoStatus.Information = info;

  // This IRP will be completed by the caller function.
  return RequestContext->Irp->IoStatus.Status;
}
