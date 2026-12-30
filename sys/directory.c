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
#include "core/wire_validate.h"
#include "util/irp_buffer_helper.h"

// EVENT_CONTEXT_MAX_SIZE and sizeof(EVENT_CONTEXT) are both 8-byte aligned
// (pinned in abi_static_asserts.c), so
// maxPatternLength = EVENT_CONTEXT_MAX_SIZE - sizeof(EVENT_CONTEXT) keeps the
// 8-byte-rounded EVENT_CONTEXT length <= EVENT_CONTEXT_MAX_SIZE and fits in a
// counted UNICODE_STRING (the wire search pattern starts at
// sizeof(EVENT_CONTEXT) and is not guaranteed to be NUL-terminated).
C_ASSERT(EVENT_CONTEXT_MAX_SIZE - sizeof(EVENT_CONTEXT) <= MAXUSHORT);
C_ASSERT((sizeof(EVENT_CONTEXT) % sizeof(WCHAR)) == 0);

NTSTATUS
DokanQueryDirectory(__in PREQUEST_CONTEXT RequestContext);

NTSTATUS
DokanNotifyChangeDirectory(__in PREQUEST_CONTEXT RequestContext);

NTSTATUS
DokanDispatchDirectoryControl(__in PREQUEST_CONTEXT RequestContext) {
  PFILE_OBJECT fileObject;

  fileObject = RequestContext->IrpSp->FileObject;
  DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p", fileObject);

  if (fileObject == NULL || !RequestContext->Vcb ||
      !DokanCheckCCB(RequestContext, fileObject->FsContext2)) {
    return STATUS_INVALID_PARAMETER;
  }

  switch (RequestContext->IrpSp->MinorFunction) {
    case IRP_MN_QUERY_DIRECTORY:
      return DokanQueryDirectory(RequestContext);
    case IRP_MN_NOTIFY_CHANGE_DIRECTORY:
      return DokanNotifyChangeDirectory(RequestContext);
  }
  DOKAN_LOG_FINE_IRP(RequestContext, "Unsupported MinorFunction %x",
                     RequestContext->IrpSp->MinorFunction);
  return STATUS_INVALID_PARAMETER;
}

static BOOLEAN DokanValidateQueryDirectoryPattern(
    __in PREQUEST_CONTEXT RequestContext,
    __in_opt const UNICODE_STRING *QueryFileName) {
  const ULONG maxPatternLength = EVENT_CONTEXT_MAX_SIZE - sizeof(EVENT_CONTEXT);

  if (QueryFileName == NULL) {
    return TRUE;
  }
  if ((QueryFileName->Length % sizeof(WCHAR)) != 0 ||
      (QueryFileName->Length > 0 && QueryFileName->Buffer == NULL) ||
      QueryFileName->Length > maxPatternLength) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Invalid search pattern (Length=%hu, Buffer=%p)",
                       QueryFileName->Length, QueryFileName->Buffer);
    return FALSE;
  }
  return TRUE;
}

// Synchronizes initial search-pattern latching on Ccb and allocates/populates
// the outbound EVENT_CONTEXT while holding Fcb->MainResource (shared on the
// common post-initial path, exclusive only once to publish the initial
// pattern). Releases Fcb->MainResource before returning.
static NTSTATUS DokanAllocateQueryDirectoryEvent(
    __in PREQUEST_CONTEXT RequestContext, __in PDokanFCB Fcb,
    __in PDokanCCB Ccb, __in_opt const UNICODE_STRING *QueryFileName,
    __out PEVENT_CONTEXT *EventContextOut, __out PBOOLEAN InitialQueryOut) {
  NTSTATUS status = STATUS_SUCCESS;
  BOOLEAN needsInit = FALSE;
  PWCHAR newPattern = NULL;

  *EventContextOut = NULL;
  *InitialQueryOut = FALSE;

  DokanFCBLockRO(Fcb);
  if (Ccb->SearchPattern == NULL &&
      !DokanCCBFlagsIsSet(Ccb, DOKAN_DIR_MATCH_ALL)) {
    needsInit = TRUE;
    DokanFCBUnlock(Fcb);
    DokanFCBLockRW(Fcb);
  }

  __try {
    const WCHAR *patternBuf = Ccb->SearchPattern;
    ULONG patternLen = (patternBuf != NULL) ? Ccb->SearchPatternLength : 0;
    BOOLEAN latching = (BOOLEAN)(needsInit && patternBuf == NULL &&
                                 !DokanCCBFlagsIsSet(Ccb, DOKAN_DIR_MATCH_ALL));
    BOOLEAN latchMatchAll = FALSE;

    if (latching && QueryFileName != NULL && QueryFileName->Length > 0) {
      newPattern =
          DokanAllocZero((SIZE_T)QueryFileName->Length + sizeof(WCHAR));
      if (newPattern == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        __leave;
      }
      RtlCopyMemory(newPattern, QueryFileName->Buffer, QueryFileName->Length);
      patternBuf = newPattern;
      patternLen = QueryFileName->Length;
    } else if (latching) {
      latchMatchAll = TRUE;
    }

    PEVENT_CONTEXT eventContext = AllocateEventContext(
        RequestContext, sizeof(EVENT_CONTEXT) + patternLen, Ccb);
    if (eventContext == NULL) {
      status = STATUS_INSUFFICIENT_RESOURCES;
      __leave;
    }

    if (newPattern != NULL) {
      Ccb->SearchPatternLength = patternLen;
      Ccb->SearchPattern = newPattern;
      newPattern = NULL;
    } else if (latchMatchAll) {
      DokanCCBFlagsSetBit(Ccb, DOKAN_DIR_MATCH_ALL);
    }

    if (patternLen > 0 && patternBuf != NULL) {
      eventContext->Operation.Directory.SearchPatternLength = patternLen;
      eventContext->Operation.Directory.SearchPatternOffset =
          (ULONG)sizeof(EVENT_CONTEXT);
      RtlCopyMemory((PCHAR)eventContext + sizeof(EVENT_CONTEXT), patternBuf,
                    patternLen);
    }

    *InitialQueryOut = latching;
    *EventContextOut = eventContext;
  } __finally {
    if (newPattern != NULL) {
      DokanFree(newPattern);
    }
    DokanFCBUnlock(Fcb);
  }

  return status;
}

NTSTATUS
DokanQueryDirectory(__in PREQUEST_CONTEXT RequestContext) {
  PFILE_OBJECT fileObject;
  PDokanCCB ccb;
  PDokanFCB fcb;
  PUNICODE_STRING queryFileName;
  NTSTATUS status;
  PEVENT_CONTEXT eventContext = NULL;
  ULONG index;
  BOOLEAN initialQuery = FALSE;

  fileObject = RequestContext->IrpSp->FileObject;

  if (fileObject == NULL || !RequestContext->Vcb) {
    return STATUS_INVALID_PARAMETER;
  }

  ccb = fileObject->FsContext2;
  if (ccb == NULL) {
    return STATUS_INVALID_PARAMETER;
  }

  fcb = ccb->Fcb;
  if (fcb == NULL) {
    return STATUS_INVALID_PARAMETER;
  }

  // Reject non-directory handles before MDL pinning and user-mode IPC.
  if (!DokanFCBFlagsIsSet(fcb, DOKAN_FILE_DIRECTORY)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "QueryDirectory on non-directory FCB=%p",
                       fcb);
    return STATUS_INVALID_PARAMETER;
  }

  queryFileName = RequestContext->IrpSp->Parameters.QueryDirectory.FileName;
  if (!DokanValidateQueryDirectoryPattern(RequestContext, queryFileName)) {
    return STATUS_INVALID_PARAMETER;
  }

  if (RequestContext->IrpSp->Flags & SL_INDEX_SPECIFIED) {
    DOKAN_LOG_FINE_IRP(
        RequestContext, "Index specified %lu",
        RequestContext->IrpSp->Parameters.QueryDirectory.FileIndex);
  }
  if (RequestContext->IrpSp->Flags & SL_RETURN_SINGLE_ENTRY) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Return single entry");
  }
  if (RequestContext->IrpSp->Flags & SL_RESTART_SCAN) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Restart scan");
  }
  if (queryFileName != NULL) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Pattern=\"%wZ\"", queryFileName);
  }

  DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p FileInformationClass=%s",
                     fileObject,
                     DokanGetFileInformationClassStr(
                         RequestContext->IrpSp->Parameters.QueryDirectory
                             .FileInformationClass));

  OplockDebugRecordMajorFunction(fcb, IRP_MJ_DIRECTORY_CONTROL);

  // Build an MDL for UserBuffer so the pull thread can safely write results in
  // another process context.
  if (RequestContext->Irp->MdlAddress == NULL) {
    status = DokanAllocateMdl(
        RequestContext,
        RequestContext->IrpSp->Parameters.QueryDirectory.Length);
    if (!NT_SUCCESS(status)) {
      return status;
    }
    RequestContext->Flags |= DOKAN_MDL_ALLOCATED;
  }

  status = DokanAllocateQueryDirectoryEvent(
      RequestContext, fcb, ccb, queryFileName, &eventContext, &initialQuery);
  if (!NT_SUCCESS(status)) {
    DokanFreeAllocatedMdl(RequestContext);
    return status;
  }

  if (initialQuery) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Initial query");
  }

  eventContext->Context = ccb->UserContext;

  // index specifies the next directory entry to return.
  if (RequestContext->IrpSp->Flags & SL_INDEX_SPECIFIED) {
    index = RequestContext->IrpSp->Parameters.QueryDirectory.FileIndex;
    DOKAN_LOG_FINE_IRP(RequestContext, "Using FileIndex %lu", index);
  } else if (FlagOn(RequestContext->IrpSp->Flags, SL_RESTART_SCAN)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "SL_RESTART_SCAN");
    index = 0;
  } else {
    index = (ULONG)InterlockedCompareExchange64(
        (LONG64 volatile *)&ccb->Context, 0, 0);
    DOKAN_LOG_FINE_IRP(RequestContext, "ccb->Context %lu", index);
  }

  eventContext->Operation.Directory.FileInformationClass =
      RequestContext->IrpSp->Parameters.QueryDirectory.FileInformationClass;
  eventContext->Operation.Directory.BufferLength =
      RequestContext->IrpSp->Parameters.QueryDirectory.Length;
  eventContext->Operation.Directory.FileIndex = index;

  if (eventContext->Operation.Directory.SearchPatternLength > 0) {
    UNICODE_STRING searchPattern;
    searchPattern.Length =
        (USHORT)eventContext->Operation.Directory.SearchPatternLength;
    searchPattern.MaximumLength = searchPattern.Length;
    searchPattern.Buffer =
        (PWCH)((PCHAR)eventContext +
               eventContext->Operation.Directory.SearchPatternOffset);
    DOKAN_LOG_FINE_IRP(RequestContext, "ccb->SearchPattern %wZ",
                       &searchPattern);
  }

  // DokanRegisterPendingIrp frees eventContext and any allocated MDL if
  // registration fails.
  return DokanRegisterPendingIrp(RequestContext, eventContext);
}

NTSTATUS
DokanNotifyChangeDirectory(__in PREQUEST_CONTEXT RequestContext) {
  PDokanCCB ccb;
  PDokanFCB fcb;
  PFILE_OBJECT fileObject;
  NTSTATUS status = STATUS_PENDING;

  fileObject = RequestContext->IrpSp->FileObject;
  DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p", fileObject);

  if (fileObject == NULL || !RequestContext->Vcb) {
    return STATUS_INVALID_PARAMETER;
  }

  ccb = fileObject->FsContext2;
  if (ccb == NULL) {
    return STATUS_INVALID_PARAMETER;
  }

  fcb = ccb->Fcb;
  if (fcb == NULL) {
    return STATUS_INVALID_PARAMETER;
  }

  // Reject non-directory handles before acquiring VCB/FCB resources
  // (DOKAN_FILE_DIRECTORY is set at create completion and only cleared once
  // OpenCount reaches 0), matching FastFAT status order and keeping invalid
  // file-handle calls off Vcb->Resource.
  if (!DokanFCBFlagsIsSet(fcb, DOKAN_FILE_DIRECTORY)) {
    return STATUS_INVALID_PARAMETER;
  }

  // Acquire Vcb->Resource RO before Fcb->MainResource RO to preserve canonical
  // lock ordering (Vcb->Resource -> Fcb->MainResource ->
  // Vcb->DirNotifyNameLock -> Vcb->NotifySync) while serializing against both
  // DokanCleanupAllChangeNotificationWaiters (Vcb->Resource RW) and
  // DokanDispatchCleanup (Fcb->MainResource RW).
  DokanVCBLockRO(RequestContext->Vcb);
  DokanFCBLockRO(fcb);
  __try {
    if (IsUnmountPendingVcb(RequestContext->Vcb)) {
      status = STATUS_NO_SUCH_DEVICE;
      __leave;
    }

    if ((ReadNoFence((LONG const volatile *)&fileObject->Flags) &
         FO_CLEANUP_COMPLETE) != 0) {
      RequestContext->Irp->IoStatus.Information = 0;
      status = STATUS_NOTIFY_CLEANUP;
      __leave;
    }

    if (DokanFCBIsPendingDeletion(fcb) || DokanFCBIsPosixUnlinked(fcb)) {
      status = STATUS_DELETE_PENDING;
      __leave;
    }

    // Tracked for debugging and to let POSIX directory replacement clean up
    // only CCBs that registered in DirNotifyList.
    DokanFCBFlagsSetBit(fcb, DOKAN_EVER_USED_IN_NOTIFY_LIST);
    DokanCCBFlagsSetBit(ccb, DOKAN_EVER_USED_IN_NOTIFY_LIST);
    // Note that this stores a pointer to the FileName embedded in the FCB in
    // the opaque DirNotifyList (the string is not copied). Hold
    // DirNotifyNameLock shared and release it in __finally in case
    // FsRtlNotifyFullChangeDirectory raises (for example on low pool).
    DokanResourceLockRO(&RequestContext->Vcb->DirNotifyNameLock);
    __try {
      FsRtlNotifyFullChangeDirectory(
          RequestContext->Vcb->NotifySync, &RequestContext->Vcb->DirNotifyList,
          ccb, (PSTRING)&fcb->FileName,
          BooleanFlagOn(RequestContext->IrpSp->Flags, SL_WATCH_TREE), FALSE,
          RequestContext->IrpSp->Parameters.NotifyDirectory.CompletionFilter,
          RequestContext->Irp, NULL, NULL);
    } __finally {
      DokanResourceUnlock(&RequestContext->Vcb->DirNotifyNameLock);
    }

    // FsRtlNotifyFullChangeDirectory has now completed or pended the IRP and it
    // is unsafe to access or complete the IRP.
    RequestContext->DoNotComplete = TRUE;
  } __finally {
    DokanFCBUnlock(fcb);
    DokanVCBUnlock(RequestContext->Vcb);
  }

  return status;
}

// Compile-time layout invariants relied on by DokanCoreValidateDirEntryChain
// and DokanValidateDirEntryShortNames for every supported directory class.
#define DOKAN_ASSERT_DIR_ENTRY_LAYOUT(type, expected_align)             \
  C_ASSERT(FIELD_OFFSET(type, NextEntryOffset) == 0 &&                  \
           RTL_FIELD_SIZE(type, NextEntryOffset) == sizeof(uint32_t) && \
           RTL_FIELD_SIZE(type, FileNameLength) == sizeof(uint32_t) &&  \
           _Alignof(type) == (expected_align))
#define DOKAN_ASSERT_DIR_BOTH_LAYOUT(type)                             \
  C_ASSERT(FIELD_OFFSET(type, ShortNameLength) > 0 &&                  \
           FIELD_OFFSET(type, ShortNameLength) <                       \
               FIELD_OFFSET(type, FileName) &&                         \
           RTL_FIELD_SIZE(type, ShortNameLength) == sizeof(uint8_t) && \
           RTL_FIELD_SIZE(type, ShortName) == 12u * sizeof(WCHAR))

DOKAN_ASSERT_DIR_ENTRY_LAYOUT(FILE_DIRECTORY_INFORMATION, sizeof(ULONGLONG));
DOKAN_ASSERT_DIR_ENTRY_LAYOUT(FILE_FULL_DIR_INFORMATION, sizeof(ULONGLONG));
DOKAN_ASSERT_DIR_ENTRY_LAYOUT(FILE_BOTH_DIR_INFORMATION, sizeof(ULONGLONG));
DOKAN_ASSERT_DIR_ENTRY_LAYOUT(FILE_NAMES_INFORMATION, sizeof(ULONG));
DOKAN_ASSERT_DIR_ENTRY_LAYOUT(FILE_ID_BOTH_DIR_INFORMATION, sizeof(ULONGLONG));
DOKAN_ASSERT_DIR_ENTRY_LAYOUT(FILE_ID_FULL_DIR_INFORMATION, sizeof(ULONGLONG));
DOKAN_ASSERT_DIR_ENTRY_LAYOUT(FILE_ID_EXTD_DIR_INFORMATION, sizeof(ULONGLONG));
DOKAN_ASSERT_DIR_ENTRY_LAYOUT(FILE_ID_EXTD_BOTH_DIR_INFORMATION,
                              sizeof(ULONGLONG));
DOKAN_ASSERT_DIR_BOTH_LAYOUT(FILE_BOTH_DIR_INFORMATION);
DOKAN_ASSERT_DIR_BOTH_LAYOUT(FILE_ID_BOTH_DIR_INFORMATION);
DOKAN_ASSERT_DIR_BOTH_LAYOUT(FILE_ID_EXTD_BOTH_DIR_INFORMATION);

#undef DOKAN_ASSERT_DIR_BOTH_LAYOUT
#undef DOKAN_ASSERT_DIR_ENTRY_LAYOUT

typedef struct _DOKAN_DIR_ENTRY_LAYOUT {
  uint32_t NameLengthOffset;
  uint32_t NameOffset;
  uint32_t EntryAlignment;
  uint32_t ShortNameLengthOffset;  // 0 when the class has no ShortName field.
  uint32_t ShortNameMaxBytes;
} DOKAN_DIR_ENTRY_LAYOUT;

// Maps each supported directory FILE_INFORMATION_CLASS to its WDK entry layout.
// Per WDK <ntifs.h>, FILE_NAMES_INFORMATION requires LONG (4-byte) alignment
// (which also accepts 8-byte QuadAlign output from dokan3.dll, matching
// [MS-FSCC] batching); all other supported classes require LONGLONG (8-byte)
// alignment.
static BOOLEAN DokanGetDirEntryLayout(__in FILE_INFORMATION_CLASS InfoClass,
                                      __out DOKAN_DIR_ENTRY_LAYOUT *Layout) {
#define DOKAN_DIR_LAYOUT(type)                                           \
  (DOKAN_DIR_ENTRY_LAYOUT){(uint32_t)FIELD_OFFSET(type, FileNameLength), \
                           (uint32_t)FIELD_OFFSET(type, FileName),       \
                           (uint32_t)_Alignof(type), 0u, 0u}
#define DOKAN_DIR_BOTH_LAYOUT(type)                                       \
  (DOKAN_DIR_ENTRY_LAYOUT) {                                              \
    (uint32_t)FIELD_OFFSET(type, FileNameLength),                         \
        (uint32_t)FIELD_OFFSET(type, FileName), (uint32_t)_Alignof(type), \
        (uint32_t)FIELD_OFFSET(type, ShortNameLength),                    \
        (uint32_t)RTL_FIELD_SIZE(type, ShortName)                         \
  }

  switch (InfoClass) {
    case FileDirectoryInformation:
      *Layout = DOKAN_DIR_LAYOUT(FILE_DIRECTORY_INFORMATION);
      return TRUE;
    case FileFullDirectoryInformation:
      *Layout = DOKAN_DIR_LAYOUT(FILE_FULL_DIR_INFORMATION);
      return TRUE;
    case FileBothDirectoryInformation:
      *Layout = DOKAN_DIR_BOTH_LAYOUT(FILE_BOTH_DIR_INFORMATION);
      return TRUE;
    case FileNamesInformation:
      *Layout = DOKAN_DIR_LAYOUT(FILE_NAMES_INFORMATION);
      return TRUE;
    case FileIdBothDirectoryInformation:
      *Layout = DOKAN_DIR_BOTH_LAYOUT(FILE_ID_BOTH_DIR_INFORMATION);
      return TRUE;
    case FileIdFullDirectoryInformation:
      *Layout = DOKAN_DIR_LAYOUT(FILE_ID_FULL_DIR_INFORMATION);
      return TRUE;
    case FileIdExtdDirectoryInformation:
      *Layout = DOKAN_DIR_LAYOUT(FILE_ID_EXTD_DIR_INFORMATION);
      return TRUE;
    case FileIdExtdBothDirectoryInformation:
      *Layout = DOKAN_DIR_BOTH_LAYOUT(FILE_ID_EXTD_BOTH_DIR_INFORMATION);
      return TRUE;
    default:
      RtlZeroMemory(Layout, sizeof(*Layout));
      return FALSE;
  }

#undef DOKAN_DIR_BOTH_LAYOUT
#undef DOKAN_DIR_LAYOUT
}

// Validates ShortNameLength on *Both* directory classes after
// DokanCoreValidateDirEntryChain has verified every entry header and
// NextEntryOffset lies in [0, BufBytes) and terminates at 0.
static BOOLEAN DokanValidateDirEntryShortNames(
    __in_bcount(BufBytes) const uint8_t *Buf, __in uint32_t BufBytes,
    __in const DOKAN_DIR_ENTRY_LAYOUT *Layout) {
  uint32_t pos = 0u;
  if (Layout->ShortNameLengthOffset == 0u) {
    return TRUE;
  }
  while (BufBytes - pos >= Layout->NameOffset) {
    // Read unsigned so negative CCHAR values (0x80..0xFF) fail the upper bound.
    const uint8_t shortNameLen = Buf[pos + Layout->ShortNameLengthOffset];
    uint32_t nextOffset = 0u;
    if (shortNameLen > Layout->ShortNameMaxBytes || (shortNameLen & 1u) != 0u) {
      return FALSE;
    }
    RtlCopyMemory(&nextOffset, Buf + pos, sizeof(nextOffset));
    if (nextOffset == 0u) {
      return TRUE;
    }
    if (nextOffset < Layout->NameOffset || nextOffset > BufBytes - pos) {
      return FALSE;
    }
    pos += nextOffset;
  }
  return FALSE;
}

// Validates an untrusted METHOD_BUFFERED directory reply payload (already
// bounded against EventInfo->Length by DokanCoreValidateReplyPayload)
// before copying it into the caller's output buffer. Rejects zero-length
// NT_SUCCESS / STATUS_BUFFER_OVERFLOW replies as a Dokan wire rule matching
// MatchFiles (dokan/directory.c), which always emits at least one entry on
// STATUS_SUCCESS and at least the fixed header on STATUS_BUFFER_OVERFLOW (and
// STATUS_NO_SUCH_FILE / STATUS_NO_MORE_FILES when empty, rather than the WDK
// NtQueryDirectoryFile subsequent-call STATUS_SUCCESS / Information == 0
// signal), so callers never observe success/overflow over an uninitialized
// output buffer.
static BOOLEAN DokanValidateDirectoryReply(
    __in PREQUEST_CONTEXT RequestContext,
    __in const EVENT_INFORMATION *EventInfo,
    __in_bcount(EventInfo->BufferLength) const uint8_t *Payload) {
  const FILE_INFORMATION_CLASS infoClass =
      RequestContext->IrpSp->Parameters.QueryDirectory.FileInformationClass;
  DOKAN_DIR_ENTRY_LAYOUT layout = {0};

  if (!DokanGetDirEntryLayout(infoClass, &layout)) {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Rejecting directory reply for unsupported FileInformationClass=%d",
        (int)infoClass);
    return FALSE;
  }
  if (!DokanCoreValidateDirEntryChain(
          Payload, EventInfo->BufferLength, layout.NameLengthOffset,
          layout.NameOffset, layout.EntryAlignment,
          EventInfo->Status == STATUS_BUFFER_OVERFLOW) ||
      !DokanValidateDirEntryShortNames(Payload, EventInfo->BufferLength,
                                       &layout)) {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Rejecting malformed directory entry chain (class=%d, status=%x, "
        "len=%lu)",
        (int)infoClass, EventInfo->Status, EventInfo->BufferLength);
    return FALSE;
  }
  return TRUE;
}

// Runs at <= DISPATCH_LEVEL without Fcb->MainResource (pull thread, cancel
// routine, or pending-IRP teardown). A failed or canceled SL_RESTART_SCAN
// rewinds the cursor because user mode may have replaced or dropped its cached
// DirList; never trust EventInfo->Operation.Directory.Index on error paths.
static VOID DokanRewindCursorOnFailedRestart(__in UCHAR IrpSpFlags,
                                             __inout_opt PDokanCCB Ccb) {
  if (Ccb != NULL && FlagOn(IrpSpFlags, SL_RESTART_SCAN) &&
      !FlagOn(IrpSpFlags, SL_INDEX_SPECIFIED)) {
    InterlockedExchange64((LONG64 volatile *)&Ccb->Context, 0);
  }
}

_IRQL_requires_max_(DISPATCH_LEVEL) VOID
    DokanRewindDirectoryCursorOnCanceledRestart(
        _In_ const IO_STACK_LOCATION *IrpSp) {
  if (IrpSp->MajorFunction != IRP_MJ_DIRECTORY_CONTROL ||
      IrpSp->MinorFunction != IRP_MN_QUERY_DIRECTORY) {
    return;
  }
  PFILE_OBJECT fileObject = IrpSp->FileObject;
  if (fileObject == NULL || fileObject->FsContext2 == NULL ||
      GetIdentifierType(fileObject->FsContext2) != CCB) {
    return;
  }
  DokanRewindCursorOnFailedRestart(IrpSp->Flags,
                                   (PDokanCCB)fileObject->FsContext2);
}

VOID DokanCompleteDirectoryControl(__in PREQUEST_CONTEXT RequestContext,
                                   __in PEVENT_INFORMATION EventInfo) {
  ULONG bufferLen = 0;
  PVOID buffer = NULL;
  PDokanCCB ccb = NULL;
  BOOLEAN isSuccessOrOverflow = FALSE;

  DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p",
                     RequestContext->IrpSp->FileObject);

  bufferLen = RequestContext->IrpSp->Parameters.QueryDirectory.Length;
  ccb = (RequestContext->IrpSp->FileObject != NULL)
            ? RequestContext->IrpSp->FileObject->FsContext2
            : NULL;

  if (EventInfo->Operation.Directory.Reserved0 != 0) {
    DokanRewindCursorOnFailedRestart(RequestContext->IrpSp->Flags, ccb);
    RequestContext->Irp->IoStatus.Information = 0;
    RequestContext->Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
    DokanFreeAllocatedMdl(RequestContext);
    return;
  }

  buffer = GetOutputBuffer(RequestContext->Irp);
  if (bufferLen == 0 || buffer == NULL || bufferLen < EventInfo->BufferLength) {
    DokanRewindCursorOnFailedRestart(RequestContext->IrpSp->Flags, ccb);
    RequestContext->Irp->IoStatus.Information = 0;
    RequestContext->Irp->IoStatus.Status = STATUS_INSUFFICIENT_RESOURCES;
    DokanFreeAllocatedMdl(RequestContext);
    return;
  }

  isSuccessOrOverflow = (BOOLEAN)(NT_SUCCESS(EventInfo->Status) ||
                                  EventInfo->Status == STATUS_BUFFER_OVERFLOW);

  if (isSuccessOrOverflow) {
    // Address the variable-length tail via FIELD_OFFSET rather than the fixed
    // 8-byte EventInfo->Buffer array member.
    const uint8_t *payload =
        (const uint8_t *)EventInfo + FIELD_OFFSET(EVENT_INFORMATION, Buffer);
    if (!DokanValidateDirectoryReply(RequestContext, EventInfo, payload)) {
      DokanRewindCursorOnFailedRestart(RequestContext->IrpSp->Flags, ccb);
      RequestContext->Irp->IoStatus.Information = 0;
      RequestContext->Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
      DokanFreeAllocatedMdl(RequestContext);
      return;
    }
    RtlCopyMemory(buffer, payload, EventInfo->BufferLength);
    if (EventInfo->BufferLength < bufferLen) {
      RtlZeroMemory((PUCHAR)buffer + EventInfo->BufferLength,
                    bufferLen - EventInfo->BufferLength);
    }
  }

  DOKAN_LOG_FINE_IRP(RequestContext, "EventInfo->Directory.Index = %lu",
                     EventInfo->Operation.Directory.Index);
  DOKAN_LOG_FINE_IRP(RequestContext, "EventInfo->BufferLength = %lu",
                     EventInfo->BufferLength);
  DOKAN_LOG_FINE_IRP(RequestContext, "EventInfo->Status = %x(%lu)",
                     EventInfo->Status, EventInfo->Status);

  if (ccb != NULL) {
    // Runs on the pull thread: never acquire Fcb->MainResource here.
    if (isSuccessOrOverflow) {
      InterlockedExchange64((LONG64 volatile *)&ccb->Context,
                            (LONG64)EventInfo->Operation.Directory.Index);
    } else {
      DokanRewindCursorOnFailedRestart(RequestContext->IrpSp->Flags, ccb);
    }
  }

  RequestContext->Irp->IoStatus.Information =
      isSuccessOrOverflow ? EventInfo->BufferLength : 0;
  RequestContext->Irp->IoStatus.Status = EventInfo->Status;

  DokanFreeAllocatedMdl(RequestContext);
}
