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
#include "util/irp_buffer_helper.h"
#include "core/irp_math.h"

_Static_assert((EVENT_CONTEXT_MAX_SIZE & 7u) == 0u,
               "EVENT_CONTEXT_MAX_SIZE must be 8-byte aligned so raw and "
               "aligned lengths agree on the staged-write threshold");

typedef struct _DOKAN_WRITE_PLAN {
  ULONG WriteLength;
  ULONG EventLength;
  SIZE_T StagedAllocBytes;
  LARGE_INTEGER ByteOffset;
  BOOLEAN FromUserBuffer;
  BOOLEAN WriteToEof;
  BOOLEAN IsPagingIo;
  BOOLEAN IsNonCached;
  BOOLEAN IsSynchronousIo;
  BOOLEAN UseOplockRetry;
} DOKAN_WRITE_PLAN;

// Validates the write source buffer without mapping system PTEs so oversized or
// oplock-parked MDL-backed writes do not consume system VA before staging.
static _Must_inspect_result_ NTSTATUS
DokanValidateWriteBuffer(_In_ const IRP *Irp, _In_ ULONG WriteLength,
                         _Out_ PBOOLEAN OutFromUserBuffer) {
  *OutFromUserBuffer = FALSE;
  if (Irp->MdlAddress != NULL) {
    return DokanHasSingleMdlSpan(Irp->MdlAddress, WriteLength)
               ? STATUS_SUCCESS
               : STATUS_INVALID_PARAMETER;
  }
  // Do not call DokanAllocateMdl here: it locks pages with IoWriteAccess and
  // would reject read-only source buffers.
  if (Irp->UserBuffer == NULL) {
    return (Irp->RequestorMode != KernelMode) ? STATUS_INVALID_USER_BUFFER
                                              : STATUS_INVALID_PARAMETER;
  }
  *OutFromUserBuffer = TRUE;
  return STATUS_SUCCESS;
}

static _IRQL_requires_max_(DISPATCH_LEVEL) _Must_inspect_result_ NTSTATUS
    DokanMapWriteBuffer(_In_ const IRP *Irp, _In_ ULONG WriteLength,
                        _In_ BOOLEAN FromUserBuffer,
                        _Outptr_result_nullonfailure_ PVOID *OutBuffer) {
  *OutBuffer = NULL;
  if (FromUserBuffer) {
    if (Irp->UserBuffer == NULL) {
      return STATUS_INVALID_PARAMETER;
    }
    *OutBuffer = Irp->UserBuffer;
    return STATUS_SUCCESS;
  }
  return DokanMapSingleMdl(Irp->MdlAddress, WriteLength, OutBuffer);
}

static _IRQL_requires_max_(APC_LEVEL) _Must_inspect_result_ NTSTATUS
    DokanCopyWritePayload(_Out_writes_bytes_(Length) PVOID Dest,
                          _In_reads_bytes_(Length) const VOID *Source,
                          _In_ ULONG Length, _In_ BOOLEAN FromUserBuffer,
                          _In_ KPROCESSOR_MODE RequestorMode) {
  if (!FromUserBuffer) {
    RtlCopyMemory(Dest, Source, Length);
    return STATUS_SUCCESS;
  }
  // DokanExceptionFilter passes STATUS_ACCESS_VIOLATION through, so catch
  // MDL-less UserMode faults locally while letting unexpected KernelMode
  // exceptions propagate.
  NTSTATUS status = STATUS_SUCCESS;
  __try {
    if (RequestorMode != KernelMode) {
      ProbeForRead(Source, Length, sizeof(UCHAR));
    }
    RtlCopyMemory(Dest, Source, Length);
  } __except ((RequestorMode != KernelMode ||
               FsRtlIsNtstatusExpected((NTSTATUS)GetExceptionCode()))
                  ? EXCEPTION_EXECUTE_HANDLER
                  : EXCEPTION_CONTINUE_SEARCH) {
    status = (NTSTATUS)GetExceptionCode();
    if (NT_SUCCESS(status)) {
      status = STATUS_INVALID_USER_BUFFER;
    }
  }
  return status;
}

_IRQL_requires_max_(APC_LEVEL) _Must_inspect_result_ BOOLEAN
    DokanCheckWriteByteRangeLock(__in const REQUEST_CONTEXT *RequestContext,
                                 __in PDokanFCB Fcb,
                                 __in LARGE_INTEGER ResolvedOffset,
                                 __in BOOLEAN WriteToEof) {
  if (RequestContext->Dcb == NULL || RequestContext->Dcb->FileLockInUserMode) {
    return TRUE;
  }
  PIRP irp = RequestContext->Irp;
  PIO_STACK_LOCATION irpSp = RequestContext->IrpSp;
  ASSERT(KeGetCurrentIrql() <= APC_LEVEL);
  ASSERT(irpSp->MajorFunction == IRP_MJ_WRITE);
  ASSERT(!FlagOn(irp->Flags, IRP_PAGING_IO));
  // Cached Fcb->AdvancedFCBHeader.FileSize starts at 4096 and stays stale
  // across appends (#1390, #1555), so the kernel cannot resolve the true EOF
  // range for FILE_WRITE_TO_END_OF_FILE (-1) without risking false conflicts.
  // Return TRUE instead of passing the -1 sentinel to
  // FsRtlCheckLockForWriteAccess until authoritative EOF tracking lands.
  if (WriteToEof) {
    return TRUE;
  }
  // DokanDispatchWrite leaves IrpSp->Parameters.Write.ByteOffset intact for
  // DokanValidateIrpIoReply. Check the resolved CurrentByteOffset for raw
  // FILE_USE_FILE_POINTER_POSITION (-2) IRPs instead of the -2 sentinel.
  if (irpSp->Parameters.Write.ByteOffset.QuadPart != ResolvedOffset.QuadPart) {
    LARGE_INTEGER startOffset = ResolvedOffset;
    LARGE_INTEGER length;
    length.QuadPart = (LONGLONG)irpSp->Parameters.Write.Length;
    return FsRtlFastCheckLockForWrite(
        &Fcb->FileLock, &startOffset, &length, irpSp->Parameters.Write.Key,
        irpSp->FileObject, IoGetRequestorProcess(irp));
  }
  return FsRtlCheckLockForWriteAccess(&Fcb->FileLock, irp);
}

typedef struct _DOKAN_STAGED_WRITE_OPLOCK_CONTEXT {
  PEVENT_CONTEXT Event;
  PEVENT_CONTEXT Stub;
} DOKAN_STAGED_WRITE_OPLOCK_CONTEXT;

// Non-paged PostIrpRoutine for the post-staging UseOplockRetry re-check.
// FsRtlCheckOplock invokes this synchronously on the caller's thread before
// queueing Irp or exposing it to ACK/cancel, so detaching and freeing the
// staged contexts here (while the stack-local context is still live) refunds
// StagedWriteBytes before a fast retry on NotificationThread or a
// STATUS_CANCELLED completion can run, without ever overshooting the pool cap.
static VOID DokanPrePostStagedWriteIrp(_In_opt_ PVOID Context, _In_ PIRP Irp) {
  DokanPrePostIrp(NULL, Irp);
  DOKAN_STAGED_WRITE_OPLOCK_CONTEXT *staged =
      (DOKAN_STAGED_WRITE_OPLOCK_CONTEXT *)Context;
  if (staged == NULL) {
    return;
  }
  PEVENT_CONTEXT stub = staged->Stub;
  PEVENT_CONTEXT event = staged->Event;
  staged->Stub = NULL;
  staged->Event = NULL;
  if (stub != NULL) {
    DokanFreeEventContext(stub);
  }
  if (event != NULL) {
    DokanFreeEventContext(event);
  }
}

// Non-paged completion wrapper paired with DokanPrePostStagedWriteIrp. Context
// is DokanSubmitNonPagingWrite's stack-local DOKAN_STAGED_WRITE_OPLOCK_CONTEXT,
// valid only during the synchronous PostIrpRoutine call; never dereference it
// here and resolve DeviceObject from the current IRP stack location instead
// (matching DokanOplockComplete and DokanPrePostIrp).
static VOID DokanRetryStagedWriteAfterOplockBreak(_In_opt_ PVOID Context,
                                                  _In_ PIRP Irp) {
  UNREFERENCED_PARAMETER(Context);
  if (Irp == NULL) {
    DOKAN_LOG("NULL Irp received");
    return;
  }
  DokanRetryIrpAfterOplockBreak(IoGetCurrentIrpStackLocation(Irp)->DeviceObject,
                                Irp);
}

static _IRQL_requires_max_(APC_LEVEL) _Must_inspect_result_ NTSTATUS
    DokanCheckWriteOplockAndLock(
        _In_ const REQUEST_CONTEXT *RequestContext, _Inout_ PDokanFCB Fcb,
        _In_ PVOID OplockContext,
        _In_ POPLOCK_WAIT_COMPLETE_ROUTINE CompletionRoutine,
        _In_ POPLOCK_FS_PREPOST_IRP PostIrpRoutine,
        _In_ const DOKAN_WRITE_PLAN *Plan) {
  // Check oplocks before byte-range locks per [MS-FSA] 2.1.5.4 and FastFAT.
  // A non-NULL completion routine keeps FsRtlCheckOplock non-blocking.
  NTSTATUS status = DokanCheckOplock(Fcb, RequestContext->Irp, OplockContext,
                                     CompletionRoutine, PostIrpRoutine);
  if (status != STATUS_SUCCESS) {
    return status;
  }
  // FsRtlCheckLockForWriteAccess and FsRtlFastCheckLockForWrite do not block.
  if (!DokanCheckWriteByteRangeLock(RequestContext, Fcb, Plan->ByteOffset,
                                    Plan->WriteToEof)) {
    RequestContext->Irp->IoStatus.Information = 0;
    return STATUS_FILE_LOCK_CONFLICT;
  }
  return STATUS_SUCCESS;
}

static _IRQL_requires_max_(APC_LEVEL) _Must_inspect_result_ NTSTATUS
    DokanPlanWriteEventLength(_In_ PREQUEST_CONTEXT RequestContext,
                              _Inout_ DOKAN_WRITE_PLAN *Plan) {
  const ULONGLONG totalEventLength =
      (ULONGLONG)sizeof(EVENT_CONTEXT) + (ULONGLONG)Plan->WriteLength;
  if (totalEventLength > (ULONGLONG)MAXULONG) {
    DOKAN_INIT_LOGGER(logger, RequestContext->DeviceObject->DriverObject,
                      IRP_MJ_WRITE);
    DokanLogError(&logger, STATUS_INVALID_PARAMETER,
                  L"Write with unsupported total size: %I64u",
                  totalEventLength);
    return STATUS_INVALID_PARAMETER;
  }

  Plan->EventLength = (ULONG)totalEventLength;
  Plan->StagedAllocBytes = 0;
  Plan->UseOplockRetry = FALSE;
  if (Plan->EventLength <= EVENT_CONTEXT_MAX_SIZE) {
    return STATUS_SUCCESS;
  }

  ULONG alignedEventLength = 0;
  ULONG allocBytes = 0;
  if (!DokanCalcEventContextAllocLength(Plan->EventLength, &alignedEventLength,
                                        &allocBytes)) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  ASSERT(alignedEventLength > EVENT_CONTEXT_MAX_SIZE);
  UNREFERENCED_PARAMETER(alignedEventLength);

  if (!Plan->IsPagingIo &&
      (ULONGLONG)allocBytes > (ULONGLONG)(DOKAN_MAX_STAGED_WRITE_IRP_BYTES)) {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Rejected oversized non-paging write Length=%lu Alloc=%lu Cap=%llu",
        Plan->WriteLength, allocBytes,
        (ULONGLONG)(DOKAN_MAX_STAGED_WRITE_IRP_BYTES));
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  Plan->StagedAllocBytes = (SIZE_T)allocBytes;
  Plan->UseOplockRetry = (BOOLEAN)(!Plan->IsPagingIo && !Plan->FromUserBuffer);
  return STATUS_SUCCESS;
}

// Pre-checks oplocks for a large MDL-backed non-paging write before flushing
// sections, reserving staged-write budget, mapping system PTEs, or allocating
// NonPagedPoolNx. On STATUS_PENDING, Irp is owned by
// DokanRetryIrpAfterOplockBreak (re-dispatched on NotificationThread in the
// System process at PASSIVE_LEVEL, safe because Irp->MdlAddress is already
// locked) and the caller must not touch Irp, Fcb, Vcb, or Dcb afterward.
static _IRQL_requires_max_(APC_LEVEL) _Must_inspect_result_ NTSTATUS
    DokanPrecheckStagedWriteOplock(_In_ PREQUEST_CONTEXT RequestContext,
                                   _Inout_ PDokanFCB Fcb) {
  NTSTATUS status = STATUS_SUCCESS;
  DokanFCBLockRO(Fcb);
  __try {
    status =
        DokanCheckOplock(Fcb, RequestContext->Irp, RequestContext->DeviceObject,
                         DokanRetryIrpAfterOplockBreak, DokanPrePostIrp);
    if (status == STATUS_PENDING) {
      // MainResource RO is still held, blocking DokanDispatchClose from freeing
      // Fcb/Vcb while logging the stack-copied Irp pointer value.
      DOKAN_LOG_FINE_IRP(RequestContext,
                         "Pre-stage FsRtlCheckOplock returned STATUS_PENDING");
    } else if (status != STATUS_SUCCESS) {
      RequestContext->Irp->IoStatus.Information = 0;
    }
  } __finally {
    DokanFCBUnlock(Fcb);
  }
  return status;
}

static _IRQL_requires_max_(APC_LEVEL) _Must_inspect_result_ NTSTATUS
    DokanFlushWriteSection(_In_ PREQUEST_CONTEXT RequestContext,
                           _In_ const FILE_OBJECT *FileObject,
                           _Inout_ PDokanFCB Fcb,
                           _In_ const DOKAN_WRITE_PLAN *Plan) {
  if (Plan->IsPagingIo || FileObject->SectionObjectPointer == NULL) {
    return STATUS_SUCCESS;
  }
  // On DokanRetryIrpAfterOplockBreak re-entry (NotificationThread), any
  // triggered IRP_PAGING_IO write bypasses oplocks/PendingRetryIrp and is
  // delivered inline via PullIrpCsq (or NotifyEvent).
  LARGE_INTEGER offset = Plan->ByteOffset;
  const NTSTATUS status =
      DokanFlushAndPurgeFcbRange(RequestContext, Fcb, /*FileObject=*/NULL,
                                 Plan->WriteToEof ? NULL : &offset,
                                 Plan->WriteToEof ? 0 : Plan->WriteLength,
                                 /*Purge=*/TRUE, /*FlushImageSection=*/FALSE);
  if (!NT_SUCCESS(status)) {
    RequestContext->Irp->IoStatus.Information = 0;
  }
  return status;
}

static VOID DokanPopulateWriteEventHeader(_In_ PREQUEST_CONTEXT RequestContext,
                                          _In_ const DokanCCB *Ccb,
                                          _In_ const DOKAN_WRITE_PLAN *Plan,
                                          _Inout_ PEVENT_CONTEXT EventContext) {
  EventContext->Context = Ccb->UserContext;
  if (Plan->IsPagingIo) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Paging IO");
    EventContext->FileFlags |= DOKAN_PAGING_IO;
  }
  if (Plan->IsSynchronousIo) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Synchronous IO");
    EventContext->FileFlags |= DOKAN_SYNCHRONOUS_IO;
  }
  if (Plan->IsNonCached) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Nocache");
    EventContext->FileFlags |= DOKAN_NOCACHE;
  }
  // Offset of file to write (stays -1 / FILE_WRITE_TO_END_OF_FILE when
  // WriteToEof is TRUE; IrpSp->Parameters.Write.ByteOffset is left intact).
  EventContext->Operation.Write.ByteOffset = Plan->ByteOffset;
  if (Plan->WriteToEof) {
    EventContext->FileFlags |= DOKAN_WRITE_TO_END_OF_FILE;
    DOKAN_LOG_FINE_IRP(RequestContext, "WriteOffset = end of file");
  }
  EventContext->Operation.Write.BufferLength = Plan->WriteLength;
  // Zero-length writes complete earlier in-kernel, so the payload always starts
  // immediately after the fixed EVENT_CONTEXT header.
  EventContext->Operation.Write.BufferOffset = sizeof(EVENT_CONTEXT);
  // Reserved for 3.x USER_LOCK_EX (feature bit 9, #1571); zero in 3.0.0.
  EventContext->Operation.Write.Key = 0;
}

static _IRQL_requires_max_(APC_LEVEL) _Ret_maybenull_ PEVENT_CONTEXT
    DokanAllocateStagedWriteStub(_In_ PREQUEST_CONTEXT RequestContext,
                                 _In_ PDokanCCB Ccb,
                                 _In_ const EVENT_CONTEXT *EventContext) {
  const ULONG stubLength = (ULONG)sizeof(EVENT_CONTEXT);
  PEVENT_CONTEXT stub = AllocateEventContext(RequestContext, stubLength, Ccb);
  if (stub == NULL) {
    return NULL;
  }
  // Copy the fixed EventContext header without the write payload; the stub
  // carries no inline slice so BufferOffset must be 0.
  RtlCopyMemory(stub, EventContext, sizeof(EVENT_CONTEXT));
  stub->Length = stubLength;
  stub->Operation.Write.BufferOffset = 0;
  // Request enough space to copy EventContext (already 8-byte aligned).
  stub->Operation.Write.RequestLength = EventContext->Length;
  return stub;
}

// Reserves staged-write budget (when Plan->StagedAllocBytes > 0), maps the
// source buffer, and allocates the EVENT_CONTEXT. On success, any staged budget
// charge is owned by *OutEventContext and refunded by DokanFreeEventContext.
static _IRQL_requires_max_(APC_LEVEL) _Must_inspect_result_ NTSTATUS
    DokanReserveAndAllocWriteEvent(
        _In_ PREQUEST_CONTEXT RequestContext, _In_ PDokanCCB Ccb,
        _In_ const DOKAN_WRITE_PLAN *Plan,
        _Outptr_result_nullonfailure_ PVOID *OutSourceBuffer,
        _Outptr_result_nullonfailure_ PEVENT_CONTEXT *OutEventContext) {
  *OutSourceBuffer = NULL;
  *OutEventContext = NULL;
  PDokanDCB dcb = RequestContext->Dcb;
  const SIZE_T stagedBytes = Plan->StagedAllocBytes;

  if (stagedBytes > 0 &&
      !DokanReserveStagedWriteBytes(dcb, stagedBytes, Plan->IsPagingIo)) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Staged write budget exhausted Bytes=%Iu Paging=%lu",
                       stagedBytes, (ULONG)Plan->IsPagingIo);
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  // Map after reserving budget (skipping system PTE allocation when full) and
  // before AllocateEventContext (skipping large zeroed pool allocation if
  // mapping fails).
  PVOID sourceBuffer = NULL;
  NTSTATUS status = DokanMapWriteBuffer(RequestContext->Irp, Plan->WriteLength,
                                        Plan->FromUserBuffer, &sourceBuffer);
  if (!NT_SUCCESS(status)) {
    DokanReleaseStagedWriteBytes(dcb, stagedBytes);
    return status;
  }

  PEVENT_CONTEXT eventContext =
      AllocateEventContext(RequestContext, Plan->EventLength, Ccb);
  if (eventContext == NULL) {
    DokanReleaseStagedWriteBytes(dcb, stagedBytes);
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  ASSERT((eventContext->Length > EVENT_CONTEXT_MAX_SIZE) == (stagedBytes > 0));
  if (stagedBytes > 0) {
    PDRIVER_EVENT_CONTEXT driverEventContext =
        CONTAINING_RECORD(eventContext, DRIVER_EVENT_CONTEXT, EventContext);
    driverEventContext->ChargedStagedWriteBytes = stagedBytes;
    driverEventContext->ChargedStagedWriteDcb = dcb;
  }

  *OutSourceBuffer = sourceBuffer;
  *OutEventContext = eventContext;
  return STATUS_SUCCESS;
}

// Allocates and fills the write EVENT_CONTEXT (plus the fixed-size NotifyEvent
// stub for staged writes) and copies the payload without holding
// Fcb->MainResource, avoiding deadlock if reading an MDL-less UserBuffer faults
// a mapped view of the same file. Does not write DRIVER_CONTEXT_EVENT.
static _IRQL_requires_max_(APC_LEVEL) _Must_inspect_result_ NTSTATUS
    DokanBuildWriteEventContexts(
        _In_ PREQUEST_CONTEXT RequestContext, _In_ PDokanCCB Ccb,
        _In_ const DOKAN_WRITE_PLAN *Plan,
        _Outptr_result_nullonfailure_ PEVENT_CONTEXT *OutEventContext,
        _Outptr_result_maybenull_ PEVENT_CONTEXT *OutStubContext) {
  *OutEventContext = NULL;
  *OutStubContext = NULL;

  PVOID sourceBuffer = NULL;
  PEVENT_CONTEXT eventContext = NULL;
  NTSTATUS status = DokanReserveAndAllocWriteEvent(
      RequestContext, Ccb, Plan, &sourceBuffer, &eventContext);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  PEVENT_CONTEXT stubContext = NULL;
  BOOLEAN succeeded = FALSE;
  __try {
    DokanPopulateWriteEventHeader(RequestContext, Ccb, Plan, eventContext);
    if (Plan->StagedAllocBytes > 0) {
      stubContext =
          DokanAllocateStagedWriteStub(RequestContext, Ccb, eventContext);
      if (stubContext == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        __leave;
      }
    }

    status = DokanCopyWritePayload(
        (PCHAR)eventContext + eventContext->Operation.Write.BufferOffset,
        sourceBuffer, Plan->WriteLength, Plan->FromUserBuffer,
        RequestContext->Irp->RequestorMode);
    if (!NT_SUCCESS(status)) {
      __leave;
    }

    *OutEventContext = eventContext;
    *OutStubContext = stubContext;
    succeeded = TRUE;
  } __finally {
    if (!succeeded) {
      if (stubContext != NULL) {
        DokanFreeEventContext(stubContext);
      }
      DokanFreeEventContext(eventContext);
    }
  }
  return status;
}

// Checks oplocks and byte-range locks under Fcb->MainResource RO and registers
// a non-paging write IRP. Always takes ownership of EventContext (and its
// staged-write budget charge) and StubContext, including on error,
// STATUS_PENDING, and exception unwind.
static _IRQL_requires_max_(APC_LEVEL) _Must_inspect_result_ NTSTATUS
    DokanSubmitNonPagingWrite(_In_ PREQUEST_CONTEXT RequestContext,
                              _Inout_ PDokanFCB Fcb,
                              _In_ const DOKAN_WRITE_PLAN *Plan,
                              _In_ PEVENT_CONTEXT EventContext,
                              _In_opt_ PEVENT_CONTEXT StubContext) {
  ASSERT(!Plan->IsPagingIo);
  const BOOLEAN isStaged = (BOOLEAN)(StubContext != NULL);
  ASSERT(!Plan->UseOplockRetry || isStaged);
  DOKAN_STAGED_WRITE_OPLOCK_CONTEXT owned = {EventContext, StubContext};
  PEVENT_CONTEXT notifyContext = isStaged ? StubContext : EventContext;
  PDokanDCB dcb = RequestContext->Dcb;
  NTSTATUS status = STATUS_SUCCESS;
  BOOLEAN fcbLocked = FALSE;
  BOOLEAN removeLockHeld = FALSE;
  BOOLEAN stagedOnIrp = FALSE;
  UCHAR removeLockTag = 0;

  __try {
    if (isStaged && !Plan->UseOplockRetry) {
      // MDL-less staged writes stay on DokanOplockComplete because
      // Irp->UserBuffer cannot be re-read from NotificationThread's System
      // process context; attach the staged payload before FsRtlCheckOplock.
      RequestContext->Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT] =
          owned.Event;
      stagedOnIrp = TRUE;
    }

    DokanFCBLockRO(Fcb);
    fcbLocked = TRUE;

    PVOID oplockContext = notifyContext;
    POPLOCK_WAIT_COMPLETE_ROUTINE completionRoutine = DokanOplockComplete;
    POPLOCK_FS_PREPOST_IRP postIrpRoutine = DokanPrePostIrp;
    if (Plan->UseOplockRetry) {
      // Pin Dcb->RemoveLock across the retry-based oplock re-check and any
      // fallback local refund in __finally: once FsRtlCheckOplock returns
      // STATUS_PENDING, a racing cancel, close, and unmount could otherwise
      // delete Dcb right after DokanFCBUnlock runs.
      if (!NT_SUCCESS(IoAcquireRemoveLock(&dcb->RemoveLock, &removeLockTag))) {
        RequestContext->Irp->IoStatus.Information = 0;
        status = STATUS_NO_SUCH_DEVICE;
        __leave;
      }
      removeLockHeld = TRUE;
      oplockContext = &owned;
      completionRoutine = DokanRetryStagedWriteAfterOplockBreak;
      postIrpRoutine = DokanPrePostStagedWriteIrp;
    }

    status =
        DokanCheckWriteOplockAndLock(RequestContext, Fcb, oplockContext,
                                     completionRoutine, postIrpRoutine, Plan);
    if (status == STATUS_PENDING) {
      if (!Plan->UseOplockRetry) {
        // DokanOplockComplete now owns notifyContext and any staged
        // DRIVER_CONTEXT_EVENT payload; clear ownership before logging so
        // __finally never touches Irp or double-frees on unwind.
        owned.Event = NULL;
        owned.Stub = NULL;
        stagedOnIrp = FALSE;
      }
      // When UseOplockRetry is TRUE, stagedOnIrp is FALSE and
      // DokanPrePostStagedWriteIrp already detached, freed, and refunded
      // owned.Stub/owned.Event before Irp was exposed to ACK or cancel;
      // __finally leaves Irp untouched and frees either only if still non-NULL.
      DOKAN_LOG_FINE_IRP(RequestContext,
                         "FsRtlCheckOplock returned STATUS_PENDING");
      __leave;
    }
    if (status != STATUS_SUCCESS) {
      RequestContext->Irp->IoStatus.Information = 0;
      __leave;
    }

    ASSERT(owned.Event != NULL && (!isStaged || owned.Stub != NULL));
    if (removeLockHeld) {
      // Irp is still exclusively owned here (UseOplockRetry path); release
      // before DokanRegisterPendingIrp acquires its own RemoveLock reference,
      // then attach the staged payload for registration.
      IoReleaseRemoveLock(&dcb->RemoveLock, &removeLockTag);
      removeLockHeld = FALSE;
      RequestContext->Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT] =
          owned.Event;
    }

    // DokanRegisterPendingIrp always takes ownership of notifyContext and any
    // staged DRIVER_CONTEXT_EVENT payload, including on error returns.
    owned.Event = NULL;
    owned.Stub = NULL;
    stagedOnIrp = FALSE;
    status = DokanRegisterPendingIrp(RequestContext, notifyContext);
  } __finally {
    if (fcbLocked) {
      DokanFCBUnlock(Fcb);
    }
    if (stagedOnIrp) {
      RequestContext->Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT] =
          NULL;
    }
    if (owned.Stub != NULL) {
      DokanFreeEventContext(owned.Stub);
    }
    if (owned.Event != NULL) {
      DokanFreeEventContext(owned.Event);
    }
    if (removeLockHeld) {
      IoReleaseRemoveLock(&dcb->RemoveLock, &removeLockTag);
    }
  }
  return status;
}

NTSTATUS
DokanDispatchWrite(__in PREQUEST_CONTEXT RequestContext) {
  DOKAN_WRITE_PLAN plan = {0};

  // Clear any stale caller-left value so teardown and completion paths never
  // treat it as a staged large-write EVENT_CONTEXT on inline or early-failing
  // IRP_MJ_WRITE requests.
  RequestContext->Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT] = NULL;
  PFILE_OBJECT fileObject = RequestContext->IrpSp->FileObject;
  plan.WriteLength = RequestContext->IrpSp->Parameters.Write.Length;
  DOKAN_LOG_FINE_IRP(
      RequestContext,
      "FileObject=%p MdlAddress=%p UserBuffer=%p Length=%lu ByteOffset=%I64u",
      fileObject, RequestContext->Irp->MdlAddress,
      RequestContext->Irp->UserBuffer, plan.WriteLength,
      RequestContext->IrpSp->Parameters.Write.ByteOffset.QuadPart);
  plan.IsPagingIo = BooleanFlagOn(RequestContext->Irp->Flags, IRP_PAGING_IO);

  // Validate the offset on zero-length writes and complete immediately without
  // forwarding to user mode.
  if (plan.WriteLength == 0) {
    return DokanValidateZeroLengthIoOffset(
        fileObject, RequestContext->IrpSp->Parameters.Write.ByteOffset,
        /*IsWrite=*/TRUE, plan.IsPagingIo);
  }

  if (fileObject == NULL || !RequestContext->Vcb ||
      !DokanCheckCCB(RequestContext, fileObject->FsContext2)) {
    return STATUS_INVALID_PARAMETER;
  }

  PDokanCCB ccb = fileObject->FsContext2;
  PDokanFCB fcb = ccb->Fcb;
  ASSERT(fcb != NULL);
  if (fcb == NULL) {
    return STATUS_INVALID_PARAMETER;
  }

  OplockDebugRecordMajorFunction(fcb, IRP_MJ_WRITE);
  if (DokanFCBFlagsIsSet(fcb, DOKAN_FILE_DIRECTORY)) {
    return STATUS_INVALID_PARAMETER;
  }

  plan.IsNonCached = BooleanFlagOn(RequestContext->Irp->Flags, IRP_NOCACHE);
  plan.IsSynchronousIo = BooleanFlagOn(fileObject->Flags, FO_SYNCHRONOUS_IO);

  // Resolve and validate the byte range before checking the buffer or flushing
  // the section; on NTFS, invalid/overflowing write ranges fail with
  // STATUS_INVALID_PARAMETER ahead of buffer checks, and paging writes to EOF
  // complete as a zero-byte no-op without touching the caller buffer.
  const DOKAN_CORE_IO_RANGE_STATUS rangeStatus = DokanResolveIrpIoRange(
      fileObject, RequestContext->IrpSp->Parameters.Write.ByteOffset,
      plan.WriteLength, /*IsWrite=*/TRUE, plan.IsPagingIo, &plan.ByteOffset);
  if (rangeStatus == DokanCoreIoRangePagingWriteToEof) {
    DOKAN_LOG_FINE_IRP(RequestContext, "WriteToEoF & isPagingIo");
    RequestContext->Irp->IoStatus.Information = 0;
    return STATUS_SUCCESS;
  }
  if (rangeStatus == DokanCoreIoRangeWriteToEof) {
    plan.WriteToEof = TRUE;
  } else if (rangeStatus != DokanCoreIoRangeOk) {
    RequestContext->Irp->IoStatus.Information = 0;
    return STATUS_INVALID_PARAMETER;
  }

  NTSTATUS status = DokanValidateWriteBuffer(
      RequestContext->Irp, plan.WriteLength, &plan.FromUserBuffer);
  if (!NT_SUCCESS(status)) {
    RequestContext->Irp->IoStatus.Information = 0;
    return status;
  }

  status = DokanPlanWriteEventLength(RequestContext, &plan);
  if (!NT_SUCCESS(status)) {
    RequestContext->Irp->IoStatus.Information = 0;
    return status;
  }

  if (plan.UseOplockRetry) {
    status = DokanPrecheckStagedWriteOplock(RequestContext, fcb);
    if (status != STATUS_SUCCESS) {
      return status;
    }
  }

  status = DokanFlushWriteSection(RequestContext, fileObject, fcb, &plan);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  PEVENT_CONTEXT eventContext = NULL;
  PEVENT_CONTEXT stubContext = NULL;
  status = DokanBuildWriteEventContexts(RequestContext, ccb, &plan,
                                        &eventContext, &stubContext);
  if (!NT_SUCCESS(status)) {
    RequestContext->Irp->IoStatus.Information = 0;
    return status;
  }

  if (plan.IsPagingIo) {
    if (stubContext != NULL) {
      RequestContext->Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT] =
          eventContext;
      return DokanRegisterPendingIrp(RequestContext, stubContext);
    }
    return DokanRegisterPendingIrp(RequestContext, eventContext);
  }

  return DokanSubmitNonPagingWrite(RequestContext, fcb, &plan, eventContext,
                                   stubContext);
}

// Monotonically advances cached FCB FileSize (and, when HAS_SIZES is set,
// EOF-clamped AllocationSize) under Fcb->SizeLock; never shrinks cached sizes
// because concurrent write completions hold MainResource shared without a
// QuerySizeEpoch and may arrive out of order. Returns TRUE when cached FileSize
// advanced. Keep in sync with DokanWriteResultNeedsFcbUpdate (sys/dokan.h) and
// DokanClassifySizeEpochEffect / DokanClassifyWriteSizeEffect (sys/event.c).
static BOOLEAN DokanAdvanceFcbSizesMax(
    __in PDokanFCB Fcb, __in const DOKAN_DEFERRED_WRITE_RESULT *Result,
    __in BOOLEAN ForceEpochBump) {
  const BOOLEAN hasEndOffset =
      (BOOLEAN)((Result->Flags & DOKAN_WRITE_REPLY_HAS_END_OFFSET) != 0u);
  const BOOLEAN hasSizes =
      (BOOLEAN)((Result->Flags & DOKAN_WRITE_REPLY_HAS_SIZES) != 0u);
  const BOOLEAN hasTargetEof = (BOOLEAN)(hasEndOffset || hasSizes);
  const LONG64 targetEof = DokanGetWriteResultTargetEof(Result);
  const LONG64 targetAlloc = (hasSizes && Result->AllocationSize > targetEof)
                                 ? Result->AllocationSize
                                 : targetEof;
  if (!ForceEpochBump &&
      (!hasTargetEof || DokanReadFcbFileSize(Fcb) >= targetEof) &&
      (!hasSizes || DokanReadFcbAllocationSize(Fcb) >= targetAlloc)) {
    return FALSE;
  }

  KIRQL oldIrql;
  BOOLEAN fileSizeAdvanced = FALSE;
  BOOLEAN allocAdvanced = FALSE;
  KeAcquireSpinLock(&Fcb->SizeLock, &oldIrql);
  if (hasTargetEof && Fcb->AdvancedFCBHeader.FileSize.QuadPart < targetEof) {
    InterlockedExchange64(&Fcb->AdvancedFCBHeader.FileSize.QuadPart, targetEof);
    fileSizeAdvanced = TRUE;
  }
  if (hasSizes &&
      Fcb->AdvancedFCBHeader.AllocationSize.QuadPart < targetAlloc) {
    InterlockedExchange64(&Fcb->AdvancedFCBHeader.AllocationSize.QuadPart,
                          targetAlloc);
    allocAdvanced = TRUE;
  }
  if (fileSizeAdvanced || allocAdvanced || ForceEpochBump) {
    // Bump SizeEpoch under the same SizeLock that rechecks cached sizes so a
    // query dispatched before this write completed cannot publish a stale
    // pre-write EOF (including during a pending overwrite/resize or a
    // sub-4 KiB EOF_EXTENDED write below the initial placeholder FileSize).
    DokanBumpFcbSizeEpochLocked(Fcb);
  }
  KeReleaseSpinLock(&Fcb->SizeLock, oldIrql);
  return fileSizeAdvanced;
}

// Serializes non-paging size updates under Fcb->MainResource RO against
// DokanCompleteCreate's and DokanCompleteSetInformation's MainResource RW so a
// completing destructive create or resize cannot interleave between recording
// concurrent write ends and advancing cached sizes, and keeps Fcb->FileName
// stable for DokanNotifyReportChange. Caller must hold Fcb->MainResource at
// least shared.
static VOID DokanApplyWriteEndLocked(
    __in PREQUEST_CONTEXT RequestContext, __in PDokanFCB Fcb,
    __in const DOKAN_DEFERRED_WRITE_RESULT *Result, __in ULONG BytesWritten) {
  ASSERT(ExIsResourceAcquiredSharedLite(Fcb->AdvancedFCBHeader.Resource) > 0);
  const BOOLEAN hasEndOffset =
      (BOOLEAN)((Result->Flags & DOKAN_WRITE_REPLY_HAS_END_OFFSET) != 0u);
  const BOOLEAN hasSizes =
      (BOOLEAN)((Result->Flags & DOKAN_WRITE_REPLY_HAS_SIZES) != 0u);
  const BOOLEAN growthKnown =
      (BOOLEAN)((Result->Flags & DOKAN_WRITE_REPLY_GROWTH_KNOWN) != 0u);
  const BOOLEAN eofExtended =
      (BOOLEAN)((Result->Flags & DOKAN_WRITE_REPLY_EOF_EXTENDED) != 0u);
  BOOLEAN recordedPendingOverwrite = FALSE;
  if (BytesWritten > 0 && (hasEndOffset || hasSizes) &&
      ReadAcquire(&Fcb->PendingOverwriteCount) > 0) {
    // Prefer EndOffset over EndOfFile so a pre-truncate in-place write cannot
    // resurrect a larger prior EOF across a pending overwrite or resize.
    const LONG64 recordedEnd =
        hasEndOffset ? Result->EndOffset : Result->EndOfFile;
    DokanRecordOverwriteConcurrentWriteEnd(Fcb, recordedEnd);
    recordedPendingOverwrite = TRUE;
  }
  const BOOLEAN fileSizeAdvanced = DokanAdvanceFcbSizesMax(
      Fcb, Result, (BOOLEAN)(recordedPendingOverwrite || eofExtended));
  const BOOLEAN notifySize = growthKnown ? eofExtended : fileSizeAdvanced;
  if (notifySize) {
    DokanNotifyReportChange(RequestContext, Fcb, FILE_NOTIFY_CHANGE_SIZE,
                            FILE_ACTION_MODIFIED);
  }
}

static VOID DokanApplyWriteCompletionFlags(__in PREQUEST_CONTEXT RequestContext,
                                           __in PDokanFCB Fcb,
                                           __inout PFILE_OBJECT FileObject,
                                           __in BOOLEAN UpdateModifiedFlags,
                                           __in BOOLEAN UpdateCurrentOffset,
                                           __in LONG64 WriteEndOffset) {
  const BOOLEAN isPagingIo =
      BooleanFlagOn(RequestContext->Irp->Flags, IRP_PAGING_IO);
  if (UpdateModifiedFlags) {
    DokanFCBFlagsSetBit(Fcb, DOKAN_FILE_CHANGE_LAST_WRITE);

    if (!isPagingIo && (ReadNoFence((LONG const volatile *)&FileObject->Flags) &
                        FO_FILE_MODIFIED) == 0) {
      InterlockedOr((LONG volatile *)&FileObject->Flags, FO_FILE_MODIFIED);
    }
  }

  if (UpdateCurrentOffset) {
    // Update current byte offset only for synchronous non-paging I/O.
    FileObject->CurrentByteOffset.QuadPart = (LONGLONG)WriteEndOffset;
    DOKAN_LOG_FINE_IRP(RequestContext, "Updated CurrentByteOffset %lld",
                       FileObject->CurrentByteOffset.QuadPart);
  }
}

_IRQL_requires_max_(APC_LEVEL) _Check_return_ BOOLEAN
    DokanTryCompleteWrite(__in PREQUEST_CONTEXT RequestContext,
                          __in const EVENT_INFORMATION *EventInfo,
                          __out PDOKAN_DEFERRED_WRITE_RESULT OutDeferredWrite) {
  PDokanFCB fcb;
  PDokanCCB ccb;
  PFILE_OBJECT fileObject;
  BOOLEAN isPagingIo = FALSE;

  RtlZeroMemory(OutDeferredWrite, sizeof(*OutDeferredWrite));

  fileObject = RequestContext->IrpSp->FileObject;
  ASSERT(fileObject != NULL);

  DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p", fileObject);

  // Release any staged payload if user mode replied without completing a
  // successful FSCTL_EVENT_WRITE transfer. The IRP is already detached from
  // PendingIrp with its cancel routine cleared, and the helper is a no-op when
  // the slot is NULL.
  DokanFreePendingWriteEventContext(RequestContext->Irp);

  isPagingIo = BooleanFlagOn(RequestContext->Irp->Flags, IRP_PAGING_IO);

  ccb = fileObject->FsContext2;
  ASSERT(ccb != NULL);

  fcb = ccb->Fcb;
  ASSERT(fcb != NULL);

  // ValidateReplyBatch verified BufferLength fits inside the frame; for
  // IRP_MJ_WRITE, DokanValidateIrpIoReply additionally requires
  // BufferLength == 0, valid Operation.Write.{Flags, EndOfFile,
  // AllocationSize, EndOffset}, and BytesWritten <= Parameters.Write.Length.
  const ULONG writeLength = RequestContext->IrpSp->Parameters.Write.Length;
  DOKAN_CORE_IO_REPLY_PLAN plan = {0};
  const DOKAN_CORE_IO_REPLY_ACTION action = DokanValidateIrpIoReply(
      fileObject, RequestContext->IrpSp->Parameters.Write.ByteOffset,
      writeLength, EventInfo, /*IsWrite=*/TRUE, isPagingIo, &plan);
  if (action != DokanCoreIoReplyOk) {
    RequestContext->Irp->IoStatus.Information = 0;
    if (action == DokanCoreIoReplyFailed) {
      RequestContext->Irp->IoStatus.Status = EventInfo->Status;
    } else {
      DOKAN_LOG_FINE_IRP(
          RequestContext,
          "Rejected invalid write reply Status=0x%08lx WriteLen=%lu "
          "BufLen=%lu BytesWritten=%lu Flags=0x%08lx ReportedEnd=%lld",
          (ULONG)EventInfo->Status, writeLength, EventInfo->BufferLength,
          EventInfo->Operation.Write.BytesWritten,
          EventInfo->Operation.Write.Flags,
          EventInfo->Operation.Write.EndOffset.QuadPart);
      RequestContext->Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
    }
    return TRUE;
  }

  RequestContext->Irp->IoStatus.Status = EventInfo->Status;
  RequestContext->Irp->IoStatus.Information = plan.bytes_transferred;

  const LONG64 writeEnd = (LONG64)plan.end_offset;
  DOKAN_DEFERRED_WRITE_RESULT writeResult = {0};
  DokanInitDeferredWriteResult(EventInfo, (BOOLEAN)plan.has_valid_end_offset,
                               writeEnd, &writeResult);
  // Paging data writes never extend logical EOF (WDK/FastFAT contract and
  // DOKAN_OPERATIONS::WriteFile), so do not advance cached sizes, apply
  // HAS_SIZES/EOF_EXTENDED, or bump SizeEpoch here; otherwise a backend that
  // does not clamp a final-page paging write would inflate cached FileSize past
  // EOF. Also skip FCB locking, deferral, and change notifications on paging
  // I/O (avoiding deadlock with Mm/Cc and unlocked fcb->FileName reads). Paging
  // set-size updates remain in DokanApplyCompletedSetFileSize (sys/fileinfo.c).
  // Keep this fast-path predicate in sync with DokanClassifySizeEpochEffect /
  // DokanClassifyWriteSizeEffect (sys/event.c).
  const BOOLEAN needsFcbUpdate =
      (BOOLEAN)(!isPagingIo && plan.bytes_transferred > 0 &&
                DokanWriteResultNeedsFcbUpdate(
                    fcb, &writeResult,
                    (BOOLEAN)(ReadAcquire(&fcb->PendingOverwriteCount) != 0)));
  if (needsFcbUpdate) {
    // Defer the entire size update, flag/offset update, and IRP completion when
    // MainResource is contended so the reply thread does not block behind a
    // section flush or NtCreateSection waiting on user mode. Do not advance
    // FileSize inline while deferring only
    // DokanRecordOverwriteConcurrentWriteEnd, which would race
    // DokanCompleteCreate and DokanApplyCompletedSetFileSize and could roll
    // FileSize backward.
    if (!DokanFCBTryLockRO(fcb)) {
      *OutDeferredWrite = writeResult;
      return FALSE;
    }
    DokanApplyWriteEndLocked(RequestContext, fcb, &writeResult,
                             plan.bytes_transferred);
    DokanFCBUnlock(fcb);
  }

  DokanApplyWriteCompletionFlags(RequestContext, fcb, fileObject,
                                 (BOOLEAN)plan.update_modified_flags,
                                 (BOOLEAN)plan.update_current_offset, writeEnd);
  return TRUE;
}

_IRQL_requires_max_(APC_LEVEL) VOID DokanFinishDeferredWrite(
    __in PREQUEST_CONTEXT RequestContext,
    __in const DOKAN_DEFERRED_WRITE_RESULT *WriteResult) {
  PFILE_OBJECT fileObject = RequestContext->IrpSp->FileObject;
  if (fileObject == NULL || fileObject->FsContext2 == NULL) {
    ASSERT(FALSE);
    return;
  }
  const DokanCCB *ccb = (const DokanCCB *)fileObject->FsContext2;
  PDokanFCB fcb = ccb->Fcb;
  if (fcb == NULL) {
    ASSERT(FALSE);
    return;
  }
  ASSERT(!BooleanFlagOn(RequestContext->Irp->Flags, IRP_PAGING_IO));
  const ULONG bytesWritten = (ULONG)RequestContext->Irp->IoStatus.Information;
  const BOOLEAN hasEndOffset =
      (BOOLEAN)((WriteResult->Flags & DOKAN_WRITE_REPLY_HAS_END_OFFSET) != 0u);
  ASSERT(bytesWritten > 0 &&
         (!hasEndOffset || WriteResult->EndOffset >= (LONG64)bytesWritten));

  DokanFCBLockRO(fcb);
  DokanApplyWriteEndLocked(RequestContext, fcb, WriteResult, bytesWritten);
  DokanFCBUnlock(fcb);

  const BOOLEAN updateCurrentOffset =
      (BOOLEAN)(hasEndOffset &&
                (ReadNoFence((LONG const volatile *)&fileObject->Flags) &
                 FO_SYNCHRONOUS_IO) != 0);
  DokanApplyWriteCompletionFlags(RequestContext, fcb, fileObject,
                                 /*UpdateModifiedFlags=*/TRUE,
                                 updateCurrentOffset, WriteResult->EndOffset);
}
