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

  IoEvent->EventResult->StructSize = sizeof(EVENT_INFORMATION);
  IoEvent->EventResult->SerialNumber = IoEvent->EventContext->SerialNumber;
  IoEvent->EventResult->Context = IoEvent->EventContext->Context;
  return STATUS_SUCCESS;
}

static VOID RecordFallbackError(_Inout_ PDOKAN_IO_EVENT IoEvent,
                                NTSTATUS Status) {
  assert(IoEvent != NULL);
  assert(IoEvent->EventContext != NULL);
  assert(IoEvent->EventResult == NULL);

  BOOL hadOpenInfo = IoEvent->DokanOpenInfo != NULL;
  ReleaseDokanOpenInfo(IoEvent);

  const ULONG major = IoEvent->EventContext->MajorFunction;
  if (major == IRP_MJ_WRITE &&
      IoEvent->EventContext->Operation.Write.RequestLength > 0) {
    // DokanCompleteWrite does not release DRIVER_CONTEXT_EVENT for staged
    // writes larger than EVENT_CONTEXT_MAX_SIZE (sys/write.c); skip the early
    // fallback reply so cancel/timeout cleanup frees that NonPagedPoolNx
    // buffer instead of leaking it.
    return;
  }
  BOOL clearContext =
      major == IRP_MJ_CREATE || (hadOpenInfo && IoEvent->DokanOpenInfo == NULL);

  IoEvent->HasFallbackStatus = TRUE;
  // Match DokanCancelPendingIrp and DispatchCleanup: never fail IRP_MJ_CLEANUP
  // on fallback OOM after local teardown.
  IoEvent->FallbackStatus = major == IRP_MJ_CLEANUP ? STATUS_SUCCESS : Status;
  IoEvent->FallbackContext = clearContext ? 0 : IoEvent->EventContext->Context;
}

BOOL DokanHasPendingEventReply(_In_opt_ const DOKAN_IO_EVENT *IoEvent) {
  return IoEvent != NULL &&
         (IoEvent->EventResult != NULL || IoEvent->HasFallbackStatus);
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

static DWORD GetEventInfoSize(ULONG MajorFunction,
                              const EVENT_INFORMATION *EventInfo) {
  if (MajorFunction == IRP_MJ_WRITE ||
      (MajorFunction == IRP_MJ_QUERY_SECURITY &&
       EventInfo->Status == STATUS_BUFFER_OVERFLOW)) {
    // For writes, BufferLength carries bytes written rather than inline Buffer
    // bytes; for QuerySecurity buffer-overflow replies, it carries the required
    // security descriptor byte size.
    return sizeof(EVENT_INFORMATION);
  }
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
  IoEvent->FallbackContext = 0;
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
  DWORD inputLength =
      GetEventInfoSize(IoEvent->EventContext->MajorFunction, eventInfo);
  eventInfo->StructSize = inputLength;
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
  FallbackReply->StructSize = sizeof(EVENT_INFORMATION);
  FallbackReply->SerialNumber = IoEvent->EventContext->SerialNumber;
  FallbackReply->Status = IoEvent->FallbackStatus;
  FallbackReply->Context = IoEvent->FallbackContext;
  FallbackReply->BufferLength = 0;
  FallbackReply->PullEventTimeoutMs = PullTimeoutMs;

  Reply->EventInfo = FallbackReply;
  Reply->InputLength = sizeof(EVENT_INFORMATION);
  Reply->EventResultSize = 0;
  Reply->PoolAllocated = FALSE;
  Reply->OwnsEventResult = FALSE;
}

DWORD SendAndPullEventInformation(_Inout_opt_ PDOKAN_IO_EVENT IoEvent,
                                  _Inout_opt_ PDOKAN_IO_BATCH IoBatch,
                                  _In_ BOOL ReleaseBatchBuffers) {
  if (IoBatch == NULL && IoEvent == NULL) {
    return ERROR_INVALID_PARAMETER;
  }

  const BOOL mainPullThread = IoBatch != NULL && IoBatch->MainPullThread;
  const ULONG pullTimeoutMs =
      mainPullThread ? /*infinite*/ 0u : (ULONG)DOKAN_PULL_EVENT_TIMEOUT_MS;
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
    assert(!ReleaseBatchBuffers || IoBatch == NULL ||
           IoEvent->IoBatch != IoBatch);
    if (IoEvent->EventResult != NULL) {
      PrepareEventResultReply(IoEvent, pullTimeoutMs, &reply);
    } else if (IoEvent->HasFallbackStatus) {
      PrepareFallbackReply(IoEvent, pullTimeoutMs, &fallbackReply, &reply);
    }

    if (ReleaseBatchBuffers) {
      // Release only after copying needed EventContext fields above.
      ReleaseIoEventBuffers(IoEvent);
    } else {
      ClearIoEventReplyState(IoEvent);
    }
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

  PVOID outputBuffer = NULL;
  DWORD outputLength = 0;
  PDWORD bytesReturned = NULL;
  if (IoBatch != NULL) {
    outputBuffer = &IoBatch->EventContext[0];
    outputLength = BATCH_EVENT_CONTEXT_SIZE;
    bytesReturned = &IoBatch->NumberOfBytesTransferred;
  }

  DWORD lastError = SendOverlappedDeviceIoControl(
      dokanInstance->Device, FSCTL_EVENT_PROCESS_N_PULL, reply.EventInfo,
      reply.InputLength, outputBuffer, outputLength, IoBatch, bytesReturned);
  if (reply.OwnsEventResult) {
    FreeIoEventResult(reply.EventInfo, reply.EventResultSize,
                      reply.PoolAllocated);
  }
  if (lastError != (DWORD)ERROR_SUCCESS && !dokanInstance->FileSystemStopped) {
    DokanDbgPrintW(
        L"Dokan Error: Dokan device result ioctl failed for wait with "
        L"code %lu.\n",
        lastError);
  }
  return lastError;
}
