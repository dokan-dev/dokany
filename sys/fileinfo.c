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
#include "core/wire_validate.h"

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

// Compile-time layout invariants for the 10 fixed-size forwarded
// IRP_MJ_QUERY_INFORMATION classes and FILE_STREAM_INFORMATION (matching
// dokan/fileinfo.c and WDK <ntifs.h>).
_Static_assert(sizeof(FILE_BASIC_INFORMATION) == 40u,
               "FILE_BASIC_INFORMATION size mismatch");
_Static_assert(sizeof(FILE_STANDARD_INFORMATION) == 24u,
               "FILE_STANDARD_INFORMATION size mismatch");
_Static_assert(sizeof(FILE_INTERNAL_INFORMATION) == 8u,
               "FILE_INTERNAL_INFORMATION size mismatch");
_Static_assert(sizeof(FILE_EA_INFORMATION) == 4u,
               "FILE_EA_INFORMATION size mismatch");
_Static_assert(sizeof(FILE_NETWORK_OPEN_INFORMATION) == 56u,
               "FILE_NETWORK_OPEN_INFORMATION size mismatch");
_Static_assert(sizeof(FILE_ATTRIBUTE_TAG_INFORMATION) == 8u,
               "FILE_ATTRIBUTE_TAG_INFORMATION size mismatch");
_Static_assert(sizeof(FILE_STANDARD_LINK_INFORMATION) == 12u,
               "FILE_STANDARD_LINK_INFORMATION size mismatch");
_Static_assert(sizeof(FILE_ID_INFORMATION) == 24u,
               "FILE_ID_INFORMATION size mismatch");
_Static_assert(sizeof(FILE_STAT_INFORMATION) == 72u,
               "FILE_STAT_INFORMATION size mismatch");
_Static_assert(sizeof(FILE_STAT_LX_INFORMATION) == 96u,
               "FILE_STAT_LX_INFORMATION size mismatch");
_Static_assert(FIELD_OFFSET(FILE_STAT_INFORMATION, AllocationSize) == 40 &&
                   RTL_FIELD_SIZE(FILE_STAT_INFORMATION, AllocationSize) ==
                       sizeof(LARGE_INTEGER) &&
                   FIELD_OFFSET(FILE_STAT_INFORMATION, EndOfFile) == 48 &&
                   RTL_FIELD_SIZE(FILE_STAT_INFORMATION, EndOfFile) ==
                       sizeof(LARGE_INTEGER) &&
                   FIELD_OFFSET(FILE_STAT_LX_INFORMATION, AllocationSize) ==
                       40 &&
                   RTL_FIELD_SIZE(FILE_STAT_LX_INFORMATION, AllocationSize) ==
                       sizeof(LARGE_INTEGER) &&
                   FIELD_OFFSET(FILE_STAT_LX_INFORMATION, EndOfFile) == 48 &&
                   RTL_FIELD_SIZE(FILE_STAT_LX_INFORMATION, EndOfFile) ==
                       sizeof(LARGE_INTEGER),
               "FILE_STAT*_INFORMATION size-field layout mismatch");
_Static_assert(
    FIELD_OFFSET(FILE_STREAM_INFORMATION, NextEntryOffset) == 0 &&
        RTL_FIELD_SIZE(FILE_STREAM_INFORMATION, NextEntryOffset) ==
            sizeof(uint32_t) &&
        FIELD_OFFSET(FILE_STREAM_INFORMATION, StreamNameLength) == 4 &&
        RTL_FIELD_SIZE(FILE_STREAM_INFORMATION, StreamNameLength) ==
            sizeof(uint32_t) &&
        FIELD_OFFSET(FILE_STREAM_INFORMATION, StreamSize) == 8 &&
        RTL_FIELD_SIZE(FILE_STREAM_INFORMATION, StreamSize) ==
            sizeof(LARGE_INTEGER) &&
        FIELD_OFFSET(FILE_STREAM_INFORMATION, StreamAllocationSize) == 16 &&
        RTL_FIELD_SIZE(FILE_STREAM_INFORMATION, StreamAllocationSize) ==
            sizeof(LARGE_INTEGER) &&
        FIELD_OFFSET(FILE_STREAM_INFORMATION, StreamName) == 24 &&
        _Alignof(FILE_STREAM_INFORMATION) == sizeof(ULONGLONG),
    "FILE_STREAM_INFORMATION layout mismatch");

// Returns TRUE only for query classes whose completion calls
// DokanPublishQueryFileSizes, so non-publishing fixed-size classes do not
// snapshot Fcb->SizeEpoch.
static BOOLEAN DokanIsSizePublishingQueryClass(
    __in FILE_INFORMATION_CLASS InfoClass) {
  return (BOOLEAN)(InfoClass == FileAllInformation ||
                   InfoClass == FileStandardInformation ||
                   InfoClass == FileNetworkOpenInformation);
}

// Returns the exact reply byte length for each supported fixed-size forwarded
// IRP_MJ_QUERY_INFORMATION class, or 0 for variable-length, kernel-handled, or
// unsupported classes. Keep in sync with DokanIsLockFreeQueryInfoIrp
// (sys/event.c) and DokanEndDispatchGetFileInformation (dokan/fileinfo.c).
static ULONG DokanGetExactFixedQueryReplyLength(
    __in FILE_INFORMATION_CLASS InfoClass) {
  switch (InfoClass) {
    case FileBasicInformation:
      return (ULONG)sizeof(FILE_BASIC_INFORMATION);
    case FileStandardInformation:
      return (ULONG)sizeof(FILE_STANDARD_INFORMATION);
    case FileInternalInformation:
      return (ULONG)sizeof(FILE_INTERNAL_INFORMATION);
    case FileEaInformation:
      return (ULONG)sizeof(FILE_EA_INFORMATION);
    case FileNetworkOpenInformation:
      return (ULONG)sizeof(FILE_NETWORK_OPEN_INFORMATION);
    case FileAttributeTagInformation:
      return (ULONG)sizeof(FILE_ATTRIBUTE_TAG_INFORMATION);
    case FileStandardLinkInformation:
      return (ULONG)sizeof(FILE_STANDARD_LINK_INFORMATION);
    case FileIdInformation:
      return (ULONG)sizeof(FILE_ID_INFORMATION);
    case FileStatInformation:
      return (ULONG)sizeof(FILE_STAT_INFORMATION);
    case FileStatLxInformation:
      return (ULONG)sizeof(FILE_STAT_LX_INFORMATION);
    default:
      return 0u;
  }
}

// Matches DokanEndDispatchGetFileInformation (dokan/fileinfo.c) for classes
// outside the supported IRP_MJ_QUERY_INFORMATION allowlist.
static NTSTATUS DokanGetUnsupportedQueryInfoStatus(
    __in FILE_INFORMATION_CLASS InfoClass) {
  if (InfoClass == FileAlternateNameInformation ||
      InfoClass == FileCompressionInformation) {
    return STATUS_NOT_IMPLEMENTED;
  }
  return STATUS_INVALID_PARAMETER;
}

// Validates the allowlist and caller output buffer for IRP_MJ_QUERY_INFORMATION
// classes not handled directly in the kernel. Returns STATUS_SUCCESS only when
// the IRP may be forwarded to user mode.
static NTSTATUS DokanValidateForwardedQueryDispatch(
    __in PREQUEST_CONTEXT RequestContext,
    __in FILE_INFORMATION_CLASS InfoClass) {
  const PVOID systemBuffer = RequestContext->Irp->AssociatedIrp.SystemBuffer;
  const ULONG bufferLen = RequestContext->IrpSp->Parameters.QueryFile.Length;

  if (InfoClass == FileAllInformation) {
    // Validate the fixed header directly instead of calling
    // PrepareOutputHelper, which would zero-fill SystemBuffer and wipe the
    // I/O-manager-prefilled AccessInformation, ModeInformation, and
    // AlignmentInformation sub-structures.
    if (bufferLen <
        (ULONG)FIELD_OFFSET(FILE_ALL_INFORMATION, NameInformation.FileName)) {
      return STATUS_BUFFER_TOO_SMALL;
    }
    return (systemBuffer != NULL) ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
  }

  if (InfoClass == FileStreamInformation) {
    if (RequestContext->Dcb == NULL || !RequestContext->Dcb->UseAltStream) {
      DOKAN_LOG_FINE_IRP(RequestContext, "Alternate stream disabled");
      return STATUS_INVALID_PARAMETER;
    }
    // Match DispatchQueryInformation (dokan/fileinfo.c) for sub-header
    // kernel-mode IRPs; user-mode NtQueryInformationFile enforces
    // sizeof(FILE_STREAM_INFORMATION) before reaching the FSD.
    if (bufferLen < (ULONG)FIELD_OFFSET(FILE_STREAM_INFORMATION, StreamName)) {
      return STATUS_BUFFER_TOO_SMALL;
    }
    return (systemBuffer != NULL) ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
  }

  const ULONG exactLen = DokanGetExactFixedQueryReplyLength(InfoClass);
  if (exactLen == 0u) {
    const NTSTATUS rejectStatus = DokanGetUnsupportedQueryInfoStatus(InfoClass);
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Unsupported FileInfoClass=%s (0x%lx, status=0x%08lx)",
                       DokanGetFileInformationClassStr(InfoClass),
                       (ULONG)InfoClass, (ULONG)rejectStatus);
    return rejectStatus;
  }

  if (bufferLen < exactLen) {
    return STATUS_INFO_LENGTH_MISMATCH;
  }
  if (systemBuffer == NULL) {
    return STATUS_INVALID_PARAMETER;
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
    RequestContext->Irp->IoStatus.Information = 0;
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
    if (fcb == NULL) {
      status = STATUS_INVALID_PARAMETER;
      __leave;
    }

    OplockDebugRecordMajorFunction(fcb, IRP_MJ_QUERY_INFORMATION);
    switch (infoClass) {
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
          RequestContext->Irp->IoStatus.Information = 0;
          status = STATUS_INVALID_PARAMETER;
          __leave;
        }

        // set the current file offset
        posInfo->CurrentByteOffset = fileObject->CurrentByteOffset;
        status = STATUS_SUCCESS;
        __leave;
      } break;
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
        status = DokanValidateForwardedQueryDispatch(RequestContext, infoClass);
        if (!NT_SUCCESS(status)) {
          __leave;
        }
        break;
    }

    // Forward allowlisted non-kernel query classes to user mode.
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
    if (DokanIsSizePublishingQueryClass(infoClass)) {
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
    // Keep in sync with DokanFileAllReplyMayBumpSizeEpoch /
    // DokanClassifySizeEpochEffect (sys/event.c).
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

static BOOLEAN DokanIsForwardedQueryClass(
    __in const REQUEST_CONTEXT *RequestContext,
    __in FILE_INFORMATION_CLASS InfoClass, __in ULONG ExactFixedLen) {
  if (ExactFixedLen > 0u || InfoClass == FileAllInformation) {
    return TRUE;
  }
  return (BOOLEAN)(InfoClass == FileStreamInformation &&
                   RequestContext->Dcb != NULL &&
                   RequestContext->Dcb->UseAltStream != 0);
}

static BOOLEAN DokanGetQuerySizeOffsets(__in FILE_INFORMATION_CLASS InfoClass,
                                        __out PULONG AllocationSizeOffset,
                                        __out PULONG EndOfFileOffset) {
  switch (InfoClass) {
    case FileAllInformation:
      *AllocationSizeOffset = (ULONG)FIELD_OFFSET(
          FILE_ALL_INFORMATION, StandardInformation.AllocationSize);
      *EndOfFileOffset = (ULONG)FIELD_OFFSET(FILE_ALL_INFORMATION,
                                             StandardInformation.EndOfFile);
      return TRUE;
    case FileStandardInformation:
      *AllocationSizeOffset =
          (ULONG)FIELD_OFFSET(FILE_STANDARD_INFORMATION, AllocationSize);
      *EndOfFileOffset =
          (ULONG)FIELD_OFFSET(FILE_STANDARD_INFORMATION, EndOfFile);
      return TRUE;
    case FileNetworkOpenInformation:
      *AllocationSizeOffset =
          (ULONG)FIELD_OFFSET(FILE_NETWORK_OPEN_INFORMATION, AllocationSize);
      *EndOfFileOffset =
          (ULONG)FIELD_OFFSET(FILE_NETWORK_OPEN_INFORMATION, EndOfFile);
      return TRUE;
    case FileStatInformation:
      *AllocationSizeOffset =
          (ULONG)FIELD_OFFSET(FILE_STAT_INFORMATION, AllocationSize);
      *EndOfFileOffset = (ULONG)FIELD_OFFSET(FILE_STAT_INFORMATION, EndOfFile);
      return TRUE;
    case FileStatLxInformation:
      *AllocationSizeOffset =
          (ULONG)FIELD_OFFSET(FILE_STAT_LX_INFORMATION, AllocationSize);
      *EndOfFileOffset =
          (ULONG)FIELD_OFFSET(FILE_STAT_LX_INFORMATION, EndOfFile);
      return TRUE;
    default:
      *AllocationSizeOffset = 0u;
      *EndOfFileOffset = 0u;
      return FALSE;
  }
}

// Rejects negative AllocationSize or EndOfFile in a query reply payload before
// copying to SystemBuffer or updating AdvancedFCBHeader. Reads via
// RtlCopyMemory to avoid unaligned 64-bit loads on ARM64.
static BOOLEAN DokanValidateQueryReplySizes(
    __in PREQUEST_CONTEXT RequestContext, __in FILE_INFORMATION_CLASS InfoClass,
    _In_reads_bytes_(ReplyLength) const UCHAR *ReplyPayload,
    __in ULONG ReplyLength) {
  ULONG allocOffset = 0u;
  ULONG eofOffset = 0u;
  if (!DokanGetQuerySizeOffsets(InfoClass, &allocOffset, &eofOffset)) {
    return TRUE;
  }
  if (ReplyLength < (ULONG)sizeof(LARGE_INTEGER) ||
      allocOffset > ReplyLength - (ULONG)sizeof(LARGE_INTEGER) ||
      eofOffset > ReplyLength - (ULONG)sizeof(LARGE_INTEGER)) {
    return FALSE;
  }
  LARGE_INTEGER allocationSize = {0};
  LARGE_INTEGER endOfFile = {0};
  RtlCopyMemory(&allocationSize, ReplyPayload + allocOffset,
                sizeof(allocationSize));
  RtlCopyMemory(&endOfFile, ReplyPayload + eofOffset, sizeof(endOfFile));
  if (allocationSize.QuadPart < 0 || endOfFile.QuadPart < 0) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Rejecting negative QueryInformation sizes InfoClass=%s "
                       "AllocationSize=%lld EndOfFile=%lld",
                       DokanGetFileInformationClassStr(InfoClass),
                       allocationSize.QuadPart, endOfFile.QuadPart);
    return FALSE;
  }
  return TRUE;
}

// Validates a METHOD_BUFFERED FileStreamInformation reply payload (already
// bounded against EventInfo->Length by DokanCoreValidateReplyPayload and
// against QueryFile.Length by the caller). Strictly lock-free because
// FileStreamInformation drains in LockFreeQueryList (sys/event.c).
static BOOLEAN DokanValidateStreamInfoReply(
    __in PREQUEST_CONTEXT RequestContext,
    _In_reads_bytes_(ReplyLength) const UCHAR *ReplyPayload,
    __in ULONG ReplyLength) {
  // Zero-length replies are valid for both STATUS_SUCCESS (no streams, such as
  // a plain directory) and STATUS_BUFFER_OVERFLOW (first entry does not fit,
  // matching DokanEndDispatchFindStreams in dokan/fileinfo.c).
  if (ReplyLength == 0u) {
    return TRUE;
  }

  const uint32_t nameOffset =
      (uint32_t)FIELD_OFFSET(FILE_STREAM_INFORMATION, StreamName);
  if (!DokanCoreValidateDirEntryChain(
          (const uint8_t *)ReplyPayload, (uint32_t)ReplyLength,
          (uint32_t)FIELD_OFFSET(FILE_STREAM_INFORMATION, StreamNameLength),
          nameOffset, (uint32_t)_Alignof(FILE_STREAM_INFORMATION),
          /*allow_truncated_single_entry=*/false, /*allow_colon=*/true)) {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Rejecting malformed FileStreamInformation chain ReplyLen=%lu",
        ReplyLength);
    return FALSE;
  }

  uint32_t pos = 0u;
  while ((uint32_t)ReplyLength - pos >= nameOffset) {
    const UCHAR *entry = ReplyPayload + pos;
    uint32_t nextOffset = 0u;
    LARGE_INTEGER streamSize = {0};
    LARGE_INTEGER streamAllocSize = {0};
    RtlCopyMemory(&nextOffset, entry, sizeof(nextOffset));
    RtlCopyMemory(&streamSize,
                  entry + FIELD_OFFSET(FILE_STREAM_INFORMATION, StreamSize),
                  sizeof(streamSize));
    RtlCopyMemory(
        &streamAllocSize,
        entry + FIELD_OFFSET(FILE_STREAM_INFORMATION, StreamAllocationSize),
        sizeof(streamAllocSize));
    if (streamSize.QuadPart < 0 || streamAllocSize.QuadPart < 0) {
      DOKAN_LOG_FINE_IRP(
          RequestContext,
          "Rejecting negative FileStreamInformation size offset=%lu "
          "StreamSize=%lld StreamAllocationSize=%lld",
          (ULONG)pos, streamSize.QuadPart, streamAllocSize.QuadPart);
      return FALSE;
    }
    if (nextOffset == 0u) {
      return TRUE;
    }
    if (nextOffset < nameOffset || nextOffset > (uint32_t)ReplyLength - pos) {
      return FALSE;
    }
    pos += nextOffset;
  }
  return FALSE;
}

static BOOLEAN DokanValidateQueryReplyPayload(
    __in PREQUEST_CONTEXT RequestContext, __in FILE_INFORMATION_CLASS InfoClass,
    __in ULONG ExactFixedLen,
    _In_reads_bytes_(ReplyLength) const UCHAR *ReplyPayload,
    __in ULONG ReplyLength) {
  if (InfoClass == FileStreamInformation) {
    return DokanValidateStreamInfoReply(RequestContext, ReplyPayload,
                                        ReplyLength);
  }
  if (ReplyLength != ExactFixedLen) {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Invalid fixed QueryInformation reply length InfoClass=%s "
        "BufferLen=%lu ReplyLen=%lu ExpectedLen=%lu",
        DokanGetFileInformationClassStr(InfoClass),
        RequestContext->IrpSp->Parameters.QueryFile.Length, ReplyLength,
        ExactFixedLen);
    return FALSE;
  }
  return DokanValidateQueryReplySizes(RequestContext, InfoClass, ReplyPayload,
                                      ReplyLength);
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
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Short FileAllInformation reply BufferLen=%lu ReplyLen=%lu MinLen=%lu",
        RequestContext->IrpSp->Parameters.QueryFile.Length, ReplyLength,
        headerBytes);
    RequestContext->Irp->IoStatus.Information = 0;
    RequestContext->Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
    return;
  }
  if (!DokanValidateQueryReplySizes(RequestContext, FileAllInformation,
                                    ReplyPayload, ReplyLength)) {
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
      (BOOLEAN)(DokanFCBIsPendingDeletion(Fcb) || DokanFCBIsPosixUnlinked(Fcb));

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

// Classes allowlisted in DokanIsLockFreeQueryInfoIrp (sys/event.c) drain ahead
// of CompleteList and must not acquire any FCB/VCB ERESOURCE here (only
// FileAllInformation may lock Fcb->MainResource). Keep
// DokanIsSizePublishingQueryReply (sys/event.c) in sync if another allowlisted
// class begins calling DokanPublishQueryFileSizes.
VOID DokanCompleteQueryInformation(__in PREQUEST_CONTEXT RequestContext,
                                   __in PEVENT_INFORMATION EventInfo) {
  RequestContext->Irp->IoStatus.Information = 0;

  PFILE_OBJECT fileObject = RequestContext->IrpSp->FileObject;
  DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p", fileObject);

  PDokanCCB ccb =
      (fileObject != NULL) ? (PDokanCCB)fileObject->FsContext2 : NULL;
  ASSERT(ccb != NULL);
  if (ccb == NULL || ccb->Fcb == NULL) {
    RequestContext->Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
    return;
  }

  PDokanFCB fcb = ccb->Fcb;
  PVOID buffer = RequestContext->Irp->AssociatedIrp.SystemBuffer;
  const ULONG bufferLen = RequestContext->IrpSp->Parameters.QueryFile.Length;
  const FILE_INFORMATION_CLASS infoClass =
      RequestContext->IrpSp->Parameters.QueryFile.FileInformationClass;
  const ULONG exactFixedLen = DokanGetExactFixedQueryReplyLength(infoClass);

  // Defensive completion-side allowlist mirroring
  // DokanValidateForwardedQueryDispatch.
  if (!DokanIsForwardedQueryClass(RequestContext, infoClass, exactFixedLen)) {
    const NTSTATUS rejectStatus = DokanGetUnsupportedQueryInfoStatus(infoClass);
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Rejecting QueryInformation reply for unsupported InfoClass=%s "
        "(0x%lx) Status=0x%08lx",
        DokanGetFileInformationClassStr(infoClass), (ULONG)infoClass,
        (ULONG)rejectStatus);
    RequestContext->Irp->IoStatus.Status = rejectStatus;
    return;
  }

  // Inspect status before checking EventInfo->BufferLength against bufferLen so
  // non-output NT_WARNING/NT_ERROR replies preserve their status with
  // Information == 0 and non-zero NT_SUCCESS replies are rejected as
  // STATUS_INVALID_PARAMETER.
  const NTSTATUS status = EventInfo->Status;
  if (NT_SUCCESS(status) && status != STATUS_SUCCESS) {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Rejecting non-zero NT_SUCCESS QueryInformation reply InfoClass=%s "
        "Status=0x%08lx",
        DokanGetFileInformationClassStr(infoClass), (ULONG)status);
    RequestContext->Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
    return;
  }

  const BOOLEAN allowsOutput = (BOOLEAN)(status == STATUS_SUCCESS ||
                                         (infoClass == FileStreamInformation &&
                                          status == STATUS_BUFFER_OVERFLOW));
  if (!allowsOutput) {
    RequestContext->Irp->IoStatus.Status = status;
    return;
  }

  // Buffer is not specified or smaller than the returned payload.
  const ULONG replyLen = EventInfo->BufferLength;
  if (bufferLen == 0u || buffer == NULL || bufferLen < replyLen) {
    RequestContext->Irp->IoStatus.Status = STATUS_INSUFFICIENT_RESOURCES;
    return;
  }

  // Address the variable-length tail via FIELD_OFFSET rather than the fixed
  // 8-byte EventInfo->Buffer array member. ValidateReplyBatch already verified
  // EventInfo->BufferLength fits within EventInfo->Length.
  const UCHAR *replyPayload =
      (const UCHAR *)EventInfo + FIELD_OFFSET(EVENT_INFORMATION, Buffer);

  if (infoClass == FileAllInformation) {
    DokanCompleteFileAllInformation(RequestContext, fcb, replyPayload, replyLen,
                                    (PFILE_ALL_INFORMATION)buffer);
    return;
  }

  if (!DokanValidateQueryReplyPayload(RequestContext, infoClass, exactFixedLen,
                                      replyPayload, replyLen)) {
    RequestContext->Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
    return;
  }

  if (replyLen > 0u) {
    RtlCopyMemory(buffer, replyPayload, replyLen);
    if (replyLen < bufferLen) {
      RtlZeroMemory((PUCHAR)buffer + replyLen, bufferLen - replyLen);
    }
  }
  RequestContext->Irp->IoStatus.Information = replyLen;
  RequestContext->Irp->IoStatus.Status = status;

  if (infoClass == FileStandardInformation) {
    PFILE_STANDARD_INFORMATION standardInfo =
        (PFILE_STANDARD_INFORMATION)buffer;
    standardInfo->DeletePending = (BOOLEAN)(DokanFCBIsPendingDeletion(fcb) ||
                                            DokanFCBIsPosixUnlinked(fcb));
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

// Centralizes checked cache flush, paging-I/O drain fence, and optional cache
// purge / cache-map teardown for an FCB. Callers must run at <= APC_LEVEL and
// must not hold Vcb->Resource, PagingIoResource, or MainResource shared
// (recursive exclusive is allowed). Holds MainResource RW across
// DataSectionObject flush/purge/uninit (paging I/O paths take no MainResource;
// cancel and batch-completion loops drain paging I/O first and defer
// CREATE/CLEANUP cancel off-thread). Saturating all pull threads waiting on
// MainResource (or Vcb->Resource RW held by a blocked rename completion, e.g.
// SingleThread) stalls a flush until IrpTimeout.
//
// Returns CcFlushCache's IoStatus.Status, STATUS_NO_SUCH_DEVICE when writeback
// is skipped because unmount is pending, or STATUS_SUCCESS when Fcb or
// DataSectionObject is NULL. When CcFlushCache fails on a live volume, skips
// CcPurgeCacheSection so dirty pages remain resident in DataSectionObject,
// while still calling CcUninitializeCacheMap (TruncateSize == NULL) when
// Purge is TRUE and FileObject is non-NULL.
_IRQL_requires_max_(APC_LEVEL) _Check_return_ NTSTATUS
    DokanFlushAndPurgeFcbRange(__in PREQUEST_CONTEXT RequestContext,
                               __in PDokanFCB Fcb,
                               __in_opt PFILE_OBJECT FileObject,
                               __in_opt PLARGE_INTEGER FileOffset,
                               __in ULONG Length, __in BOOLEAN Purge,
                               __in BOOLEAN FlushImageSection) {
  ASSERT(FileObject == NULL || Purge);

  if (Fcb == NULL) {
    return STATUS_SUCCESS;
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

  if (Fcb->SectionObjectPointers.DataSectionObject == NULL) {
    return STATUS_SUCCESS;
  }

  IO_STATUS_BLOCK ioStatus;
  RtlZeroMemory(&ioStatus, sizeof(ioStatus));
  ioStatus.Status = STATUS_SUCCESS;

  DokanFCBLockRW(Fcb);
  __try {
    BOOLEAN unmountPending = IsUnmountPendingVcb(RequestContext->Vcb);
    if (unmountPending) {
      ioStatus.Status = STATUS_NO_SUCH_DEVICE;
    } else {
      DOKAN_LOG_FINE_IRP(
          RequestContext,
          "CcFlushCache FCB=%p, OpenCount=%lu, UncleanCount=%lu.", Fcb,
          Fcb->OpenCount, Fcb->UncleanCount);
      CcFlushCache(&Fcb->SectionObjectPointers, FileOffset, Length, &ioStatus);
      if (!NT_SUCCESS(ioStatus.Status)) {
        DOKAN_LOG_FINE_IRP(
            RequestContext, "CcFlushCache failed FCB=%p Status=0x%08lx %s", Fcb,
            (ULONG)ioStatus.Status, DokanGetNTSTATUSStr(ioStatus.Status));
        unmountPending = IsUnmountPendingVcb(RequestContext->Vcb);
      }
    }

    // Skip CcPurgeCacheSection when writeback failed on a live volume so dirty
    // pages remain resident in DataSectionObject instead of being discarded;
    // still purge during unmount because user-mode writeback can no longer
    // succeed. Keep CcUninitializeCacheMap (TruncateSize == NULL) outside the
    // status guard so callers passing FileObject (such as IRP_MJ_CLEANUP) still
    // detach any PrivateCacheMap without discarding dirty pages.
    if (Purge) {
      if (NT_SUCCESS(ioStatus.Status) || unmountPending) {
        DokanPagingIoLockRW(Fcb);
        DokanPagingIoUnlock(Fcb);

        CcPurgeCacheSection(&Fcb->SectionObjectPointers, FileOffset, Length,
                            FALSE);
      }
      if (FileObject != NULL) {
        DOKAN_LOG_FINE_IRP(RequestContext,
                           "CcUninitializeCacheMap FileObject=%p", FileObject);
        CcUninitializeCacheMap(FileObject, NULL, NULL);
      }
    }
  } __finally {
    DokanFCBUnlock(Fcb);
  }

  DOKAN_LOG_FINE_IRP(
      RequestContext,
      "Flush/purge done FCB=%p, OpenCount=%lu, UncleanCount=%lu, "
      "Status=0x%08lx.",
      Fcb, Fcb->OpenCount, Fcb->UncleanCount, (ULONG)ioStatus.Status);
  return ioStatus.Status;
}

// Best-effort wrapper around DokanFlushAndPurgeFcbRange for callers (such as
// IRP_MJ_CLEANUP and pre-rename flushing) that must not fail on writeback
// errors.
VOID DokanFlushAndPurgeFcb(__in PREQUEST_CONTEXT RequestContext,
                           __in PDokanFCB Fcb, __in_opt PFILE_OBJECT FileObject,
                           __in_opt PLARGE_INTEGER FileOffset,
                           __in ULONG Length, __in BOOLEAN Purge,
                           __in BOOLEAN FlushImageSection) {
  (VOID) DokanFlushAndPurgeFcbRange(RequestContext, Fcb, FileObject, FileOffset,
                                    Length, Purge, FlushImageSection);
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
  BOOLEAN IsStreamRename;
  BOOLEAN InsertSeparator;
  size_t SourcePrefixBytes;
  size_t LeafOffsetBytes;
  size_t LeafBytes;
  size_t DestBytes;
  uint32_t EventLength;
} DOKAN_RENAME_PLAN, *PDOKAN_RENAME_PLAN;

#define DOKAN_RENAME_TARGET_LOOKUP_ATTEMPTS 8

static BOOLEAN DokanIsFcbUnlinkedForRename(__in const DokanFCB *Fcb) {
  return (BOOLEAN)(DokanFCBIsPosixUnlinked(Fcb) ||
                   ReadAcquire8((CHAR const volatile *)&Fcb->Unlinked) !=
                       FALSE);
}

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
    if (!RequestContext->Dcb->PosixUnlinkRename &&
        (flags & DOKAN_CORE_FILE_RENAME_POSIX_SEMANTICS) != 0u) {
      DOKAN_LOG_FINE_IRP(RequestContext,
                         "Rejecting FILE_RENAME_POSIX_SEMANTICS without "
                         "DOKAN_EVENT_POSIX_UNLINK_RENAME (Flags=0x%lx)",
                         flags);
      return STATUS_NOT_SUPPORTED;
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
  if (DokanFCBIsPosixUnlinked(TargetFcb)) {
    DokanFCBUnlock(TargetFcb);
    return STATUS_DELETE_PENDING;
  }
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
// targetFcb before returning so DokanDispatchRenameInformation can acquire fcb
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

  // Reject POSIX-displaced and finalized-unlinked sources before flushing;
  // also block stream renames on them because Vcb->FcbTable is path-keyed and
  // re-inserting under the old base path would collide with the replacement.
  if (DokanIsFcbUnlinkedForRename(Fcb)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Rejecting rename of unlinked FCB=%p",
                       Fcb);
    return STATUS_ACCESS_DENIED;
  }
  if (targetFcb != NULL && DokanFCBIsPosixUnlinked(targetFcb)) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Rejecting rename into POSIX-unlinked parent FCB=%p",
                       targetFcb);
    return STATUS_DELETE_PENDING;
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
  if (DokanIsFcbUnlinkedForRename(Fcb)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Rejecting rename of unlinked FCB=%p",
                       Fcb);
    return STATUS_ACCESS_DENIED;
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
  OutPlan->IsStreamRename = isSourceNamedStream;
  if (TargetFileObject == NULL) {
    const FILE_RENAME_INFORMATION *renameInfo =
        (const FILE_RENAME_INFORMATION *)
            RequestContext->Irp->AssociatedIrp.SystemBuffer;
    OutPlan->IsStreamRename =
        (BOOLEAN)(isSourceNamedStream || renameInfo->FileName[0] == L':');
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
// stay aligned with DokanComputeCreateLookupKey) for staging in
// Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT]. Eliminates post-commit
// rename OOM desync and reliance on user mode's echoed EVENT_INFORMATION.Buffer
// while keeping the outbound DOKAN_RENAME_INFORMATION.FileName untrimmed for
// user-mode callbacks.
static _Success_(NT_SUCCESS(return)) NTSTATUS DokanAllocPendingRenameContext(
    __in PREQUEST_CONTEXT RequestContext,
    __in_bcount(DestBytes) const WCHAR *DestName, __in size_t DestBytes,
    __in BOOLEAN IsStreamRename,
    _Outptr_ PDOKAN_PENDING_RENAME *OutPendingRename) {
  *OutPendingRename = NULL;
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

  InitializeListHead(&pendingRename->ListEntry);
  RtlCopyMemory(buffer, DestName, canonicalLength);
  pendingRename->Buffer = buffer;
  pendingRename->Length = (USHORT)canonicalLength;

  const FILE_INFORMATION_CLASS infoClass =
      RequestContext->IrpSp->Parameters.SetFile.FileInformationClass;
  const FILE_RENAME_INFORMATION *renameInfo =
      (const FILE_RENAME_INFORMATION *)
          RequestContext->Irp->AssociatedIrp.SystemBuffer;
  const ULONG posixReplaceMask = DOKAN_CORE_FILE_RENAME_REPLACE_IF_EXISTS |
                                 DOKAN_CORE_FILE_RENAME_POSIX_SEMANTICS;
  UNICODE_STRING canonicalName =
      DokanWrapUnicodeString(buffer, (USHORT)canonicalLength);
  const BOOLEAN destIsStream =
      (BOOLEAN)(RequestContext->Dcb->UseAltStream != 0 &&
                DokanSearchUnicodeStringChar(&canonicalName, L':') != -1);
  pendingRename->IsPosixNodeReplace =
      (BOOLEAN)(infoClass == FileRenameInformationEx && !IsStreamRename &&
                !destIsStream &&
                (DokanReadRenameExFlags(renameInfo) & posixReplaceMask) ==
                    posixReplaceMask);

  *OutPendingRename = pendingRename;
  return STATUS_SUCCESS;
}

// Populates DOKAN_RENAME_INFORMATION from a validated DOKAN_RENAME_PLAN and
// allocates the canonical completion buffer without yet attaching it to the
// IRP. Caller must hold DokanFCBLockRO(Fcb).
static _Success_(NT_SUCCESS(return)) NTSTATUS PopulateRenameEventInformations(
    __in PREQUEST_CONTEXT RequestContext, __in PDokanFCB Fcb,
    __in PEVENT_CONTEXT EventContext, __in_opt PFILE_OBJECT TargetFileObject,
    __in_opt const UNICODE_STRING *TargetParentName,
    __in const DOKAN_RENAME_PLAN *Plan,
    _Outptr_ PDOKAN_PENDING_RENAME *OutPendingRename) {
  *OutPendingRename = NULL;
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
  return DokanAllocPendingRenameContext(RequestContext, (const WCHAR *)dest,
                                        Plan->DestBytes, Plan->IsStreamRename,
                                        OutPendingRename);
}

// Breaks handle-level oplocks on a POSIX-replace target FCB (or one of its
// alternate streams) and verifies every data/execute/delete open grants
// FILE_SHARE_DELETE. Caller holds TargetFcb->MainResource exclusively and no
// other FCB or VCB lock. On STATUS_PENDING, the IRP is owned by FsRtl and must
// not be touched again by the caller.
static NTSTATUS DokanBreakPosixTargetOplockAndCheckShareLocked(
    __in PREQUEST_CONTEXT RequestContext, __inout PDokanFCB TargetFcb) {
  NTSTATUS status =
      FsRtlOplockBreakH(DokanGetFcbOplock(TargetFcb), RequestContext->Irp, 0,
                        RequestContext->DeviceObject,
                        DokanRetryIrpAfterOplockBreak, DokanPrePostIrp);
  if (status != STATUS_SUCCESS) {
    if (status == STATUS_PENDING) {
      DOKAN_LOG_("FsRtlOplockBreakH returned STATUS_PENDING for target FCB=%p",
                 TargetFcb);
    }
    return status;
  }
  // IoSetShareAccess/IoUpdateShareAccess exclude pure metadata-only opens from
  // ShareAccess.OpenCount, matching NTFS where share=0 attribute opens do not
  // block POSIX replacement.
  if (TargetFcb->ShareAccess.SharedDelete < TargetFcb->ShareAccess.OpenCount) {
    return STATUS_SHARING_VIOLATION;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS DokanCheckPosixTargetTypeAndOplockShareLocked(
    __in PREQUEST_CONTEXT RequestContext, __inout PDokanFCB DestFcb,
    __in BOOLEAN SrcIsDirectory) {
  const BOOLEAN destIsDir =
      (BOOLEAN)(DokanFCBFlagsIsSet(DestFcb, DOKAN_FILE_DIRECTORY) != 0);
  if (!SrcIsDirectory && destIsDir) {
    return STATUS_FILE_IS_A_DIRECTORY;
  }
  // DOKAN_FILE_DIRECTORY is set only in DokanCompleteCreate; defer the
  // non-directory check to user mode when only an in-flight first create or a
  // sectionless closing handle keeps DestFcb alive.
  const BOOLEAN destKnownFile =
      (BOOLEAN)(!destIsDir &&
                (DestFcb->UncleanCount > 0 ||
                 DestFcb->SectionObjectPointers.DataSectionObject != NULL ||
                 DestFcb->SectionObjectPointers.ImageSectionObject != NULL));
  if (SrcIsDirectory && destKnownFile) {
    return STATUS_NOT_A_DIRECTORY;
  }
  return DokanBreakPosixTargetOplockAndCheckShareLocked(RequestContext,
                                                        DestFcb);
}

static NTSTATUS DokanCheckPosixTargetSectionsLocked(
    __in PREQUEST_CONTEXT RequestContext, __inout PDokanFCB TargetFcb,
    __in BOOLEAN IsSimpleRename) {
  if (DokanFCBFlagsIsSet(TargetFcb, DOKAN_FILE_DIRECTORY)) {
    return STATUS_SUCCESS;
  }
  if (TargetFcb->SectionObjectPointers.ImageSectionObject != NULL &&
      !MmFlushImageSection(&TargetFcb->SectionObjectPointers,
                           MmFlushForDelete)) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Cannot POSIX-replace active image section FCB=%p",
                       TargetFcb);
    return STATUS_ACCESS_DENIED;
  }
  if (IsSimpleRename &&
      TargetFcb->SectionObjectPointers.DataSectionObject != NULL) {
    // Qualified renames already flushed the target parent's cached descendants
    // in DokanPrepareRenameDispatch. Flush without purging so active
    // data-mapped views stay intact and a failed MoveFile keeps cached pages.
    DokanFlushAndPurgeFcb(RequestContext, TargetFcb, /*FileObject=*/NULL,
                          /*FileOffset=*/NULL, /*Length=*/0, /*Purge=*/FALSE,
                          /*FlushImageSection=*/FALSE);
  }
  return STATUS_SUCCESS;
}

static NTSTATUS DokanCheckPosixTargetDeleteAndSectionsLocked(
    __in PREQUEST_CONTEXT RequestContext, __inout PDokanFCB DestFcb,
    __in BOOLEAN IsSimpleRename) {
  // DokanFCB does not cache FILE_ATTRIBUTE_READONLY, so a target that is both
  // read-only and legacy delete-pending returns STATUS_DELETE_PENDING here
  // before user mode can report STATUS_ACCESS_DENIED without
  // FILE_RENAME_IGNORE_READONLY_ATTRIBUTE.
  if (DokanFCBIsPendingDeletion(DestFcb)) {
    return STATUS_DELETE_PENDING;
  }
  return DokanCheckPosixTargetSectionsLocked(RequestContext, DestFcb,
                                             IsSimpleRename);
}

typedef struct _DOKAN_POSIX_TARGET_CHECK {
  PDokanFCB SourceFcb;
  const UNICODE_STRING *DestName;
  BOOLEAN SrcIsDirectory;
  BOOLEAN IsSimpleRename;
} DOKAN_POSIX_TARGET_CHECK;

// Validates a pinned base target FCB under a single MainResource RW hold.
// Sets *OutRetry if DestFcb was detached or renamed away, or sets *OutWaitFcb
// to DestFcb (borrowing the caller's existing pin for transfer) if an
// already-admitted IRP_MJ_CREATE must finish before POSIX replacement.
static NTSTATUS DokanCheckPosixBaseTarget(
    __in PREQUEST_CONTEXT RequestContext, __inout PDokanFCB DestFcb,
    __in const DOKAN_POSIX_TARGET_CHECK *Check,
    __in BOOLEAN CheckDeleteAndSections, __out PBOOLEAN OutRetry,
    _Outptr_result_maybenull_ PDokanFCB *OutWaitFcb) {
  *OutRetry = FALSE;
  *OutWaitFcb = NULL;
  const BOOLEAN caseInsensitive = (BOOLEAN)((RequestContext->Dcb->MountOptions &
                                             DOKAN_EVENT_CASE_SENSITIVE) == 0);
  NTSTATUS status = STATUS_SUCCESS;
  DokanFCBLockRW(DestFcb);
  __try {
    if (DokanFCBIsDetachedOrUnlinked(DestFcb) ||
        !RtlEqualUnicodeString(&DestFcb->FileName, Check->DestName,
                               caseInsensitive)) {
      *OutRetry = TRUE;
    } else if (DestFcb->PendingCreateCount > 0) {
      *OutWaitFcb = DestFcb;
    } else {
      status = DokanCheckPosixTargetTypeAndOplockShareLocked(
          RequestContext, DestFcb, Check->SrcIsDirectory);
      if (status == STATUS_SUCCESS && CheckDeleteAndSections) {
        status = DokanCheckPosixTargetDeleteAndSectionsLocked(
            RequestContext, DestFcb, Check->IsSimpleRename);
      }
    }
  } __finally {
    DokanFCBUnlock(DestFcb);
  }
  return status;
}

static NTSTATUS DokanBreakPosixTargetAdsOplocksAndShare(
    __in PREQUEST_CONTEXT RequestContext, __in const UNICODE_STRING *DestName,
    _In_reads_(Count) PDokanFCB const *AdsFcbs, __in ULONG Count,
    _Outptr_result_maybenull_ PDokanFCB *OutWaitFcb) {
  *OutWaitFcb = NULL;
  const BOOLEAN caseInsensitive = (BOOLEAN)((RequestContext->Dcb->MountOptions &
                                             DOKAN_EVENT_CASE_SENSITIVE) == 0);
  for (ULONG i = 0; i < Count; ++i) {
    PDokanFCB adsFcb = AdsFcbs[i];
    NTSTATUS status = STATUS_SUCCESS;
    DokanFCBLockRW(adsFcb);
    __try {
      if (DokanFCBIsDetachedOrUnlinked(adsFcb) ||
          !DokanIsAlternateStreamName(DestName, &adsFcb->FileName,
                                      caseInsensitive)) {
        __leave;
      }
      if (adsFcb->PendingCreateCount > 0) {
        *OutWaitFcb = adsFcb;
      } else {
        status = DokanBreakPosixTargetOplockAndCheckShareLocked(RequestContext,
                                                                adsFcb);
      }
    } __finally {
      DokanFCBUnlock(adsFcb);
    }
    if (status != STATUS_SUCCESS || *OutWaitFcb != NULL) {
      return status;
    }
  }
  return STATUS_SUCCESS;
}

static NTSTATUS DokanCheckPosixTargetAdsSections(
    __in PREQUEST_CONTEXT RequestContext, __in const UNICODE_STRING *DestName,
    _In_reads_(Count) PDokanFCB const *AdsFcbs, __in ULONG Count,
    __in BOOLEAN IsSimpleRename) {
  const BOOLEAN caseInsensitive = (BOOLEAN)((RequestContext->Dcb->MountOptions &
                                             DOKAN_EVENT_CASE_SENSITIVE) == 0);
  for (ULONG i = 0; i < Count; ++i) {
    PDokanFCB adsFcb = AdsFcbs[i];
    NTSTATUS status = STATUS_SUCCESS;
    DokanFCBLockRW(adsFcb);
    __try {
      if (!DokanFCBIsDetachedOrUnlinked(adsFcb) &&
          DokanIsAlternateStreamName(DestName, &adsFcb->FileName,
                                     caseInsensitive)) {
        // Do not reject delete-pending named streams: NTFS permits POSIX
        // replacement of a base file whose alternate stream is delete-pending.
        status = DokanCheckPosixTargetSectionsLocked(RequestContext, adsFcb,
                                                     IsSimpleRename);
      }
    } __finally {
      DokanFCBUnlock(adsFcb);
    }
    if (status != STATUS_SUCCESS) {
      return status;
    }
  }
  return STATUS_SUCCESS;
}

static NTSTATUS DokanCheckPosixRenameTargetOnce(
    __in PREQUEST_CONTEXT RequestContext,
    __in const DOKAN_POSIX_TARGET_CHECK *Check, __out PBOOLEAN OutRetry,
    _Outptr_result_maybenull_ PDokanFCB *OutWaitFcb) {
  *OutRetry = FALSE;
  *OutWaitFcb = NULL;
  PDokanVCB vcb = RequestContext->Vcb;
  BOOLEAN isSameKey = FALSE;
  BOOLEAN hasResidentStreams = FALSE;
  PDokanFCB destFcb = DokanFindAndPinLiveFcb(
      vcb, Check->DestName, Check->SourceFcb, &isSameKey, &hasResidentStreams);
  if (isSameKey) {
    return STATUS_SUCCESS;
  }

  // Collect alternate-stream FCBs before locking destFcb so streamless targets
  // complete all checks in one destFcb->MainResource RW hold even when
  // unrelated streams are resident elsewhere on the volume.
  PDokanFCB stackAds[DOKAN_INLINE_FLUSH_FCB_COUNT] = {0};
  PDokanFCB *adsFcbs = stackAds;
  ULONG adsCount = 0;
  NTSTATUS status = STATUS_SUCCESS;
  __try {
    if (hasResidentStreams) {
      status = DokanCollectAndPinAlternateStreamFcbs(
          vcb, Check->DestName, Check->SourceFcb, stackAds,
          DOKAN_INLINE_FLUSH_FCB_COUNT, &adsFcbs, &adsCount);
    }

    if (status == STATUS_SUCCESS && destFcb != NULL) {
      status = DokanCheckPosixBaseTarget(
          RequestContext, destFcb, Check,
          /*CheckDeleteAndSections=*/(BOOLEAN)(adsCount == 0), OutRetry,
          OutWaitFcb);
    }
    if (status == STATUS_SUCCESS && !*OutRetry && *OutWaitFcb == NULL &&
        adsCount > 0) {
      status = DokanBreakPosixTargetAdsOplocksAndShare(
          RequestContext, Check->DestName, adsFcbs, adsCount, OutWaitFcb);
    }
    if (status == STATUS_SUCCESS && !*OutRetry && *OutWaitFcb == NULL &&
        adsCount > 0 && destFcb != NULL) {
      // Re-check base type/oplock/share because destFcb->MainResource was
      // dropped during the ADS share pass, and retry if destFcb was replaced.
      status = DokanCheckPosixBaseTarget(RequestContext, destFcb, Check,
                                         /*CheckDeleteAndSections=*/TRUE,
                                         OutRetry, OutWaitFcb);
    }
    if (status == STATUS_SUCCESS && !*OutRetry && *OutWaitFcb == NULL &&
        adsCount > 0) {
      status = DokanCheckPosixTargetAdsSections(RequestContext, Check->DestName,
                                                adsFcbs, adsCount,
                                                Check->IsSimpleRename);
    }
  } __finally {
    // Transfer strictly one already-held pin when returning *OutWaitFcb so
    // callers never invoke DokanTryPinFcb without Vcb->Resource held. On an
    // exception unwind, release every pin (all target MainResource locks were
    // already dropped by the callee __finally blocks above) and clear
    // *OutWaitFcb because the caller will not receive it.
    if (AbnormalTermination()) {
      *OutWaitFcb = NULL;
    }
    PDokanFCB keepWait = *OutWaitFcb;
    for (ULONG i = 0; i < adsCount; ++i) {
      if (adsFcbs[i] == keepWait) {
        keepWait = NULL;
      } else {
        DokanUnpinFcb(vcb, adsFcbs[i]);
      }
    }
    if (adsFcbs != stackAds) {
      DokanFree(adsFcbs);
    }
    if (destFcb != NULL && destFcb != keepWait) {
      DokanUnpinFcb(vcb, destFcb);
    }
  }
  return status;
}

// Runs NTFS-ordered pre-dispatch checks for a POSIX node-replacing rename
// (drain already-admitted creates -> type mismatch -> H oplock break ->
// FILE_SHARE_DELETE on base then ADS -> base DELETE_PENDING -> active
// ImageSectionObject -> simple-rename DataSectionObject flush). Must be called
// at PASSIVE_LEVEL with the destination POSIX rename fence active, no VCB or
// FCB locks held, and before staging DOKAN_PENDING_RENAME on the IRP.
static NTSTATUS DokanCheckPosixRenameTarget(
    __in PREQUEST_CONTEXT RequestContext, __in PDokanFCB SourceFcb,
    __in BOOLEAN SrcIsDirectory, __in const UNICODE_STRING *DestName,
    __in BOOLEAN IsSimpleRename) {
  const DOKAN_POSIX_TARGET_CHECK check = {SourceFcb, DestName, SrcIsDirectory,
                                          IsSimpleRename};
  ULONG createWaits = 0;
  for (ULONG attempt = 0; attempt < DOKAN_RENAME_TARGET_LOOKUP_ATTEMPTS;) {
    BOOLEAN retry = FALSE;
    PDokanFCB waitFcb = NULL;
    NTSTATUS status = DokanCheckPosixRenameTargetOnce(RequestContext, &check,
                                                      &retry, &waitFcb);
    if (waitFcb != NULL) {
      if (createWaits >= DOKAN_POSIX_RENAME_FENCE_WAIT_LIMIT) {
        DokanUnpinFcb(RequestContext->Vcb, waitFcb);
        return STATUS_SHARING_VIOLATION;
      }
      ++createWaits;
      NTSTATUS waitStatus = DokanWaitForPosixRenameEvent(
          RequestContext, &waitFcb->PendingCreateDoneEvent);
      DokanUnpinFcb(RequestContext->Vcb, waitFcb);
      if (!NT_SUCCESS(waitStatus)) {
        return waitStatus;
      }
      continue;
    }
    if (!retry) {
      return status;
    }
    ++attempt;
  }
  return STATUS_SHARING_VIOLATION;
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
  const BOOLEAN hasPosixExFlag =
      (BOOLEAN)(isEx &&
                (rawFlags & DOKAN_CORE_FILE_DISPOSITION_POSIX_SEMANTICS) != 0u);
  PFILE_OBJECT fileObject = RequestContext->IrpSp->FileObject;

  DOKAN_CORE_DISPOSITION_DECISION decision = {0};
  DokanFCBLockRO(Fcb);
  if (isOnClose && !hasUndefinedExFlags &&
      DokanIsFileObjectCleanupComplete(fileObject)) {
    // DokanDispatchCleanup already published FO_CLEANUP_COMPLETE and consumed
    // DOKAN_DELETE_ON_CLOSE under Fcb->MainResource RW; reject instead of
    // reporting a stale no-op success or forwarding post-cleanup.
    status = STATUS_FILE_CLOSED;
  } else if (!hasUndefinedExFlags && DokanFCBIsPosixUnlinked(Fcb)) {
    // NTFS rejects every valid disposition update (including DO_NOT_DELETE and
    // FILE_DISPOSITION_ON_CLOSE) on a POSIX-unlinked handle with
    // STATUS_FILE_DELETED, while undefined Ex flags still fail
    // STATUS_NOT_SUPPORTED below.
    status = STATUS_FILE_DELETED;
  } else if (!hasUndefinedExFlags && hasPosixExFlag) {
    // FILE_DISPOSITION_POSIX_SEMANTICS is not yet implemented; reject rather
    // than silently degrading to legacy delete-on-last-close semantics.
    // Checked after DokanFCBIsPosixUnlinked so handles displaced by a POSIX
    // rename still return STATUS_FILE_DELETED without forwarding.
    status = STATUS_NOT_SUPPORTED;
  } else {
    const BOOLEAN ccbDeleteOnClose =
        (BOOLEAN)(DokanCCBFlagsIsSet(Ccb, DOKAN_DELETE_ON_CLOSE) != 0);
    const BOOLEAN fcbDeletePending =
        (BOOLEAN)(DokanFCBIsPendingDeletion(Fcb) != 0);
    const BOOLEAN isProvisionalDelete =
        (BOOLEAN)(fcbDeletePending &&
                  DokanHasProvisionalDeletePendingLocked(Fcb));
    const BOOLEAN valid = (BOOLEAN)DokanCoreValidateDisposition(
        isEx != FALSE, rawFlags, ccbDeleteOnClose != FALSE,
        fcbDeletePending != FALSE, &decision);
    status = valid ? (NTSTATUS)decision.status : STATUS_INVALID_PARAMETER;
    if (NT_SUCCESS(status) && !decision.forward_to_usermode && !isOnClose) {
      if (isProvisionalDelete) {
        // An in-flight FILE_DELETE_ON_CLOSE cleanup set DELETE_PENDING
        // provisionally and may still reply DECLINED; do not elide an explicit
        // delete request as a local no-op so user mode validates it and
        // DokanCompleteDispositionInformation commits it (and checks
        // MmFlushImageSection).
        decision.forward_to_usermode = true;
      } else {
        fileObject->DeletePending = fcbDeletePending;
      }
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

  // Read the mount-immutable resolved sector size from Dcb (matching
  // DEVICE_OBJECT::SectorSize and DokanPopulateDiskGeometry) to avoid reading
  // the PREfast-restricted DEVICE_OBJECT::SectorSize field (C28175).
  const ULONG sectorSize = RequestContext->Dcb->SectorSize;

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

// Runs source oplock check (via PendingRetryIrp), unlocks Fcb, acquires the
// destination POSIX rename fence, drains already-admitted creates and validates
// the destination (base and alternate streams) with no locks held, and stages
// *PendingRename on the IRP on STATUS_SUCCESS. Caller enters holding
// DokanFCBLockRO(Fcb) with *FcbLocked == TRUE.
static NTSTATUS DokanCheckAndStagePosixRename(
    __inout PREQUEST_CONTEXT RequestContext, __inout PDokanFCB Fcb,
    __in BOOLEAN IsSimpleRename, __inout PBOOLEAN FcbLocked,
    __inout PDOKAN_PENDING_RENAME *PendingRename) {
  // Match NTFS precedence: a legacy DELETE_PENDING source fails with
  // STATUS_ACCESS_DENIED before fencing the destination, checking target
  // type/share mode, or breaking a target handle-level oplock.
  if (DokanFCBIsPendingDeletion(Fcb)) {
    return STATUS_ACCESS_DENIED;
  }
  const BOOLEAN srcIsDirectory =
      (BOOLEAN)(DokanFCBFlagsIsSet(Fcb, DOKAN_FILE_DIRECTORY) != 0);
  NTSTATUS status =
      DokanCheckOplock(Fcb, RequestContext->Irp, RequestContext->DeviceObject,
                       DokanRetryIrpAfterOplockBreak, DokanPrePostIrp);
  if (status != STATUS_SUCCESS) {
    return status;
  }
  DokanFCBUnlock(Fcb);
  *FcbLocked = FALSE;

  PDOKAN_PENDING_RENAME pending = *PendingRename;
  UNICODE_STRING canonicalDest =
      DokanWrapUnicodeString(pending->Buffer, pending->Length);
  // Fence the destination key and its alternate streams before draining
  // already-admitted creates and dispatching MoveFile. On any non-success
  // return (including STATUS_PENDING from an oplock break), the caller's
  // __finally calls DokanDestroyPendingRename to release the fence without
  // touching the IRP.
  status = DokanAcquirePosixRenameFence(RequestContext, &canonicalDest,
                                        &pending->Fence);
  if (!NT_SUCCESS(status)) {
    return status;
  }
  if (DokanIsFcbUnlinkedForRename(Fcb) || DokanFCBIsPendingDeletion(Fcb)) {
    return STATUS_ACCESS_DENIED;
  }
  status = DokanCheckPosixRenameTarget(RequestContext, Fcb, srcIsDirectory,
                                       &canonicalDest, IsSimpleRename);
  if (status != STATUS_SUCCESS) {
    return status;
  }
  if (DokanIsFcbUnlinkedForRename(Fcb) || DokanFCBIsPendingDeletion(Fcb)) {
    return STATUS_ACCESS_DENIED;
  }
  NT_ASSERT(
      RequestContext->Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT] ==
      NULL);
  RequestContext->Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT] =
      pending;
  *PendingRename = NULL;
  return STATUS_SUCCESS;
}

static NTSTATUS DokanDispatchRenameInformation(
    __inout PREQUEST_CONTEXT RequestContext, __inout PDokanFCB Fcb,
    __in PDokanCCB Ccb, __in BOOLEAN IsPagingIo) {
  if (IsPagingIo) {
    return STATUS_INVALID_PARAMETER;
  }

  NTSTATUS status = STATUS_INVALID_PARAMETER;
  PFILE_OBJECT targetFileObject = NULL;
  WCHAR targetParentStackBuf[DOKAN_INLINE_RENAME_PARENT_CHARS];
  UNICODE_STRING targetParentName = {0, 0, NULL};
  PWCH targetParentHeapBuf = NULL;
  DOKAN_RENAME_PLAN renamePlan = {0};
  PEVENT_CONTEXT eventContext = NULL;
  PDOKAN_PENDING_RENAME pendingRename = NULL;
  BOOLEAN fcbLocked = FALSE;
  BOOLEAN renameContextStaged = FALSE;

  __try {
    status = DokanPrepareRenameDispatch(
        RequestContext, Fcb, targetParentStackBuf,
        (USHORT)sizeof(targetParentStackBuf), &targetFileObject,
        &targetParentName, &targetParentHeapBuf);
    if (!NT_SUCCESS(status)) {
      __leave;
    }

    DokanFCBLockRO(Fcb);
    fcbLocked = TRUE;

    const UNICODE_STRING *targetParentPtr =
        targetFileObject != NULL ? &targetParentName : NULL;
    status = DokanPlanRenameEvent(RequestContext, Fcb, targetFileObject,
                                  targetParentPtr, &renamePlan);
    if (!NT_SUCCESS(status)) {
      __leave;
    }

    eventContext =
        AllocateEventContext(RequestContext, renamePlan.EventLength, Ccb);
    if (eventContext == NULL) {
      status = STATUS_INSUFFICIENT_RESOURCES;
      __leave;
    }
    eventContext->Context = Ccb->UserContext;
    eventContext->Operation.SetFile.FileInformationClass =
        RequestContext->IrpSp->Parameters.SetFile.FileInformationClass;
    eventContext->Operation.SetFile.BufferOffset = sizeof(EVENT_CONTEXT);
    eventContext->Operation.SetFile.BufferLength =
        (ULONG)FIELD_OFFSET(DOKAN_RENAME_INFORMATION, FileName) +
        (ULONG)renamePlan.DestBytes;

    status = PopulateRenameEventInformations(RequestContext, Fcb, eventContext,
                                             targetFileObject, targetParentPtr,
                                             &renamePlan, &pendingRename);
    if (!NT_SUCCESS(status)) {
      __leave;
    }

    if (pendingRename->IsPosixNodeReplace) {
      status = DokanCheckAndStagePosixRename(RequestContext, Fcb,
                                             renamePlan.IsSimpleRename,
                                             &fcbLocked, &pendingRename);
      if (status != STATUS_SUCCESS) {
        __leave;
      }
    } else {
      NT_ASSERT(RequestContext->Irp->Tail.Overlay
                    .DriverContext[DRIVER_CONTEXT_EVENT] == NULL);
      RequestContext->Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT] =
          pendingRename;
      pendingRename = NULL;
      renameContextStaged = TRUE;

      status = DokanCheckOplock(Fcb, RequestContext->Irp, eventContext,
                                DokanOplockComplete, DokanPrePostIrp);
      if (status == STATUS_PENDING) {
        renameContextStaged = FALSE;
        eventContext = NULL;
        __leave;
      }
      if (status != STATUS_SUCCESS) {
        __leave;
      }
      DokanFCBUnlock(Fcb);
      fcbLocked = FALSE;
      renameContextStaged = FALSE;
    }

    // DokanRegisterPendingIrp takes ownership of eventContext and the staged
    // rename context (freeing both on every non-STATUS_PENDING return).
    PEVENT_CONTEXT toSend = eventContext;
    eventContext = NULL;
    status = DokanRegisterPendingIrp(RequestContext, toSend);
  } __finally {
    if (renameContextStaged) {
      DokanReleasePendingRenameContext(RequestContext->Irp,
                                       /*MarkOutcomeUnknown=*/FALSE);
    }
    DokanDestroyPendingRename(pendingRename);
    if (eventContext != NULL) {
      DokanFreeEventContext(eventContext);
    }
    if (targetParentHeapBuf != NULL) {
      DokanFree(targetParentHeapBuf);
    }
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
  PEVENT_CONTEXT eventContext = NULL;
  BOOLEAN isPagingIo = FALSE;
  BOOLEAN fcbLocked = FALSE;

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
        status = DokanDispatchRenameInformation(RequestContext, fcb, ccb,
                                                isPagingIo);
        __leave;
      default:
        DOKAN_LOG_FINE_IRP(
            RequestContext, "Unsupported FileInfoClass %x",
            RequestContext->IrpSp->Parameters.SetFile.FileInformationClass);
    }

    if (!isPagingIo) {
      DokanFCBLockRO(fcb);
      fcbLocked = TRUE;
    }

    status = DokanValidateSetInfoEventLength(RequestContext, &eventLength);
    if (!NT_SUCCESS(status)) {
      __leave;
    }

    eventContext = AllocateEventContext(RequestContext, eventLength, ccb);
    if (eventContext == NULL) {
      status = STATUS_INSUFFICIENT_RESOURCES;
      __leave;
    }

    eventContext->Context = ccb->UserContext;

    eventContext->Operation.SetFile.FileInformationClass =
        RequestContext->IrpSp->Parameters.SetFile.FileInformationClass;

    // Offset from the beginning of EVENT_CONTEXT to FileInformation (0 iff
    // absent).
    const ULONG setFileLength =
        RequestContext->IrpSp->Parameters.SetFile.Length;
    eventContext->Operation.SetFile.BufferOffset =
        (setFileLength > 0) ? (ULONG)sizeof(EVENT_CONTEXT) : 0u;
    eventContext->Operation.SetFile.BufferLength = setFileLength;
    if (setFileLength > 0) {
      // copy FileInformation
      RtlCopyMemory(
          (PCHAR)eventContext + eventContext->Operation.SetFile.BufferOffset,
          RequestContext->Irp->AssociatedIrp.SystemBuffer, setFileLength);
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
      if (status == STATUS_PENDING) {
        eventContext = NULL;
        DOKAN_LOG_FINE_IRP(RequestContext,
                           "FsRtlCheckOplock returned STATUS_PENDING");
        __leave;
      }
      if (status != STATUS_SUCCESS) {
        __leave;
      }
    }

    // DokanRegisterPendingIrp takes ownership of eventContext, including on
    // error returns.
    PEVENT_CONTEXT toSend = eventContext;
    eventContext = NULL;
    status = DokanRegisterPendingIrp(RequestContext, toSend);

  } __finally {
    if (fcbLocked) {
      DokanFCBUnlock(fcb);
    }
    if (eventContext != NULL) {
      DokanFreeEventContext(eventContext);
    }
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
// (and always sends BufferLength == 0), so normalize non-zero NT_SUCCESS
// replies to STATUS_INVALID_PARAMETER without mutating Vcb->FcbTable (leaving
// the staged context for DokanCompleteSetInformation's __finally to free with
// MarkOutcomeUnknown=FALSE).
static _Success_(NT_SUCCESS(return)) NTSTATUS DokanConsumePendingRenameContext(
    __in PREQUEST_CONTEXT RequestContext, __inout PDokanFCB Fcb,
    _Outptr_ PDOKAN_PENDING_RENAME *OutPendingRename) {
  *OutPendingRename = NULL;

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

  if (pendingRename->Buffer == NULL || pendingRename->Length == 0 ||
      (pendingRename->Length % sizeof(WCHAR)) != 0) {
    DokanDestroyPendingRename(pendingRename);
    NT_ASSERT(FALSE);
    WriteRelease8((CHAR volatile *)&Fcb->RenameOutcomeUnknown, (CHAR)TRUE);
    return STATUS_DRIVER_INTERNAL_ERROR;
  }

  *OutPendingRename = pendingRename;
  return STATUS_SUCCESS;
}

// Applies a successful FileDispositionInformation(Ex) reply. Caller must hold
// DokanFCBLockRW(Fcb) so Fcb->FileName and CCB/FCB delete flags are serialized
// against DokanDispatchCleanup and rename completion.
static VOID DokanCompleteDispositionInformation(
    __in PREQUEST_CONTEXT RequestContext, __inout PDokanFCB Fcb,
    __inout PDokanCCB Ccb) {
  BOOLEAN isEx = FALSE;
  uint32_t rawFlags = 0;
  const NTSTATUS readStatus =
      DokanReadDispositionRequest(RequestContext, &isEx, &rawFlags);
  if (!NT_SUCCESS(readStatus)) {
    RequestContext->Irp->IoStatus.Status = readStatus;
    return;
  }
  if (DokanFCBIsPosixUnlinked(Fcb)) {
    RequestContext->Irp->IoStatus.Status = STATUS_FILE_DELETED;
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

  // Disposition replies carry no DeletePending echo; derive delete intent
  // directly from the validated request and preserve STATUS_CANNOT_DELETE
  // precedence on the volume root (including for non-zero NT_SUCCESS replies).
  BOOLEAN requestDelete = (BOOLEAN)(rawFlags != 0u);
  if (isEx) {
    requestDelete =
        (BOOLEAN)((rawFlags & DOKAN_CORE_FILE_DISPOSITION_DELETE) != 0u);
  }
  if (requestDelete &&
      DokanCoreIsVolumeRootPath((const uint16_t *)Fcb->FileName.Buffer,
                                Fcb->FileName.Length)) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Refusing delete disposition on volume root");
    RequestContext->Irp->IoStatus.Status = STATUS_CANNOT_DELETE;
    return;
  }

  // Only exact STATUS_SUCCESS commits a disposition transition; reject other
  // NT_SUCCESS replies with STATUS_INVALID_PARAMETER.
  if (RequestContext->Irp->IoStatus.Status != STATUS_SUCCESS) {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Unexpected non-zero NT_SUCCESS disposition status 0x%08X.",
        RequestContext->Irp->IoStatus.Status);
    RequestContext->Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
    return;
  }

  if (!requestDelete) {
    DokanClearProvisionalDeletePendingLocked(Fcb);
    DokanFCBFlagsClearBit(Fcb, DOKAN_FCB_STATE_DELETE_PENDING);
    DOKAN_LOG_FINE_IRP(RequestContext, "FileObject->DeletePending = FALSE");
    fileObject->DeletePending = FALSE;
    return;
  }

  if (!MmFlushImageSection(&Fcb->SectionObjectPointers, MmFlushForDelete)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Cannot delete user mapped image");
    RequestContext->Irp->IoStatus.Status = STATUS_CANNOT_DELETE;
  } else {
    DokanClearProvisionalDeletePendingLocked(Fcb);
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
    __in PREQUEST_CONTEXT RequestContext,
    __in const EVENT_INFORMATION *EventInfo, __inout PDokanFCB Fcb,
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

  // DokanValidateSetFileReply already verified Operation.SetFile (including
  // non-negative EndOfFile and AllocationSize when HAS_SIZES is set) before
  // entering either the paging or non-paging completion path.
  const BOOLEAN hasSizes = BooleanFlagOn(EventInfo->Operation.SetFile.Flags,
                                         DOKAN_SETFILE_REPLY_HAS_SIZES);
  const LONG64 reportedEof = EventInfo->Operation.SetFile.EndOfFile.QuadPart;
  const LONG64 reportedAlloc =
      EventInfo->Operation.SetFile.AllocationSize.QuadPart;
  NT_ASSERT(!hasSizes || (reportedEof >= 0 && reportedAlloc >= 0));

  LONG64 reconciledEof = hasSizes ? reportedEof : newSize.QuadPart;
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

  // Do not call CcSetFileSizes here: dokan3.sys never calls
  // CcInitializeCacheMap, and completion runs on the pull thread (and on paging
  // I/O without MainResource). For non-paging requests with a non-NULL
  // DataSectionObject, DokanPrepareSetSizeSectionLocked already ran
  // MmCanFileBeTruncated and flush/purge at dispatch.
  FSRTL_ADVANCED_FCB_HEADER *header = &Fcb->AdvancedFCBHeader;
  LONG64 appliedAlloc = newSize.QuadPart;
  KIRQL oldIrql;
  KeAcquireSpinLock(&Fcb->SizeLock, &oldIrql);
  if (hasSizes) {
    // Clamp AllocationSize >= reconciledEof in the FCB header only (e.g. for
    // sparse files or when a concurrent write raised reconciledEof) so
    // byte-range lock oplock checks stay active across the full logical EOF.
    appliedAlloc =
        (reportedAlloc < reconciledEof) ? reconciledEof : reportedAlloc;
    InterlockedExchange64(&header->FileSize.QuadPart, reconciledEof);
    InterlockedExchange64(&header->AllocationSize.QuadPart, appliedAlloc);
  } else if (InfoClass == FileEndOfFileInformation) {
    InterlockedExchange64(&header->FileSize.QuadPart, reconciledEof);
    appliedAlloc = header->AllocationSize.QuadPart;
  } else {
    InterlockedExchange64(&header->AllocationSize.QuadPart, newSize.QuadPart);
    if (reconciledEof < header->FileSize.QuadPart) {
      InterlockedExchange64(&header->FileSize.QuadPart, reconciledEof);
    }
  }
  // Keep in sync with DokanClassifySizeEpochEffect (sys/event.c).
  DokanBumpFcbSizeEpochLocked(Fcb);
  KeReleaseSpinLock(&Fcb->SizeLock, oldIrql);

  DOKAN_LOG_FINE_IRP(
      RequestContext,
      "Updated %s req=%lld hasSizes=%u reconciledEof=%lld alloc=%lld",
      DokanGetFileInformationClassStr(InfoClass), newSize.QuadPart, hasSizes,
      reconciledEof, appliedAlloc);
}

typedef enum _DOKAN_RENAME_COMPLETE_PREP {
  DokanRenamePrepProceed = 0,
  DokanRenamePrepDone,
  DokanRenamePrepDeferred,
} DOKAN_RENAME_COMPLETE_PREP;

// Re-stages Consumed (with its active fence) on the already-detached IRP and
// pins SourceFcb (caller must hold Vcb->Resource RW) for deferred retry.
static BOOLEAN DokanTryDeferRenameOnSourceLocked(
    __in PREQUEST_CONTEXT RequestContext, __inout PDokanFCB SourceFcb,
    __in PDOKAN_PENDING_RENAME Consumed,
    _Outptr_opt_result_maybenull_ PDokanFCB *OutContendedFcb) {
  if (OutContendedFcb == NULL) {
    return FALSE;
  }
  *OutContendedFcb = NULL;
  if (!DokanTryPinFcb(SourceFcb)) {
    return FALSE;
  }
  *OutContendedFcb = SourceFcb;
  RequestContext->Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT] =
      Consumed;
  return TRUE;
}

// Consumes the staged rename context, acquires Vcb->Resource RW, detaches any
// conflicting destination FCB, and acquires Fcb->MainResource RW (returning
// *OutFcbLocked == TRUE on DokanRenamePrepProceed). For POSIX node-replacing
// renames with OutContendedFcb != NULL, defers on either target or source
// MainResource contention without blocking while holding Vcb->Resource.
static DOKAN_RENAME_COMPLETE_PREP DokanPrepareRenameCompletion(
    __in PREQUEST_CONTEXT RequestContext, __inout PDokanFCB Fcb,
    __in BOOLEAN ForceDetachNonDir, __out PBOOLEAN OutVcbLocked,
    __out PBOOLEAN OutFcbLocked,
    _Outptr_result_maybenull_ PDOKAN_PENDING_RENAME *OutConsumedRename,
    _Outptr_opt_result_maybenull_ PDokanFCB *OutContendedFcb) {
  *OutVcbLocked = FALSE;
  *OutFcbLocked = FALSE;
  *OutConsumedRename = NULL;
  if (OutContendedFcb != NULL) {
    *OutContendedFcb = NULL;
  }

  PDOKAN_PENDING_RENAME consumed = NULL;
  NTSTATUS renameStatus =
      DokanConsumePendingRenameContext(RequestContext, Fcb, &consumed);
  if (!NT_SUCCESS(renameStatus)) {
    RequestContext->Irp->IoStatus.Status = renameStatus;
    return DokanRenamePrepDone;
  }

  DokanVCBLockRW(RequestContext->Vcb);
  *OutVcbLocked = TRUE;
  UNICODE_STRING newName =
      DokanWrapUnicodeString(consumed->Buffer, consumed->Length);
  if (DokanIsFcbUnlinkedForRename(Fcb)) {
    // A concurrent POSIX rename displaced Fcb before this completion ran (for
    // example out-of-order replies). Keep Fcb detached and mark any occupant
    // of newName unknown so new opens never alias either FCB.
    WriteRelease8((CHAR volatile *)&Fcb->RenameOutcomeUnknown, (CHAR)TRUE);
    DokanMarkRenameTargetOutcomeUnknownLocked(RequestContext->Vcb, Fcb,
                                              &newName);
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Skipping FcbTable re-insert for unlinked Fcb=%p -> \"%wZ\"", Fcb,
        &newName);
    *OutConsumedRename = consumed;
    return DokanRenamePrepDone;
  }

  const BOOLEAN deferOnContention =
      (BOOLEAN)(consumed->IsPosixNodeReplace && OutContendedFcb != NULL);
  // Probe the source FCB before detaching destination entries so a contended
  // source (including same-key/case-only 0x03) defers with zero FcbTable
  // mutation. Unlock immediately to keep single-FCB lock order.
  if (deferOnContention) {
    if (DokanFCBTryLockRW(Fcb)) {
      DokanFCBUnlock(Fcb);
    } else if (DokanTryDeferRenameOnSourceLocked(RequestContext, Fcb, consumed,
                                                 OutContendedFcb)) {
      return DokanRenamePrepDeferred;
    }
  }

  if (!DokanDetachConflictingRenameTargetLocked(
          RequestContext->Vcb, Fcb, &newName, consumed->IsPosixNodeReplace,
          ForceDetachNonDir, OutContendedFcb)) {
    // Re-stage consumed (with its active fence) for the deferred worker; the
    // IRP is already detached from PendingIrp with CancelRoutine == NULL.
    RequestContext->Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT] =
        consumed;
    return DokanRenamePrepDeferred;
  }

  // If another thread acquired Fcb->MainResource during target detachment,
  // defer without blocking the pull thread or holding Vcb->Resource across the
  // wait. Any POSIX-displaced target was already removed from Vcb->FcbTable and
  // consumed->Fence stays active until the worker finishes.
  if (!deferOnContention || !DokanFCBTryLockRW(Fcb)) {
    if (deferOnContention &&
        DokanTryDeferRenameOnSourceLocked(RequestContext, Fcb, consumed,
                                          OutContendedFcb)) {
      return DokanRenamePrepDeferred;
    }
    DokanFCBLockRW(Fcb);
  }
  *OutFcbLocked = TRUE;
  *OutConsumedRename = consumed;
  return DokanRenamePrepProceed;
}

static VOID DokanNotifyCompletedSetInformation(
    __in PREQUEST_CONTEXT RequestContext, __in PDokanFCB Fcb,
    __in FILE_INFORMATION_CLASS InfoClass,
    __inout PUNICODE_STRING OldFileName) {
  switch (InfoClass) {
    case FileAllocationInformation:
    case FileEndOfFileInformation:
    case FileValidDataLengthInformation:
      DokanNotifyReportChange(RequestContext, Fcb, FILE_NOTIFY_CHANGE_SIZE,
                              FILE_ACTION_MODIFIED);
      break;
    case FileBasicInformation:
      DokanNotifyReportChange(
          RequestContext, Fcb,
          FILE_NOTIFY_CHANGE_ATTRIBUTES | FILE_NOTIFY_CHANGE_LAST_WRITE |
              FILE_NOTIFY_CHANGE_LAST_ACCESS | FILE_NOTIFY_CHANGE_CREATION,
          FILE_ACTION_MODIFIED);
      break;
    case FileRenameInformation:
    case FileRenameInformationEx: {
      const BOOLEAN caseInsensitive =
          (BOOLEAN)((RequestContext->Dcb->MountOptions &
                     DOKAN_EVENT_CASE_SENSITIVE) == 0);
      ULONG filter = FILE_NOTIFY_CHANGE_FILE_NAME;
      if (DokanFCBFlagsIsSet(Fcb, DOKAN_FILE_DIRECTORY)) {
        filter = FILE_NOTIFY_CHANGE_DIR_NAME;
      }
      if (IsInSameDirectory(OldFileName, &Fcb->FileName, caseInsensitive)) {
        DokanNotifyReportChange0(RequestContext, Fcb, OldFileName, filter,
                                 FILE_ACTION_RENAMED_OLD_NAME);
        DokanNotifyReportChange(RequestContext, Fcb, filter,
                                FILE_ACTION_RENAMED_NEW_NAME);
      } else {
        DokanNotifyReportChange0(RequestContext, Fcb, OldFileName, filter,
                                 FILE_ACTION_REMOVED);
        DokanNotifyReportChange(RequestContext, Fcb, filter, FILE_ACTION_ADDED);
      }
      if (OldFileName->Buffer != NULL) {
        DokanFree(OldFileName->Buffer);
        OldFileName->Buffer = NULL;
      }
      break;
    }
    default:
      break;
  }
}

static BOOLEAN DokanCompleteSetInformationInternal(
    __in PREQUEST_CONTEXT RequestContext, __in PEVENT_INFORMATION EventInfo,
    __in BOOLEAN ForceDetachNonDir,
    _Outptr_opt_result_maybenull_ PDokanFCB *OutContendedFcb) {
  PDokanCCB ccb;
  PDokanFCB fcb = NULL;
  UNICODE_STRING oldFileName = {0, 0, NULL};
  PDOKAN_PENDING_RENAME consumedRename = NULL;
  BOOLEAN fcbLocked = FALSE;
  BOOLEAN vcbLocked = FALSE;
  BOOLEAN deferred = FALSE;
  FILE_INFORMATION_CLASS infoClass;

  if (OutContendedFcb != NULL) {
    *OutContendedFcb = NULL;
  }

  __try {
    // IRP_MJ_SET_INFORMATION writes no output payload; never leak user mode's
    // EventInfo->BufferLength (even if an in-bounds payload is supplied) back
    // to the caller via IoStatus.Information.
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

    // Validate Operation.SetFile before paging size updates and before
    // DokanPrepareRenameCompletion so an invalid rename reply is rejected
    // without detaching a conflicting target FCB or deferring.
    if (!DokanValidateSetFileReply(infoClass, EventInfo)) {
      DOKAN_LOG_FINE_IRP(
          RequestContext,
          "Rejected invalid SetFile reply infoClass=%s Flags=0x%08lx "
          "Outcome=%lu NotifyFilter=0x%08lx Reserved0=0x%08lx",
          DokanGetFileInformationClassStr(infoClass),
          EventInfo->Operation.SetFile.Flags,
          EventInfo->Operation.SetFile.Outcome,
          EventInfo->Operation.SetFile.NotifyFilter,
          EventInfo->Operation.SetFile.Reserved0);
      RequestContext->Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
      __leave;
    }

    if (!NT_SUCCESS(RequestContext->Irp->IoStatus.Status)) {
      __leave;
    }

    // Do not acquire FCB/VCB locks or emit change notifications for paging I/O
    // to avoid deadlock with Mm/Cc and unlocked FCB FileName reads. Still
    // synchronize cached size under leaf Fcb->SizeLock (for example when
    // CreateFileMappingW extends EOF via paging FileEndOfFileInformation).
    if (BooleanFlagOn(RequestContext->Irp->Flags, IRP_PAGING_IO)) {
      DokanApplyCompletedSetFileSize(RequestContext, EventInfo, fcb, infoClass,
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
      const DOKAN_RENAME_COMPLETE_PREP prep = DokanPrepareRenameCompletion(
          RequestContext, fcb, ForceDetachNonDir, &vcbLocked, &fcbLocked,
          &consumedRename, OutContendedFcb);
      if (prep != DokanRenamePrepProceed) {
        deferred = (BOOLEAN)(prep == DokanRenamePrepDeferred);
        __leave;
      }
    } else {
      DokanFCBLockRW(fcb);
      fcbLocked = TRUE;
    }

    switch (infoClass) {
      case FileAllocationInformation:
      case FileEndOfFileInformation:
        DokanApplyCompletedSetFileSize(RequestContext, EventInfo, fcb,
                                       infoClass, /*IsPagingIo=*/FALSE);
        break;
      case FileDispositionInformation:
      case FileDispositionInformationEx:
        DokanCompleteDispositionInformation(RequestContext, fcb, ccb);
        break;
      case FileRenameInformation:
      case FileRenameInformationEx: {
        if (consumedRename == NULL || consumedRename->Buffer == NULL) {
          NT_ASSERT(FALSE);
          RequestContext->Irp->IoStatus.Status = STATUS_DRIVER_INTERNAL_ERROR;
          __leave;
        }
        // Process rename; Fence->DestName continues to borrow the transferred
        // buffer safely until DokanDestroyPendingRename runs in __finally while
        // Vcb->Resource RW and Fcb->MainResource RW are still held.
        oldFileName =
            DokanWrapUnicodeString(fcb->FileName.Buffer, fcb->FileName.Length);
        PWCH newBuffer = consumedRename->Buffer;
        USHORT newLength = consumedRename->Length;
        consumedRename->Buffer = NULL;
        DokanRenameFcb(RequestContext, fcb, newBuffer, newLength);
        DOKAN_LOG_FINE_IRP(RequestContext, "Fcb=%p renamed \"%wZ\"", fcb,
                           &fcb->FileName);
        break;
      }
    }

    DokanNotifyCompletedSetInformation(RequestContext, fcb, infoClass,
                                       &oldFileName);

  } __finally {
    if (!deferred) {
      // Release any POSIX rename fence before unlocking Fcb and Vcb so
      // Fence->DestName cannot outlive the transferred FileName.Buffer and
      // waiting creates observe the updated FcbTable and notifications.
      DokanDestroyPendingRename(consumedRename);
      DokanReleasePendingRenameContext(RequestContext->Irp,
                                       /*MarkOutcomeUnknown=*/FALSE);
      DokanReleasePendingTruncateIfCounted(RequestContext);
    }
    if (fcbLocked) {
      DokanFCBUnlock(fcb);
    }
    if (vcbLocked) {
      DokanVCBUnlock(RequestContext->Vcb);
    }
  }
  return (BOOLEAN)(!deferred);
}

VOID DokanCompleteSetInformation(__in PREQUEST_CONTEXT RequestContext,
                                 __in PEVENT_INFORMATION EventInfo) {
  (VOID) DokanCompleteSetInformationInternal(RequestContext, EventInfo,
                                             /*ForceDetachNonDir=*/TRUE,
                                             /*OutContendedFcb=*/NULL);
}

BOOLEAN DokanTryCompleteSetInformation(
    __in PREQUEST_CONTEXT RequestContext, __in PEVENT_INFORMATION EventInfo,
    __in BOOLEAN ForceDetachNonDir,
    _Outptr_result_maybenull_ PDokanFCB *OutContendedFcb) {
  return DokanCompleteSetInformationInternal(
      RequestContext, EventInfo, ForceDetachNonDir, OutContendedFcb);
}