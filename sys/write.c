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

NTSTATUS
DokanDispatchWrite(__in PREQUEST_CONTEXT RequestContext) {
  PFILE_OBJECT fileObject;
  NTSTATUS status = STATUS_INVALID_PARAMETER;
  PEVENT_CONTEXT eventContext;
  ULONG eventLength;
  PDokanCCB ccb;
  PDokanFCB fcb = NULL;
  PVOID buffer;
  BOOLEAN writeToEoF = FALSE;
  BOOLEAN isPagingIo = FALSE;
  BOOLEAN isNonCached = FALSE;
  BOOLEAN isSynchronousIo = FALSE;
  BOOLEAN fcbLocked = FALSE;

  __try {
    fileObject = RequestContext->IrpSp->FileObject;
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "FileObject=%p MdlAddress=%p UserBuffer=%p Length=%ld ByteOffset=%I64u",
        fileObject, RequestContext->Irp->MdlAddress,
        RequestContext->Irp->UserBuffer,
        RequestContext->IrpSp->Parameters.Write.Length,
        RequestContext->IrpSp->Parameters.Write.ByteOffset.QuadPart);
    //
    //  If this is a zero length write then return SUCCESS immediately.
    //

    if (RequestContext->IrpSp->Parameters.Write.Length == 0) {
      status = STATUS_SUCCESS;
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

    if (RequestContext->Irp->MdlAddress) {
      buffer =
          MmGetSystemAddressForMdlNormalSafe(RequestContext->Irp->MdlAddress);
    } else {
      buffer = RequestContext->Irp->UserBuffer;
    }

    if (buffer == NULL) {
      status = STATUS_INVALID_PARAMETER;
      __leave;
    }

    if (RequestContext->IrpSp->Parameters.Write.ByteOffset.LowPart ==
            FILE_WRITE_TO_END_OF_FILE &&
        RequestContext->IrpSp->Parameters.Write.ByteOffset.HighPart == -1) {
      writeToEoF = TRUE;
    }

    isPagingIo = (RequestContext->Irp->Flags & IRP_PAGING_IO);

    if (RequestContext->Irp->Flags & IRP_NOCACHE) {
      isNonCached = TRUE;
    }

    if (fileObject->Flags & FO_SYNCHRONOUS_IO) {
      isSynchronousIo = TRUE;
    }

    if (!isPagingIo && (fileObject->SectionObjectPointer != NULL)) {
      DokanFlushAndPurgeFcb(
          RequestContext, fcb, /*FileObject=*/NULL,
          writeToEoF ? NULL
                     : &RequestContext->IrpSp->Parameters.Write.ByteOffset,
          writeToEoF ? 0 : RequestContext->IrpSp->Parameters.Write.Length,
          /*Purge=*/TRUE, /*FlushImageSection=*/FALSE);
    }

    // Cannot write at end of the file when using paging IO
    if (writeToEoF && isPagingIo) {
      DOKAN_LOG_FINE_IRP(RequestContext, "WriteToEoF & isPagingIo");
      status = STATUS_SUCCESS;
      __leave;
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

    // When the length is bigger than usual event notitfication buffer,
    // saves pointer in DiverContext to copy EventContext after allocating
    // more bigger memory.
    RequestContext->Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT] =
        eventContext;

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

    // offset of file to write
    eventContext->Operation.Write.ByteOffset =
        RequestContext->IrpSp->Parameters.Write.ByteOffset;

    if (writeToEoF) {
      eventContext->FileFlags |= DOKAN_WRITE_TO_END_OF_FILE;
      DOKAN_LOG_FINE_IRP(RequestContext, "WriteOffset = end of file");
    }

    if (isSynchronousIo &&
        ((RequestContext->IrpSp->Parameters.Write.ByteOffset.LowPart ==
          FILE_USE_FILE_POINTER_POSITION) &&
         (RequestContext->IrpSp->Parameters.Write.ByteOffset.HighPart == -1))) {
      // NOTE:
      // http://msdn.microsoft.com/en-us/library/ms795960.aspx
      // Do not check IrpSp->Parameters.Write.ByteOffset.QuadPart == 0
      // Probably the document is wrong.
      eventContext->Operation.Write.ByteOffset.QuadPart =
          fileObject->CurrentByteOffset.QuadPart;
    }

    // the size of buffer to write
    eventContext->Operation.Write.BufferLength =
        RequestContext->IrpSp->Parameters.Write.Length;

    // the offset from the beginning of structure where write contents are
    // copied
    eventContext->Operation.Write.BufferOffset = sizeof(EVENT_CONTEXT);

    // copies the content to write to EventContext
    RtlCopyMemory((PCHAR)eventContext +
                      eventContext->Operation.Write.BufferOffset,
        buffer, RequestContext->IrpSp->Parameters.Write.Length);

    // When eventContext->Length fits in the inline event notification buffer,
    // return it to user-mode using a pending event.
    if (eventContext->Length <= EVENT_CONTEXT_MAX_SIZE) {
      // EventContext is no longer needed, clear it
      RequestContext->Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT] = 0;

      //
      //  We now check whether we can proceed based on the state of
      //  the file oplocks.
      //
      // FsRtlCheckOpLock is called with non-NULL completion routine - not blocking.
      if (!isPagingIo) {
        DokanFCBLockRO(fcb);
        fcbLocked = TRUE;
        status = DokanCheckOplock(fcb, RequestContext->Irp, eventContext,
                                  DokanOplockComplete,
                                  DokanPrePostIrp);

        //
        //  if FsRtlCheckOplock returns STATUS_PENDING the IRP has been posted
        //  to service an oplock break and we need to leave now.
        //
        if (status != STATUS_SUCCESS) {
          if (status == STATUS_PENDING) {
            DOKAN_LOG_FINE_IRP(RequestContext, "FsRtlCheckOplock returned STATUS_PENDING");
          } else {
            DokanFreeEventContext(eventContext);
          }
          __leave;
        }
      }

      // register this IRP to IRP waiting list and make it pending status
      status = DokanRegisterPendingIrp(RequestContext, eventContext);

      // Resuests bigger memory
      // eventContext will be freed later using
      // Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT]
    } else {
      ULONG eventWriteContextLength = sizeof(EVENT_CONTEXT);
      PEVENT_CONTEXT eventWriteContext =
          AllocateEventContext(RequestContext, eventWriteContextLength, ccb);

      // no more memory!
      if (eventWriteContext == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        RequestContext->Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT] = 0;
        DokanFreeEventContext(eventContext);
        __leave;
      }

      // copies the fixed EventContext header without the write payload
      RtlCopyMemory(eventWriteContext, eventContext, sizeof(EVENT_CONTEXT));
      // puts actual size of RequestContext
      eventWriteContext->Length = eventWriteContextLength;
      // requests enough size to copy EventContext (already 8-byte aligned)
      eventWriteContext->Operation.Write.RequestLength = eventContext->Length;

      //
      //  We now check whether we can proceed based on the state of
      //  the file oplocks.
      //
      // FsRtlCheckOpLock is called with non-NULL completion routine - not
      // blocking.
      if (!isPagingIo) {
        DokanFCBLockRO(fcb);
        fcbLocked = TRUE;
        status = FsRtlCheckOplock(DokanGetFcbOplock(fcb), RequestContext->Irp,
                                  eventWriteContext,
                                  DokanOplockComplete, DokanPrePostIrp);

        //
        //  if FsRtlCheckOplock returns STATUS_PENDING the IRP has been posted
        //  to service an oplock break and we need to leave now.
        //
        if (status != STATUS_SUCCESS) {
          if (status == STATUS_PENDING) {
            DOKAN_LOG_FINE_IRP(RequestContext,
                               "FsRtlCheckOplock returned STATUS_PENDING");
          } else {
            DokanFreeEventContext(eventWriteContext);
            RequestContext->Irp->Tail.Overlay
                .DriverContext[DRIVER_CONTEXT_EVENT] = 0;
            DokanFreeEventContext(eventContext);
          }
          __leave;
        }
      }

      // regiters this IRP to IRP wainting list and make it pending status
      status = DokanRegisterPendingIrp(RequestContext, eventWriteContext);
    }

  } __finally {
    if (fcbLocked)
      DokanFCBUnlock(fcb);
  }

  return status;
}

static BOOLEAN DokanAdvanceFcbFileSizeMax(__in PDokanFCB Fcb,
                                          __in LONG64 WriteEndOffset,
                                          __in BOOLEAN ForceEpochBump) {
  if (!ForceEpochBump && DokanReadFcbFileSize(Fcb) >= WriteEndOffset) {
    return FALSE;
  }
  KIRQL oldIrql;
  BOOLEAN advanced = FALSE;
  KeAcquireSpinLock(&Fcb->SizeLock, &oldIrql);
  if (Fcb->AdvancedFCBHeader.FileSize.QuadPart < WriteEndOffset) {
    InterlockedExchange64(&Fcb->AdvancedFCBHeader.FileSize.QuadPart,
                          WriteEndOffset);
    DokanBumpFcbSizeEpochLocked(Fcb);
    advanced = TRUE;
  } else if (ForceEpochBump) {
    // A pending overwrite or resize may already have shrunk the backing file
    // below cached FileSize. Bump SizeEpoch under the same SizeLock that
    // rechecks FileSize so a query dispatched before this write completed
    // cannot publish a stale pre-write shrunk EOF (which a later
    // FileAllocationInformation clamp would not raise back to WriteEndOffset).
    DokanBumpFcbSizeEpochLocked(Fcb);
  }
  KeReleaseSpinLock(&Fcb->SizeLock, oldIrql);
  return advanced;
}

static VOID DokanUpdateFileSizeOnWriteComplete(
    __in PREQUEST_CONTEXT RequestContext, __in PDokanFCB Fcb,
    __in LONG64 WriteEndOffset, __in ULONG BytesWritten,
    __in BOOLEAN IsPagingIo) {
  // Skip change notifications on paging I/O: we do not acquire the FCB lock on
  // paging writes (avoiding deadlock with Mm/Cc), and reading fcb->FileName
  // unlocked would race DokanRenameFcb. Paging-only writes report size/write
  // changes on SetEndOfFile or Cleanup.
  if (IsPagingIo) {
    DokanAdvanceFcbFileSizeMax(Fcb, WriteEndOffset, /*ForceEpochBump=*/FALSE);
    return;
  }

  // Fast path when no destructive create or size change is in flight and
  // FileSize already covers WriteEndOffset: skip MainResource acquisition.
  if (ReadAcquire(&Fcb->PendingOverwriteCount) == 0 &&
      DokanReadFcbFileSize(Fcb) >= WriteEndOffset) {
    return;
  }

  // Serialize non-paging EOF updates under Fcb->MainResource RO against
  // DokanCompleteCreate's and DokanCompleteSetInformation's MainResource RW so
  // a completing destructive create or resize cannot interleave between
  // recording concurrent write ends and advancing FileSize, and advance
  // FileSize monotonically under the shared lock.
  DokanFCBLockRO(Fcb);
  BOOLEAN recordedPendingOverwrite = FALSE;
  if (BytesWritten > 0 && ReadAcquire(&Fcb->PendingOverwriteCount) > 0) {
    DokanRecordOverwriteConcurrentWriteEnd(Fcb, WriteEndOffset);
    recordedPendingOverwrite = TRUE;
  }
  if (DokanAdvanceFcbFileSizeMax(Fcb, WriteEndOffset,
                                 recordedPendingOverwrite)) {
    DokanNotifyReportChange(RequestContext, Fcb, FILE_NOTIFY_CHANGE_SIZE,
                            FILE_ACTION_MODIFIED);
  }
  DokanFCBUnlock(Fcb);
}

VOID DokanCompleteWrite(__in PREQUEST_CONTEXT RequestContext,
                        __in PEVENT_INFORMATION EventInfo) {
  PDokanFCB fcb;
  PDokanCCB ccb;
  PFILE_OBJECT fileObject;
  BOOLEAN isPagingIo = FALSE;

  fileObject = RequestContext->IrpSp->FileObject;
  ASSERT(fileObject != NULL);

  DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p", fileObject);

  // Release any staged payload if user mode replied without completing a
  // successful FSCTL_EVENT_WRITE transfer. The IRP is already detached from
  // PendingIrp with its cancel routine cleared, and the helper is a no-op when
  // the slot is NULL.
  DokanFreePendingWriteEventContext(RequestContext->Irp);

  isPagingIo = (RequestContext->Irp->Flags & IRP_PAGING_IO);

  ccb = fileObject->FsContext2;
  ASSERT(ccb != NULL);

  fcb = ccb->Fcb;
  ASSERT(fcb != NULL);

  ccb->UserContext = EventInfo->Context;

  RequestContext->Irp->IoStatus.Status = EventInfo->Status;
  RequestContext->Irp->IoStatus.Information = EventInfo->BufferLength;

  if (NT_SUCCESS(RequestContext->Irp->IoStatus.Status)) {
    DokanUpdateFileSizeOnWriteComplete(
        RequestContext, fcb,
        EventInfo->Operation.Write.CurrentByteOffset.QuadPart,
        EventInfo->BufferLength, isPagingIo);

    DokanFCBFlagsSetBit(fcb, DOKAN_FILE_CHANGE_LAST_WRITE);

    if (!isPagingIo && (ReadNoFence((LONG const volatile *)&fileObject->Flags) &
                        FO_FILE_MODIFIED) == 0) {
      InterlockedOr((LONG volatile *)&fileObject->Flags, FO_FILE_MODIFIED);
    }

    if (EventInfo->BufferLength != 0 && fileObject->Flags & FO_SYNCHRONOUS_IO &&
        !isPagingIo) {
      // update current byte offset only when synchronous IO and not paging IO
      fileObject->CurrentByteOffset.QuadPart =
          EventInfo->Operation.Write.CurrentByteOffset.QuadPart;
      DOKAN_LOG_FINE_IRP(RequestContext, "Updated CurrentByteOffset %I64u",
                         fileObject->CurrentByteOffset.QuadPart);
    }
  }
}
