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

// EVENT_CONTEXT_MAX_SIZE and sizeof(EVENT_CONTEXT) are both 8-byte aligned
// (pinned in abi_static_asserts.c), so
// maxPatternLength = EVENT_CONTEXT_MAX_SIZE - sizeof(EVENT_CONTEXT) keeps the
// 8-byte-rounded EVENT_CONTEXT length <= EVENT_CONTEXT_MAX_SIZE while leaving
// headroom after SearchPatternBase[0] + patternLen for the NUL terminator.
C_ASSERT(sizeof(EVENT_CONTEXT) >=
         FIELD_OFFSET(EVENT_CONTEXT, Operation.Directory.SearchPatternBase) +
             sizeof(WCHAR));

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
      eventContext->FileFlags |= DOKAN_DIR_MATCH_ALL;
    }

    if (patternLen > 0 && patternBuf != NULL) {
      eventContext->Operation.Directory.SearchPatternLength = patternLen;
      eventContext->Operation.Directory.SearchPatternOffset = 0;
      RtlCopyMemory(&eventContext->Operation.Directory.SearchPatternBase[0],
                    patternBuf, patternLen);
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
    DOKAN_LOG_FINE_IRP(RequestContext, "ccb->SearchPattern %ws",
                       &eventContext->Operation.Directory.SearchPatternBase[0]);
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
  // lock ordering (Vcb->Resource -> Fcb->MainResource -> Vcb->NotifySync) while
  // serializing against both DokanCleanupAllChangeNotificationWaiters
  // (Vcb->Resource RW) and DokanDispatchCleanup (Fcb->MainResource RW).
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

    if (DokanFCBIsPendingDeletion(fcb)) {
      status = STATUS_DELETE_PENDING;
      __leave;
    }

    // These flags are only set for debugging purposes.
    DokanFCBFlagsSetBit(fcb, DOKAN_EVER_USED_IN_NOTIFY_LIST);
    DokanCCBFlagsSetBit(ccb, DOKAN_EVER_USED_IN_NOTIFY_LIST);
    // Note that this stores a pointer to the FileName embedded in the FCB in
    // the opaque DirNotifyList (the string is not copied).
    FsRtlNotifyFullChangeDirectory(
        RequestContext->Vcb->NotifySync, &RequestContext->Vcb->DirNotifyList,
        ccb, (PSTRING)&fcb->FileName,
        BooleanFlagOn(RequestContext->IrpSp->Flags, SL_WATCH_TREE), FALSE,
        RequestContext->IrpSp->Parameters.NotifyDirectory.CompletionFilter,
        RequestContext->Irp, NULL, NULL);

    // FsRtlNotifyFullChangeDirectory has now completed or pended the IRP and it
    // is unsafe to access or complete the IRP.
    RequestContext->DoNotComplete = TRUE;
  } __finally {
    DokanFCBUnlock(fcb);
    DokanVCBUnlock(RequestContext->Vcb);
  }

  return status;
}

// Runs on the pull thread without Fcb->MainResource. A failed SL_RESTART_SCAN
// still rewinds the cursor (user mode may have dropped its cached DirList);
// never trust EventInfo->Operation.Directory.Index on error paths.
static VOID DokanRewindCursorOnFailedRestart(__in UCHAR IrpSpFlags,
                                             __inout_opt PDokanCCB Ccb) {
  if (Ccb != NULL && FlagOn(IrpSpFlags, SL_RESTART_SCAN) &&
      !FlagOn(IrpSpFlags, SL_INDEX_SPECIFIED)) {
    InterlockedExchange64((LONG64 volatile *)&Ccb->Context, 0);
  }
}

VOID DokanCompleteDirectoryControl(__in PREQUEST_CONTEXT RequestContext,
                                   __in PEVENT_INFORMATION EventInfo) {
  ULONG bufferLen = 0;
  PVOID buffer = NULL;
  PDokanCCB ccb = NULL;
  BOOLEAN isSuccessOrOverflow = FALSE;

  DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p",
                     RequestContext->IrpSp->FileObject);

  buffer = GetOutputBuffer(RequestContext->Irp);
  bufferLen = RequestContext->IrpSp->Parameters.QueryDirectory.Length;
  ccb = (RequestContext->IrpSp->FileObject != NULL)
            ? RequestContext->IrpSp->FileObject->FsContext2
            : NULL;

  if (bufferLen == 0 || buffer == NULL || bufferLen < EventInfo->BufferLength) {
    DokanRewindCursorOnFailedRestart(RequestContext->IrpSp->Flags, ccb);
    RequestContext->Irp->IoStatus.Information = 0;
    RequestContext->Irp->IoStatus.Status = STATUS_INSUFFICIENT_RESOURCES;
    DokanFreeAllocatedMdl(RequestContext);
    return;
  }

  isSuccessOrOverflow = (BOOLEAN)(NT_SUCCESS(EventInfo->Status) ||
                                  EventInfo->Status == STATUS_BUFFER_OVERFLOW);

  if (isSuccessOrOverflow && EventInfo->BufferLength > 0) {
    RtlCopyMemory(buffer, EventInfo->Buffer, EventInfo->BufferLength);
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
    ccb->UserContext = EventInfo->Context;
  }

  RequestContext->Irp->IoStatus.Information =
      isSuccessOrOverflow ? EventInfo->BufferLength : 0;
  RequestContext->Irp->IoStatus.Status = EventInfo->Status;

  DokanFreeAllocatedMdl(RequestContext);
}
