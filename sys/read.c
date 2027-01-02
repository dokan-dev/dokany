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

static NTSTATUS DokanHandleRecognizerRead(
    __in PREQUEST_CONTEXT RequestContext) {
  ULONG bufferLength = RequestContext->IrpSp->Parameters.Read.Length;
  PVOID currentAddress = NULL;
  NTSTATUS status;

  if (RequestContext->Vcb != NULL || RequestContext->Dcb == NULL ||
      RequestContext->Irp->RequestorMode != KernelMode ||
      RequestContext->Irp->MdlAddress == NULL) {
    RequestContext->Irp->IoStatus.Information = 0;
    return STATUS_INVALID_DEVICE_REQUEST;
  }

  DOKAN_LOG_FINE_IRP(RequestContext, "Reads by File System Recognizers");

  status = DokanMapSingleMdl(RequestContext->Irp->MdlAddress, bufferLength,
                             &currentAddress);
  if (!NT_SUCCESS(status)) {
    RequestContext->Irp->IoStatus.Information = 0;
    return status;
  }

  // Zero-fill the synthetic boot-sector read so filesystem recognizers never
  // inspect uninitialized buffer contents, while returning STATUS_SUCCESS so
  // IopMountVolume continues to offer the volume to Dokan (registered with
  // DO_LOW_PRIORITY_FILESYSTEM).
  RtlZeroMemory(currentAddress, bufferLength);
  RequestContext->Irp->IoStatus.Information = bufferLength;
  return STATUS_SUCCESS;
}

NTSTATUS
DokanDispatchRead(__in PREQUEST_CONTEXT RequestContext)

/*++

Routine Description:

        This device control dispatcher handles read IRPs.

Arguments:

        DeviceObject - Context for the activity.
        Irp          - The device control argument block.

Return Value:

        NTSTATUS

--*/
{
  PFILE_OBJECT fileObject;
  ULONG bufferLength;
  LARGE_INTEGER byteOffset = {0};
  NTSTATUS status = STATUS_INVALID_PARAMETER;
  PDokanCCB ccb;
  PDokanFCB fcb = NULL;
  PEVENT_CONTEXT eventContext = NULL;
  ULONG eventLength;
  BOOLEAN fcbLocked = FALSE;
  BOOLEAN isPagingIo = FALSE;
  BOOLEAN isSynchronousIo = FALSE;
  BOOLEAN noCache = FALSE;

  __try {
    fileObject = RequestContext->IrpSp->FileObject;
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "FileObject=%p MdlAddress=%p UserBuffer=%p Length=%ld ByteOffset=%I64u",
        fileObject, RequestContext->Irp->MdlAddress,
        RequestContext->Irp->UserBuffer,
        RequestContext->IrpSp->Parameters.Read.Length,
        RequestContext->IrpSp->Parameters.Read.ByteOffset.QuadPart);

    isPagingIo = BooleanFlagOn(RequestContext->Irp->Flags, IRP_PAGING_IO);

    //
    //  Validate the offset on zero-length reads and complete immediately
    //  without forwarding to user mode (leaving IRP_MN_COMPLETE unchanged).
    //
    if (RequestContext->IrpSp->Parameters.Read.Length == 0) {
      status = STATUS_SUCCESS;
      if (RequestContext->IrpSp->MinorFunction != IRP_MN_COMPLETE) {
        status = DokanValidateZeroLengthIoOffset(
            fileObject, RequestContext->IrpSp->Parameters.Read.ByteOffset,
            /*IsWrite=*/FALSE, isPagingIo);
      }
      __leave;
    }

    if (RequestContext->IrpSp->MinorFunction == IRP_MN_COMPLETE) {
      RequestContext->Irp->MdlAddress = NULL;
      status = STATUS_SUCCESS;
      __leave;
    }

    if (fileObject == NULL) {
      status = DokanHandleRecognizerRead(RequestContext);
      __leave;
    }

    if (!RequestContext->Vcb ||
        !DokanCheckCCB(RequestContext, fileObject->FsContext2)) {
      status = STATUS_INVALID_DEVICE_REQUEST;
      __leave;
    }

    bufferLength = RequestContext->IrpSp->Parameters.Read.Length;

    ccb = fileObject->FsContext2;
    if (ccb == NULL || ccb->Fcb == NULL) {
      ASSERT(FALSE);
      status = STATUS_INVALID_DEVICE_REQUEST;
      __leave;
    }
    fcb = ccb->Fcb;

    OplockDebugRecordMajorFunction(fcb, IRP_MJ_READ);

    if (DokanFCBFlagsIsSet(fcb, DOKAN_FILE_DIRECTORY)) {
      DOKAN_LOG_FINE_IRP(RequestContext, "DOKAN_FILE_DIRECTORY FCB=%p", fcb);
      status = STATUS_INVALID_PARAMETER;
      __leave;
    }

    isSynchronousIo = BooleanFlagOn(fileObject->Flags, FO_SYNCHRONOUS_IO);
    noCache = BooleanFlagOn(RequestContext->Irp->Flags, IRP_NOCACHE);

    const DOKAN_CORE_IO_RANGE_STATUS rangeStatus = DokanResolveIrpIoRange(
        fileObject, RequestContext->IrpSp->Parameters.Read.ByteOffset,
        bufferLength, /*IsWrite=*/FALSE, isPagingIo, &byteOffset);
    if (rangeStatus != DokanCoreIoRangeOk) {
      // NTFS returns STATUS_INVALID_PARAMETER for both invalid negative offsets
      // and ranges whose end exceeds INT64_MAX; exact INT64_MAX end offsets
      // proceed to normal EOF handling.
      RequestContext->Irp->IoStatus.Information = 0;
      status = STATUS_INVALID_PARAMETER;
      __leave;
    }

    // make a MDL for UserBuffer that can be used later on another thread
    // context
    if (RequestContext->Irp->MdlAddress == NULL) {
      status = DokanAllocateMdl(RequestContext, bufferLength);
      if (!NT_SUCCESS(status)) {
        __leave;
      }
      RequestContext->Flags |= DOKAN_MDL_ALLOCATED;
    } else if (!DokanHasSingleMdlSpan(RequestContext->Irp->MdlAddress,
                                      bufferLength)) {
      RequestContext->Irp->IoStatus.Information = 0;
      status = STATUS_INVALID_PARAMETER;
      __leave;
    }

    if (!isPagingIo && (fileObject->SectionObjectPointer != NULL)) {
      status = DokanFlushAndPurgeFcbRange(
          RequestContext, fcb, /*FileObject=*/NULL, &byteOffset, bufferLength,
          /*Purge=*/FALSE, /*FlushImageSection=*/FALSE);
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

    if (isPagingIo) {
      DOKAN_LOG_FINE_IRP(RequestContext, "Paging IO");
      eventContext->FileFlags |= DOKAN_PAGING_IO;
    }
    if (isSynchronousIo) {
      DOKAN_LOG_FINE_IRP(RequestContext, "Synchronous IO");
      eventContext->FileFlags |= DOKAN_SYNCHRONOUS_IO;
    }

    if (noCache) {
      DOKAN_LOG_FINE_IRP(RequestContext, "Nocache");
      eventContext->FileFlags |= DOKAN_NOCACHE;
    }

    // offset of file to read
    eventContext->Operation.Read.ByteOffset = byteOffset;

    // buffer size for read
    // user-mode file system application can return this size
    eventContext->Operation.Read.BufferLength =
        RequestContext->IrpSp->Parameters.Read.Length;
    // Reserved for 3.x USER_LOCK_EX (feature bit 9, #1571); zero in 3.0.0.
    eventContext->Operation.Read.Key = 0;

    //
    //  We now check whether we can proceed based on the state of
    //  the file oplocks.
    //
    if (!isPagingIo) {
      DokanFCBLockRO(fcb);
      fcbLocked = TRUE;
      // FsRtlCheckOpLock is called with non-NULL completion routine - not blocking.
      status = DokanCheckOplock(fcb, RequestContext->Irp, eventContext,
                                DokanOplockComplete, DokanPrePostIrp);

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

      //
      // We have to check for read access according to the current
      // state of the file locks, and set FileSize from the Fcb.
      //
      // FsRtlCheckLockForReadAccess does not block.
      if (!FsRtlCheckLockForReadAccess(&fcb->FileLock, RequestContext->Irp)) {
        status = STATUS_FILE_LOCK_CONFLICT;
        __leave;
      }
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
    if (status != STATUS_PENDING) {
      DokanFreeAllocatedMdl(RequestContext);
      if (AbnormalTermination() || !NT_SUCCESS(status)) {
        RequestContext->Irp->IoStatus.Information = 0;
      }
    }
  }

  return status;
}

VOID DokanCompleteRead(__in PREQUEST_CONTEXT RequestContext,
                       __in PEVENT_INFORMATION EventInfo) {
  ULONG bufferLen = 0;
  PVOID buffer = NULL;
  PFILE_OBJECT fileObject;

  fileObject = RequestContext->IrpSp->FileObject;
  if (fileObject == NULL) {
    ASSERT(FALSE);
    RequestContext->Irp->IoStatus.Information = 0;
    RequestContext->Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
    DokanFreeAllocatedMdl(RequestContext);
    return;
  }

  DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p", fileObject);

  // available buffer size
  bufferLen = RequestContext->IrpSp->Parameters.Read.Length;

  DOKAN_LOG_FINE_IRP(RequestContext, "BufferLen %lu, Event.BufferLen %lu",
                     bufferLen, EventInfo->BufferLength);

  // Operation.Read.{Flags, DirectLength} are reserved (DirectLength for future
  // 0x815 direct completion, #1403) and must both be 0 on 0x812.
  if (EventInfo->Operation.Read.Flags != 0 ||
      EventInfo->Operation.Read.DirectLength != 0) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Rejected read reply with non-zero Flags=0x%08lx "
                       "DirectLength=%lu",
                       EventInfo->Operation.Read.Flags,
                       EventInfo->Operation.Read.DirectLength);
    RequestContext->Irp->IoStatus.Information = 0;
    RequestContext->Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
    DokanFreeAllocatedMdl(RequestContext);
    return;
  }

  // Validate the reply before mapping or touching the caller's DO_DIRECT_IO MDL
  // so failed (including STATUS_END_OF_FILE) and malformed replies leave the
  // caller buffer untouched and report Information = 0.
  const BOOLEAN isPagingIo =
      BooleanFlagOn(RequestContext->Irp->Flags, IRP_PAGING_IO);
  DOKAN_CORE_IO_REPLY_PLAN plan = {0};
  const DOKAN_CORE_IO_REPLY_ACTION action = DokanValidateIrpIoReply(
      fileObject, RequestContext->IrpSp->Parameters.Read.ByteOffset, bufferLen,
      EventInfo, /*IsWrite=*/FALSE, isPagingIo, &plan);
  if (action != DokanCoreIoReplyOk) {
    RequestContext->Irp->IoStatus.Information = 0;
    if (action == DokanCoreIoReplyFailed) {
      RequestContext->Irp->IoStatus.Status = EventInfo->Status;
    } else {
      DOKAN_LOG_FINE_IRP(RequestContext,
                         "Rejected invalid read reply Status=0x%08lx "
                         "BufferLen=%lu ReplyLen=%lu",
                         (ULONG)EventInfo->Status, bufferLen,
                         EventInfo->BufferLength);
      RequestContext->Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
    }
    DokanFreeAllocatedMdl(RequestContext);
    return;
  }

  // Completion runs in the replying daemon process context, so only a mapped
  // single MDL is valid here (never Irp->UserBuffer).
  if (plan.bytes_transferred > 0 || plan.zero_paging_tail) {
    const NTSTATUS mapStatus =
        DokanMapSingleMdl(RequestContext->Irp->MdlAddress, bufferLen, &buffer);
    if (!NT_SUCCESS(mapStatus)) {
      RequestContext->Irp->IoStatus.Information = 0;
      RequestContext->Irp->IoStatus.Status = mapStatus;
      DokanFreeAllocatedMdl(RequestContext);
      return;
    }
    if (plan.bytes_transferred > 0) {
      // Offset from EventInfo rather than indexing the fixed 8-byte Buffer
      // member; ValidateReplyBatch already verified BufferLength
      // fits inside EventInfo->Length.
      const UCHAR *replyPayload =
          (const UCHAR *)EventInfo + FIELD_OFFSET(EVENT_INFORMATION, Buffer);
      RtlCopyMemory(buffer, replyPayload, plan.bytes_transferred);
    }
    if (plan.zero_paging_tail) {
      // Zero only the unread tail on short successful paging reads; non-paging
      // reads leave [bytes_transferred, bufferLen) untouched, matching NTFS.
      RtlZeroMemory((PUCHAR)buffer + plan.bytes_transferred,
                    bufferLen - plan.bytes_transferred);
    }
  }

  RequestContext->Irp->IoStatus.Information = plan.bytes_transferred;
  RequestContext->Irp->IoStatus.Status = EventInfo->Status;

  if (plan.update_current_offset) {
    // Update current byte offset only for synchronous non-paging I/O.
    fileObject->CurrentByteOffset.QuadPart = (LONGLONG)plan.end_offset;
    DOKAN_LOG_FINE_IRP(RequestContext, "Updated CurrentByteOffset %lld",
                       fileObject->CurrentByteOffset.QuadPart);
  }

  DokanFreeAllocatedMdl(RequestContext);
}
