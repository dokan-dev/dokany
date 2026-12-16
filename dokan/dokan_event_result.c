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
  assert(IoEvent->EventResult == NULL && IoEvent->EventResultSize == 0);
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
    ReleaseDokanOpenInfo(IoEvent);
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
    ReleaseDokanOpenInfo(IoEvent);
  } else {
    DokanCompleteDispatchError(IoEvent, status);
  }
  return FALSE;
}
