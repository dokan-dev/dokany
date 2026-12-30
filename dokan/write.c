/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2020 - 2025 Google, Inc.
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

#include "dokani.h"
#include "dokan_pool.h"

#include <assert.h>
#include <malloc.h>
#include <stdint.h>

DWORD SendWriteRequest(PDOKAN_IO_EVENT IoEvent, ULONG WriteEventContextLength,
                       PDOKAN_IO_BATCH *WriteIoBatch) {
  PDOKAN_IO_BATCH buffer = NULL;
  if (WriteEventContextLength <= BATCH_EVENT_CONTEXT_SIZE) {
    buffer = PopIoBatchBuffer();
    if (!buffer) {
      DokanDbgPrintW(L"Dokan Error: Failed to allocate IO event buffer.\n");
      return ERROR_NO_SYSTEM_RESOURCES;
    }
  } else {
    const SIZE_T headerBytes =
        (SIZE_T)FIELD_OFFSET(DOKAN_IO_BATCH, EventContext);
    if ((SIZE_T)WriteEventContextLength > SIZE_MAX - headerBytes) {
      DokanDbgPrintW(L"Dokan Error: IO event buffer size overflow (%lu).\n",
                     WriteEventContextLength);
      return ERROR_INVALID_PARAMETER;
    }
    buffer = (PDOKAN_IO_BATCH)_aligned_malloc(
        headerBytes + (SIZE_T)WriteEventContextLength,
        DOKAN_IO_BATCH_ALIGNMENT);
    if (!buffer) {
      DokanDbgPrintW(L"Dokan Error: Failed to allocate IO event buffer.\n");
      return ERROR_NO_SYSTEM_RESOURCES;
    }
    buffer->PoolAllocated = FALSE;
    buffer->OverlappedEvent = NULL;
  }
  assert(((uintptr_t)&buffer->EventContext[0] % DOKAN_IO_BATCH_ALIGNMENT) ==
         0u);
  *WriteIoBatch = buffer;

  assert(IoEvent->EventResult != NULL &&
         IoEvent->EventResultSize >= DOKAN_EVENT_INFO_HEADER_SIZE);
  IoEvent->EventResult->Length = DOKAN_EVENT_INFO_HEADER_SIZE;
  IoEvent->EventResult->Flags = 0;
  IoEvent->EventResult->BufferLength = 0;
  IoEvent->EventResult->PullEventTimeoutMs = 0;
  DWORD bytesReturned = 0;
  DWORD lastError = SendOverlappedDeviceIoControl(
      IoEvent->DokanInstance->Device, FSCTL_EVENT_WRITE, IoEvent->EventResult,
      DOKAN_EVENT_INFO_HEADER_SIZE, &buffer->EventContext[0],
      WriteEventContextLength, buffer, &bytesReturned);
  if (lastError != ERROR_SUCCESS) {
    return lastError;
  }
  size_t frameLength = 0u;
  if (!DokanValidateEventContextFrame(&buffer->EventContext[0],
                                      (size_t)bytesReturned, &frameLength) ||
      frameLength != (size_t)bytesReturned) {
    DokanDbgPrintW(
        L"Dokan Error: Invalid FSCTL_EVENT_WRITE frame "
        L"(returned=%lu, frame=%Iu).\n",
        bytesReturned, frameLength);
    // ERROR_BAD_LENGTH maps to STATUS_INFO_LENGTH_MISMATCH in ntstatus.i.
    return ERROR_BAD_LENGTH;
  }
  buffer->NumberOfBytesTransferred = bytesReturned;
  return ERROR_SUCCESS;
}

static VOID ReleaseExtraWriteIoBatch(PDOKAN_IO_BATCH WriteIoBatch,
                                     const DOKAN_IO_BATCH *OriginalIoBatch) {
  if (WriteIoBatch == OriginalIoBatch) {
    return;
  }
  // Heap batches from SendWriteRequest leave EventContextBatchCount
  // uninitialized, so they must bypass PushIoBatchBuffer's refcount decrement.
  if (WriteIoBatch->PoolAllocated) {
    PushIoBatchBuffer(WriteIoBatch);
  } else {
    FreeIoBatchBuffer(WriteIoBatch);
  }
}

static VOID PopulateWriteSuccessReply(
    _Inout_ PEVENT_INFORMATION EventResult,
    _In_ const EVENT_CONTEXT *WriteEventContext, _In_ ULONG WrittenLength) {
  if (WrittenLength > WriteEventContext->Operation.Write.BufferLength) {
    EventResult->Status = STATUS_INVALID_PARAMETER;
    return;
  }
  const LONGLONG byteOffset =
      WriteEventContext->Operation.Write.ByteOffset.QuadPart;
  const BOOL isAppend =
      (WriteEventContext->FileFlags & DOKAN_WRITE_TO_END_OF_FILE) != 0u ||
      byteOffset == -1;
  if (isAppend) {
    // DOKAN_OPERATIONS::WriteFile has no out-parameter for the resolved append
    // end offset yet (#1555); leave HAS_END_OFFSET clear and EndOffset zero.
    EventResult->Operation.Write.BytesWritten = WrittenLength;
    EventResult->Operation.Write.Flags = 0u;
    EventResult->Operation.Write.EndOffset.QuadPart = 0;
    return;
  }
  if (byteOffset < 0 ||
      (ULONGLONG)WrittenLength > (ULONGLONG)(MAXLONGLONG - byteOffset)) {
    EventResult->Status = STATUS_INVALID_PARAMETER;
    return;
  }
  EventResult->Operation.Write.BytesWritten = WrittenLength;
  EventResult->Operation.Write.Flags = DOKAN_WRITE_REPLY_HAS_END_OFFSET;
  EventResult->Operation.Write.EndOffset.QuadPart =
      byteOffset + (LONGLONG)WrittenLength;
}

VOID DispatchWrite(PDOKAN_IO_EVENT IoEvent) {
  PDOKAN_IO_BATCH writeIoBatch = IoEvent->IoBatch;
  PEVENT_CONTEXT writeEventContext = IoEvent->EventContext;
  ULONG writtenLength = 0;
  NTSTATUS status;

  PDOKAN_SHARED_FILENAME fileName = DokanAcquireEventFileNameOrFail(IoEvent);
  if (fileName == NULL) {
    return;
  }

  if (!DokanPrepareDispatchResult(IoEvent, 0, /*UseExtraMemoryPool=*/FALSE,
                                  /*ClearNonPoolBuffer=*/TRUE, fileName)) {
    return;
  }

  DbgPrint(
      "###WriteFile file handle = 0x%p, eventID = %04d, event Info = 0x%p\n",
      IoEvent->DokanOpenInfo,
      IoEvent->DokanOpenInfo != NULL ? IoEvent->DokanOpenInfo->EventId : -1,
      IoEvent);

  // Since driver requested bigger memory,
  // allocate enough memory and send it to driver
  if (IoEvent->EventContext->Operation.Write.RequestLength > 0) {
    if (IoEvent->EventContext->Operation.Write.BufferOffset != 0u) {
      IoEvent->EventResult->Status = STATUS_INVALID_PARAMETER;
      IoEvent->EventResult->BufferLength = 0;
      DokanFilenameStringRelease(fileName);
      EventCompletion(IoEvent);
      return;
    }
    DWORD error = SendWriteRequest(
        IoEvent, IoEvent->EventContext->Operation.Write.RequestLength,
        &writeIoBatch);
    if (error != ERROR_SUCCESS) {
      if (error == ERROR_OPERATION_ABORTED) {
        IoEvent->EventResult->Status = STATUS_CANCELLED;
        DbgPrint(
            "WriteFile Error : User should already canceled the operation. "
            "Return STATUS_CANCELLED. \n");
      } else {
        IoEvent->EventResult->Status = DokanNtStatusFromWin32(error);
        DbgPrint("Unknown SendWriteRequest Error : LastError from "
                 "SendWriteRequest = %lu. \nUnknown SendWriteRequest error : "
                 "EventContext had been destoryed. Status = %X. \n",
                 error, IoEvent->EventResult->Status);
      }
      ReleaseExtraWriteIoBatch(writeIoBatch, IoEvent->IoBatch);
      DokanFilenameStringRelease(fileName);
      EventCompletion(IoEvent);
      return;
    }
    writeEventContext = writeIoBatch->EventContext;
  }

  const VOID *writeBuffer = NULL;
  if (writeEventContext->Operation.Write.RequestLength != 0u ||
      !DokanResolveEventContextSlice(
          writeEventContext, writeEventContext->Operation.Write.BufferOffset,
          writeEventContext->Operation.Write.BufferLength, /*Alignment=*/1u,
          &writeBuffer) ||
      (writeEventContext->Operation.Write.BufferLength > 0u &&
       writeBuffer == NULL)) {
    IoEvent->EventResult->Status = STATUS_INVALID_PARAMETER;
    IoEvent->EventResult->BufferLength = 0;
    ReleaseExtraWriteIoBatch(writeIoBatch, IoEvent->IoBatch);
    DokanFilenameStringRelease(fileName);
    EventCompletion(IoEvent);
    return;
  }

  // for the case SendWriteRequest success
  if (IoEvent->DokanInstance->DokanOperations->WriteFile) {
    // Preserve WriteFile's non-optional _In_ Buffer contract if a future 3.x
    // driver forwards a zero-length write frame (BufferOffset == 0).
    static const UCHAR kEmptyWriteByte = 0;
    const VOID *callbackBuffer =
        (writeBuffer != NULL) ? writeBuffer : &kEmptyWriteByte;
    status = IoEvent->DokanInstance->DokanOperations->WriteFile(
        fileName->Buffer, callbackBuffer,
        writeEventContext->Operation.Write.BufferLength, &writtenLength,
        writeEventContext->Operation.Write.ByteOffset.QuadPart,
        &IoEvent->DokanFileInfo);
  } else {
    status = STATUS_NOT_IMPLEMENTED;
  }

  IoEvent->EventResult->Status = status;
  IoEvent->EventResult->BufferLength = 0;

  if (status == STATUS_SUCCESS) {
    PopulateWriteSuccessReply(IoEvent->EventResult, writeEventContext,
                              writtenLength);
  }

  ReleaseExtraWriteIoBatch(writeIoBatch, IoEvent->IoBatch);

  DokanFilenameStringRelease(fileName);
  EventCompletion(IoEvent);
}
