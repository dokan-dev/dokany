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
#include "network.h"
#include "util/fcb.h"
#include "util/irp_buffer_helper.h"
#include "util/str.h"
#include "core/fileinfo_rules.h"
#include "core/path_rules.h"

NTSTATUS FillNameInformation(__in PREQUEST_CONTEXT RequestContext,
                             __in PDokanFCB Fcb,
                             __in PFILE_NAME_INFORMATION NameInfo) {
  PUNICODE_STRING fileName = &Fcb->FileName;
  PCHAR dest = (PCHAR)&NameInfo->FileName;
  NameInfo->FileNameLength = fileName->Length;

  NTSTATUS status =
      DokanAppendNetworkNamePrefix(RequestContext, NameInfo, &dest);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  if (!AppendVarSizeOutputString(RequestContext->Irp, dest, fileName,
                                 /*UpdateInformationOnFailure=*/FALSE,
                                 /*FillSpaceWithPartialString=*/TRUE)) {
    return STATUS_BUFFER_OVERFLOW;
  }
  return STATUS_SUCCESS;
}

static ULONG DokanGetMinQueryReplyLength(
    __in FILE_INFORMATION_CLASS InfoClass) {
  switch (InfoClass) {
    case FileAllInformation:
      return (ULONG)FIELD_OFFSET(FILE_ALL_INFORMATION,
                                 NameInformation.FileName);
    case FileStandardInformation:
      return (ULONG)sizeof(FILE_STANDARD_INFORMATION);
    case FileNetworkOpenInformation:
      return (ULONG)sizeof(FILE_NETWORK_OPEN_INFORMATION);
    default:
      return 0;
  }
}

NTSTATUS
DokanDispatchQueryInformation(__in PREQUEST_CONTEXT RequestContext) {
  NTSTATUS status = STATUS_INVALID_PARAMETER;
  PFILE_OBJECT fileObject;
  FILE_INFORMATION_CLASS infoClass;
  PDokanCCB ccb;
  PDokanFCB fcb = NULL;
  ULONG eventLength;
  PEVENT_CONTEXT eventContext;
  BOOLEAN fcbLocked = FALSE;

  // PAGED_CODE();

  __try {
    fileObject = RequestContext->IrpSp->FileObject;
    infoClass =
        RequestContext->IrpSp->Parameters.QueryFile.FileInformationClass;

    DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p InfoClass=%s ", fileObject,
                  DokanGetFileInformationClassStr(infoClass));

    if (fileObject == NULL || !RequestContext->Vcb ||
        !DokanCheckCCB(RequestContext, fileObject->FsContext2)) {
      status = STATUS_INVALID_PARAMETER;
      __leave;
    }

    ccb = (PDokanCCB)fileObject->FsContext2;
    ASSERT(ccb != NULL);

    fcb = ccb->Fcb;
    ASSERT(fcb != NULL);

    OplockDebugRecordMajorFunction(fcb, IRP_MJ_QUERY_INFORMATION);
    switch (infoClass) {
    case FileAllInformation: {
      // Validate the fixed header directly instead of calling
      // PrepareOutputHelper, which would zero-fill SystemBuffer and wipe the
      // I/O-manager-prefilled AccessInformation, ModeInformation, and
      // AlignmentInformation sub-structures.
      if (RequestContext->Irp->AssociatedIrp.SystemBuffer == NULL ||
          RequestContext->IrpSp->Parameters.QueryFile.Length <
              (ULONG)FIELD_OFFSET(FILE_ALL_INFORMATION,
                                  NameInformation.FileName)) {
        RequestContext->Irp->IoStatus.Information = 0;
        status = STATUS_BUFFER_TOO_SMALL;
        __leave;
      }
    } break;
    case FileNormalizedNameInformation:
    case FileNameInformation: {
      PFILE_NAME_INFORMATION nameInfo;
      if (!PrepareOutputHelper(RequestContext->Irp, &nameInfo,
                               FIELD_OFFSET(FILE_NAME_INFORMATION, FileName),
                               /*SetInformationOnFailure=*/FALSE)) {
        status = STATUS_BUFFER_TOO_SMALL;
        __leave;
      }

      if (!fcbLocked) {
        DokanFCBLockRO(fcb);
        fcbLocked = TRUE;
      }
      status = FillNameInformation(RequestContext, fcb, nameInfo);
      __leave;
    } break;
    case FilePositionInformation: {
      PFILE_POSITION_INFORMATION posInfo;
      if (!PREPARE_OUTPUT(RequestContext->Irp, posInfo,
                          /*SetInformationOnFailure=*/FALSE)) {
        status = STATUS_INFO_LENGTH_MISMATCH;
        __leave;
      }

      if (fileObject->CurrentByteOffset.QuadPart < 0) {
        status = STATUS_INVALID_PARAMETER;
        __leave;
      }

      // set the current file offset
      posInfo->CurrentByteOffset = fileObject->CurrentByteOffset;
      status = STATUS_SUCCESS;
      __leave;
    } break;
    case FileStreamInformation:
      if (!RequestContext->Dcb->UseAltStream) {
        DOKAN_LOG_FINE_IRP(RequestContext, "Alternate stream disabled");
        status = STATUS_INVALID_PARAMETER;
        __leave;
      }
      break;
    case FileNetworkPhysicalNameInformation: {
#if DOKAN_ENABLE_NETWORK_FS
      if (!fcbLocked) {
        DokanFCBLockRO(fcb);
        fcbLocked = TRUE;
      }
      status = DokanQueryNetworkPhysicalName(RequestContext, fcb);
#else
      status = STATUS_INVALID_PARAMETER;
#endif  // DOKAN_ENABLE_NETWORK_FS
      __leave;
    }
    default:
      DOKAN_LOG_FINE_IRP(RequestContext, "Unsupported FileInfoClass %x", infoClass);
    }

    // If the request is not handled by the switch case we send it to userland.
    eventLength = sizeof(EVENT_CONTEXT);
    eventContext = AllocateEventContext(RequestContext, eventLength, ccb);

    if (eventContext == NULL) {
      status = STATUS_INSUFFICIENT_RESOURCES;
      __leave;
    }

    eventContext->Context = ccb->UserContext;
    eventContext->Operation.File.FileInformationClass = infoClass;

    // bytes length which is able to be returned
    eventContext->Operation.File.BufferLength =
        RequestContext->IrpSp->Parameters.QueryFile.Length;

    // Snapshot SizeEpoch before queuing to user mode so a delayed reply for a
    // size-publishing class cannot overwrite newer writes, truncations, or
    // overwrite creates at completion.
    if (DokanGetMinQueryReplyLength(infoClass) > 0) {
      RequestContext->QuerySizeEpoch = DokanReadFcbSizeEpoch(fcb);
    }

    // register this IRP to pending IRP list
    status = DokanRegisterPendingIrp(RequestContext, eventContext);

  } __finally {
    if (fcbLocked)
      DokanFCBUnlock(fcb);
  }

  return status;
}

static VOID DokanPublishQueryFileSizes(__in PREQUEST_CONTEXT RequestContext,
                                       __inout PDokanFCB Fcb,
                                       __in LONGLONG AllocationSize,
                                       __in LONGLONG FileSize) {
  FSRTL_ADVANCED_FCB_HEADER *header = &Fcb->AdvancedFCBHeader;
  ASSERT(RequestContext->IrpSp->FileObject->FsContext == header);
  if (AllocationSize < 0 || FileSize < 0) {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Skipping negative query sizes AllocationSize: %lld, EndOfFile: %lld",
        AllocationSize, FileSize);
    return;
  }

  const LONG64 dispatchEpoch = RequestContext->QuerySizeEpoch;
  BOOLEAN published = FALSE;
  LONG64 currentEpoch = 0;
  KIRQL oldIrql;
  KeAcquireSpinLock(&Fcb->SizeLock, &oldIrql);
  currentEpoch = Fcb->SizeEpoch;
  if (currentEpoch == dispatchEpoch) {
    // Advance SizeEpoch when a query actually changes cached sizes so an older
    // in-flight query that snapshotted the same epoch cannot roll back a size
    // published ahead of a delayed extending-write reply (whose completion then
    // takes the covered-write fast path without bumping SizeEpoch). Among
    // overlapping queries, the first size-changing reply wins; any fresher
    // external backing-store change waits for the next non-overlapping query.
    const BOOLEAN changed =
        (BOOLEAN)(header->AllocationSize.QuadPart != AllocationSize ||
                  header->FileSize.QuadPart != FileSize);
    InterlockedExchange64(&header->AllocationSize.QuadPart, AllocationSize);
    InterlockedExchange64(&header->FileSize.QuadPart, FileSize);
    if (changed) {
      DokanBumpFcbSizeEpochLocked(Fcb);
    }
    published = TRUE;
  }
  KeReleaseSpinLock(&Fcb->SizeLock, oldIrql);

  if (published) {
    DOKAN_LOG_FINE_IRP(RequestContext, "AllocationSize: %lld, EndOfFile: %lld",
                       AllocationSize, FileSize);
  } else {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Skipping stale query sizes (dispatchEpoch=%lld currentEpoch=%lld)",
        dispatchEpoch, currentEpoch);
  }
}

static VOID DokanCompleteFileAllInformation(
    __in PREQUEST_CONTEXT RequestContext, __in PDokanFCB Fcb,
    _In_reads_bytes_(ReplyLength) const UCHAR *ReplyPayload,
    __in ULONG ReplyLength, __inout PFILE_ALL_INFORMATION AllInfo) {
  // Ensure every byte in [0, NameInformation.FileName) belongs to a copied,
  // kernel-written, or I/O-manager-prefilled sub-structure so skipping
  // RtlZeroMemory cannot expose uninitialized inter-member pool padding.
  _Static_assert(
      sizeof(FILE_BASIC_INFORMATION) + sizeof(FILE_STANDARD_INFORMATION) +
              sizeof(FILE_INTERNAL_INFORMATION) + sizeof(FILE_EA_INFORMATION) +
              sizeof(FILE_ACCESS_INFORMATION) +
              sizeof(FILE_POSITION_INFORMATION) +
              sizeof(FILE_MODE_INFORMATION) +
              sizeof(FILE_ALIGNMENT_INFORMATION) +
              (size_t)FIELD_OFFSET(FILE_NAME_INFORMATION, FileName) ==
          (size_t)FIELD_OFFSET(FILE_ALL_INFORMATION, NameInformation.FileName),
      "FILE_ALL_INFORMATION must have no inter-member padding before "
      "NameInformation.FileName");
  const ULONG headerBytes =
      (ULONG)FIELD_OFFSET(FILE_ALL_INFORMATION, NameInformation.FileName);
  if (ReplyLength < headerBytes) {
    RequestContext->Irp->IoStatus.Information = 0;
    RequestContext->Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
    return;
  }

  // Copy only the four FSD-owned sub-structures so the I/O-manager-prefilled
  // AccessInformation, ModeInformation, and AlignmentInformation remain intact,
  // and never copy PositionInformation from user mode.
  RtlCopyMemory(
      &AllInfo->BasicInformation,
      ReplyPayload + FIELD_OFFSET(FILE_ALL_INFORMATION, BasicInformation),
      sizeof(AllInfo->BasicInformation));
  RtlCopyMemory(
      &AllInfo->StandardInformation,
      ReplyPayload + FIELD_OFFSET(FILE_ALL_INFORMATION, StandardInformation),
      sizeof(AllInfo->StandardInformation));
  RtlCopyMemory(
      &AllInfo->InternalInformation,
      ReplyPayload + FIELD_OFFSET(FILE_ALL_INFORMATION, InternalInformation),
      sizeof(AllInfo->InternalInformation));
  RtlCopyMemory(
      &AllInfo->EaInformation,
      ReplyPayload + FIELD_OFFSET(FILE_ALL_INFORMATION, EaInformation),
      sizeof(AllInfo->EaInformation));

  AllInfo->PositionInformation.CurrentByteOffset =
      RequestContext->IrpSp->FileObject->CurrentByteOffset;
  AllInfo->StandardInformation.DeletePending =
      (BOOLEAN)DokanFCBIsPendingDeletion(Fcb);

  const LONGLONG allocationSize =
      AllInfo->StandardInformation.AllocationSize.QuadPart;
  const LONGLONG fileSize = AllInfo->StandardInformation.EndOfFile.QuadPart;

  RequestContext->Irp->IoStatus.Information = headerBytes;
  DokanFCBLockRO(Fcb);
  RequestContext->Irp->IoStatus.Status =
      FillNameInformation(RequestContext, Fcb, &AllInfo->NameInformation);
  DokanFCBUnlock(Fcb);

  DokanPublishQueryFileSizes(RequestContext, Fcb, allocationSize, fileSize);
}

VOID DokanCompleteQueryInformation(__in PREQUEST_CONTEXT RequestContext,
                                   __in PEVENT_INFORMATION EventInfo) {
  DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p",
                     RequestContext->IrpSp->FileObject);

  PDokanCCB ccb = (PDokanCCB)RequestContext->IrpSp->FileObject->FsContext2;
  ASSERT(ccb != NULL);
  if (ccb == NULL || ccb->Fcb == NULL) {
    RequestContext->Irp->IoStatus.Information = 0;
    RequestContext->Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
    return;
  }

  ccb->UserContext = EventInfo->Context;
  PDokanFCB fcb = ccb->Fcb;

  PVOID buffer = RequestContext->Irp->AssociatedIrp.SystemBuffer;
  const ULONG bufferLen = RequestContext->IrpSp->Parameters.QueryFile.Length;
  const FILE_INFORMATION_CLASS infoClass =
      RequestContext->IrpSp->Parameters.QueryFile.FileInformationClass;

  // Buffer is not specified or smaller than the returned payload.
  if (bufferLen == 0 || buffer == NULL || bufferLen < EventInfo->BufferLength) {
    RequestContext->Irp->IoStatus.Information = 0;
    RequestContext->Irp->IoStatus.Status = STATUS_INSUFFICIENT_RESOURCES;
    return;
  }

  if (NT_SUCCESS(EventInfo->Status)) {
    const ULONG minReplyLen = DokanGetMinQueryReplyLength(infoClass);
    if (bufferLen < minReplyLen || EventInfo->BufferLength < minReplyLen) {
      DOKAN_LOG_FINE_IRP(
          RequestContext,
          "Short QueryInformation reply InfoClass=%s BufferLen=%lu "
          "ReplyLen=%lu MinLen=%lu",
          DokanGetFileInformationClassStr(infoClass), bufferLen,
          EventInfo->BufferLength, minReplyLen);
      RequestContext->Irp->IoStatus.Information = 0;
      RequestContext->Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
      return;
    }
  }

  const UCHAR *replyPayload =
      (const UCHAR *)EventInfo + FIELD_OFFSET(EVENT_INFORMATION, Buffer);

  if (infoClass == FileAllInformation) {
    if (!NT_SUCCESS(EventInfo->Status)) {
      RequestContext->Irp->IoStatus.Information = 0;
      RequestContext->Irp->IoStatus.Status = EventInfo->Status;
      return;
    }
    DokanCompleteFileAllInformation(RequestContext, fcb, replyPayload,
                                    EventInfo->BufferLength,
                                    (PFILE_ALL_INFORMATION)buffer);
    return;
  }

  RtlZeroMemory(buffer, bufferLen);
  if (EventInfo->BufferLength > 0) {
    RtlCopyMemory(buffer, replyPayload, EventInfo->BufferLength);
  }
  RequestContext->Irp->IoStatus.Information = EventInfo->BufferLength;
  RequestContext->Irp->IoStatus.Status = EventInfo->Status;

  if (!NT_SUCCESS(EventInfo->Status)) {
    return;
  }

  if (infoClass == FileStandardInformation) {
    PFILE_STANDARD_INFORMATION standardInfo =
        (PFILE_STANDARD_INFORMATION)buffer;
    standardInfo->DeletePending = (BOOLEAN)DokanFCBIsPendingDeletion(fcb);
    DokanPublishQueryFileSizes(RequestContext, fcb,
                               standardInfo->AllocationSize.QuadPart,
                               standardInfo->EndOfFile.QuadPart);
  } else if (infoClass == FileNetworkOpenInformation) {
    PFILE_NETWORK_OPEN_INFORMATION networkInfo =
        (PFILE_NETWORK_OPEN_INFORMATION)buffer;
    DokanPublishQueryFileSizes(RequestContext, fcb,
                               networkInfo->AllocationSize.QuadPart,
                               networkInfo->EndOfFile.QuadPart);
  }
}

// Centralizes cache flush, paging-I/O drain fence, and optional cache purge /
// cache-map teardown for an FCB. Callers must not hold Vcb->Resource,
// PagingIoResource, or MainResource shared (recursive exclusive is allowed).
// Holds MainResource RW across DataSectionObject flush/purge/uninit (paging
// I/O paths take no MainResource; cancel and batch-completion loops drain
// paging I/O first and defer CREATE/CLEANUP cancel off-thread). Saturating all
// pull threads waiting on MainResource (or Vcb->Resource RW held by a blocked
// rename completion, e.g. SingleThread) stalls a flush until IrpTimeout.
VOID DokanFlushAndPurgeFcb(__in PREQUEST_CONTEXT RequestContext,
                           __in PDokanFCB Fcb, __in_opt PFILE_OBJECT FileObject,
                           __in_opt PLARGE_INTEGER FileOffset,
                           __in ULONG Length, __in BOOLEAN Purge,
                           __in BOOLEAN FlushImageSection) {
  ASSERT(FileObject == NULL || Purge);

  if (Fcb == NULL) {
    return;
  }

  ASSERT(ExIsResourceAcquiredExclusiveLite(Fcb->AdvancedFCBHeader.Resource) ||
         !ExIsResourceAcquiredSharedLite(Fcb->AdvancedFCBHeader.Resource));

  if (FlushImageSection &&
      Fcb->SectionObjectPointers.ImageSectionObject != NULL) {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "MmFlushImageSection FCB=%p, OpenCount=%lu, UncleanCount=%lu.", Fcb,
        Fcb->OpenCount, Fcb->UncleanCount);
    MmFlushImageSection(&Fcb->SectionObjectPointers, MmFlushForWrite);
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "MmFlushImageSection done FCB=%p, OpenCount=%lu, UncleanCount=%lu.",
        Fcb, Fcb->OpenCount, Fcb->UncleanCount);
  }

  if (Fcb->SectionObjectPointers.DataSectionObject != NULL) {
    DokanFCBLockRW(Fcb);
    if (!IsUnmountPendingVcb(RequestContext->Vcb)) {
      DOKAN_LOG_FINE_IRP(
          RequestContext,
          "CcFlushCache FCB=%p, OpenCount=%lu, UncleanCount=%lu.", Fcb,
          Fcb->OpenCount, Fcb->UncleanCount);
      CcFlushCache(&Fcb->SectionObjectPointers, FileOffset, Length, NULL);
    }

    if (Purge) {
      DokanPagingIoLockRW(Fcb);
      DokanPagingIoUnlock(Fcb);

      CcPurgeCacheSection(&Fcb->SectionObjectPointers, FileOffset, Length,
                          FALSE);
      if (FileObject != NULL) {
        DOKAN_LOG_FINE_IRP(RequestContext,
                           "CcUninitializeCacheMap FileObject=%p", FileObject);
        CcUninitializeCacheMap(FileObject, NULL, NULL);
      }
    }
    DokanFCBUnlock(Fcb);
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "CcFlushCache done FCB=%p, OpenCount=%lu, UncleanCount=%lu.", Fcb,
        Fcb->OpenCount, Fcb->UncleanCount);
  }
}

// Checked cache flush, paging-I/O drain fence, and cache purge. Always
// propagates unmount and CcFlushCache writeback errors; when RequirePurge is
// TRUE, also maps CcPurgeCacheSection returning FALSE to
// STATUS_USER_MAPPED_FILE. Callers must hold Fcb->MainResource exclusively and
// must not hold Vcb->Resource or Fcb->PagingIoResource.
static NTSTATUS DokanFlushAndPurgeFcbLocked(
    __in PREQUEST_CONTEXT RequestContext, __in PDokanFCB Fcb,
    __in BOOLEAN RequirePurge) {
  if (Fcb == NULL || Fcb->SectionObjectPointers.DataSectionObject == NULL) {
    return STATUS_SUCCESS;
  }

  ASSERT(ExIsResourceAcquiredExclusiveLite(Fcb->AdvancedFCBHeader.Resource));

  if (IsUnmountPendingVcb(RequestContext->Vcb)) {
    return STATUS_NO_SUCH_DEVICE;
  }

  IO_STATUS_BLOCK ioStatus;
  RtlZeroMemory(&ioStatus, sizeof(ioStatus));
  ioStatus.Status = STATUS_SUCCESS;

  DOKAN_LOG_FINE_IRP(
      RequestContext,
      "CcFlushCache (checked) FCB=%p, OpenCount=%lu, UncleanCount=%lu.", Fcb,
      Fcb->OpenCount, Fcb->UncleanCount);
  CcFlushCache(&Fcb->SectionObjectPointers, /*FileOffset=*/NULL, /*Length=*/0,
               &ioStatus);
  if (!NT_SUCCESS(ioStatus.Status)) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "CcFlushCache failed FCB=%p Status=0x%08x %s", Fcb,
                       ioStatus.Status, DokanGetNTSTATUSStr(ioStatus.Status));
    return ioStatus.Status;
  }

  DokanPagingIoLockRW(Fcb);
  DokanPagingIoUnlock(Fcb);

  if (Fcb->SectionObjectPointers.DataSectionObject != NULL &&
      !CcPurgeCacheSection(&Fcb->SectionObjectPointers, /*FileOffset=*/NULL,
                           /*Length=*/0, /*UninitializeCacheMaps=*/FALSE)) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "CcPurgeCacheSection failed FCB=%p RequirePurge=%u", Fcb,
                       (unsigned)RequirePurge);
    if (RequirePurge) {
      return STATUS_USER_MAPPED_FILE;
    }
  }

  DOKAN_LOG_FINE_IRP(RequestContext,
                     "CcFlushCache+Purge (checked) done FCB=%p, OpenCount=%lu, "
                     "UncleanCount=%lu.",
                     Fcb, Fcb->OpenCount, Fcb->UncleanCount);
  return STATUS_SUCCESS;
}

// Checked cache flush, paging-I/O drain fence, and cache purge for callers
// (such as destructive IRP_MJ_CREATE and truncating SetInformation) that must
// propagate writeback or purge failures instead of discarding dirty data or
// proceeding with stale pages. Callers must hold Fcb->MainResource exclusively
// and must not hold Vcb->Resource or Fcb->PagingIoResource.
NTSTATUS DokanFlushAndPurgeFcbChecked(__in PREQUEST_CONTEXT RequestContext,
                                      __in PDokanFCB Fcb) {
  return DokanFlushAndPurgeFcbLocked(RequestContext, Fcb,
                                     /*RequirePurge=*/TRUE);
}

#define DOKAN_INLINE_FLUSH_FCB_COUNT 16

static BOOLEAN IsCachedDescendantFcb(__in PREQUEST_CONTEXT RequestContext,
                                     __in PDokanFCB FcbRelatedTo,
                                     __in PDokanFCB Fcb) {
  if (DokanFCBFlagsIsSet(Fcb, DOKAN_FILE_DIRECTORY)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "FCB=%p is directory so skip it.", Fcb);
    return FALSE;
  }

  if (Fcb->SectionObjectPointers.DataSectionObject == NULL &&
      Fcb->SectionObjectPointers.ImageSectionObject == NULL) {
    return FALSE;
  }

  DOKAN_LOG_FINE_IRP(RequestContext, "Check \"%wZ\" if is related to \"%wZ\"",
                     &Fcb->FileName, &FcbRelatedTo->FileName);

  if (Fcb->FileName.Buffer == NULL || FcbRelatedTo->FileName.Buffer == NULL ||
      FcbRelatedTo->FileName.Length == 0 ||
      (Fcb->FileName.Length % sizeof(WCHAR)) != 0 ||
      (FcbRelatedTo->FileName.Length % sizeof(WCHAR)) != 0 ||
      Fcb->FileName.Length <= FcbRelatedTo->FileName.Length) {
    return FALSE;
  }

  const size_t pathChars = Fcb->FileName.Length / sizeof(WCHAR);
  const size_t prefixChars = FcbRelatedTo->FileName.Length / sizeof(WCHAR);
  const BOOLEAN hasComponentBoundary = (BOOLEAN)DokanCoreHasUncBoundary(
      (const uint16_t *)Fcb->FileName.Buffer, pathChars,
      (const uint16_t *)FcbRelatedTo->FileName.Buffer, prefixChars);
  // Preserve flushing named data streams attached directly to the directory
  // (e.g. \Dir:stream) when alternate streams are enabled, while still
  // excluding lexical siblings such as \Dir2\file.dat.
  const BOOLEAN isDirectoryStream =
      (BOOLEAN)(RequestContext->Dcb->UseAltStream &&
                Fcb->FileName.Buffer[prefixChars] == L':');
  if (!hasComponentBoundary && !isDirectoryStream) {
    return FALSE;
  }

  const BOOLEAN caseInsensitive = (BOOLEAN)((RequestContext->Dcb->MountOptions &
                                             DOKAN_EVENT_CASE_SENSITIVE) == 0);
  return RtlPrefixUnicodeString(&FcbRelatedTo->FileName, &Fcb->FileName,
                                caseInsensitive);
}

static BOOLEAN EnsureFcbArrayCapacity(__in PREQUEST_CONTEXT RequestContext,
                                      __inout PDokanFCB **Fcbs,
                                      __in PDokanFCB *StackFcbs,
                                      __in ULONG Count,
                                      __inout PULONG Capacity) {
  if (Count < *Capacity) {
    return TRUE;
  }
  if (*Capacity > MAXULONG / 2 / sizeof(PDokanFCB)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "FlushAllCachedFcb capacity overflow.");
    return FALSE;
  }

  ULONG newCapacity = (*Capacity) * 2;
  PDokanFCB *newArray = DokanAllocZero(newCapacity * sizeof(PDokanFCB));
  if (newArray == NULL) {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "FlushAllCachedFcb failed to grow FCB list to %lu entries.",
        newCapacity);
    return FALSE;
  }

  RtlCopyMemory(newArray, *Fcbs, Count * sizeof(PDokanFCB));
  if (*Fcbs != StackFcbs) {
    DokanFree(*Fcbs);
  }
  *Fcbs = newArray;
  *Capacity = newCapacity;
  return TRUE;
}

VOID FlushAllCachedFcb(__in PREQUEST_CONTEXT RequestContext,
                       __in PDokanFCB FcbRelatedTo,
                       __in_opt PFILE_OBJECT FileObject) {
  if (FcbRelatedTo == NULL) {
    return;
  }

  if (!DokanFCBFlagsIsSet(FcbRelatedTo, DOKAN_FILE_DIRECTORY)) {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "FlushAllCachedFcb file passed in. Flush only: FCB=%p FileObject=%p.",
        FcbRelatedTo, FileObject);
    DokanFlushAndPurgeFcb(RequestContext, FcbRelatedTo, FileObject,
                          /*FileOffset=*/NULL, /*Length=*/0, /*Purge=*/TRUE,
                          /*FlushImageSection=*/TRUE);
    return;
  }

  PDokanVCB vcb = FcbRelatedTo->Vcb;
  PDokanFCB stackFcbs[DOKAN_INLINE_FLUSH_FCB_COUNT];
  PDokanFCB *fcbs = stackFcbs;
  ULONG capacity = DOKAN_INLINE_FLUSH_FCB_COUNT;
  ULONG count = 0;

  // Pin matching cached descendant FCBs under a shared VCB lock, then release
  // Vcb->Resource BEFORE calling Cc/Mm flush and purge routines so we never
  // invert the FastFAT / WDK lock order (Vcb->Resource vs Cc/Mm and FCB locks,
  // or recursive IRP_MJ_CLOSE -> DokanFreeFCB acquiring Vcb->Resource RW).
  DokanVCBLockRO(vcb);

  PVOID restartKey = NULL;
  for (PDokanFCB *fcbInTable =
           (PDokanFCB *)RtlEnumerateGenericTableWithoutSplayingAvl(
               &vcb->FcbTable, &restartKey);
       fcbInTable != NULL;
       fcbInTable = (PDokanFCB *)RtlEnumerateGenericTableWithoutSplayingAvl(
           &vcb->FcbTable, &restartKey)) {
    PDokanFCB fcb = *fcbInTable;
    if (!IsCachedDescendantFcb(RequestContext, FcbRelatedTo, fcb)) {
      continue;
    }
    // Grow storage BEFORE pinning so an OOM break never leaves an unstored pin
    // that would need DokanUnpinFcb while Vcb->Resource is still held.
    // Pre-rename descendant flushing is best-effort (as CcPurgeCacheSection
    // failures already are), so breaking on OOM flushes all pinned entries so
    // far without failing the rename.
    if (!EnsureFcbArrayCapacity(RequestContext, &fcbs, stackFcbs, count,
                                &capacity)) {
      break;
    }
    if (!DokanTryPinFcb(fcb)) {
      continue;
    }
    fcbs[count++] = fcb;
  }

  DokanVCBUnlock(vcb);

  for (ULONG i = 0; i < count; ++i) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Flush pinned FCB=%p if it is possible.",
                       fcbs[i]);
    DokanFlushAndPurgeFcb(RequestContext, fcbs[i], /*FileObject=*/NULL,
                          /*FileOffset=*/NULL, /*Length=*/0, /*Purge=*/TRUE,
                          /*FlushImageSection=*/TRUE);
    DokanUnpinFcb(vcb, fcbs[i]);
  }

  if (fcbs != stackFcbs) {
    DokanFree(fcbs);
  }

  DOKAN_LOG_FINE_IRP(RequestContext, "Finished");
}

// Inline stack buffer size (in UTF-16 code units) for snapshotting the target
// parent directory FCB path before releasing targetFcb's lock.
#define DOKAN_INLINE_RENAME_PARENT_CHARS 128

typedef struct _DOKAN_RENAME_PLAN {
  BOOLEAN IsSimpleRename;
  BOOLEAN InsertSeparator;
  size_t SourcePrefixBytes;
  size_t LeafOffsetBytes;
  size_t LeafBytes;
  size_t DestBytes;
  uint32_t EventLength;
} DOKAN_RENAME_PLAN, *PDOKAN_RENAME_PLAN;

static ULONG DokanReadRenameExFlags(
    __in const FILE_RENAME_INFORMATION *RenameInfo) {
  // FILE_RENAME_INFORMATION exposes the Flags union member only when
  // NTDDI_VERSION >= NTDDI_WIN10_RS1; it occupies bytes [0, sizeof(ULONG))
  // ahead of RootDirectory across all target architectures.
  _Static_assert(
      FIELD_OFFSET(FILE_RENAME_INFORMATION, ReplaceIfExists) == 0,
      "FILE_RENAME_INFORMATION.ReplaceIfExists must start at offset 0");
  _Static_assert(
      FIELD_OFFSET(FILE_RENAME_INFORMATION, RootDirectory) >=
          (LONG)sizeof(ULONG),
      "FILE_RENAME_INFORMATION.RootDirectory must follow ULONG Flags");
  ULONG flags = 0;
  RtlCopyMemory(&flags, RenameInfo, sizeof(flags));
  return flags;
}

static VOID PopulateRenameFlags(__in FILE_INFORMATION_CLASS InfoClass,
                                __in const FILE_RENAME_INFORMATION *RenameInfo,
                                __inout PDOKAN_RENAME_INFORMATION
                                    RenameContext) {
  if (InfoClass == FileRenameInformationEx) {
    RenameContext->Flags = DokanReadRenameExFlags(RenameInfo);
  } else {
    RenameContext->ReplaceIfExists = RenameInfo->ReplaceIfExists;
  }
}

static NTSTATUS DokanValidateRenameInput(__in PREQUEST_CONTEXT RequestContext,
                                         __in FILE_INFORMATION_CLASS
                                             InfoClass) {
  const FILE_RENAME_INFORMATION *renameInfo =
      (const FILE_RENAME_INFORMATION *)
          RequestContext->Irp->AssociatedIrp.SystemBuffer;
  if (renameInfo == NULL) {
    return STATUS_INVALID_PARAMETER;
  }

  ULONG inputLength = RequestContext->IrpSp->Parameters.SetFile.Length;
  const ULONG headerBytes =
      (ULONG)FIELD_OFFSET(FILE_RENAME_INFORMATION, FileName);
  if (inputLength < headerBytes) {
    return STATUS_INFO_LENGTH_MISMATCH;
  }

  ULONG maxFileNameBytes = inputLength - headerBytes;
  if (renameInfo->FileNameLength == 0 ||
      (renameInfo->FileNameLength % sizeof(WCHAR)) != 0 ||
      renameInfo->FileNameLength > maxFileNameBytes) {
    return STATUS_INVALID_PARAMETER;
  }

  if (InfoClass == FileRenameInformationEx) {
    ULONG flags = DokanReadRenameExFlags(renameInfo);
    NTSTATUS flagStatus =
        (NTSTATUS)DokanCoreValidateRenameExFlags((uint32_t)flags);
    if (!NT_SUCCESS(flagStatus)) {
      DOKAN_LOG_FINE_IRP(RequestContext,
                         "Unsupported FileRenameInformationEx Flags=0x%lx",
                         flags);
      return flagStatus;
    }
  }

  return STATUS_SUCCESS;
}

static BOOLEAN DokanIsTargetFileObjectOnVolume(
    __in PREQUEST_CONTEXT RequestContext, __in PFILE_OBJECT TargetFileObject) {
  PDokanVCB vcb = RequestContext->Vcb;
  if (vcb == NULL || TargetFileObject == NULL) {
    return FALSE;
  }
  // Network mounts address the named volume device (Vcb->DeviceObject) with
  // Vpb == NULL; disk mounts address the underlying storage device bound to
  // this volume's VPB (TargetFileObject->Vpb == vcb->Vpb).
  if (TargetFileObject->DeviceObject == vcb->DeviceObject) {
    return TRUE;
  }
  if (vcb->Vpb != NULL && TargetFileObject->Vpb == vcb->Vpb &&
      (TargetFileObject->DeviceObject == RequestContext->Dcb->DeviceObject ||
       TargetFileObject->DeviceObject == vcb->TargetDeviceObject ||
       TargetFileObject->DeviceObject == vcb->Vpb->RealDevice)) {
    return TRUE;
  }
  return FALSE;
}

static NTSTATUS DokanResolveRenameTargetFcb(
    __in PREQUEST_CONTEXT RequestContext, __in PFILE_OBJECT TargetFileObject,
    __out PDokanFCB *OutTargetFcb) {
  *OutTargetFcb = NULL;
  if (!DokanIsTargetFileObjectOnVolume(RequestContext, TargetFileObject)) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Rename target FileObject=%p is not on this volume",
                       TargetFileObject);
    return STATUS_NOT_SAME_DEVICE;
  }
  if (TargetFileObject->FsContext2 == NULL ||
      GetIdentifierType(TargetFileObject->FsContext2) != CCB) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Rename target FileObject=%p lacks valid CCB",
                       TargetFileObject);
    return STATUS_INVALID_PARAMETER;
  }
  PDokanCCB targetCcb = (PDokanCCB)TargetFileObject->FsContext2;
  if (!DokanCheckCCB(RequestContext, targetCcb) || targetCcb->Fcb == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  *OutTargetFcb = targetCcb->Fcb;
  return STATUS_SUCCESS;
}

// Copies TargetFcb->FileName into StackBuf (or a pool allocation returned via
// *OutHeapBuf for long paths) under TargetFcb's shared lock and unlocks
// TargetFcb before returning so callers never hold two FCB locks at once.
static NTSTATUS DokanSnapshotFcbFileName(
    __in PDokanFCB TargetFcb,
    _Pre_maybenull_ _Pre_writable_byte_size_(StackBufBytes) PWCH StackBuf,
    __in USHORT StackBufBytes, __out PUNICODE_STRING OutName,
    _Outptr_result_maybenull_ PWCH *OutHeapBuf) {
  OutName->Buffer = NULL;
  OutName->Length = 0;
  OutName->MaximumLength = 0;
  *OutHeapBuf = NULL;

  DokanFCBLockRO(TargetFcb);
  USHORT len = TargetFcb->FileName.Length;
  PWCH src = TargetFcb->FileName.Buffer;
  if (src == NULL || len == 0 || (len % sizeof(WCHAR)) != 0) {
    DokanFCBUnlock(TargetFcb);
    return STATUS_INVALID_PARAMETER;
  }

  PWCH dst = StackBuf;
  if (StackBuf == NULL || len > StackBufBytes) {
    dst = (PWCH)DokanAlloc(len);
    if (dst == NULL) {
      DokanFCBUnlock(TargetFcb);
      return STATUS_INSUFFICIENT_RESOURCES;
    }
    *OutHeapBuf = dst;
  }
  RtlCopyMemory(dst, src, len);
  DokanFCBUnlock(TargetFcb);

  *OutName = DokanWrapUnicodeString(dst, len);
  return STATUS_SUCCESS;
}

static BOOLEAN DokanIsVolumeRootFcb(__in PDokanFCB Fcb) {
  DokanFCBLockRO(Fcb);
  BOOLEAN isRoot = (BOOLEAN)DokanCoreIsVolumeRootPath(
      (const uint16_t *)Fcb->FileName.Buffer, Fcb->FileName.Length);
  DokanFCBUnlock(Fcb);
  return isRoot;
}

// Validates rename input and targetFileObject, rejects volume-root directory
// sources and directories with open descendants before flushing, flushes cached
// descendants with no locks held, and snapshots targetFcb->FileName (releasing
// targetFcb before returning so DokanDispatchSetInformation can acquire fcb
// without dual-FCB lock nesting).
static NTSTATUS DokanPrepareRenameDispatch(
    __in PREQUEST_CONTEXT RequestContext, __in PDokanFCB Fcb,
    _Pre_maybenull_ _Pre_writable_byte_size_(StackBufBytes) PWCH StackBuf,
    __in USHORT StackBufBytes, __out PFILE_OBJECT *OutTargetFileObject,
    __out PUNICODE_STRING OutTargetParentName,
    _Outptr_result_maybenull_ PWCH *OutTargetParentHeapBuf) {
  *OutTargetFileObject = NULL;
  OutTargetParentName->Buffer = NULL;
  OutTargetParentName->Length = 0;
  OutTargetParentName->MaximumLength = 0;
  *OutTargetParentHeapBuf = NULL;

  NTSTATUS status = DokanValidateRenameInput(
      RequestContext,
      RequestContext->IrpSp->Parameters.SetFile.FileInformationClass);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  PFILE_OBJECT targetFileObject =
      RequestContext->IrpSp->Parameters.SetFile.FileObject;
  PDokanFCB targetFcb = NULL;
  if (targetFileObject != NULL) {
    status = DokanResolveRenameTargetFcb(RequestContext, targetFileObject,
                                         &targetFcb);
    if (!NT_SUCCESS(status)) {
      return status;
    }
  }

  // Reject volume-root directory sources before flushing so a caller holding
  // DELETE on "\" does not flush/purge every cached FCB in Vcb->FcbTable only
  // to fail with STATUS_ACCESS_DENIED. Gate on DOKAN_FILE_DIRECTORY to avoid
  // an extra lock on regular-file renames; DokanPlanRenameEvent still enforces
  // the check unconditionally under Fcb's shared lock.
  if (DokanFCBFlagsIsSet(Fcb, DOKAN_FILE_DIRECTORY) &&
      DokanIsVolumeRootFcb(Fcb)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Rejecting rename of volume root");
    return STATUS_ACCESS_DENIED;
  }

  // Reject directory renames while any descendant has an open handle or
  // admitted in-flight create ([MS-FSA] 2.1.5.15.12), after input validation
  // and the volume-root check, and before flushing, with no FCB lock held.
  if (DokanFCBFlagsIsSet(Fcb, DOKAN_FILE_DIRECTORY) &&
      DokanHasOpenDescendantFcb(RequestContext->Vcb, Fcb)) {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Rejecting directory rename for FCB=%p: open descendant exists", Fcb);
    return STATUS_ACCESS_DENIED;
  }

  if (targetFileObject != NULL && targetFcb != NULL && targetFcb != Fcb) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "FileObject Specified so perform flush %p \"%wZ\"",
                       targetFileObject, &(targetFileObject->FileName));
    FlushAllCachedFcb(RequestContext, targetFcb, targetFileObject);
  }
  FlushAllCachedFcb(RequestContext, Fcb, RequestContext->IrpSp->FileObject);

  if (targetFcb != NULL) {
    status =
        DokanSnapshotFcbFileName(targetFcb, StackBuf, StackBufBytes,
                                 OutTargetParentName, OutTargetParentHeapBuf);
    if (!NT_SUCCESS(status)) {
      return status;
    }
  }

  *OutTargetFileObject = targetFileObject;
  return STATUS_SUCCESS;
}

static NTSTATUS DokanPlanSimpleRenameTarget(
    __in PREQUEST_CONTEXT RequestContext, __in PDokanFCB Fcb,
    __in BOOLEAN IsSourceNamedStream, __out PDOKAN_RENAME_PLAN OutPlan) {
  const FILE_RENAME_INFORMATION *renameInfo =
      (const FILE_RENAME_INFORMATION *)
          RequestContext->Irp->AssociatedIrp.SystemBuffer;
  if (IsSourceNamedStream && renameInfo->FileName[0] != L':') {
    return STATUS_INVALID_PARAMETER;
  }
  if (!RequestContext->Dcb->UseAltStream && renameInfo->FileName[0] == L':') {
    return STATUS_INVALID_PARAMETER;
  }
  BOOLEAN isDirectory =
      (BOOLEAN)(DokanFCBFlagsIsSet(Fcb, DOKAN_FILE_DIRECTORY) != 0);
  if (!DokanCorePlanSimpleRename(
          (const uint16_t *)Fcb->FileName.Buffer, Fcb->FileName.Length,
          (const uint16_t *)renameInfo->FileName, renameInfo->FileNameLength,
          RequestContext->Dcb->UseAltStream != 0, isDirectory != FALSE,
          &OutPlan->SourcePrefixBytes, &OutPlan->LeafBytes,
          &OutPlan->DestBytes)) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Rejected invalid simple rename target (Length=%lu)",
                       renameInfo->FileNameLength);
    return IsSourceNamedStream ? STATUS_INVALID_PARAMETER
                               : STATUS_OBJECT_NAME_INVALID;
  }
  OutPlan->IsSimpleRename = TRUE;
  return STATUS_SUCCESS;
}

static NTSTATUS DokanPlanQualifiedRenameTarget(
    __in PREQUEST_CONTEXT RequestContext, __in PFILE_OBJECT TargetFileObject,
    __in_opt const UNICODE_STRING *TargetParentName,
    __in BOOLEAN IsSourceNamedStream, __out PDOKAN_RENAME_PLAN OutPlan) {
  // Qualified and RootDirectory-relative targets cannot rename a named
  // stream handle ([MS-FSA 2.1.5.15.12] requires a bare ":<stream>" target).
  if (IsSourceNamedStream) {
    return STATUS_INVALID_PARAMETER;
  }
  bool insertSep = false;
  if (TargetParentName == NULL || TargetFileObject->FileName.Buffer == NULL ||
      TargetFileObject->FileName.Length == 0 ||
      !DokanCorePlanTargetRename(
          (const uint16_t *)TargetParentName->Buffer, TargetParentName->Length,
          (const uint16_t *)TargetFileObject->FileName.Buffer,
          TargetFileObject->FileName.Length, &OutPlan->LeafOffsetBytes,
          &OutPlan->LeafBytes, &insertSep, &OutPlan->DestBytes)) {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Rejected invalid target rename path (Parent=%hu Target=%hu)",
        TargetParentName != NULL ? TargetParentName->Length : 0,
        TargetFileObject->FileName.Length);
    return STATUS_OBJECT_NAME_INVALID;
  }
  OutPlan->IsSimpleRename = FALSE;
  OutPlan->InsertSeparator = (BOOLEAN)insertSep;
  return STATUS_SUCCESS;
}

// Plans a single-pass rename destination and 8-byte-aligned EVENT_CONTEXT frame
// length while holding DokanFCBLockRO(Fcb).
static NTSTATUS DokanPlanRenameEvent(
    __in PREQUEST_CONTEXT RequestContext, __in PDokanFCB Fcb,
    __in_opt PFILE_OBJECT TargetFileObject,
    __in_opt const UNICODE_STRING *TargetParentName,
    __out PDOKAN_RENAME_PLAN OutPlan) {
  RtlZeroMemory(OutPlan, sizeof(*OutPlan));

  if (Fcb->FileName.Buffer == NULL || Fcb->FileName.Length == 0 ||
      (Fcb->FileName.Length % sizeof(WCHAR)) != 0) {
    return STATUS_INVALID_PARAMETER;
  }
  if (DokanCoreIsVolumeRootPath((const uint16_t *)Fcb->FileName.Buffer,
                                Fcb->FileName.Length)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Rejecting rename of volume root");
    return STATUS_ACCESS_DENIED;
  }

  BOOLEAN isSourceNamedStream =
      (BOOLEAN)(DokanSearchUnicodeStringChar(&Fcb->FileName, L':') != -1);
  NTSTATUS status;
  if (TargetFileObject == NULL) {
    status = DokanPlanSimpleRenameTarget(RequestContext, Fcb,
                                         isSourceNamedStream, OutPlan);
  } else {
    status = DokanPlanQualifiedRenameTarget(RequestContext, TargetFileObject,
                                            TargetParentName,
                                            isSourceNamedStream, OutPlan);
  }
  if (!NT_SUCCESS(status)) {
    return status;
  }

  if (OutPlan->DestBytes > MAXUSHORT - sizeof(WCHAR) ||
      !DokanCoreCalcRenameEventLength(
          (uint32_t)sizeof(EVENT_CONTEXT),
          (uint32_t)FIELD_OFFSET(DOKAN_RENAME_INFORMATION, FileName),
          (uint32_t)OutPlan->DestBytes, (uint32_t)EVENT_CONTEXT_MAX_SIZE,
          &OutPlan->EventLength)) {
    InterlockedIncrement64((LONG64 *)&RequestContext->Vcb->VolumeMetrics
                               .LargeIRPRegistrationCanceled);
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Rename destination exceeds EVENT_CONTEXT_MAX_SIZE "
                       "(DestBytes=%Iu)",
                       OutPlan->DestBytes);
    return STATUS_INVALID_PARAMETER;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS DokanValidateSetInfoEventLength(
    __in PREQUEST_CONTEXT RequestContext, __out PULONG OutEventLength) {
  *OutEventLength = 0;
  ULONG setFileLength = RequestContext->IrpSp->Parameters.SetFile.Length;
  if (setFileLength > 0 &&
      RequestContext->Irp->AssociatedIrp.SystemBuffer == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  // EVENT_CONTEXT_MAX_SIZE and sizeof(EVENT_CONTEXT) are both 8-byte aligned
  // (pinned in sys/abi_static_asserts.c), so 8-byte rounding in
  // AllocateEventContext cannot cross EVENT_CONTEXT_MAX_SIZE.
  if (setFileLength > EVENT_CONTEXT_MAX_SIZE - sizeof(EVENT_CONTEXT)) {
    InterlockedIncrement64((LONG64 *)&RequestContext->Vcb->VolumeMetrics
                               .LargeIRPRegistrationCanceled);
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "SetFile Length=%lu exceeds EVENT_CONTEXT_MAX_SIZE",
                       setFileLength);
    return STATUS_INVALID_PARAMETER;
  }
  *OutEventLength = sizeof(EVENT_CONTEXT) + setFileLength;
  return STATUS_SUCCESS;
}

// Pre-allocates the canonical destination filename buffer (trimming trailing
// :$DATA / ::$DATA when alternate streams are enabled so Vcb->FcbTable keys
// stay aligned with DokanComputeCreateLookupKey) and stages it in
// Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT] before oplock checks or
// pending registration. Eliminates post-commit rename OOM desync and reliance
// on user mode's echoed EVENT_INFORMATION.Buffer while keeping the outbound
// DOKAN_RENAME_INFORMATION.FileName untrimmed for user-mode callbacks.
static NTSTATUS DokanStagePendingRenameContext(
    __in PREQUEST_CONTEXT RequestContext,
    __in_bcount(DestBytes) const WCHAR *DestName, __in size_t DestBytes) {
  if (DestName == NULL || DestBytes == 0 ||
      DestBytes > MAXUSHORT - sizeof(WCHAR) ||
      (DestBytes % sizeof(WCHAR)) != 0) {
    return STATUS_INVALID_PARAMETER;
  }

  size_t canonicalLength = DestBytes;
  if (RequestContext->Dcb->UseAltStream) {
    canonicalLength =
        DokanCoreTrimDefaultDataStream((const uint16_t *)DestName, DestBytes);
  }
  if (canonicalLength == 0 || canonicalLength > DestBytes ||
      (canonicalLength % sizeof(WCHAR)) != 0) {
    return STATUS_INVALID_PARAMETER;
  }

  PDOKAN_PENDING_RENAME pendingRename =
      (PDOKAN_PENDING_RENAME)DokanAllocZero(sizeof(DOKAN_PENDING_RENAME));
  if (pendingRename == NULL) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  PWCH buffer = (PWCH)DokanAllocZero(canonicalLength + sizeof(WCHAR));
  if (buffer == NULL) {
    DokanFree(pendingRename);
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  RtlCopyMemory(buffer, DestName, canonicalLength);
  pendingRename->Buffer = buffer;
  pendingRename->Length = (USHORT)canonicalLength;

  NT_ASSERT(
      RequestContext->Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT] ==
      NULL);
  RequestContext->Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT] =
      pendingRename;
  return STATUS_SUCCESS;
}

// Populates DOKAN_RENAME_INFORMATION from a validated DOKAN_RENAME_PLAN and
// stages the pre-allocated canonical completion buffer on RequestContext->Irp.
// Caller must hold DokanFCBLockRO(Fcb).
static NTSTATUS PopulateRenameEventInformations(
    __in PREQUEST_CONTEXT RequestContext, __in PDokanFCB Fcb,
    __in PEVENT_CONTEXT EventContext, __in_opt PFILE_OBJECT TargetFileObject,
    __in_opt const UNICODE_STRING *TargetParentName,
    __in const DOKAN_RENAME_PLAN *Plan) {
  // Handle FileRenameInformation separately because FILE_RENAME_INFORMATION
  // contains a HANDLE field whose size differs between 32-bit and 64-bit.
  const FILE_RENAME_INFORMATION *renameInfo =
      (const FILE_RENAME_INFORMATION *)
          RequestContext->Irp->AssociatedIrp.SystemBuffer;
  PDOKAN_RENAME_INFORMATION renameContext =
      (PDOKAN_RENAME_INFORMATION)((PCHAR)EventContext +
                                  EventContext->Operation.SetFile.BufferOffset);

  PopulateRenameFlags(
      RequestContext->IrpSp->Parameters.SetFile.FileInformationClass,
      renameInfo, renameContext);

  PCHAR dest = (PCHAR)renameContext->FileName;
  if (Plan->IsSimpleRename) {
    RtlCopyMemory(dest, Fcb->FileName.Buffer, Plan->SourcePrefixBytes);
    RtlCopyMemory(dest + Plan->SourcePrefixBytes, renameInfo->FileName,
                  Plan->LeafBytes);
  } else {
    if (TargetFileObject == NULL || TargetParentName == NULL ||
        TargetParentName->Buffer == NULL ||
        TargetFileObject->FileName.Buffer == NULL) {
      return STATUS_INVALID_PARAMETER;
    }
    RtlCopyMemory(dest, TargetParentName->Buffer, TargetParentName->Length);
    size_t offset = TargetParentName->Length;
    if (Plan->InsertSeparator) {
      *(PWCHAR)(dest + offset) = L'\\';
      offset += sizeof(WCHAR);
    }
    RtlCopyMemory(
        dest + offset,
        (const CHAR *)TargetFileObject->FileName.Buffer + Plan->LeafOffsetBytes,
        Plan->LeafBytes);
  }

  *(PWCHAR)(dest + Plan->DestBytes) = L'\0';
  renameContext->FileNameLength = (ULONG)Plan->DestBytes;

  UNICODE_STRING destName =
      DokanWrapUnicodeString(renameContext->FileName, (USHORT)Plan->DestBytes);
  DOKAN_LOG_FINE_IRP(
      RequestContext,
      "Rename: \"%wZ\" => \"%wZ\", Fcb=%p, OpenCount=%lu, UncleanCount=%lu",
      &Fcb->FileName, &destName, Fcb, Fcb->OpenCount, Fcb->UncleanCount);
  // Stage last so no intervening call can unwind before the caller sets
  // renameContextStaged = TRUE.
  return DokanStagePendingRenameContext(RequestContext, (const WCHAR *)dest,
                                        Plan->DestBytes);
}

static NTSTATUS DokanReadDispositionRequest(
    __in PREQUEST_CONTEXT RequestContext, __out PBOOLEAN OutIsEx,
    __out uint32_t *OutRawFlags) {
  *OutIsEx = FALSE;
  *OutRawFlags = 0;

  const void *buffer = RequestContext->Irp->AssociatedIrp.SystemBuffer;
  if (buffer == NULL) {
    return STATUS_INVALID_PARAMETER;
  }

  const FILE_INFORMATION_CLASS infoClass =
      RequestContext->IrpSp->Parameters.SetFile.FileInformationClass;
  const BOOLEAN isEx = (BOOLEAN)(infoClass == FileDispositionInformationEx);
  ULONG minLen = (ULONG)sizeof(FILE_DISPOSITION_INFORMATION);
  if (isEx) {
    minLen = (ULONG)sizeof(FILE_DISPOSITION_INFORMATION_EX);
  }
  if (RequestContext->IrpSp->Parameters.SetFile.Length < minLen) {
    return STATUS_INFO_LENGTH_MISMATCH;
  }

  *OutIsEx = isEx;
  if (isEx) {
    *OutRawFlags =
        (uint32_t)((const FILE_DISPOSITION_INFORMATION_EX *)buffer)->Flags;
  } else {
    *OutRawFlags =
        (uint32_t)((const FILE_DISPOSITION_INFORMATION *)buffer)->DeleteFile;
  }
  return STATUS_SUCCESS;
}

static BOOLEAN DokanIsFileObjectCleanupComplete(__in PFILE_OBJECT FileObject) {
  return (BOOLEAN)((ReadNoFence((LONG const volatile *)&FileObject->Flags) &
                    FO_CLEANUP_COMPLETE) != 0);
}

// Validates FileDispositionInformation(Ex) input and decides whether to
// forward to user mode. Volume-root deletes are intentionally not rejected
// here so conformant backends can return STATUS_DIRECTORY_NOT_EMPTY on
// non-empty roots; DokanCompleteDispositionInformation blocks any
// NT_SUCCESS delete reply on the volume root.
static NTSTATUS DokanPrepareDispositionDispatch(
    __in PREQUEST_CONTEXT RequestContext, __in PDokanFCB Fcb,
    __in PDokanCCB Ccb, __in BOOLEAN IsPagingIo,
    __out PBOOLEAN OutForwardToUserMode) {
  *OutForwardToUserMode = FALSE;
  if (IsPagingIo) {
    return STATUS_INVALID_PARAMETER;
  }

  BOOLEAN isEx = FALSE;
  uint32_t rawFlags = 0;
  NTSTATUS status =
      DokanReadDispositionRequest(RequestContext, &isEx, &rawFlags);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  const FILE_INFORMATION_CLASS infoClass =
      RequestContext->IrpSp->Parameters.SetFile.FileInformationClass;
  const BOOLEAN isOnClose =
      (BOOLEAN)(isEx &&
                (rawFlags & DOKAN_CORE_FILE_DISPOSITION_ON_CLOSE) != 0u);
  const BOOLEAN hasUndefinedExFlags =
      (BOOLEAN)(isEx &&
                (rawFlags & ~DOKAN_CORE_VALID_FILE_DISPOSITION_EX_FLAGS) != 0u);
  PFILE_OBJECT fileObject = RequestContext->IrpSp->FileObject;

  DOKAN_CORE_DISPOSITION_DECISION decision = {0};
  DokanFCBLockRO(Fcb);
  if (isOnClose && !hasUndefinedExFlags &&
      DokanIsFileObjectCleanupComplete(fileObject)) {
    // DokanDispatchCleanup already published FO_CLEANUP_COMPLETE and consumed
    // DOKAN_DELETE_ON_CLOSE under Fcb->MainResource RW; reject instead of
    // reporting a stale no-op success or forwarding post-cleanup.
    status = STATUS_FILE_CLOSED;
  } else {
    const BOOLEAN ccbDeleteOnClose =
        (BOOLEAN)(DokanCCBFlagsIsSet(Ccb, DOKAN_DELETE_ON_CLOSE) != 0);
    const BOOLEAN fcbDeletePending =
        (BOOLEAN)(DokanFCBIsPendingDeletion(Fcb) != 0);
    const BOOLEAN valid = (BOOLEAN)DokanCoreValidateDisposition(
        isEx != FALSE, rawFlags, ccbDeleteOnClose != FALSE,
        fcbDeletePending != FALSE, &decision);
    status = valid ? (NTSTATUS)decision.status : STATUS_INVALID_PARAMETER;
    if (NT_SUCCESS(status) && !decision.forward_to_usermode && !isOnClose) {
      fileObject->DeletePending = fcbDeletePending;
    }
  }
  DokanFCBUnlock(Fcb);

  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Rejected %s Flags=0x%x Status=0x%08x",
                       DokanGetFileInformationClassStr(infoClass), rawFlags,
                       status);
    return status;
  }

  *OutForwardToUserMode = (BOOLEAN)decision.forward_to_usermode;
  return STATUS_SUCCESS;
}

static NTSTATUS DokanSetPositionInformation(
    __in PREQUEST_CONTEXT RequestContext, __inout PFILE_OBJECT FileObject) {
  const FILE_POSITION_INFORMATION *posInfo =
      (const FILE_POSITION_INFORMATION *)
          RequestContext->Irp->AssociatedIrp.SystemBuffer;
  if (posInfo == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  if (RequestContext->IrpSp->Parameters.SetFile.Length <
      sizeof(FILE_POSITION_INFORMATION)) {
    return STATUS_INFO_LENGTH_MISMATCH;
  }

  // EVENT_START does not pass a per-mount sector size, and dokan3.sys owns the
  // virtual FILE_DEVICE_DISK object (reporting DOKAN_DEFAULT_SECTOR_SIZE in
  // DokanPopulateDiskGeometry and never writing DEVICE_OBJECT::SectorSize).
  // Use DOKAN_DEFAULT_SECTOR_SIZE directly to match disk/volume geometry and
  // avoid reading the PREfast-restricted DEVICE_OBJECT::SectorSize (C28175).
  const ULONG sectorSize = DOKAN_DEFAULT_SECTOR_SIZE;

  const BOOLEAN noIntermediateBuffering =
      BooleanFlagOn(FileObject->Flags, FO_NO_INTERMEDIATE_BUFFERING);
  const NTSTATUS status = (NTSTATUS)DokanCoreValidatePositionInfo(
      (int64_t)posInfo->CurrentByteOffset.QuadPart,
      noIntermediateBuffering != FALSE, (uint32_t)sectorSize);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Rejected FilePositionInformation %lld (NoBuffering=%u SectorSize=%lu)",
        posInfo->CurrentByteOffset.QuadPart, (unsigned)noIntermediateBuffering,
        sectorSize);
    return status;
  }

  DOKAN_LOG_FINE_IRP(RequestContext, "FilePositionInformation %lld",
                     posInfo->CurrentByteOffset.QuadPart);
  FileObject->CurrentByteOffset = posInfo->CurrentByteOffset;
  return STATUS_SUCCESS;
}

static NTSTATUS DokanReadSetFileSizeRequest(
    __in PREQUEST_CONTEXT RequestContext, __in FILE_INFORMATION_CLASS InfoClass,
    __out PLARGE_INTEGER OutNewSize) {
  OutNewSize->QuadPart = 0;

  const void *buffer = RequestContext->Irp->AssociatedIrp.SystemBuffer;
  if (buffer == NULL) {
    return STATUS_INVALID_PARAMETER;
  }

  const BOOLEAN isAllocation =
      (BOOLEAN)(InfoClass == FileAllocationInformation);
  ULONG minLen = (ULONG)sizeof(FILE_END_OF_FILE_INFORMATION);
  if (isAllocation) {
    minLen = (ULONG)sizeof(FILE_ALLOCATION_INFORMATION);
  }
  if (RequestContext->IrpSp->Parameters.SetFile.Length < minLen) {
    return STATUS_INFO_LENGTH_MISMATCH;
  }

  LARGE_INTEGER newSize = {0};
  if (isAllocation) {
    newSize = ((const FILE_ALLOCATION_INFORMATION *)buffer)->AllocationSize;
  } else {
    newSize = ((const FILE_END_OF_FILE_INFORMATION *)buffer)->EndOfFile;
  }
  const NTSTATUS status =
      (NTSTATUS)DokanCoreValidateSetFileSize((int64_t)newSize.QuadPart);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  *OutNewSize = newSize;
  return STATUS_SUCCESS;
}

// Runs oplock, MmCanFileBeTruncated, and flush/purge pre-checks for a
// non-paging FileEndOfFileInformation or FileAllocationInformation request.
// Caller must hold DokanFCBLockRW(Fcb) exclusively and neither Vcb->Resource
// nor Fcb->PagingIoResource.
static NTSTATUS DokanPrepareSetSizeSectionLocked(
    __in PREQUEST_CONTEXT RequestContext, __inout PDokanFCB Fcb,
    __in FILE_INFORMATION_CLASS InfoClass, __in PLARGE_INTEGER NewSize) {
  ASSERT(ExIsResourceAcquiredExclusiveLite(Fcb->AdvancedFCBHeader.Resource));

  // Break conflicting oplocks BEFORE checking/purging sections and route
  // retries through Dcb->PendingRetryIrp. Never acquire MainResource RW or
  // flush/purge inline inside the oplock completion routine:
  // DokanOplockRequest holds MainResource RO on the ACK thread, so acquiring
  // RW inline would self-deadlock.
  NTSTATUS status =
      DokanCheckOplock(Fcb, RequestContext->Irp, RequestContext->DeviceObject,
                       DokanRetryIrpAfterOplockBreak, DokanPrePostIrp);
  if (status != STATUS_SUCCESS) {
    if (status == STATUS_PENDING) {
      DOKAN_LOG_FINE_IRP(RequestContext,
                         "FsRtlCheckOplock returned STATUS_PENDING");
    }
    return status;
  }

  if (Fcb->SectionObjectPointers.DataSectionObject == NULL) {
    return STATUS_SUCCESS;
  }

  // Invoke MmCanFileBeTruncated without gating on cached FileSize or
  // AllocationSize so stale cached sizes (or zero-AllocationSize placeholders)
  // cannot hide a user-mapped section. Because MmCanFileBeTruncated also
  // checks active image sections, this fails closed with
  // STATUS_USER_MAPPED_FILE on extensions when DataSectionObject is non-NULL
  // and an active SEC_IMAGE section exists (even on a write handle opened
  // before SEC_IMAGE, where NTFS allows extension); files with only
  // ImageSectionObject set still return above.
  if (!MmCanFileBeTruncated(&Fcb->SectionObjectPointers, NewSize)) {
    DOKAN_LOG_FINE_IRP(
        RequestContext, "Cannot resize user-mapped file FCB=%p %s=%lld", Fcb,
        DokanGetFileInformationClassStr(InfoClass), NewSize->QuadPart);
    return STATUS_USER_MAPPED_FILE;
  }

  // Require CcPurgeCacheSection to succeed when truncating file data below
  // cached FileSize (both EOF and allocation shrinks below EOF). On extensions,
  // equal-size requests, and FileAllocationInformation trims of unused
  // preallocation that stay >= FileSize, keep CcFlushCache checked and purge
  // best-effort so unmapped standby sections still clear while an active mapped
  // view (already permitted by MmCanFileBeTruncated) does not reject the
  // request, because CcPurgeCacheSection refuses mapped files (matching NTFS).
  if (NewSize->QuadPart < DokanReadFcbFileSize(Fcb)) {
    return DokanFlushAndPurgeFcbChecked(RequestContext, Fcb);
  }
  return DokanFlushAndPurgeFcbLocked(RequestContext, Fcb,
                                     /*RequirePurge=*/FALSE);
}

static NTSTATUS DokanDispatchSetSizeInformation(
    __inout PREQUEST_CONTEXT RequestContext, __inout PDokanFCB Fcb,
    __in PDokanCCB Ccb, __in FILE_INFORMATION_CLASS InfoClass,
    __in BOOLEAN IsPagingIo) {
  LARGE_INTEGER newSize = {0};
  NTSTATUS status =
      DokanReadSetFileSizeRequest(RequestContext, InfoClass, &newSize);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Rejected %s Status=0x%08x",
                       DokanGetFileInformationClassStr(InfoClass), status);
    return status;
  }

  if (DokanFCBFlagsIsSet(Fcb, DOKAN_FILE_DIRECTORY)) {
    return STATUS_INVALID_PARAMETER;
  }

  ULONG eventLength = 0;
  status = DokanValidateSetInfoEventLength(RequestContext, &eventLength);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  DOKAN_LOG_FINE_IRP(RequestContext, "%s %lld (PagingIo=%u)",
                     DokanGetFileInformationClassStr(InfoClass),
                     newSize.QuadPart, (unsigned)IsPagingIo);

  BOOLEAN fcbLocked = FALSE;

  __try {
    if (!IsPagingIo) {
      DokanFCBLockRW(Fcb);
      fcbLocked = TRUE;

      status = DokanPrepareSetSizeSectionLocked(RequestContext, Fcb, InfoClass,
                                                &newSize);
      if (status != STATUS_SUCCESS) {
        __leave;
      }
    }

    PEVENT_CONTEXT eventContext =
        AllocateEventContext(RequestContext, eventLength, Ccb);
    if (eventContext == NULL) {
      status = STATUS_INSUFFICIENT_RESOURCES;
      __leave;
    }

    eventContext->Context = Ccb->UserContext;
    eventContext->Operation.SetFile.FileInformationClass = InfoClass;
    eventContext->Operation.SetFile.BufferOffset = sizeof(EVENT_CONTEXT);
    eventContext->Operation.SetFile.BufferLength =
        RequestContext->IrpSp->Parameters.SetFile.Length;
    RtlCopyMemory(
        (PCHAR)eventContext + eventContext->Operation.SetFile.BufferOffset,
        RequestContext->Irp->AssociatedIrp.SystemBuffer,
        RequestContext->IrpSp->Parameters.SetFile.Length);

    if (!IsPagingIo) {
      PDOKAN_PENDING_TRUNCATE pendingTruncate =
          (PDOKAN_PENDING_TRUNCATE)DokanAlloc(sizeof(DOKAN_PENDING_TRUNCATE));
      if (pendingTruncate == NULL) {
        DokanFreeEventContext(eventContext);
        status = STATUS_INSUFFICIENT_RESOURCES;
        __leave;
      }
      // Reserve against SyncTypeCreateSection and link pendingTruncate while
      // still holding MainResource RW so no new section can slip in between
      // purge and reservation, then release MainResource RW BEFORE
      // DokanRegisterPendingIrp so it is never held across user-mode IPC.
      DokanAcquirePendingTruncateRef(Fcb, pendingTruncate);
      RequestContext->PendingTruncate = pendingTruncate;
      RequestContext->Flags |= DOKAN_PENDING_TRUNCATE_COUNTED;

      DokanFCBUnlock(Fcb);
      fcbLocked = FALSE;
    }

    // DokanRegisterPendingIrp takes ownership of eventContext and any
    // DOKAN_PENDING_TRUNCATE_COUNTED reservation (releasing both on every
    // non-STATUS_PENDING return).
    status = DokanRegisterPendingIrp(RequestContext, eventContext);
  } __finally {
    if (fcbLocked) {
      DokanFCBUnlock(Fcb);
    }
  }

  return status;
}

NTSTATUS
DokanDispatchSetInformation(__in PREQUEST_CONTEXT RequestContext) {
  NTSTATUS status = STATUS_INVALID_PARAMETER;
  PFILE_OBJECT fileObject;
  PDokanCCB ccb;
  PDokanFCB fcb = NULL;
  ULONG eventLength = 0;
  BOOLEAN isRename = FALSE;
  PFILE_OBJECT targetFileObject = NULL;
  WCHAR targetParentStackBuf[DOKAN_INLINE_RENAME_PARENT_CHARS];
  UNICODE_STRING targetParentName = {0, 0, NULL};
  PWCH targetParentHeapBuf = NULL;
  DOKAN_RENAME_PLAN renamePlan = {0};
  PEVENT_CONTEXT eventContext;
  BOOLEAN isPagingIo = FALSE;
  BOOLEAN fcbLocked = FALSE;
  BOOLEAN renameContextStaged = FALSE;

  __try {
    // Clear any stale caller-left value in DRIVER_CONTEXT_EVENT so teardown
    // paths never treat it as a staged DOKAN_PENDING_RENAME on non-rename or
    // early-failing IRP_MJ_SET_INFORMATION requests.
    RequestContext->Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT] =
        NULL;
    fileObject = RequestContext->IrpSp->FileObject;
    DOKAN_LOG_FINE_IRP(
        RequestContext, "FileObject=%p InfoClass=%s", fileObject,
        DokanGetFileInformationClassStr(
            RequestContext->IrpSp->Parameters.SetFile.FileInformationClass));

    if (fileObject == NULL || !RequestContext->Vcb ||
        !DokanCheckCCB(RequestContext, fileObject->FsContext2)) {
      status = STATUS_INVALID_PARAMETER;
      __leave;
    }

    ccb = (PDokanCCB)fileObject->FsContext2;
    ASSERT(ccb != NULL);

    isPagingIo = BooleanFlagOn(RequestContext->Irp->Flags, IRP_PAGING_IO);

    fcb = ccb->Fcb;
    ASSERT(fcb != NULL);
    OplockDebugRecordMajorFunction(fcb, IRP_MJ_SET_INFORMATION);
    switch (RequestContext->IrpSp->Parameters.SetFile.FileInformationClass) {
      case FileAllocationInformation:
      case FileEndOfFileInformation:
        status = DokanDispatchSetSizeInformation(
            RequestContext, fcb, ccb,
            RequestContext->IrpSp->Parameters.SetFile.FileInformationClass,
            isPagingIo);
        __leave;
      case FileDispositionInformation:
      case FileDispositionInformationEx: {
        BOOLEAN forwardDisposition = FALSE;
        status = DokanPrepareDispositionDispatch(
            RequestContext, fcb, ccb, isPagingIo, &forwardDisposition);
        if (!NT_SUCCESS(status) || !forwardDisposition) {
          __leave;
        }
      } break;
    case FilePositionInformation:
      status = DokanSetPositionInformation(RequestContext, fileObject);
      __leave;
    case FileRenameInformation:
    case FileRenameInformationEx:
      if (isPagingIo) {
        status = STATUS_INVALID_PARAMETER;
        __leave;
      }
      isRename = TRUE;
      status = DokanPrepareRenameDispatch(
          RequestContext, fcb, targetParentStackBuf,
          (USHORT)sizeof(targetParentStackBuf), &targetFileObject,
          &targetParentName, &targetParentHeapBuf);
      if (!NT_SUCCESS(status)) {
        __leave;
      }
      break;
    default:
      DOKAN_LOG_FINE_IRP(
          RequestContext, "Unsupported FileInfoClass %x",
          RequestContext->IrpSp->Parameters.SetFile.FileInformationClass);
    }

    if (!isPagingIo) {
      DokanFCBLockRO(fcb);
      fcbLocked = TRUE;
    }

    if (isRename) {
      status = DokanPlanRenameEvent(
          RequestContext, fcb, targetFileObject,
          targetFileObject != NULL ? &targetParentName : NULL, &renamePlan);
      if (!NT_SUCCESS(status)) {
        __leave;
      }
      eventLength = renamePlan.EventLength;
    } else {
      status = DokanValidateSetInfoEventLength(RequestContext, &eventLength);
      if (!NT_SUCCESS(status)) {
        __leave;
      }
    }

    eventContext = AllocateEventContext(RequestContext, eventLength, ccb);
    if (eventContext == NULL) {
      status = STATUS_INSUFFICIENT_RESOURCES;
      __leave;
    }

    eventContext->Context = ccb->UserContext;

    eventContext->Operation.SetFile.FileInformationClass =
        RequestContext->IrpSp->Parameters.SetFile.FileInformationClass;

    // the offset from beginning of structure to fill FileInfo
    eventContext->Operation.SetFile.BufferOffset = sizeof(EVENT_CONTEXT);

    if (isRename) {
      eventContext->Operation.SetFile.BufferLength =
          (ULONG)FIELD_OFFSET(DOKAN_RENAME_INFORMATION, FileName) +
          (ULONG)renamePlan.DestBytes;
      status = PopulateRenameEventInformations(
          RequestContext, fcb, eventContext, targetFileObject,
          targetFileObject != NULL ? &targetParentName : NULL, &renamePlan);
      if (!NT_SUCCESS(status)) {
        DokanFreeEventContext(eventContext);
        __leave;
      }
      renameContextStaged = TRUE;
    } else {
      eventContext->Operation.SetFile.BufferLength =
          RequestContext->IrpSp->Parameters.SetFile.Length;
      if (RequestContext->IrpSp->Parameters.SetFile.Length > 0) {
        // copy FileInformation
        RtlCopyMemory(
            (PCHAR)eventContext + eventContext->Operation.SetFile.BufferOffset,
            RequestContext->Irp->AssociatedIrp.SystemBuffer,
            RequestContext->IrpSp->Parameters.SetFile.Length);
      }
    }

    if (!isPagingIo) {
      // FsRtlCheckOpLock is called with non-NULL completion routine - not
      // blocking.
      status = DokanCheckOplock(fcb, RequestContext->Irp, eventContext,
                                DokanOplockComplete, DokanPrePostIrp);
      //
      //  if FsRtlCheckOplock returns STATUS_PENDING the IRP has been posted
      //  to service an oplock break and we need to leave now.
      //
      if (status != STATUS_SUCCESS) {
        if (status == STATUS_PENDING) {
          renameContextStaged = FALSE;
          DOKAN_LOG_FINE_IRP(RequestContext,
                             "FsRtlCheckOplock returned STATUS_PENDING");
        } else {
          DokanFreeEventContext(eventContext);
        }
        __leave;
      }
    }

    // DokanRegisterPendingIrp assumes ownership of any staged rename context
    // (freeing it on every non-STATUS_PENDING return); clear the local flag
    // first so __finally never touches an IRP that may already have completed.
    renameContextStaged = FALSE;
    // register this IRP to waiting IRP list and make it pending status
    status = DokanRegisterPendingIrp(RequestContext, eventContext);

  } __finally {
    if (renameContextStaged) {
      DokanFreePendingRenameContext(RequestContext->Irp,
                                    /*MarkOutcomeUnknown=*/FALSE);
    }
    if (targetParentHeapBuf != NULL) {
      DokanFree(targetParentHeapBuf);
    }
    if (fcbLocked)
      DokanFCBUnlock(fcb);
  }

  return status;
}

// Returns TRUE if FileName1 and FileName2 are rooted paths whose parent
// directories match under CaseInsensitive. Malformed, non-rooted, or
// volume-root paths return FALSE.
static BOOLEAN IsInSameDirectory(__in_opt const UNICODE_STRING *FileName1,
                                 __in_opt const UNICODE_STRING *FileName2,
                                 __in BOOLEAN CaseInsensitive) {
  if (FileName1 == NULL || FileName2 == NULL) {
    return FALSE;
  }
  size_t parentBytes1 = 0;
  size_t parentBytes2 = 0;
  if (!DokanCoreParentSpan((const uint16_t *)FileName1->Buffer,
                           FileName1->Length, &parentBytes1) ||
      !DokanCoreParentSpan((const uint16_t *)FileName2->Buffer,
                           FileName2->Length, &parentBytes2)) {
    return FALSE;
  }
  if (parentBytes1 != parentBytes2) {
    return FALSE;
  }
  UNICODE_STRING parent1 =
      DokanWrapUnicodeString(FileName1->Buffer, (USHORT)parentBytes1);
  UNICODE_STRING parent2 =
      DokanWrapUnicodeString(FileName2->Buffer, (USHORT)parentBytes2);
  return RtlEqualUnicodeString(&parent1, &parent2, CaseInsensitive);
}

// Validates a successful rename reply and transfers ownership of the
// dispatch-staged canonical destination filename buffer. dokan3.dll
// (dokan/setfile.c) commits FileNameTable renames strictly on STATUS_SUCCESS
// and sends BufferLength == 0 for any non-zero NT_SUCCESS status, so normalize
// non-zero NT_SUCCESS replies to STATUS_INVALID_PARAMETER without mutating
// Vcb->FcbTable (leaving the staged context for DokanCompleteSetInformation's
// __finally to free with MarkOutcomeUnknown=FALSE).
static _Success_(NT_SUCCESS(return)) NTSTATUS
    DokanConsumePendingRenameContext(__in PREQUEST_CONTEXT RequestContext,
                                     __inout PDokanFCB Fcb,
                                     _Outptr_ PWCH *OutBuffer,
                                     __out PUSHORT OutLength) {
  *OutBuffer = NULL;
  *OutLength = 0;

  if (RequestContext->Irp->IoStatus.Status != STATUS_SUCCESS) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Unexpected non-zero NT_SUCCESS rename status 0x%08X.",
                       RequestContext->Irp->IoStatus.Status);
    return STATUS_INVALID_PARAMETER;
  }

  PDOKAN_PENDING_RENAME pendingRename =
      (PDOKAN_PENDING_RENAME)InterlockedExchangePointer(
          (PVOID volatile *)&RequestContext->Irp->Tail.Overlay
              .DriverContext[DRIVER_CONTEXT_EVENT],
          NULL);
  if (pendingRename == NULL) {
    NT_ASSERT(FALSE);
    WriteRelease8((CHAR volatile *)&Fcb->RenameOutcomeUnknown, (CHAR)TRUE);
    return STATUS_DRIVER_INTERNAL_ERROR;
  }

  PWCH buffer = pendingRename->Buffer;
  USHORT length = pendingRename->Length;
  DokanFree(pendingRename);

  if (buffer == NULL || length == 0 || (length % sizeof(WCHAR)) != 0) {
    if (buffer != NULL) {
      DokanFree(buffer);
    }
    NT_ASSERT(FALSE);
    WriteRelease8((CHAR volatile *)&Fcb->RenameOutcomeUnknown, (CHAR)TRUE);
    return STATUS_DRIVER_INTERNAL_ERROR;
  }

  *OutBuffer = buffer;
  *OutLength = length;
  return STATUS_SUCCESS;
}

// Applies a successful FileDispositionInformation(Ex) reply. Caller must hold
// DokanFCBLockRW(Fcb) so Fcb->FileName and CCB/FCB delete flags are serialized
// against DokanDispatchCleanup and rename completion.
static VOID DokanCompleteDispositionInformation(
    __in PREQUEST_CONTEXT RequestContext, __inout PDokanFCB Fcb,
    __inout PDokanCCB Ccb, __in PEVENT_INFORMATION EventInfo) {
  BOOLEAN isEx = FALSE;
  uint32_t rawFlags = 0;
  const NTSTATUS readStatus =
      DokanReadDispositionRequest(RequestContext, &isEx, &rawFlags);
  if (!NT_SUCCESS(readStatus)) {
    RequestContext->Irp->IoStatus.Status = readStatus;
    return;
  }

  PFILE_OBJECT fileObject = RequestContext->IrpSp->FileObject;
  const BOOLEAN isOnClose =
      (BOOLEAN)(isEx &&
                (rawFlags & DOKAN_CORE_FILE_DISPOSITION_ON_CLOSE) != 0u);
  if (isOnClose) {
    // FILE_DISPOSITION_ON_CLOSE targets only this handle's delete-on-close
    // state and must never alter DOKAN_FCB_STATE_DELETE_PENDING or
    // FileObject->DeletePending. If DokanDispatchCleanup won the FCB lock while
    // this request was in flight, it already published FO_CLEANUP_COMPLETE and
    // consumed DOKAN_DELETE_ON_CLOSE; fail with STATUS_FILE_CLOSED rather than
    // reporting success for a lost race.
    if (DokanIsFileObjectCleanupComplete(fileObject)) {
      DOKAN_LOG_FINE_IRP(
          RequestContext,
          "Rejecting FILE_DISPOSITION_ON_CLOSE after cleanup on Ccb=%p", Ccb);
      RequestContext->Irp->IoStatus.Status = STATUS_FILE_CLOSED;
      return;
    }
    if (RequestContext->Irp->IoStatus.Status != STATUS_SUCCESS) {
      DOKAN_LOG_FINE_IRP(
          RequestContext,
          "Unexpected non-zero NT_SUCCESS disposition status 0x%08X.",
          RequestContext->Irp->IoStatus.Status);
      RequestContext->Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
      return;
    }
    DOKAN_CORE_DISPOSITION_DECISION decision = {0};
    const BOOLEAN ccbDeleteOnClose =
        (BOOLEAN)(DokanCCBFlagsIsSet(Ccb, DOKAN_DELETE_ON_CLOSE) != 0);
    const BOOLEAN fcbDeletePending =
        (BOOLEAN)(DokanFCBIsPendingDeletion(Fcb) != 0);
    if (DokanCoreValidateDisposition(
            /*is_ex=*/true, rawFlags, ccbDeleteOnClose != FALSE,
            fcbDeletePending != FALSE, &decision) &&
        decision.clear_ccb_delete_on_close) {
      DokanCCBFlagsClearBit(Ccb, DOKAN_DELETE_ON_CLOSE);
      DOKAN_LOG_FINE_IRP(RequestContext,
                         "Cleared DOKAN_DELETE_ON_CLOSE on Ccb=%p", Ccb);
    }
    return;
  }

  // Check both the validated request's delete intent and the replied echo so a
  // raw responder (or a non-zero NT_SUCCESS callback, where dokan/setfile.c
  // leaves Operation.Delete.DeletePending zero) cannot report success for a
  // volume-root delete.
  BOOLEAN requestDelete = (BOOLEAN)(rawFlags != 0u);
  if (isEx) {
    requestDelete =
        (BOOLEAN)((rawFlags & DOKAN_CORE_FILE_DISPOSITION_DELETE) != 0u);
  }
  const BOOLEAN replyDelete =
      (BOOLEAN)(EventInfo->Operation.Delete.DeletePending != 0);
  if ((requestDelete || replyDelete) &&
      DokanCoreIsVolumeRootPath((const uint16_t *)Fcb->FileName.Buffer,
                                Fcb->FileName.Length)) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Refusing delete disposition on volume root");
    RequestContext->Irp->IoStatus.Status = STATUS_CANNOT_DELETE;
    return;
  }

  // dokan/setfile.c populates Operation.Delete.DeletePending only on
  // STATUS_SUCCESS; reject other NT_SUCCESS replies instead of treating a
  // zeroed echo as a clear of DOKAN_FCB_STATE_DELETE_PENDING.
  if (RequestContext->Irp->IoStatus.Status != STATUS_SUCCESS) {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Unexpected non-zero NT_SUCCESS disposition status 0x%08X.",
        RequestContext->Irp->IoStatus.Status);
    RequestContext->Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
    return;
  }

  if (!replyDelete) {
    DokanFCBFlagsClearBit(Fcb, DOKAN_FCB_STATE_DELETE_PENDING);
    DOKAN_LOG_FINE_IRP(RequestContext, "FileObject->DeletePending = FALSE");
    fileObject->DeletePending = FALSE;
    return;
  }

  if (!MmFlushImageSection(&Fcb->SectionObjectPointers, MmFlushForDelete)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Cannot delete user mapped image");
    RequestContext->Irp->IoStatus.Status = STATUS_CANNOT_DELETE;
  } else {
    DokanFCBFlagsSetBit(Fcb, DOKAN_FCB_STATE_DELETE_PENDING);
    DOKAN_LOG_FINE_IRP(RequestContext, "FileObject->DeletePending = TRUE");
    fileObject->DeletePending = TRUE;
  }
}

// Updates cached FCB FileSize / AllocationSize and bumps SizeEpoch under leaf
// Fcb->SizeLock after a successful FileEndOfFileInformation or
// FileAllocationInformation reply (no-op for other classes). When IsPagingIo is
// FALSE, the caller must hold DokanFCBLockRW(Fcb) so this reconciles any
// concurrent non-paging write completed while the resize was pending and caps
// sibling pending overwrite/resize high-water marks (mirroring
// DokanHandleCreateCompletionMetadataAndNotify). When IsPagingIo is TRUE,
// acquires no ERESOURCE and does not touch NextCCB or OverwriteEventLock, so it
// is safe on paging completions such as NtCreateSection -> FsRtlSetFileSize.
static VOID DokanApplyCompletedSetFileSize(
    __in PREQUEST_CONTEXT RequestContext, __inout PDokanFCB Fcb,
    __in FILE_INFORMATION_CLASS InfoClass, __in BOOLEAN IsPagingIo) {
  if (InfoClass != FileEndOfFileInformation &&
      InfoClass != FileAllocationInformation) {
    return;
  }

  LARGE_INTEGER newSize = {0};
  if (!NT_SUCCESS(
          DokanReadSetFileSizeRequest(RequestContext, InfoClass, &newSize))) {
    NT_ASSERT(FALSE);
    return;
  }

  LONG64 reconciledEof = newSize.QuadPart;
  if (!IsPagingIo) {
    ASSERT(ExIsResourceAcquiredExclusiveLite(Fcb->AdvancedFCBHeader.Resource));
    if (RequestContext->PendingTruncate != NULL) {
      const LONG64 concurrentWriteEnd = DokanReadPendingTruncateWriteEnd(
          Fcb, RequestContext->PendingTruncate);
      if (concurrentWriteEnd > reconciledEof) {
        reconciledEof = concurrentWriteEnd;
      }
    }
    LONG otherPendingThreshold = 0;
    if (BooleanFlagOn(RequestContext->Flags, DOKAN_PENDING_TRUNCATE_COUNTED)) {
      otherPendingThreshold = 1;
    }
    if (ReadAcquire(&Fcb->PendingOverwriteCount) > otherPendingThreshold) {
      DokanCapPendingOverwriteWriteEnds(Fcb, /*CompletingCcb=*/NULL,
                                        RequestContext->PendingTruncate,
                                        reconciledEof);
    }
  }

  FSRTL_ADVANCED_FCB_HEADER *header = &Fcb->AdvancedFCBHeader;
  KIRQL oldIrql;
  KeAcquireSpinLock(&Fcb->SizeLock, &oldIrql);
  if (InfoClass == FileEndOfFileInformation) {
    InterlockedExchange64(&header->FileSize.QuadPart, reconciledEof);
  } else {
    InterlockedExchange64(&header->AllocationSize.QuadPart, newSize.QuadPart);
    if (reconciledEof < header->FileSize.QuadPart) {
      InterlockedExchange64(&header->FileSize.QuadPart, reconciledEof);
    }
  }
  DokanBumpFcbSizeEpochLocked(Fcb);
  KeReleaseSpinLock(&Fcb->SizeLock, oldIrql);

  DOKAN_LOG_FINE_IRP(RequestContext, "Updated %s to %lld (reconciledEof=%lld)",
                     DokanGetFileInformationClassStr(InfoClass),
                     newSize.QuadPart, reconciledEof);
}

VOID DokanCompleteSetInformation(__in PREQUEST_CONTEXT RequestContext,
                                 __in PEVENT_INFORMATION EventInfo) {
  PDokanCCB ccb;
  PDokanFCB fcb = NULL;
  UNICODE_STRING oldFileName = {0, 0, NULL};
  PWCH renameBuffer = NULL;
  USHORT renameLength = 0;
  BOOLEAN fcbLocked = FALSE;
  BOOLEAN vcbLocked = FALSE;
  FILE_INFORMATION_CLASS infoClass;

  __try {
    // IRP_MJ_SET_INFORMATION writes no output payload; never leak user mode's
    // EventInfo->BufferLength (such as an echoed rename path length) back to
    // the caller via IoStatus.Information.
    RequestContext->Irp->IoStatus.Information = 0;
    RequestContext->Irp->IoStatus.Status = EventInfo->Status;

    ccb = RequestContext->IrpSp->FileObject->FsContext2;
    ASSERT(ccb != NULL);

    fcb = ccb->Fcb;
    ASSERT(fcb != NULL);

    infoClass = RequestContext->IrpSp->Parameters.SetFile.FileInformationClass;
    DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p infoClass=%s",
                       RequestContext->IrpSp->FileObject,
                       DokanGetFileInformationClassStr(infoClass));

    ccb->UserContext = EventInfo->Context;

    if (!NT_SUCCESS(RequestContext->Irp->IoStatus.Status)) {
      __leave;
    }

    // Do not acquire FCB/VCB locks or emit change notifications for paging I/O
    // to avoid deadlock with Mm/Cc and unlocked FCB FileName reads. Still
    // synchronize cached size under leaf Fcb->SizeLock (for example when
    // CreateFileMappingW extends EOF via paging FileEndOfFileInformation).
    if (BooleanFlagOn(RequestContext->Irp->Flags, IRP_PAGING_IO)) {
      DokanApplyCompletedSetFileSize(RequestContext, fcb, infoClass,
                                     /*IsPagingIo=*/TRUE);
      __leave;
    }

    // If we are going to change the FileName on the FCB, acquire Vcb->Resource
    // exclusively before any FCB lock and detach any live conflicting target
    // FCB under its own MainResource before locking the source FCB. This
    // preserves single-FCB lock order (Vcb->Resource -> single
    // Fcb->MainResource) while serializing rename displacement against
    // DokanDispatchCreate.
    if (infoClass == FileRenameInformation ||
        infoClass == FileRenameInformationEx) {
      NTSTATUS renameStatus = DokanConsumePendingRenameContext(
          RequestContext, fcb, &renameBuffer, &renameLength);
      if (!NT_SUCCESS(renameStatus)) {
        RequestContext->Irp->IoStatus.Status = renameStatus;
        __leave;
      }
      DokanVCBLockRW(RequestContext->Vcb);
      vcbLocked = TRUE;
      UNICODE_STRING newName =
          DokanWrapUnicodeString(renameBuffer, renameLength);
      DokanDetachConflictingRenameTargetLocked(RequestContext->Vcb, fcb,
                                               &newName);
    }
    DokanFCBLockRW(fcb);
    fcbLocked = TRUE;

    switch (infoClass) {
      case FileAllocationInformation:
      case FileEndOfFileInformation:
        DokanApplyCompletedSetFileSize(RequestContext, fcb, infoClass,
                                       /*IsPagingIo=*/FALSE);
        break;
      case FileDispositionInformation:
      case FileDispositionInformationEx:
        DokanCompleteDispositionInformation(RequestContext, fcb, ccb,
                                            EventInfo);
        break;
      case FileRenameInformation:
      case FileRenameInformationEx: {
        NT_ASSERT(renameBuffer != NULL);
        // Process rename
        oldFileName =
            DokanWrapUnicodeString(fcb->FileName.Buffer, fcb->FileName.Length);
        DokanRenameFcb(RequestContext, fcb, renameBuffer, renameLength);
        renameBuffer = NULL;
        DOKAN_LOG_FINE_IRP(RequestContext, "Fcb=%p renamed \"%wZ\"", fcb,
                           &fcb->FileName);
        break;
      }
    }

    switch (infoClass) {
    case FileAllocationInformation:
      DokanNotifyReportChange(RequestContext, fcb, FILE_NOTIFY_CHANGE_SIZE,
                              FILE_ACTION_MODIFIED);
      break;
    case FileBasicInformation:
      DokanNotifyReportChange(
          RequestContext, fcb,
          FILE_NOTIFY_CHANGE_ATTRIBUTES | FILE_NOTIFY_CHANGE_LAST_WRITE |
              FILE_NOTIFY_CHANGE_LAST_ACCESS | FILE_NOTIFY_CHANGE_CREATION,
          FILE_ACTION_MODIFIED);
      break;
    case FileEndOfFileInformation:
      DokanNotifyReportChange(RequestContext, fcb, FILE_NOTIFY_CHANGE_SIZE,
                              FILE_ACTION_MODIFIED);
      break;
    case FileRenameInformation:
    case FileRenameInformationEx: {
      const BOOLEAN caseInsensitive =
          (BOOLEAN)((RequestContext->Dcb->MountOptions &
                     DOKAN_EVENT_CASE_SENSITIVE) == 0);
      if (IsInSameDirectory(&oldFileName, &fcb->FileName, caseInsensitive)) {
        DokanNotifyReportChange0(RequestContext, fcb, &oldFileName,
                                 DokanFCBFlagsIsSet(fcb, DOKAN_FILE_DIRECTORY)
                                     ? FILE_NOTIFY_CHANGE_DIR_NAME
                                     : FILE_NOTIFY_CHANGE_FILE_NAME,
                                 FILE_ACTION_RENAMED_OLD_NAME);
        DokanNotifyReportChange(RequestContext, fcb,
                                DokanFCBFlagsIsSet(fcb, DOKAN_FILE_DIRECTORY)
                                    ? FILE_NOTIFY_CHANGE_DIR_NAME
                                    : FILE_NOTIFY_CHANGE_FILE_NAME,
                                FILE_ACTION_RENAMED_NEW_NAME);
      } else {
        DokanNotifyReportChange0(RequestContext, fcb, &oldFileName,
                                 DokanFCBFlagsIsSet(fcb, DOKAN_FILE_DIRECTORY)
                                     ? FILE_NOTIFY_CHANGE_DIR_NAME
                                     : FILE_NOTIFY_CHANGE_FILE_NAME,
                                 FILE_ACTION_REMOVED);
        DokanNotifyReportChange(RequestContext, fcb,
                                DokanFCBFlagsIsSet(fcb, DOKAN_FILE_DIRECTORY)
                                    ? FILE_NOTIFY_CHANGE_DIR_NAME
                                    : FILE_NOTIFY_CHANGE_FILE_NAME,
                                FILE_ACTION_ADDED);
      }
      // free old file name
      if (oldFileName.Buffer != NULL) {
        DokanFree(oldFileName.Buffer);
      }
    } break;
    case FileValidDataLengthInformation:
      DokanNotifyReportChange(RequestContext, fcb, FILE_NOTIFY_CHANGE_SIZE,
                              FILE_ACTION_MODIFIED);
      break;
    }

  } __finally {
    DokanFreePendingRenameContext(RequestContext->Irp,
                                  /*MarkOutcomeUnknown=*/FALSE);
    DokanReleasePendingTruncateIfCounted(RequestContext);
    if (renameBuffer != NULL) {
      DokanFree(renameBuffer);
    }
    if (fcbLocked) {
      DokanFCBUnlock(fcb);
    }
    if (vcbLocked) {
      DokanVCBUnlock(RequestContext->Vcb);
    }
  }
}