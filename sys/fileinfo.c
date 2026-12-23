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
      PFILE_ALL_INFORMATION allInfo;
      if (!PrepareOutputHelper(
              RequestContext->Irp, &allInfo,
              FIELD_OFFSET(FILE_ALL_INFORMATION, NameInformation.FileName),
              /*SetInformationOnFailure=*/FALSE)) {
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

    // register this IRP to pending IRP list
    status = DokanRegisterPendingIrp(RequestContext, eventContext);

  } __finally {
    if (fcbLocked)
      DokanFCBUnlock(fcb);
  }

  return status;
}

VOID DokanCompleteQueryInformation(__in PREQUEST_CONTEXT RequestContext,
                                   __in PEVENT_INFORMATION EventInfo) {
  ULONG bufferLen = 0;
  PVOID buffer = NULL;
  PDokanCCB ccb;
  PDokanFCB fcb;

  DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p",
                     RequestContext->IrpSp->FileObject);

  ccb = RequestContext->IrpSp->FileObject->FsContext2;

  ASSERT(ccb != NULL);

  ccb->UserContext = EventInfo->Context;

  fcb = ccb->Fcb;
  ASSERT(fcb != NULL);

  // where we shold copy FileInfo to
  buffer = RequestContext->Irp->AssociatedIrp.SystemBuffer;

  // available buffer size
  bufferLen = RequestContext->IrpSp->Parameters.QueryFile.Length;

  // buffer is not specified or short of size
  if (bufferLen == 0 || buffer == NULL || bufferLen < EventInfo->BufferLength) {
    RequestContext->Irp->IoStatus.Status = STATUS_INSUFFICIENT_RESOURCES;

  } else {

    //
    // we write FileInfo from user mode
    //
    ASSERT(buffer != NULL);

    RtlZeroMemory(buffer, bufferLen);
    RtlCopyMemory(buffer, EventInfo->Buffer, EventInfo->BufferLength);

    // written bytes
    RequestContext->Irp->IoStatus.Information = EventInfo->BufferLength;
    RequestContext->Irp->IoStatus.Status = EventInfo->Status;

    //Update file size to FCB
    if (NT_SUCCESS(RequestContext->Irp->IoStatus.Status) &&
        (RequestContext->IrpSp->Parameters.QueryFile.FileInformationClass ==
             FileAllInformation ||
         RequestContext->IrpSp->Parameters.QueryFile.FileInformationClass ==
             FileStandardInformation ||
         RequestContext->IrpSp->Parameters.QueryFile.FileInformationClass ==
             FileNetworkOpenInformation)) {

      FSRTL_ADVANCED_FCB_HEADER *header =
          RequestContext->IrpSp->FileObject->FsContext;
      LONGLONG allocationSize = 0;
      LONGLONG fileSize = 0;

      ASSERT(header != NULL);

      BOOLEAN deletePending = DokanFCBIsPendingDeletion(fcb);
      if (RequestContext->IrpSp->Parameters.QueryFile.FileInformationClass ==
          FileAllInformation) {
        PFILE_ALL_INFORMATION allInfo = (PFILE_ALL_INFORMATION)buffer;
        allocationSize = allInfo->StandardInformation.AllocationSize.QuadPart;
        fileSize = allInfo->StandardInformation.EndOfFile.QuadPart;

        allInfo->PositionInformation.CurrentByteOffset =
            RequestContext->IrpSp->FileObject->CurrentByteOffset;
        allInfo->StandardInformation.DeletePending = deletePending;
        DokanFCBLockRO(ccb->Fcb);
        RequestContext->Irp->IoStatus.Status = FillNameInformation(
            RequestContext, ccb->Fcb, &allInfo->NameInformation);
        DokanFCBUnlock(ccb->Fcb);
      } else if (RequestContext->IrpSp->Parameters.QueryFile
                     .FileInformationClass == FileStandardInformation) {
        PFILE_STANDARD_INFORMATION standardInfo =
            (PFILE_STANDARD_INFORMATION)buffer;
        allocationSize = standardInfo->AllocationSize.QuadPart;
        fileSize = standardInfo->EndOfFile.QuadPart;
        standardInfo->DeletePending = deletePending;
      } else if (RequestContext->IrpSp->Parameters.QueryFile
                     .FileInformationClass ==
                 FileNetworkOpenInformation) {

        PFILE_NETWORK_OPEN_INFORMATION networkInfo =
            (PFILE_NETWORK_OPEN_INFORMATION)buffer;
        allocationSize = networkInfo->AllocationSize.QuadPart;
        fileSize = networkInfo->EndOfFile.QuadPart;
      }

      InterlockedExchange64(&header->AllocationSize.QuadPart, allocationSize);
      InterlockedExchange64(&header->FileSize.QuadPart, fileSize);

      DOKAN_LOG_FINE_IRP(RequestContext,
                         "AllocationSize: %llu, EndOfFile: %llu",
                         allocationSize, fileSize);
    }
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

// Checked cache flush, paging-I/O drain fence, and cache purge for callers
// (such as destructive IRP_MJ_CREATE) that must propagate writeback or purge
// failures instead of discarding dirty data or proceeding with stale pages.
// Callers must hold Fcb->MainResource exclusively and must not hold
// Vcb->Resource or Fcb->PagingIoResource.
NTSTATUS DokanFlushAndPurgeFcbChecked(__in PREQUEST_CONTEXT RequestContext,
                                      __in PDokanFCB Fcb) {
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
    DOKAN_LOG_FINE_IRP(RequestContext, "CcPurgeCacheSection failed FCB=%p",
                       Fcb);
    return STATUS_USER_MAPPED_FILE;
  }

  DOKAN_LOG_FINE_IRP(RequestContext,
                     "CcFlushCache+Purge (checked) done FCB=%p, OpenCount=%lu, "
                     "UncleanCount=%lu.",
                     Fcb, Fcb->OpenCount, Fcb->UncleanCount);
  return STATUS_SUCCESS;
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

  return StartsWith(&Fcb->FileName, &FcbRelatedTo->FileName);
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

static VOID PopulateRenameFlags(__in FILE_INFORMATION_CLASS InfoClass,
                                __in const FILE_RENAME_INFORMATION *RenameInfo,
                                __inout PDOKAN_RENAME_INFORMATION
                                    RenameContext) {
  if (InfoClass == FileRenameInformationEx) {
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
    RtlCopyMemory(&RenameContext->Flags, RenameInfo,
                  sizeof(RenameContext->Flags));
  } else {
    RenameContext->ReplaceIfExists = RenameInfo->ReplaceIfExists;
  }
}

// Caller must hold RootDirectoryFcb locked RO so RootFileName stays stable.
static ULONG PopulateRelativeRenamePath(__in PUNICODE_STRING RootFileName,
                                        __out_opt PWCHAR DestBuffer,
                                        __in_bcount(RenameFileNameLength)
                                            const WCHAR *RenameFileName,
                                        __in ULONG RenameFileNameLength) {
  ULONG rootLength = (RootFileName->Buffer != NULL) ? RootFileName->Length : 0;
  BOOLEAN addSeparator =
      rootLength >= sizeof(WCHAR) &&
      RootFileName->Buffer[rootLength / sizeof(WCHAR) - 1] != L'\\';
  ULONG prefixLength = rootLength + (addSeparator ? sizeof(WCHAR) : 0);
  if (DestBuffer != NULL) {
    if (rootLength > 0) {
      RtlCopyMemory(DestBuffer, RootFileName->Buffer, rootLength);
    }
    if (addSeparator) {
      DestBuffer[rootLength / sizeof(WCHAR)] = L'\\';
    }
    RtlCopyMemory((PCHAR)DestBuffer + prefixLength, RenameFileName,
                  RenameFileNameLength);
  }
  return prefixLength + RenameFileNameLength;
}

// Need to be called with RootDirectoryFcb locked RO.
// If EventContext is NULL, the function will do a Dry run where it will only
// calculate the renamed FileName size and return it.
ULONG PopulateRenameEventInformations(__in PREQUEST_CONTEXT RequestContext,
                                      __in PDokanFCB Fcb,
                                      __in_opt PEVENT_CONTEXT EventContext,
                                      __in_opt PDokanFCB RootDirectoryFcb) {
  ULONG fileNameLength = 0;
  PFILE_OBJECT targetFileObject =
      RequestContext->IrpSp->Parameters.SetFile.FileObject;

  // We need to hanle FileRenameInformation separetly because the structure
  // of FILE_RENAME_INFORMATION has HANDLE type field, which size is
  // different in 32 bit and 64 bit environment. This cases problems when
  // driver is 64 bit and user mode library is 32 bit.
  PFILE_RENAME_INFORMATION renameInfo =
      (PFILE_RENAME_INFORMATION)RequestContext->Irp->AssociatedIrp.SystemBuffer;
  PDOKAN_RENAME_INFORMATION renameContext = NULL;

  if (EventContext) {
    renameContext = (PDOKAN_RENAME_INFORMATION)(
        (PCHAR)EventContext + EventContext->Operation.SetFile.BufferOffset);
    PopulateRenameFlags(
        RequestContext->IrpSp->Parameters.SetFile.FileInformationClass,
        renameInfo, renameContext);
  }

  // It is valid to provide a FileName ending with '\'. Clean them up.
  ULONG renameInfoFileNameLength = renameInfo->FileNameLength;
  while (renameInfoFileNameLength > sizeof(WCHAR) &&
         renameInfo->FileName[renameInfoFileNameLength / sizeof(WCHAR) - 1] ==
             L'\\')
    renameInfoFileNameLength -= sizeof(WCHAR);

  if (targetFileObject == NULL) {
    // Simple rename in the same directory: RenameInfo only contains the
    // filename. We need to build the full path from the Fcb.
    ULONG fcbFileNamePos = Fcb->FileName.Length / sizeof(WCHAR) - 1;
    BOOLEAN isAlternateRename = renameInfo->FileNameLength > sizeof(WCHAR) &&
                                renameInfo->FileName[0] == L':';
    WCHAR targetWchar = isAlternateRename ? L':' : L'\\';
    BOOLEAN isIgnoreTargetWchar = !isAlternateRename;
    fcbFileNamePos = DokanSearchWcharinUnicodeStringWithUlong(
        &Fcb->FileName, targetWchar, fcbFileNamePos, isIgnoreTargetWchar);
    if (isAlternateRename && fcbFileNamePos == 0) {
      // Here FCB doesn't contain the $DATA stream name but it is actually
      // renamed so we just need to append the stream.
      fcbFileNamePos = Fcb->FileName.Length / sizeof(WCHAR);
    }
    fileNameLength = fcbFileNamePos * sizeof(WCHAR) + renameInfoFileNameLength;
    if (renameContext) {
      RtlCopyMemory(renameContext->FileName, Fcb->FileName.Buffer,
                    fcbFileNamePos * sizeof(WCHAR));
      RtlCopyMemory(renameContext->FileName + fcbFileNamePos,
                    renameInfo->FileName, renameInfoFileNameLength);
    }
  } else if (renameInfo->RootDirectory == NULL || !RootDirectoryFcb) {
    // Fully qualified rename: TargetFileObject holds the full destination path.
    // Strip a single trailing backslash (except on volume root) so directory
    // renames ending in '\' keep canonical FCB keys.
    fileNameLength = targetFileObject->FileName.Length;
    if (fileNameLength > sizeof(WCHAR) &&
        targetFileObject->FileName.Buffer != NULL &&
        targetFileObject->FileName.Buffer[fileNameLength / sizeof(WCHAR) - 1] ==
            L'\\') {
      fileNameLength -= sizeof(WCHAR);
    }
    if (renameContext && fileNameLength > 0) {
      RtlCopyMemory(renameContext->FileName, targetFileObject->FileName.Buffer,
                    fileNameLength);
    }
  } else {
    // Relative rename: RenameInfo only contains the filename. We need to
    // build the full path with the RootDirectory. Using
    // TargetFileObject->RelatedFileObject is possible but not enough in some
    // cases.
    // Note: FASTFAT does not support this type of rename but NTFS does.
    fileNameLength = PopulateRelativeRenamePath(
        &RootDirectoryFcb->FileName,
        renameContext ? renameContext->FileName : NULL, renameInfo->FileName,
        renameInfoFileNameLength);
  }

  if (renameContext) {
    renameContext->FileNameLength = fileNameLength;
    DOKAN_LOG_FINE_IRP(
        RequestContext, "Rename: \"%wZ\" => \"%ls\", Fcb=%p, OpenCount=%lu, UncleanCount=%lu",
        Fcb->FileName, renameContext->FileName, Fcb, Fcb->OpenCount,
        Fcb->UncleanCount);
  }
  return fileNameLength;
}

NTSTATUS
DokanDispatchSetInformation(__in PREQUEST_CONTEXT RequestContext) {

  NTSTATUS status = STATUS_INVALID_PARAMETER;
  PVOID buffer;
  PFILE_OBJECT fileObject;
  PDokanCCB ccb;
  PDokanFCB fcb = NULL;
  ULONG eventLength;
  BOOLEAN isRename = FALSE;
  PFILE_OBJECT targetFileObject = NULL;
  PDokanFCB rootDirectoryFcb = NULL;
  BOOLEAN rootDirectoryFcbLocked = FALSE;
  PFILE_OBJECT rootDirObject = NULL;
  PEVENT_CONTEXT eventContext;
  BOOLEAN isPagingIo = FALSE;
  BOOLEAN fcbLocked = FALSE;

  __try {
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

    buffer = RequestContext->Irp->AssociatedIrp.SystemBuffer;

    isPagingIo = (RequestContext->Irp->Flags & IRP_PAGING_IO);

    fcb = ccb->Fcb;
    ASSERT(fcb != NULL);
    OplockDebugRecordMajorFunction(fcb, IRP_MJ_SET_INFORMATION);
    switch (RequestContext->IrpSp->Parameters.SetFile.FileInformationClass) {
    case FileAllocationInformation: {
      if ((fileObject->SectionObjectPointer != NULL) &&
          (fileObject->SectionObjectPointer->DataSectionObject != NULL)) {

        LARGE_INTEGER AllocationSize =
            ((PFILE_ALLOCATION_INFORMATION)buffer)->AllocationSize;
        if (AllocationSize.QuadPart <
                fcb->AdvancedFCBHeader.AllocationSize.QuadPart &&
            !MmCanFileBeTruncated(fileObject->SectionObjectPointer,
                                  &AllocationSize)) {
          status = STATUS_USER_MAPPED_FILE;
          __leave;
        }
        DOKAN_LOG_FINE_IRP(
            RequestContext, "AllocationSize %lld",
            ((PFILE_ALLOCATION_INFORMATION)buffer)->AllocationSize.QuadPart);
      }
    } break;
    case FileDispositionInformation: {
      PFILE_DISPOSITION_INFORMATION dispositionInfo =
          (PFILE_DISPOSITION_INFORMATION)buffer;
      if (dispositionInfo->DeleteFile == DokanFCBIsPendingDeletion(fcb)) {
        RequestContext->IrpSp->FileObject->DeletePending =
            dispositionInfo->DeleteFile;
        status = STATUS_SUCCESS;
        __leave;
      }
    } break;
    case FileDispositionInformationEx: {
      PFILE_DISPOSITION_INFORMATION_EX dispositionexInfo =
          (PFILE_DISPOSITION_INFORMATION_EX)buffer;
      BOOLEAN deleteRequested =
          (dispositionexInfo->Flags & FILE_DISPOSITION_DELETE) != 0;
      if (deleteRequested == DokanFCBIsPendingDeletion(fcb)) {
        RequestContext->IrpSp->FileObject->DeletePending = deleteRequested;
        status = STATUS_SUCCESS;
        __leave;
      }
    } break;
    case FileEndOfFileInformation: {
      if ((fileObject->SectionObjectPointer != NULL) &&
          (fileObject->SectionObjectPointer->DataSectionObject != NULL)) {

        PFILE_END_OF_FILE_INFORMATION pInfoEoF =
            (PFILE_END_OF_FILE_INFORMATION)buffer;

        if (pInfoEoF->EndOfFile.QuadPart <
                fcb->AdvancedFCBHeader.FileSize.QuadPart &&
            !MmCanFileBeTruncated(fileObject->SectionObjectPointer,
                                  &pInfoEoF->EndOfFile)) {
          status = STATUS_USER_MAPPED_FILE;
          __leave;
        }

        if (!isPagingIo) {
          DokanFlushAndPurgeFcb(RequestContext, fcb, /*FileObject=*/NULL,
                                /*FileOffset=*/NULL, /*Length=*/0,
                                /*Purge=*/TRUE, /*FlushImageSection=*/FALSE);
        }
      }
      DOKAN_LOG_FINE_IRP(
          RequestContext, "EndOfFile %lld",
          ((PFILE_END_OF_FILE_INFORMATION)buffer)->EndOfFile.QuadPart);
    } break;
    case FilePositionInformation: {
      PFILE_POSITION_INFORMATION posInfo;

      posInfo = (PFILE_POSITION_INFORMATION)
                    RequestContext->Irp->AssociatedIrp.SystemBuffer;
      ASSERT(posInfo != NULL);

      DOKAN_LOG_FINE_IRP(RequestContext, "FilePositionInformation %lld",
                         posInfo->CurrentByteOffset.QuadPart);
      fileObject->CurrentByteOffset = posInfo->CurrentByteOffset;

      status = STATUS_SUCCESS;

      __leave;
    } break;
    case FileRenameInformation:
    case FileRenameInformationEx:
      if (isPagingIo) {
        status = STATUS_INVALID_PARAMETER;
        __leave;
      }
      // Reject directory renames while any descendant has an open handle or
      // admitted in-flight create ([MS-FSA] 2.1.5.15.12), before flushing or
      // acquiring any FCB lock.
      if (DokanFCBFlagsIsSet(fcb, DOKAN_FILE_DIRECTORY) &&
          DokanHasOpenDescendantFcb(RequestContext->Vcb, fcb)) {
        DOKAN_LOG_FINE_IRP(
            RequestContext,
            "Rejecting directory rename for FCB=%p: open descendant exists",
            fcb);
        status = STATUS_ACCESS_DENIED;
        __leave;
      }
      isRename = TRUE;
      /* Flush any opened files before doing a rename
       * of the parent directory or the specific file
       */
      targetFileObject = RequestContext->IrpSp->Parameters.SetFile.FileObject;
      if (targetFileObject != NULL) {
        DOKAN_LOG_FINE_IRP(RequestContext,
                           "FileObject Specified so perform flush %p \"%wZ\"",
                           targetFileObject, &(targetFileObject->FileName));
        PDokanCCB targetCcb = (PDokanCCB)targetFileObject->FsContext2;
        ASSERT(targetCcb != NULL);
        PDokanFCB targetFcb = (PDokanFCB)targetCcb->Fcb;
        FlushAllCachedFcb(RequestContext, targetFcb, targetFileObject);
      }
      FlushAllCachedFcb(RequestContext, fcb, fileObject);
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

    // When this IRP is not handled in switch case, calculate the size of
    // EVENT_CONTEXT: fixed header plus FileInformation buffer size.
    eventLength = sizeof(EVENT_CONTEXT);
    if (RequestContext->IrpSp->Parameters.SetFile.Length >
        MAXULONG - eventLength) {
      DOKAN_LOG_FINE_IRP(RequestContext, "Invalid SetFile Length received");
      status = STATUS_INSUFFICIENT_RESOURCES;
      __leave;
    }
    eventLength += RequestContext->IrpSp->Parameters.SetFile.Length;

    if (isRename) {
      PFILE_RENAME_INFORMATION renameInfo =
          (PFILE_RENAME_INFORMATION)
              RequestContext->Irp->AssociatedIrp.SystemBuffer;
      if (renameInfo->RootDirectory != NULL) {
        // Relative rename
        status = ObReferenceObjectByHandle(
            renameInfo->RootDirectory, /*DesiredAccess=*/0, *IoFileObjectType,
            RequestContext->Irp->RequestorMode, (PVOID*)&rootDirObject, NULL);
        if (!NT_SUCCESS(status)) {
          DOKAN_LOG_FINE_IRP(RequestContext,
                             "Failed to get RootDirectory object - %s",
                             DokanGetNTSTATUSStr(status));
          __leave;
        }
        // TODO: Create a helper to get FCB directly from FsContext2
        PDokanCCB rootDirectoryCcb = (PDokanCCB)rootDirObject->FsContext2;
        if (DokanCheckCCB(RequestContext, rootDirectoryCcb)) {
          rootDirectoryFcb = (PDokanFCB)rootDirectoryCcb->Fcb;
          ASSERT(rootDirectoryFcb != NULL);
          DokanFCBLockRO(rootDirectoryFcb);
          rootDirectoryFcbLocked = TRUE;
          DOKAN_LOG_FINE_IRP(RequestContext, "RootDirectory FCB %p \"%wZ\"",
                             rootDirectoryFcb, rootDirectoryFcb->FileName);
          // NTFS does not seem to support relative stream rename. In our case
          // we do our best but having a FileName without the base is clearly
          // invalid.
          if (renameInfo->FileNameLength >= sizeof(WCHAR) &&
              renameInfo->FileName[0] == L':') {
            status = STATUS_INVALID_PARAMETER;
            __leave;
          }
        } else {
          ObDereferenceObject(rootDirObject);
        }
      }
      // This is a dry run just to get the needed size to AllocateEventContext
      ULONG renameFileNameLength = PopulateRenameEventInformations(
          RequestContext, fcb, NULL, rootDirectoryFcb);
      if (renameFileNameLength > MAXULONG - eventLength) {
        DOKAN_LOG_FINE_IRP(RequestContext,
                           "Invalid destination FileName length %lu",
                           renameFileNameLength);
        status = STATUS_INSUFFICIENT_RESOURCES;
        __leave;
      }
      eventLength += renameFileNameLength;
    }

    eventContext = AllocateEventContext(RequestContext, eventLength, ccb);
    if (eventContext == NULL) {
      status = STATUS_INSUFFICIENT_RESOURCES;
      __leave;
    }

    eventContext->Context = ccb->UserContext;

    eventContext->Operation.SetFile.FileInformationClass =
        RequestContext->IrpSp->Parameters.SetFile.FileInformationClass;

    // the size of FileInformation
    eventContext->Operation.SetFile.BufferLength =
        RequestContext->IrpSp->Parameters.SetFile.Length;

    // the offset from beginning of structure to fill FileInfo
    eventContext->Operation.SetFile.BufferOffset = sizeof(EVENT_CONTEXT);

    if (isRename) {
      PopulateRenameEventInformations(RequestContext, fcb, eventContext,
                                      rootDirectoryFcb);
    } else {
      // copy FileInformation
      RtlCopyMemory(
          (PCHAR)eventContext + eventContext->Operation.SetFile.BufferOffset,
          RequestContext->Irp->AssociatedIrp.SystemBuffer,
          RequestContext->IrpSp->Parameters.SetFile.Length);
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
          DOKAN_LOG_FINE_IRP(RequestContext,
                             "FsRtlCheckOplock returned STATUS_PENDING");
        } else {
          DokanFreeEventContext(eventContext);
        }
        __leave;
      }
    }

    // register this IRP to waiting IRP list and make it pending status
    status = DokanRegisterPendingIrp(RequestContext, eventContext);

  } __finally {
    if (rootDirectoryFcbLocked) {
      DokanFCBUnlock(rootDirectoryFcb);
      ObDereferenceObject(rootDirObject);
    }
    if (fcbLocked)
      DokanFCBUnlock(fcb);
  }

  return status;
}

// Returns the last index, |i|, so that [0, i] represents the range of the path
// to the parent directory. For example, if |fileName| is |C:\temp\text.txt|,
// returns 7 (the index of |\| right before |text.txt|).
//
// Returns -1 if no '\\' is found,
LONG GetParentDirectoryEndingIndex(PUNICODE_STRING fileName) {
  if (fileName == NULL || fileName->Buffer == NULL ||
      fileName->Length < sizeof(WCHAR)) {
    return -1;
  }
  // If the path ends with L'\\' (in which case, this is a directory, that last
  // '\\' character can be ignored.)
  LONG lastIndex = (LONG)(fileName->Length / sizeof(WCHAR)) - 1;
  if (fileName->Buffer[lastIndex] == L'\\') {
    lastIndex--;
  }
  for (LONG index = lastIndex; index >= 0; index--) {
    if (fileName->Buffer[index] == L'\\') {
      return index;
    }
  }
  // There is no '\\' found.
  return -1;
}

// Returns |TRUE| if |fileName1| and |fileName2| represent paths to two
// files/folders that are in the same directory.
BOOLEAN IsInSameDirectory(PUNICODE_STRING fileName1,
                          PUNICODE_STRING fileName2) {
  LONG parentEndingIndex = GetParentDirectoryEndingIndex(fileName1);
  if (parentEndingIndex != GetParentDirectoryEndingIndex(fileName2)) {
    return FALSE;
  }
  for (LONG i = 0; i < parentEndingIndex; i++) {
    // TODO: This code assumes case sensitive, which is not always
    // true. As of now we do not know if the user is in case sensitive or case
    // insensitive mode.
    if (fileName1->Buffer[i] != fileName2->Buffer[i]) {
      return FALSE;
    }
  }
  return TRUE;
}

static _Success_(NT_SUCCESS(return)) NTSTATUS
    DokanPrepareRenameCompletionBuffer(__in PREQUEST_CONTEXT RequestContext,
                                       __in PEVENT_INFORMATION EventInfo,
                                       _Outptr_ PVOID *OutBuffer,
                                       __out PUSHORT OutLength) {
  *OutBuffer = NULL;
  *OutLength = 0;

  if (EventInfo->BufferLength == 0 ||
      EventInfo->BufferLength > MAXUSHORT - sizeof(WCHAR) ||
      (EventInfo->BufferLength % sizeof(WCHAR)) != 0) {
    return STATUS_INVALID_PARAMETER;
  }

  // Copy new file name, canonicalizing trailing :$DATA / ::$DATA suffixes
  // when alternate streams are enabled so Vcb->FcbTable keys stay aligned
  // with DokanComputeCreateLookupKey.
  size_t canonicalLength = EventInfo->BufferLength;
  if (RequestContext->Dcb->UseAltStream) {
    canonicalLength = DokanCoreTrimDefaultDataStream(
        (const uint16_t *)EventInfo->Buffer, EventInfo->BufferLength);
  }
  PVOID buffer = DokanAllocZero(canonicalLength + sizeof(WCHAR));
  if (buffer == NULL) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  RtlCopyMemory(buffer, EventInfo->Buffer, canonicalLength);
  *OutBuffer = buffer;
  *OutLength = (USHORT)canonicalLength;
  return STATUS_SUCCESS;
}

VOID DokanCompleteSetInformation(__in PREQUEST_CONTEXT RequestContext,
                                 __in PEVENT_INFORMATION EventInfo) {
  PDokanCCB ccb;
  PDokanFCB fcb = NULL;
  UNICODE_STRING oldFileName;
  PVOID renameBuffer = NULL;
  USHORT renameLength = 0;
  BOOLEAN fcbLocked = FALSE;
  BOOLEAN vcbLocked = FALSE;
  FILE_INFORMATION_CLASS infoClass;

  __try {
    RequestContext->Irp->IoStatus.Information = EventInfo->BufferLength;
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
    // to avoid deadlock with Mm/Cc and unlocked FCB FileName reads.
    if (BooleanFlagOn(RequestContext->Irp->Flags, IRP_PAGING_IO)) {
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
      NTSTATUS prepStatus = DokanPrepareRenameCompletionBuffer(
          RequestContext, EventInfo, &renameBuffer, &renameLength);
      if (!NT_SUCCESS(prepStatus)) {
        if (prepStatus == STATUS_INVALID_PARAMETER) {
          RequestContext->Irp->IoStatus.Information = 0;
        }
        RequestContext->Irp->IoStatus.Status = prepStatus;
        __leave;
      }
      DokanVCBLockRW(RequestContext->Vcb);
      vcbLocked = TRUE;
      UNICODE_STRING newName =
          DokanWrapUnicodeString((PWCH)renameBuffer, renameLength);
      DokanDetachConflictingRenameTargetLocked(RequestContext->Vcb, fcb,
                                               &newName);
    }
    DokanFCBLockRW(fcb);
    fcbLocked = TRUE;

    switch (infoClass) {
    case FileDispositionInformation:
    case FileDispositionInformationEx: {
      if (EventInfo->Operation.Delete.DeletePending) {
        if (!MmFlushImageSection(&fcb->SectionObjectPointers,
                                 MmFlushForDelete)) {
          DOKAN_LOG_FINE_IRP(RequestContext, "Cannot delete user mapped image");
          RequestContext->Irp->IoStatus.Status = STATUS_CANNOT_DELETE;
        } else {
          DokanFCBFlagsSetBit(fcb, DOKAN_FCB_STATE_DELETE_PENDING);
          DOKAN_LOG_FINE_IRP(RequestContext,
                             "FileObject->DeletePending = TRUE");
          RequestContext->IrpSp->FileObject->DeletePending = TRUE;
        }
      } else {
        DokanFCBFlagsClearBit(fcb, DOKAN_FCB_STATE_DELETE_PENDING);
        DOKAN_LOG_FINE_IRP(RequestContext, "FileObject->DeletePending = FALSE");
        RequestContext->IrpSp->FileObject->DeletePending = FALSE;
      }
      break;
    }
    case FileRenameInformation:
    case FileRenameInformationEx: {
      NT_ASSERT(renameBuffer != NULL);
      // Process rename
      oldFileName =
          DokanWrapUnicodeString(fcb->FileName.Buffer, fcb->FileName.Length);
      DokanRenameFcb(RequestContext, fcb, (PWCH)renameBuffer, renameLength);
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
      if (IsInSameDirectory(&oldFileName, &fcb->FileName)) {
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
      DokanFree(oldFileName.Buffer);
    } break;
    case FileValidDataLengthInformation:
      DokanNotifyReportChange(RequestContext, fcb, FILE_NOTIFY_CHANGE_SIZE,
                              FILE_ACTION_MODIFIED);
      break;
    }

  } __finally {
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