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

static _Must_inspect_result_ NTSTATUS
DokanResolveWriteBuffer(_In_ const IRP *Irp, _In_ ULONG WriteLength,
                        _Outptr_result_nullonfailure_ PVOID *OutBuffer,
                        _Out_ PBOOLEAN OutFromUserBuffer) {
  *OutBuffer = NULL;
  *OutFromUserBuffer = FALSE;
  if (Irp->MdlAddress != NULL) {
    return DokanMapSingleMdl(Irp->MdlAddress, WriteLength, OutBuffer);
  }
  // Do not call DokanAllocateMdl here: it locks pages with IoWriteAccess and
  // would reject read-only source buffers.
  if (Irp->UserBuffer == NULL) {
    if (Irp->RequestorMode != KernelMode) {
      return STATUS_INVALID_USER_BUFFER;
    }
    return STATUS_INVALID_PARAMETER;
  }
  *OutBuffer = Irp->UserBuffer;
  *OutFromUserBuffer = TRUE;
  return STATUS_SUCCESS;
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

static _IRQL_requires_max_(APC_LEVEL) _Must_inspect_result_ NTSTATUS
    DokanCheckWriteOplockAndLock(__in const REQUEST_CONTEXT *RequestContext,
                                 __in PDokanFCB Fcb,
                                 __in PEVENT_CONTEXT NotifyContext,
                                 __in LARGE_INTEGER ResolvedOffset,
                                 __in BOOLEAN WriteToEof) {
  // Check oplocks before byte-range locks per [MS-FSA] 2.1.5.4 and FastFAT.
  // A non-NULL completion routine keeps FsRtlCheckOplock non-blocking.
  NTSTATUS status = DokanCheckOplock(Fcb, RequestContext->Irp, NotifyContext,
                                     DokanOplockComplete, DokanPrePostIrp);
  if (status != STATUS_SUCCESS) {
    return status;
  }
  // FsRtlCheckLockForWriteAccess and FsRtlFastCheckLockForWrite do not block.
  if (!DokanCheckWriteByteRangeLock(RequestContext, Fcb, ResolvedOffset,
                                    WriteToEof)) {
    RequestContext->Irp->IoStatus.Information = 0;
    return STATUS_FILE_LOCK_CONFLICT;
  }
  return STATUS_SUCCESS;
}

NTSTATUS
DokanDispatchWrite(__in PREQUEST_CONTEXT RequestContext) {
  PFILE_OBJECT fileObject;
  NTSTATUS status = STATUS_INVALID_PARAMETER;
  PEVENT_CONTEXT eventContext = NULL;
  PEVENT_CONTEXT eventWriteContext = NULL;
  ULONG eventLength;
  ULONG writeLength;
  LARGE_INTEGER byteOffset = {0};
  PDokanCCB ccb;
  PDokanFCB fcb = NULL;
  PVOID buffer = NULL;
  BOOLEAN fromUserBuffer = FALSE;
  BOOLEAN writeToEoF = FALSE;
  BOOLEAN isPagingIo = FALSE;
  BOOLEAN isNonCached = FALSE;
  BOOLEAN isSynchronousIo = FALSE;
  BOOLEAN fcbLocked = FALSE;

  __try {
    // Clear any stale caller-left value so teardown and completion paths never
    // treat it as a staged large-write EVENT_CONTEXT on inline or early-failing
    // IRP_MJ_WRITE requests.
    RequestContext->Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT] =
        NULL;
    fileObject = RequestContext->IrpSp->FileObject;
    writeLength = RequestContext->IrpSp->Parameters.Write.Length;
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "FileObject=%p MdlAddress=%p UserBuffer=%p Length=%ld ByteOffset=%I64u",
        fileObject, RequestContext->Irp->MdlAddress,
        RequestContext->Irp->UserBuffer,
        RequestContext->IrpSp->Parameters.Write.Length,
        RequestContext->IrpSp->Parameters.Write.ByteOffset.QuadPart);
    isPagingIo = BooleanFlagOn(RequestContext->Irp->Flags, IRP_PAGING_IO);
    //
    //  Validate the offset on zero-length writes and complete immediately
    //  without forwarding to user mode.
    //
    if (writeLength == 0) {
      status = DokanValidateZeroLengthIoOffset(
          fileObject, RequestContext->IrpSp->Parameters.Write.ByteOffset,
          /*IsWrite=*/TRUE, isPagingIo);
      __leave;
    }

    if (fileObject == NULL || !RequestContext->Vcb ||
        !DokanCheckCCB(RequestContext, fileObject->FsContext2)) {
      status = STATUS_INVALID_PARAMETER;
      __leave;
    }

    DOKAN_INIT_LOGGER(logger, RequestContext->DeviceObject->DriverObject,
                      IRP_MJ_WRITE);

    ccb = fileObject->FsContext2;
    ASSERT(ccb != NULL);

    fcb = ccb->Fcb;
    ASSERT(fcb != NULL);

    OplockDebugRecordMajorFunction(fcb, IRP_MJ_WRITE);
    if (DokanFCBFlagsIsSet(fcb, DOKAN_FILE_DIRECTORY)) {
      status = STATUS_INVALID_PARAMETER;
      __leave;
    }

    isNonCached = BooleanFlagOn(RequestContext->Irp->Flags, IRP_NOCACHE);
    isSynchronousIo = BooleanFlagOn(fileObject->Flags, FO_SYNCHRONOUS_IO);

    // Resolve and validate the byte range before mapping the buffer or
    // flushing the section; on NTFS, invalid/overflowing write ranges fail with
    // STATUS_INVALID_PARAMETER ahead of buffer checks, and paging writes to EOF
    // complete as a zero-byte no-op without touching the caller buffer.
    const DOKAN_CORE_IO_RANGE_STATUS rangeStatus = DokanResolveIrpIoRange(
        fileObject, RequestContext->IrpSp->Parameters.Write.ByteOffset,
        writeLength, /*IsWrite=*/TRUE, isPagingIo, &byteOffset);
    if (rangeStatus == DokanCoreIoRangePagingWriteToEof) {
      // Cannot write at end of the file when using paging IO.
      DOKAN_LOG_FINE_IRP(RequestContext, "WriteToEoF & isPagingIo");
      RequestContext->Irp->IoStatus.Information = 0;
      status = STATUS_SUCCESS;
      __leave;
    }
    if (rangeStatus == DokanCoreIoRangeWriteToEof) {
      writeToEoF = TRUE;
    } else if (rangeStatus != DokanCoreIoRangeOk) {
      RequestContext->Irp->IoStatus.Information = 0;
      status = STATUS_INVALID_PARAMETER;
      __leave;
    }

    status = DokanResolveWriteBuffer(RequestContext->Irp, writeLength, &buffer,
                                     &fromUserBuffer);
    if (!NT_SUCCESS(status)) {
      RequestContext->Irp->IoStatus.Information = 0;
      __leave;
    }

    if (!isPagingIo && (fileObject->SectionObjectPointer != NULL)) {
      status = DokanFlushAndPurgeFcbRange(
          RequestContext, fcb, /*FileObject=*/NULL,
          writeToEoF ? NULL : &byteOffset, writeToEoF ? 0 : writeLength,
          /*Purge=*/TRUE, /*FlushImageSection=*/FALSE);
      if (!NT_SUCCESS(status)) {
        RequestContext->Irp->IoStatus.Information = 0;
        __leave;
      }
    }

    // the length of EventContext is the header plus the bytes to write
    LARGE_INTEGER safeEventLength;
    safeEventLength.QuadPart =
        sizeof(EVENT_CONTEXT) +
        (ULONGLONG)RequestContext->IrpSp->Parameters.Write.Length;
    if (safeEventLength.HighPart != 0 ||
        (ULONGLONG)safeEventLength.QuadPart < sizeof(EVENT_CONTEXT)) {
      DokanLogError(&logger,
                    STATUS_INVALID_PARAMETER,
                    L"Write with unsupported total size: %I64u",
                    safeEventLength.QuadPart);
      status = STATUS_INVALID_PARAMETER;
      __leave;
    }
    eventLength = safeEventLength.LowPart;
    eventContext = AllocateEventContext(RequestContext, eventLength, ccb);

    // no more memory!
    if (eventContext == NULL) {
      status = STATUS_INSUFFICIENT_RESOURCES;
      __leave;
    }

    eventContext->Context = ccb->UserContext;

    if (isPagingIo) {
      DOKAN_LOG_FINE_IRP(RequestContext, "Paging IO");
      eventContext->FileFlags |= DOKAN_PAGING_IO;
    }
    if (isSynchronousIo) {
      DOKAN_LOG_FINE_IRP(RequestContext, "Synchronous IO");
      eventContext->FileFlags |= DOKAN_SYNCHRONOUS_IO;
    }
    if (isNonCached) {
      DOKAN_LOG_FINE_IRP(RequestContext, "Nocache");
      eventContext->FileFlags |= DOKAN_NOCACHE;
    }

    // offset of file to write (stays -1 / FILE_WRITE_TO_END_OF_FILE when
    // writeToEoF is TRUE; IrpSp->Parameters.Write.ByteOffset is left intact).
    eventContext->Operation.Write.ByteOffset = byteOffset;

    if (writeToEoF) {
      eventContext->FileFlags |= DOKAN_WRITE_TO_END_OF_FILE;
      DOKAN_LOG_FINE_IRP(RequestContext, "WriteOffset = end of file");
    }

    // the size of buffer to write
    eventContext->Operation.Write.BufferLength =
        RequestContext->IrpSp->Parameters.Write.Length;

    // the offset from the beginning of EVENT_CONTEXT where write contents are
    // copied (zero-length writes complete earlier in-kernel)
    eventContext->Operation.Write.BufferOffset = sizeof(EVENT_CONTEXT);
    // Reserved for 3.x USER_LOCK_EX (feature bit 9, #1571); zero in 3.0.0.
    eventContext->Operation.Write.Key = 0;

    // Copy the write payload without holding Fcb->MainResource, before staging
    // eventContext in DRIVER_CONTEXT_EVENT or acquiring it for the oplock
    // check.
    status = DokanCopyWritePayload(
        (PCHAR)eventContext + eventContext->Operation.Write.BufferOffset,
        buffer, writeLength, fromUserBuffer,
        RequestContext->Irp->RequestorMode);
    if (!NT_SUCCESS(status)) {
      RequestContext->Irp->IoStatus.Information = 0;
      __leave;
    }

    PEVENT_CONTEXT notifyContext = eventContext;
    if (eventContext->Length > EVENT_CONTEXT_MAX_SIZE) {
      // Request a larger user-mode buffer via FSCTL_EVENT_WRITE; stage the
      // full payload only after the copy and header allocation succeed.
      ULONG eventWriteContextLength = sizeof(EVENT_CONTEXT);
      eventWriteContext =
          AllocateEventContext(RequestContext, eventWriteContextLength, ccb);
      if (eventWriteContext == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        __leave;
      }

      // Copy the fixed EventContext header without the write payload; the stub
      // carries no inline slice so BufferOffset must be 0.
      RtlCopyMemory(eventWriteContext, eventContext, sizeof(EVENT_CONTEXT));
      eventWriteContext->Length = eventWriteContextLength;
      eventWriteContext->Operation.Write.BufferOffset = 0;
      // Request enough space to copy EventContext (already 8-byte aligned).
      eventWriteContext->Operation.Write.RequestLength = eventContext->Length;
      RequestContext->Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT] =
          eventContext;
      notifyContext = eventWriteContext;
    }

    // Check whether we can proceed based on file oplocks and byte-range locks.
    if (!isPagingIo) {
      DokanFCBLockRO(fcb);
      fcbLocked = TRUE;
      status = DokanCheckWriteOplockAndLock(RequestContext, fcb, notifyContext,
                                            byteOffset, writeToEoF);
      if (status != STATUS_SUCCESS) {
        if (status == STATUS_PENDING) {
          // DokanOplockComplete now owns notifyContext and any staged
          // DRIVER_CONTEXT_EVENT payload; do not touch the IRP on unwind.
          eventContext = NULL;
          eventWriteContext = NULL;
          DOKAN_LOG_FINE_IRP(RequestContext,
                             "FsRtlCheckOplock returned STATUS_PENDING");
        }
        __leave;
      }
    }

    // DokanRegisterPendingIrp always takes ownership of notifyContext and any
    // staged DRIVER_CONTEXT_EVENT payload, including on error returns.
    eventContext = NULL;
    eventWriteContext = NULL;
    status = DokanRegisterPendingIrp(RequestContext, notifyContext);

  } __finally {
    if (fcbLocked) {
      DokanFCBUnlock(fcb);
    }
    if (eventWriteContext != NULL) {
      DokanFreeEventContext(eventWriteContext);
    }
    if (eventContext != NULL) {
      if (RequestContext->Irp->Tail.Overlay
              .DriverContext[DRIVER_CONTEXT_EVENT] == eventContext) {
        RequestContext->Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT] =
            NULL;
      }
      DokanFreeEventContext(eventContext);
    }
  }

  return status;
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
