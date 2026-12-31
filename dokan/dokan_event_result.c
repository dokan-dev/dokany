/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2026 Dokan Project Contributors

  http://dokan-dev.github.io

This program is free software; you can redistribute it and/or modify it under
the terms of the GNU Lesser General Public License as published by the Free
Software Foundation; either version 3 of the License, or (at your option) any
later version.

This program is distributed in the hope that it will be useful, but WITHOUT ANY
WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
FOR A PARTICULAR PURPOSE. See the GNU Lesser General Public License for more
details.

You should have received a copy of the GNU Lesser General Public License along
with this program. If not, see <http://www.gnu.org/licenses/>.
*/

#include "dokani.h"
#include "dokan_pool.h"
#include "core/wire_validate.h"

#include <assert.h>
#include <stdint.h>
#include <stdlib.h>

// dokan3.dll sends at most one reply frame per FSCTL_EVENT_PROCESS_N_PULL call
// (C <= 1), so a pooled IoBatch buffer always fits an inline 0x21 frame.
C_ASSERT(BATCH_EVENT_CONTEXT_SIZE >= DOKAN_EVENT_CONTEXT_V3_0_SIZE);
C_ASSERT(sizeof(EVENT_CONTEXT) >= DOKAN_EVENT_CONTEXT_V3_0_SIZE);

typedef struct _DOKAN_OPTION_FLAG_MAP {
  ULONG64 OptionBit;
  ULONG64 EventBit;
} DOKAN_OPTION_FLAG_MAP;

ULONG64 DokanBuildEventStartFlags(_In_ ULONG64 Options,
                                  _In_ BOOL AllowIpcBatching,
                                  _In_ BOOL DriveLetterInUse) {
  static const DOKAN_OPTION_FLAG_MAP kFlagMap[] = {
      {DOKAN_OPTION_ALT_STREAM, DOKAN_EVENT_ALTERNATIVE_STREAM_ON},
      {DOKAN_OPTION_REMOVABLE, DOKAN_EVENT_REMOVABLE},
      {DOKAN_OPTION_WRITE_PROTECT, DOKAN_EVENT_WRITE_PROTECT},
      {DOKAN_OPTION_MOUNT_MANAGER, DOKAN_EVENT_MOUNT_MANAGER},
      {DOKAN_OPTION_CURRENT_SESSION, DOKAN_EVENT_CURRENT_SESSION},
      {DOKAN_OPTION_FILELOCK_USER_MODE, DOKAN_EVENT_FILELOCK_USER_MODE},
      {DOKAN_OPTION_ENABLE_UNMOUNT_NETWORK_DRIVE,
       DOKAN_EVENT_ENABLE_NETWORK_UNMOUNT},
      {DOKAN_OPTION_CASE_SENSITIVE, DOKAN_EVENT_CASE_SENSITIVE},
      {DOKAN_OPTION_DISPATCH_DRIVER_LOGS, DOKAN_EVENT_DISPATCH_DRIVER_LOGS},
      {DOKAN_OPTION_POSIX_UNLINK_RENAME, DOKAN_EVENT_POSIX_UNLINK_RENAME},
  };
  // Forward implementation-private bits 56..63 unchanged; standard upstream
  // dokan3.sys masks them off before applying mount flags.
  ULONG64 flags = Options & DOKAN_OPTION_PRIVATE_MASK;
  for (size_t i = 0; i < ARRAYSIZE(kFlagMap); ++i) {
    if ((Options & kFlagMap[i].OptionBit) != 0ULL) {
      flags |= kFlagMap[i].EventBit;
    }
  }
  if (AllowIpcBatching) {
    flags |= DOKAN_EVENT_ALLOW_IPC_BATCHING;
  }
  if (DriveLetterInUse) {
    flags |= DOKAN_EVENT_DRIVE_LETTER_IN_USE;
  }
  return flags;
}

BOOL DokanValidateEventContextFrame(_In_reads_bytes_opt_(RemainingBytes)
                                        const EVENT_CONTEXT *Context,
                                    _In_ size_t RemainingBytes,
                                    _Out_ size_t *OutAdvance) {
  *OutAdvance = 0u;
  if (Context == NULL || RemainingBytes < DOKAN_EVENT_CONTEXT_V3_0_SIZE) {
    DokanDbgPrintW(
        L"Dokan Error: Truncated EVENT_CONTEXT frame (remaining=%Iu).\n",
        RemainingBytes);
    return FALSE;
  }
  assert(((uintptr_t)Context % 8u) == 0u);
  ULONG contextLength = Context->Length;
  size_t advance = 0u;
  if (!DokanCoreStepEventContextBatch(RemainingBytes, contextLength,
                                      DOKAN_EVENT_CONTEXT_V3_0_SIZE,
                                      &advance)) {
    DokanDbgPrintW(
        L"Dokan Error: Invalid EVENT_CONTEXT length %lu (remaining=%Iu).\n",
        contextLength, RemainingBytes);
    return FALSE;
  }
  USHORT headerSize = Context->HeaderSize;
  if (headerSize < DOKAN_EVENT_CONTEXT_V3_0_SIZE ||
      (ULONG)headerSize > contextLength) {
    DokanDbgPrintW(
        L"Dokan Error: Invalid EVENT_CONTEXT HeaderSize %u (length=%lu).\n",
        (unsigned int)headerSize, contextLength);
    return FALSE;
  }
  *OutAdvance = advance;
  return TRUE;
}

BOOL DokanResolveEventContextSlice(
    _In_opt_ const EVENT_CONTEXT *Context, _In_ ULONG Offset, _In_ ULONG Length,
    _In_ ULONG Alignment, _Outptr_result_maybenull_ const VOID **OutPtr) {
  *OutPtr = NULL;
  if (Context == NULL || Alignment == 0u ||
      (Alignment & (Alignment - 1u)) != 0u) {
    return FALSE;
  }
  const ULONG headerSize = (ULONG)Context->HeaderSize;
  const ULONG totalBytes = Context->Length;
  if (headerSize < DOKAN_EVENT_CONTEXT_V3_0_SIZE ||
      !DokanCoreValidateTrailingSlice(headerSize, totalBytes, Offset, Length,
                                      totalBytes)) {
    return FALSE;
  }
  if (Length == 0u) {
    return TRUE;
  }
  const ULONG alignMask = Alignment - 1u;
  if ((Offset & alignMask) != 0u ||
      ((uintptr_t)Context & (uintptr_t)alignMask) != 0u) {
    return FALSE;
  }
  *OutPtr = (const UCHAR *)Context + Offset;
  return TRUE;
}

typedef struct _DOKAN_BYTE_SLICE {
  ULONG Offset;
  ULONG Length;
} DOKAN_BYTE_SLICE;

static BOOL HasOverlappingSlices(const DOKAN_BYTE_SLICE *Slices, size_t Count) {
  for (size_t i = 0; i < Count; ++i) {
    for (size_t j = i + 1; j < Count; ++j) {
      if (DokanCoreSlicesOverlap(Slices[i].Offset, Slices[i].Length,
                                 Slices[j].Offset, Slices[j].Length)) {
        return TRUE;
      }
    }
  }
  return FALSE;
}

static BOOL DecodeEventContextUnicodeString(
    _Inout_ PEVENT_CONTEXT EventContext, _In_ ULONG Offset,
    _Out_ DOKAN_UNICODE_STRING *OutString, _Out_ ULONG *OutSpan) {
  OutString->Length = 0;
  OutString->MaximumLength = 0;
  OutString->Buffer = NULL;
  *OutSpan = 0;
  if (Offset == 0u) {
    return TRUE;
  }
  const ULONG hdrSize =
      (ULONG)FIELD_OFFSET(DOKAN_UNICODE_STRING_INTERMEDIATE, Buffer);
  const VOID *hdrRaw = NULL;
  if (!DokanResolveEventContextSlice(EventContext, Offset, hdrSize,
                                     (ULONG)sizeof(WCHAR), &hdrRaw) ||
      hdrRaw == NULL) {
    return FALSE;
  }
  USHORT strLen = 0;
  USHORT maxLen = 0;
  RtlCopyMemory(&strLen,
                (const UCHAR *)hdrRaw +
                    offsetof(DOKAN_UNICODE_STRING_INTERMEDIATE, Length),
                sizeof(strLen));
  RtlCopyMemory(&maxLen,
                (const UCHAR *)hdrRaw +
                    offsetof(DOKAN_UNICODE_STRING_INTERMEDIATE, MaximumLength),
                sizeof(maxLen));
  const ULONG avail = EventContext->Length - Offset - hdrSize;
  if (strLen == 0u || (strLen & 1u) != 0u || (maxLen & 1u) != 0u ||
      strLen > maxLen || (ULONG)maxLen > avail) {
    return FALSE;
  }
  OutString->Length = strLen;
  OutString->MaximumLength = maxLen;
  OutString->Buffer = (PWSTR)((PCHAR)EventContext + Offset + hdrSize);
  *OutSpan = hdrSize + (ULONG)maxLen;
  return TRUE;
}

static BOOL DecodeCreateSecurityDescriptor(
    _Inout_ PEVENT_CONTEXT EventContext, _In_ ULONG Offset, _In_ ULONG Length,
    _Outptr_result_maybenull_ PSECURITY_DESCRIPTOR *OutSd) {
  *OutSd = NULL;
  const VOID *sdRaw = NULL;
  if (!DokanResolveEventContextSlice(EventContext, Offset, Length,
                                     (ULONG)sizeof(ULONG), &sdRaw)) {
    return FALSE;
  }
  if (Length == 0u) {
    return TRUE;
  }
  if (sdRaw == NULL || Length < (ULONG)sizeof(SECURITY_DESCRIPTOR_RELATIVE)) {
    return FALSE;
  }
  SECURITY_DESCRIPTOR_RELATIVE sdHeader;
  RtlCopyMemory(&sdHeader, sdRaw, sizeof(sdHeader));
  if ((sdHeader.Control & SE_SELF_RELATIVE) == 0) {
    return FALSE;
  }
  *OutSd = (PSECURITY_DESCRIPTOR)((PCHAR)EventContext + Offset);
  return TRUE;
}

BOOL DokanDecodeCreateEventPayload(
    _Inout_opt_ PEVENT_CONTEXT EventContext,
    _Out_ PDOKAN_IO_SECURITY_CONTEXT OutSecurityContext,
    _Outptr_result_maybenull_ PWCHAR *OutFileName) {
  ZeroMemory(OutSecurityContext, sizeof(*OutSecurityContext));
  *OutFileName = NULL;
  if (EventContext == NULL) {
    return FALSE;
  }

  const CREATE_CONTEXT *createCtx = &EventContext->Operation.Create;
  const DOKAN_ACCESS_STATE_INTERMEDIATE *srcAccess =
      &createCtx->SecurityContext.AccessState;

  const ULONG sdOff = srcAccess->SecurityDescriptorOffset;
  const ULONG sdLen = createCtx->SecurityDescriptorLength;
  if ((createCtx->CreateFlags & DOKAN_CREATE_FLAG_SD_ASSIGN_FAILED) != 0u &&
      (NT_SUCCESS(createCtx->SdAssignStatus) || sdLen != 0u)) {
    return FALSE;
  }
  PSECURITY_DESCRIPTOR sdPtr = NULL;
  if (!DecodeCreateSecurityDescriptor(EventContext, sdOff, sdLen, &sdPtr)) {
    return FALSE;
  }

  const ULONG objNameOff = srcAccess->UnicodeStringObjectNameOffset;
  DOKAN_UNICODE_STRING objName;
  ULONG objNameSpan = 0u;
  if (!DecodeEventContextUnicodeString(EventContext, objNameOff, &objName,
                                       &objNameSpan)) {
    return FALSE;
  }

  const ULONG objTypeOff = srcAccess->UnicodeStringObjectTypeOffset;
  DOKAN_UNICODE_STRING objType;
  ULONG objTypeSpan = 0u;
  if (!DecodeEventContextUnicodeString(EventContext, objTypeOff, &objType,
                                       &objTypeSpan)) {
    return FALSE;
  }

  const ULONG fileNameOff = createCtx->FileNameOffset;
  const ULONG fileNameLen = createCtx->FileNameLength;
  if (fileNameLen == 0u || (fileNameLen & 1u) != 0u ||
      fileNameLen > (ULONG)(UINT32_MAX - sizeof(WCHAR))) {
    return FALSE;
  }
  const ULONG fileNameSpan = fileNameLen + (ULONG)sizeof(WCHAR);
  const VOID *fileNameRaw = NULL;
  if (!DokanResolveEventContextSlice(EventContext, fileNameOff, fileNameSpan,
                                     (ULONG)sizeof(WCHAR), &fileNameRaw) ||
      fileNameRaw == NULL) {
    return FALSE;
  }
  PWCHAR fileName = (PWCHAR)((PCHAR)EventContext + fileNameOff);
  if (fileName[fileNameLen / sizeof(WCHAR)] != L'\0') {
    return FALSE;
  }

  const DOKAN_BYTE_SLICE slices[4] = {
      {sdOff, sdLen},
      {objNameOff, objNameSpan},
      {objTypeOff, objTypeSpan},
      {fileNameOff, fileNameSpan},
  };
  if (HasOverlappingSlices(slices, 4u)) {
    return FALSE;
  }

  OutSecurityContext->AccessState.SecurityEvaluated =
      srcAccess->SecurityEvaluated;
  OutSecurityContext->AccessState.GenerateAudit = srcAccess->GenerateAudit;
  OutSecurityContext->AccessState.GenerateOnClose = srcAccess->GenerateOnClose;
  OutSecurityContext->AccessState.AuditPrivileges = srcAccess->AuditPrivileges;
  OutSecurityContext->AccessState.Flags = srcAccess->Flags;
  OutSecurityContext->AccessState.RemainingDesiredAccess =
      srcAccess->RemainingDesiredAccess;
  OutSecurityContext->AccessState.PreviouslyGrantedAccess =
      srcAccess->PreviouslyGrantedAccess;
  OutSecurityContext->AccessState.OriginalDesiredAccess =
      srcAccess->OriginalDesiredAccess;
  OutSecurityContext->AccessState.SecurityDescriptor = sdPtr;
  OutSecurityContext->AccessState.ObjectName = objName;
  OutSecurityContext->AccessState.ObjectType = objType;
  OutSecurityContext->DesiredAccess = createCtx->SecurityContext.DesiredAccess;
  *OutFileName = fileName;
  return TRUE;
}

NTSTATUS DokanCopyDirectorySearchPattern(
    _In_opt_ const EVENT_CONTEXT *EventContext,
    _Out_writes_opt_(StackCapacityChars) PWCHAR StackBuffer,
    _In_ size_t StackCapacityChars,
    _Outptr_result_maybenull_ LPCWSTR *OutPattern,
    _Outptr_result_maybenull_ PWCHAR *OutHeapPattern) {
  if (StackBuffer != NULL && StackCapacityChars > 0u) {
    StackBuffer[0] = L'\0';
  }
  *OutPattern = NULL;
  *OutHeapPattern = NULL;
  if (EventContext == NULL) {
    return STATUS_INVALID_PARAMETER;
  }

  const ULONG patLen = EventContext->Operation.Directory.SearchPatternLength;
  const ULONG patOff = EventContext->Operation.Directory.SearchPatternOffset;
  if ((patLen & 1u) != 0u) {
    return STATUS_INVALID_PARAMETER;
  }
  const VOID *patRaw = NULL;
  if (!DokanResolveEventContextSlice(EventContext, patOff, patLen,
                                     (ULONG)sizeof(WCHAR), &patRaw)) {
    return STATUS_INVALID_PARAMETER;
  }
  if (patLen == 0u) {
    return STATUS_SUCCESS;
  }
  if (patRaw == NULL) {
    return STATUS_INVALID_PARAMETER;
  }

  const size_t patChars = (size_t)(patLen / sizeof(WCHAR));
  if (patChars > SIZE_MAX / sizeof(WCHAR) - 1u) {
    return STATUS_INVALID_PARAMETER;
  }
  const size_t neededChars = patChars + 1u;
  PWCHAR dst = NULL;
  if (StackBuffer != NULL && neededChars <= StackCapacityChars) {
    dst = StackBuffer;
  } else {
    dst = (PWCHAR)malloc(neededChars * sizeof(WCHAR));
    if (dst == NULL) {
      return STATUS_NO_MEMORY;
    }
    *OutHeapPattern = dst;
  }
  RtlCopyMemory(dst, patRaw, patLen);
  dst[patChars] = L'\0';
  *OutPattern = dst;
  return STATUS_SUCCESS;
}

BOOL DokanTryGetEventInformationLength(ULONG BufferSize,
                                       PULONG EventInfoLength) {
  if (EventInfoLength == NULL) {
    return FALSE;
  }
  uint32_t length = 0;
  if (!DokanCoreCalcEventInfoLength(
          (uint32_t)sizeof(EVENT_INFORMATION),
          (uint32_t)FIELD_OFFSET(EVENT_INFORMATION, Buffer[0]),
          (uint32_t)BufferSize, &length)) {
    *EventInfoLength = 0;
    return FALSE;
  }
  *EventInfoLength = (ULONG)length;
  return TRUE;
}

static BOOL TryPopExtraEventResult(ULONG SizeOfEventInfo,
                                   PDOKAN_IO_EVENT IoEvent) {
  PEVENT_INFORMATION result = NULL;
  ULONG resultSize = 0;

  if (SizeOfEventInfo <= (16 * 1024)) {
    result = Pop16KEventResult();
    resultSize = DOKAN_EVENT_INFO_16K_SIZE;
  } else if (SizeOfEventInfo <= (32 * 1024)) {
    result = Pop32KEventResult();
    resultSize = DOKAN_EVENT_INFO_32K_SIZE;
  } else if (SizeOfEventInfo <= (64 * 1024)) {
    result = Pop64KEventResult();
    resultSize = DOKAN_EVENT_INFO_64K_SIZE;
  } else if (SizeOfEventInfo <= (128 * 1024)) {
    result = Pop128KEventResult();
    resultSize = DOKAN_EVENT_INFO_128K_SIZE;
  }

  if (result == NULL) {
    return FALSE;
  }
  IoEvent->EventResult = result;
  IoEvent->EventResultSize = resultSize;
  IoEvent->PoolAllocated = TRUE;
  return TRUE;
}

static NTSTATUS CreateDispatchCommonInternal(PDOKAN_IO_EVENT IoEvent,
                                             ULONG SizeOfEventInfo,
                                             BOOL UseExtraMemoryPool,
                                             BOOL ClearNonPoolBuffer,
                                             BOOL *DefaultPoolFailed) {
  assert(IoEvent != NULL);
  assert(IoEvent->EventResult == NULL && IoEvent->EventResultSize == 0 &&
         !IoEvent->HasFallbackStatus);
  *DefaultPoolFailed = FALSE;

  ULONG expectedLength = 0;
  if (!DokanTryGetEventInformationLength(SizeOfEventInfo, &expectedLength)) {
    DokanDbgPrint(
        "Dokan Error: Event result buffer size %lu overflows "
        "EVENT_INFORMATION.\n",
        SizeOfEventInfo);
    return STATUS_INVALID_PARAMETER;
  }

  if (SizeOfEventInfo <= DOKAN_EVENT_INFO_DEFAULT_BUFFER_SIZE) {
    PEVENT_INFORMATION result = PopEventResult();
    if (result == NULL) {
      *DefaultPoolFailed = TRUE;
      return STATUS_INSUFFICIENT_RESOURCES;
    }
    IoEvent->EventResult = result;
    IoEvent->EventResultSize = DOKAN_EVENT_INFO_DEFAULT_SIZE;
    IoEvent->PoolAllocated = TRUE;
  } else if (!UseExtraMemoryPool ||
             !TryPopExtraEventResult(SizeOfEventInfo, IoEvent)) {
    PEVENT_INFORMATION result = AllocAlignedEventResult(expectedLength);
    if (result == NULL) {
      return STATUS_INSUFFICIENT_RESOURCES;
    }
    ZeroMemory(result, ClearNonPoolBuffer ? (size_t)expectedLength
                                          : (size_t)FIELD_OFFSET(
                                                EVENT_INFORMATION, Buffer[0]));
    IoEvent->EventResult = result;
    IoEvent->EventResultSize = expectedLength;
    IoEvent->PoolAllocated = FALSE;
  }

  assert(IoEvent->EventResult != NULL &&
         IoEvent->EventResultSize >= expectedLength);
  assert(((uintptr_t)&IoEvent->EventResult->Buffer[0] % 64) == 0);

  IoEvent->EventResult->Length = sizeof(EVENT_INFORMATION);
  IoEvent->EventResult->Flags =
      (IoEvent->EventContext->MajorFunction == IRP_MJ_CREATE)
          ? DOKAN_EVENT_INFO_CREATE_REPLY
          : 0u;
  IoEvent->EventResult->SerialNumber = IoEvent->EventContext->SerialNumber;
  IoEvent->EventResult->Reserved0 = 0;
  // Context is create-only; only DispatchCreate populates it on a successful
  // IRP_MJ_CREATE after inserting into OpenTable.
  IoEvent->EventResult->Context = 0;
  IoEvent->EventResult->MetadataOffset = 0;
  IoEvent->EventResult->MetadataBytes = 0;
  ZeroMemory(IoEvent->EventResult->Reserved,
             sizeof(IoEvent->EventResult->Reserved));
  return STATUS_SUCCESS;
}

static VOID RecordFallbackError(_Inout_ PDOKAN_IO_EVENT IoEvent,
                                NTSTATUS Status) {
  assert(IoEvent != NULL);
  assert(IoEvent->EventContext != NULL);
  assert(IoEvent->EventResult == NULL);

  ReleaseDokanOpenInfo(IoEvent);

  IoEvent->HasFallbackStatus = TRUE;
  // Preserve the dispatch error status (including for IRP_MJ_CLEANUP) so
  // kernel DokanCompleteCleanup knows user-mode Cleanup did not run and skips
  // latching FinalDeleteCompleted/Unlinked before normalizing the outward
  // IRP_MJ_CLEANUP status to STATUS_SUCCESS.
  IoEvent->FallbackStatus = Status;
}

BOOL DokanHasPendingEventReply(_In_opt_ const DOKAN_IO_EVENT *IoEvent) {
  return IoEvent != NULL &&
         (IoEvent->EventResult != NULL || IoEvent->HasFallbackStatus);
}

static BOOL IsKnownNoReplyMajorFunction(ULONG MajorFunction) {
  return MajorFunction == IRP_MJ_CLOSE ||
         MajorFunction == DOKAN_IRP_LOG_MESSAGE ||
         MajorFunction == DOKAN_IRP_ORPHAN_CREATE;
}

BOOL DokanSetupIoEventForProcessing(PDOKAN_IO_EVENT IoEvent) {
  // The event should not have a pending result from a previous request.
  assert(IoEvent->EventResult == NULL);
  assert(!IoEvent->HasFallbackStatus);

  const ULONG major = IoEvent->EventContext->MajorFunction;
  const ULONG64 openId = IoEvent->EventContext->Context;

  IoEvent->DokanOpenInfo = NULL;
  IoEvent->DokanFileInfo.DokanContext = (ULONG64)(UINT_PTR)IoEvent;
  IoEvent->DokanFileInfo.ProcessId = IoEvent->EventContext->ProcessId;
  IoEvent->DokanFileInfo.DokanOptions = IoEvent->DokanInstance->DokanOptions;

  if (major == DOKAN_IRP_LOG_MESSAGE) {
    return TRUE;
  }
  if (IoEvent->EventContext->SerialNumber == 0 &&
      !IsKnownNoReplyMajorFunction(major)) {
    // SerialNumber == 0 denotes a no-reply notification. Skip OpenTable lookup
    // and refuse admission for any major function without an explicit no-reply
    // handler so reply-producing dispatchers never emit a serial-0 reply.
    return FALSE;
  }
  if (major == DOKAN_IRP_ORPHAN_CREATE &&
      IoEvent->EventContext->SerialNumber != 0) {
    return FALSE;
  }
  if (major == IRP_MJ_CREATE) {
    return openId == 0;
  }
  if (openId == 0) {
    // Only volume-handle IRP_MJ_QUERY_VOLUME_INFORMATION arrives without a CCB
    // (Context == 0).
    return major == IRP_MJ_QUERY_VOLUME_INFORMATION;
  }

  PDOKAN_OPEN_ENTRY entry = NULL;
  if (major == IRP_MJ_CLOSE) {
    entry =
        DokanOpenTableTakeForClose(&IoEvent->DokanInstance->OpenTable, openId,
                                   IoEvent->EventContext->ProcessId);
  } else if (major == DOKAN_IRP_ORPHAN_CREATE) {
    entry = DokanOpenTableTakeForOrphan(
        &IoEvent->DokanInstance->OpenTable, openId,
        IoEvent->EventContext->Operation.OrphanCreate.OriginalSerialNumber);
  } else {
    entry = DokanOpenTableAcquire(&IoEvent->DokanInstance->OpenTable, openId);
  }
  if (entry == NULL) {
    return FALSE;
  }

  IoEvent->DokanOpenInfo =
      CONTAINING_RECORD(entry, DOKAN_OPEN_INFO, TableEntry);
  IoEvent->DokanFileInfo.Context = IoEvent->DokanOpenInfo->UserContext;
  IoEvent->DokanFileInfo.IsDirectory =
      (UCHAR)IoEvent->DokanOpenInfo->IsDirectory;

  if (IoEvent->EventContext->FileFlags & DOKAN_PAGING_IO) {
    IoEvent->DokanFileInfo.PagingIo = 1;
  }
  if (IoEvent->EventContext->FileFlags & DOKAN_WRITE_TO_END_OF_FILE) {
    IoEvent->DokanFileInfo.WriteToEndOfFile = 1;
  }
  if (IoEvent->EventContext->FileFlags & DOKAN_SYNCHRONOUS_IO) {
    IoEvent->DokanFileInfo.SynchronousIo = 1;
  }
  if (IoEvent->EventContext->FileFlags & DOKAN_NOCACHE) {
    IoEvent->DokanFileInfo.Nocache = 1;
  }
  return TRUE;
}

VOID DokanRejectInvalidOpenId(PDOKAN_IO_EVENT IoEvent) {
  const ULONG major = IoEvent->EventContext->MajorFunction;
  const ULONG64 serial = IoEvent->EventContext->SerialNumber;
  if (major == IRP_MJ_CLOSE) {
    DbgPrint(
        "Dokan Warning: Ignoring IRP_MJ_CLOSE with invalid or closed OpenId "
        "0x%llx (serial %llu).\n",
        (unsigned long long)IoEvent->EventContext->Context,
        (unsigned long long)serial);
    return;
  }
  if (major == DOKAN_IRP_ORPHAN_CREATE) {
    DbgPrint(
        "Dokan Warning: Ignoring DOKAN_IRP_ORPHAN_CREATE with invalid, "
        "mismatched, or closed OpenId 0x%llx (serial %llu, orig serial "
        "%llu).\n",
        (unsigned long long)IoEvent->EventContext->Context,
        (unsigned long long)serial,
        (unsigned long long)
            IoEvent->EventContext->Operation.OrphanCreate.OriginalSerialNumber);
    return;
  }
  if (serial == 0) {
    DbgPrint(
        "Dokan Warning: Ignoring no-reply IRP 0x%lx (OpenId 0x%llx, "
        "serial 0).\n",
        major, (unsigned long long)IoEvent->EventContext->Context);
    return;
  }
  DbgPrint(
      "Dokan Warning: Rejecting IRP 0x%lx with invalid or closed OpenId "
      "0x%llx (serial %llu).\n",
      major, (unsigned long long)IoEvent->EventContext->Context,
      (unsigned long long)serial);
  NTSTATUS status = STATUS_INVALID_HANDLE;
  if (major == IRP_MJ_CREATE) {
    status = STATUS_INVALID_PARAMETER;
  }
  // Reply even for canceled or timed-out IRPs: DokanCompleteIrp ignores
  // unmatched serial numbers and discards any matching orphaned POSIX rename.
  DokanCompleteDispatchError(IoEvent, status);
}

VOID HandleUnknownEvent(PDOKAN_IO_EVENT IoEvent) {
  const ULONG64 serial = IoEvent->EventContext->SerialNumber;
  DokanLogPrintW(
      DOKAN_LOG_LEVEL_WARNING,
      L"Dokan Warning: Unsupported IRP 0x%x (serial %llu), event Info = "
      L"0x%p.\n",
      (unsigned int)IoEvent->EventContext->MajorFunction,
      (unsigned long long)serial, (const void *)IoEvent->EventContext);
  if (serial == 0) {
    // SerialNumber == 0 denotes a no-reply notification.
    ReleaseDokanOpenInfo(IoEvent);
    return;
  }
  if (!DokanPrepareDispatchResult(IoEvent, 0, /*UseExtraMemoryPool=*/FALSE,
                                  /*ClearNonPoolBuffer=*/TRUE, NULL)) {
    return;
  }
  IoEvent->EventResult->Status = STATUS_INVALID_PARAMETER;
  EventCompletion(IoEvent);
}

VOID DokanCompleteDispatchError(PDOKAN_IO_EVENT IoEvent, NTSTATUS Status) {
  BOOL ignoredDefaultPoolFailed = FALSE;
  if (CreateDispatchCommonInternal(IoEvent, 0, /*UseExtraMemoryPool=*/FALSE,
                                   /*ClearNonPoolBuffer=*/TRUE,
                                   &ignoredDefaultPoolFailed) ==
      STATUS_SUCCESS) {
    IoEvent->EventResult->BufferLength = 0;
    IoEvent->EventResult->Status = Status;
    EventCompletion(IoEvent);
  } else {
    RecordFallbackError(IoEvent, Status);
  }
}

BOOL DokanPrepareDispatchResult(PDOKAN_IO_EVENT IoEvent, ULONG SizeOfEventInfo,
                                BOOL UseExtraMemoryPool,
                                BOOL ClearNonPoolBuffer,
                                _In_opt_ PDOKAN_SHARED_FILENAME FileName) {
  BOOL defaultPoolFailed = FALSE;
  NTSTATUS status =
      CreateDispatchCommonInternal(IoEvent, SizeOfEventInfo, UseExtraMemoryPool,
                                   ClearNonPoolBuffer, &defaultPoolFailed);
  if (status == STATUS_SUCCESS) {
    return TRUE;
  }
  DokanFilenameStringRelease(FileName);
  if (defaultPoolFailed) {
    RecordFallbackError(IoEvent, status);
  } else {
    DokanCompleteDispatchError(IoEvent, status);
  }
  return FALSE;
}

static DWORD GetEventInfoSize(const EVENT_INFORMATION *EventInfo) {
  ULONG eventInfoSize = 0;
  if (!DokanTryGetEventInformationLength(EventInfo->BufferLength,
                                         &eventInfoSize)) {
    return sizeof(EVENT_INFORMATION);
  }
  return (DWORD)eventInfoSize;
}

typedef struct _DOKAN_PENDING_REPLY {
  PEVENT_INFORMATION EventInfo;
  DWORD InputLength;
  ULONG EventResultSize;
  BOOL PoolAllocated;
  BOOL OwnsEventResult;
} DOKAN_PENDING_REPLY;

static VOID ClearIoEventReplyState(_Inout_ PDOKAN_IO_EVENT IoEvent) {
  IoEvent->EventResult = NULL;
  IoEvent->EventResultSize = 0;
  IoEvent->PoolAllocated = FALSE;
  IoEvent->HasFallbackStatus = FALSE;
  IoEvent->FallbackStatus = STATUS_SUCCESS;
}

static VOID ReleaseIoEventBuffers(_Inout_ PDOKAN_IO_EVENT IoEvent) {
  if (IoEvent->IoBatch != NULL) {
    PushIoBatchBuffer(IoEvent->IoBatch);
  }
  PushIoEventBuffer(IoEvent);
}

static VOID PrepareEventResultReply(_In_ const DOKAN_IO_EVENT *IoEvent,
                                    ULONG PullTimeoutMs,
                                    _Out_ DOKAN_PENDING_REPLY *Reply) {
  assert(IoEvent->EventResult != NULL);
  assert(IoEvent->EventContext != NULL);
  PEVENT_INFORMATION eventInfo = IoEvent->EventResult;
  DWORD inputLength = GetEventInfoSize(eventInfo);
  eventInfo->Length = inputLength;
  eventInfo->PullEventTimeoutMs = PullTimeoutMs;

  Reply->EventInfo = eventInfo;
  Reply->InputLength = inputLength;
  Reply->EventResultSize = IoEvent->EventResultSize;
  Reply->PoolAllocated = IoEvent->PoolAllocated;
  Reply->OwnsEventResult = TRUE;
}

static VOID PrepareFallbackReply(_In_ const DOKAN_IO_EVENT *IoEvent,
                                 ULONG PullTimeoutMs,
                                 _Out_ PEVENT_INFORMATION FallbackReply,
                                 _Out_ DOKAN_PENDING_REPLY *Reply) {
  assert(IoEvent->EventContext != NULL);
  ZeroMemory(FallbackReply, sizeof(*FallbackReply));
  FallbackReply->Length = sizeof(EVENT_INFORMATION);
  FallbackReply->Flags = (IoEvent->EventContext->MajorFunction == IRP_MJ_CREATE)
                             ? DOKAN_EVENT_INFO_CREATE_REPLY
                             : 0u;
  FallbackReply->SerialNumber = IoEvent->EventContext->SerialNumber;
  FallbackReply->Status = IoEvent->FallbackStatus;
  // Context is create-only and never echoed on error or non-create replies.
  FallbackReply->Context = 0;
  FallbackReply->BufferLength = 0;
  FallbackReply->PullEventTimeoutMs = PullTimeoutMs;

  Reply->EventInfo = FallbackReply;
  Reply->InputLength = sizeof(EVENT_INFORMATION);
  Reply->EventResultSize = 0;
  Reply->PoolAllocated = FALSE;
  Reply->OwnsEventResult = FALSE;
}

static VOID DispatchInlineOrphanCreate(_Inout_ PDOKAN_INSTANCE DokanInstance,
                                       _Inout_ PEVENT_CONTEXT OrphanContext,
                                       _In_ DWORD OrphanBytes) {
  // Validate directly instead of calling DokanValidateEventContextFrame: on
  // 32-bit x86 MSVC, a plain stack EVENT_CONTEXT is only guaranteed 4-byte
  // aligned, whereas DokanValidateEventContextFrame asserts 8-byte alignment
  // for pooled DOKAN_IO_BATCH buffers.
  if (OrphanBytes != DOKAN_EVENT_CONTEXT_V3_0_SIZE ||
      OrphanContext->Length != DOKAN_EVENT_CONTEXT_V3_0_SIZE ||
      OrphanContext->HeaderSize != DOKAN_EVENT_CONTEXT_V3_0_SIZE ||
      OrphanContext->MajorFunction != DOKAN_IRP_ORPHAN_CREATE ||
      OrphanContext->SerialNumber != 0) {
    DokanDbgPrintW(
        L"Dokan Error: Ignoring malformed inline orphan-create frame "
        L"(bytes=%lu, length=%lu, header=%u, major=0x%x, serial=%llu).\n",
        OrphanBytes, OrphanContext->Length,
        (unsigned int)OrphanContext->HeaderSize,
        (unsigned int)OrphanContext->MajorFunction,
        (unsigned long long)OrphanContext->SerialNumber);
    return;
  }
  DOKAN_IO_EVENT orphanEvent = {0};
  orphanEvent.DokanInstance = DokanInstance;
  orphanEvent.EventContext = OrphanContext;
  if (DokanSetupIoEventForProcessing(&orphanEvent)) {
    ReleaseDokanOpenInfo(&orphanEvent);
  } else {
    DokanRejectInvalidOpenId(&orphanEvent);
  }
}

static DWORD SendEventInformationNoPull(_Inout_ PDOKAN_INSTANCE DokanInstance,
                                        _Inout_ DOKAN_PENDING_REPLY *Reply) {
  assert(Reply->EventInfo != NULL);
  Reply->EventInfo->Flags |= DOKAN_EVENT_INFO_NO_PULL;
  const BOOL expectPossibleOrphan =
      (Reply->EventInfo->Flags & DOKAN_EVENT_INFO_CREATE_REPLY) != 0u &&
      NT_SUCCESS(Reply->EventInfo->Status);
  EVENT_CONTEXT orphanBuf = {0};
  DWORD orphanBytes = 0;
  PVOID outputBuffer = NULL;
  DWORD outputLength = 0;
  PDWORD bytesReturned = NULL;
  if (expectPossibleOrphan) {
    outputBuffer = &orphanBuf;
    outputLength = DOKAN_EVENT_CONTEXT_V3_0_SIZE;
    bytesReturned = &orphanBytes;
  }
  DWORD lastError = SendOverlappedDeviceIoControl(
      DokanInstance->Device, FSCTL_EVENT_PROCESS_N_PULL, Reply->EventInfo,
      Reply->InputLength, outputBuffer, outputLength, /*IoBatch=*/NULL,
      bytesReturned);
  if (Reply->OwnsEventResult) {
    FreeIoEventResult(Reply->EventInfo, Reply->EventResultSize,
                      Reply->PoolAllocated);
  }
  // Never treat an IOCTL error as "create rejected": only an explicit inline
  // DOKAN_IRP_ORPHAN_CREATE frame proves the kernel discarded the open.
  if (lastError == (DWORD)ERROR_SUCCESS && expectPossibleOrphan &&
      orphanBytes > 0) {
    DispatchInlineOrphanCreate(DokanInstance, &orphanBuf, orphanBytes);
  }
  return lastError;
}

static VOID TakePendingReplyFromIoEvent(_Inout_ PDOKAN_IO_EVENT IoEvent,
                                        _In_opt_ const DOKAN_IO_BATCH *IoBatch,
                                        _In_ ULONG PullTimeoutMs,
                                        _In_ BOOL ReleaseBatchBuffers,
                                        PEVENT_INFORMATION FallbackReply,
                                        _Inout_ DOKAN_PENDING_REPLY *Reply) {
  assert(!ReleaseBatchBuffers || IoBatch == NULL ||
         IoEvent->IoBatch != IoBatch);
  UNREFERENCED_PARAMETER(IoBatch);
  if (IoEvent->EventResult != NULL) {
    PrepareEventResultReply(IoEvent, PullTimeoutMs, Reply);
  } else if (IoEvent->HasFallbackStatus) {
    PrepareFallbackReply(IoEvent, PullTimeoutMs, FallbackReply, Reply);
  }

  if (ReleaseBatchBuffers) {
    // Release only after copying needed EventContext fields above.
    ReleaseIoEventBuffers(IoEvent);
  } else {
    ClearIoEventReplyState(IoEvent);
  }
}

DWORD SendAndPullEventInformation(_Inout_opt_ PDOKAN_IO_EVENT IoEvent,
                                  _Inout_opt_ PDOKAN_IO_BATCH IoBatch,
                                  _In_ BOOL ReleaseBatchBuffers) {
  if (IoBatch == NULL && IoEvent == NULL) {
    return ERROR_INVALID_PARAMETER;
  }

  const BOOL mainPullThread = IoBatch != NULL && IoBatch->MainPullThread;
  const ULONG pullTimeoutMs = (IoBatch == NULL || mainPullThread)
                                  ? /*infinite or no-pull*/ 0u
                                  : (ULONG)DOKAN_PULL_EVENT_TIMEOUT_MS;
  PDOKAN_INSTANCE dokanInstance =
      IoBatch != NULL ? IoBatch->DokanInstance : IoEvent->DokanInstance;
  assert(dokanInstance != NULL);

  // Plain stack storage (136 bytes) suffices here because BufferLength is 0 and
  // FSCTL_EVENT_PROCESS_N_PULL uses METHOD_BUFFERED, which copies the input
  // into an aligned kernel SystemBuffer (no 8-byte stack realignment needed on
  // 32-bit x86). Left uninitialized on the normal path; PrepareFallbackReply
  // zeroes it only when a fallback reply is actually queued.
  EVENT_INFORMATION fallbackReply;
  DOKAN_PENDING_REPLY reply = {0};

  if (IoEvent != NULL) {
    TakePendingReplyFromIoEvent(IoEvent, IoBatch, pullTimeoutMs,
                                ReleaseBatchBuffers, &fallbackReply, &reply);
  }

  if (reply.EventInfo != NULL) {
    DbgPrint(
        "Dokan Information: SendAndPullEventInformation() with NTSTATUS 0x%lx, "
        "context 0x%llx, and result object 0x%p with size %lu\n",
        (unsigned long)reply.EventInfo->Status,
        (unsigned long long)reply.EventInfo->Context,
        (const void *)reply.EventInfo, reply.InputLength);
  } else if (IoBatch == NULL || !mainPullThread) {
    if (IoBatch != NULL) {
      IoBatch->NumberOfBytesTransferred = 0;
    }
    return ERROR_SUCCESS;
  }

  DWORD lastError = ERROR_SUCCESS;
  if (IoBatch == NULL) {
    lastError = SendEventInformationNoPull(dokanInstance, &reply);
  } else {
    lastError = SendOverlappedDeviceIoControl(
        dokanInstance->Device, FSCTL_EVENT_PROCESS_N_PULL, reply.EventInfo,
        reply.InputLength, &IoBatch->EventContext[0], BATCH_EVENT_CONTEXT_SIZE,
        IoBatch, &IoBatch->NumberOfBytesTransferred);
    if (reply.OwnsEventResult) {
      FreeIoEventResult(reply.EventInfo, reply.EventResultSize,
                        reply.PoolAllocated);
    }
  }
  if (lastError != (DWORD)ERROR_SUCCESS && !dokanInstance->FileSystemStopped) {
    DokanDbgPrintW(
        L"Dokan Error: Dokan device result ioctl failed for wait with "
        L"code %lu.\n",
        lastError);
  }
  return lastError;
}

VOID DokanRetireRemainingBatch(_Inout_ PDOKAN_IO_BATCH IoBatch,
                               _Inout_opt_ PDOKAN_IO_EVENT IoEvent,
                               _In_ LONG RemainingFrames) {
  assert(IoBatch != NULL);
  assert(RemainingFrames >= 0);
  if (IoEvent != NULL) {
    assert(IoEvent->IoBatch == IoBatch);
    PushIoEventBuffer(IoEvent);
    PushIoBatchBuffer(IoBatch);
  }
  for (LONG i = 0; i < RemainingFrames; ++i) {
    PushIoBatchBuffer(IoBatch);
  }
}

VOID DokanHandleMissingIoBatch(_Inout_ PDOKAN_INSTANCE DokanInstance,
                               _Inout_opt_ PDOKAN_IO_EVENT IoEvent) {
  assert(DokanInstance != NULL);
  DokanDbgPrintW(L"Dokan Error: IoBatch allocation failed.\n");
  if (IoEvent != NULL) {
    assert(IoEvent->DokanInstance == DokanInstance);
    // Deliver any pending reply before FSCTL_EVENT_RELEASE marks the device
    // delete-pending and rejects replies with STATUS_NO_SUCH_DEVICE.
    (void)SendAndPullEventInformation(IoEvent, /*IoBatch=*/NULL,
                                      /*ReleaseBatchBuffers=*/TRUE);
  }
  // Initiate kernel release before OnDeviceIoCtlFailed so parked pull workers
  // wake before DeleteDokanInstance joins the threadpool cleanup group.
  SendReleaseIRP(DokanInstance->DeviceName);
  OnDeviceIoCtlFailed(DokanInstance, ERROR_OUTOFMEMORY);
}

static VOID DispatchRemainingOrphanCreates(
    _Inout_ PDOKAN_INSTANCE DokanInstance, _Inout_ PDOKAN_IO_BATCH IoBatch,
    _In_opt_ PEVENT_CONTEXT NextContext, _In_ LONG RemainingFrames) {
  if (NextContext == NULL || IoBatch->NumberOfBytesTransferred == 0) {
    return;
  }
  assert(IoBatch->NumberOfBytesTransferred <= BATCH_EVENT_CONTEXT_SIZE);
  const size_t totalBytes = (size_t)IoBatch->NumberOfBytesTransferred;
  PCHAR base = (PCHAR)&IoBatch->EventContext[0];
  const uintptr_t baseAddr = (uintptr_t)base;
  const uintptr_t nextAddr = (uintptr_t)NextContext;
  if (nextAddr < baseAddr || nextAddr - baseAddr >= totalBytes) {
    assert(FALSE);
    return;
  }
  size_t offset = (size_t)(nextAddr - baseAddr);
  for (LONG i = 0; i < RemainingFrames && offset < totalBytes; ++i) {
    const size_t avail = totalBytes - offset;
    if (avail < DOKAN_EVENT_CONTEXT_V3_0_SIZE) {
      break;
    }
    PEVENT_CONTEXT frame = (PEVENT_CONTEXT)(base + offset);
    const ULONG frameLen = frame->Length;
    if (frameLen < DOKAN_EVENT_CONTEXT_V3_0_SIZE || (size_t)frameLen > avail ||
        (frameLen & 7u) != 0u) {
      break;
    }
    if (frame->MajorFunction == DOKAN_IRP_ORPHAN_CREATE) {
      DispatchInlineOrphanCreate(DokanInstance, frame, (DWORD)frameLen);
    }
    offset += (size_t)frameLen;
  }
}

VOID DokanHandleMissingIoEvent(_Inout_ PDOKAN_INSTANCE DokanInstance,
                               _Inout_ PDOKAN_IO_BATCH IoBatch,
                               _In_opt_ PEVENT_CONTEXT NextContext,
                               _In_ LONG RemainingFrames) {
  assert(DokanInstance != NULL);
  assert(IoBatch != NULL);
  assert(IoBatch->DokanInstance == DokanInstance);
  assert(RemainingFrames > 0);
  DokanDbgPrintW(L"Dokan Error: IoEvent allocation failed.\n");
  // Dispatch any already-delivered 0x21 frame(s) on a stack DOKAN_IO_EVENT
  // while RemainingFrames keeps IoBatch alive and before OnDeviceIoCtlFailed
  // increments UnmountedCalled (matching DokanHandleMissingIoBatch).
  DispatchRemainingOrphanCreates(DokanInstance, IoBatch, NextContext,
                                 RemainingFrames);
  DokanRetireRemainingBatch(IoBatch, /*IoEvent=*/NULL, RemainingFrames);
  SendReleaseIRP(DokanInstance->DeviceName);
  OnDeviceIoCtlFailed(DokanInstance, ERROR_OUTOFMEMORY);
}

PDOKAN_SHARED_FILENAME DokanOpenInfoAcquireFileName(
    _In_opt_ PDOKAN_OPEN_INFO OpenInfo) {
  if (OpenInfo == NULL || OpenInfo->DokanInstance == NULL ||
      OpenInfo->NameSlot == NULL) {
    return NULL;
  }
  return DokanFilenameTableAcquire(&OpenInfo->DokanInstance->FileNameTable,
                                   OpenInfo->NameSlot);
}

static VOID InitReleasedFileInfo(_Out_ PDOKAN_FILE_INFO FileInfo,
                                 _In_ const DOKAN_INSTANCE *Instance,
                                 _In_ ULONG64 UserContext, _In_ ULONG ProcessId,
                                 _In_ UCHAR IsDirectory) {
  RtlZeroMemory(FileInfo, sizeof(*FileInfo));
  FileInfo->Context = UserContext;
  FileInfo->DokanOptions = Instance->DokanOptions;
  FileInfo->ProcessId = ProcessId;
  FileInfo->IsDirectory = IsDirectory;
}

static VOID InvokeReleasedOpenCallbacks(
    _Inout_ PDOKAN_INSTANCE Instance, _In_ LPCWSTR FileName,
    _In_ BOOL OrphanCleanupPending, _In_ BOOL CleanedUp,
    _In_ ULONG64 UserContext, _In_ ULONG ProcessId, _In_ UCHAR IsDirectory) {
  if (OrphanCleanupPending &&
      InterlockedCompareExchange(&Instance->UnmountedCalled, 0, 0) != 0) {
    return;
  }
  const DOKAN_OPERATIONS *ops = Instance->DokanOperations;
  if (ops == NULL) {
    return;
  }
  if (OrphanCleanupPending && !CleanedUp && ops->Cleanup != NULL) {
    DOKAN_FILE_INFO cleanupFileInfo;
    InitReleasedFileInfo(&cleanupFileInfo, Instance, UserContext, ProcessId,
                         IsDirectory);
    ops->Cleanup(FileName, &cleanupFileInfo);
  }
  if (ops->CloseFile != NULL) {
    // Pass a fresh descriptor so a deferred or orphan CloseFile never inherits
    // per-request flags, ProcessId, or DokanContext from the last in-flight
    // operation (such as a canceled ReadFile). Once orphan Cleanup starts
    // above, always finish CloseFile so the pair is not split even if Unmounted
    // begins concurrently.
    DOKAN_FILE_INFO closeFileInfo;
    InitReleasedFileInfo(&closeFileInfo, Instance, UserContext, ProcessId,
                         IsDirectory);
    ops->CloseFile(FileName, &closeFileInfo);
  }
}

VOID DokanReleaseOpenInfo(PDOKAN_IO_EVENT IoEvent) {
  if (!IoEvent->DokanOpenInfo) {
    return;
  }
  PDOKAN_OPEN_INFO openInfo = IoEvent->DokanOpenInfo;
  if (!DokanOpenEntryRelease(&openInfo->TableEntry)) {
    // Still waiting for IRP_MJ_CLOSE, DOKAN_IRP_ORPHAN_CREATE, or another
    // in-flight callback.
    return;
  }

  // RefCount reached 0; InterlockedDecrement provides a full barrier, making
  // TakeForClose/TakeForOrphan state and all prior callbacks visible before
  // recycle.
  PDOKAN_INSTANCE instance = IoEvent->DokanInstance;
  const BOOL closePending = openInfo->TableEntry.ClosePending;
  const BOOL orphanCleanupPending = openInfo->TableEntry.OrphanCleanupPending;
  const BOOL cleanedUp = (openInfo->CleanedUp != 0);
  const ULONG processId = orphanCleanupPending
                              ? openInfo->CreateProcessId
                              : openInfo->TableEntry.CloseProcessId;
  const ULONG64 userContext = openInfo->UserContext;
  const UCHAR isDirectory = (UCHAR)openInfo->IsDirectory;
  PDOKAN_SHARED_FILENAME fileNameForClose = NULL;
  if (closePending) {
    fileNameForClose = DokanOpenInfoAcquireFileName(openInfo);
  }
  DokanFilenameTableDetach(&instance->FileNameTable, &openInfo->NameSlot);
  PushFileOpenInfo(openInfo);
  IoEvent->DokanOpenInfo = NULL;
  if (IoEvent->EventResult) {
    // Keep Context zeroed on any late reply frame; Context is create-only and
    // must be 0 on non-create replies.
    IoEvent->EventResult->Context = 0;
  }
  if (fileNameForClose) {
    InvokeReleasedOpenCallbacks(instance, fileNameForClose->Buffer,
                                orphanCleanupPending, cleanedUp, userContext,
                                processId, isDirectory);
    DokanFilenameStringRelease(fileNameForClose);
  }
}
