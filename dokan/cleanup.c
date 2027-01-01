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

// Public-struct ABI layout and outcome parity assertions live in
// dokan_abi_static_asserts.c.

static ULONG DokanValidateCleanupOutcome(
    _In_ const DOKAN_MUTATION_RESULT *Result) {
  if (Result->StructSize != (ULONG)sizeof(*Result) || Result->Flags != 0u ||
      Result->NotifyFilter != 0u || Result->EndOfFile.QuadPart != 0 ||
      Result->AllocationSize.QuadPart != 0 ||
      Result->Outcome > DOKAN_CLEANUP_OUTCOME_REMOVED) {
    DokanLogPrintA(
        DOKAN_LOG_LEVEL_WARNING,
        "Dokan Warning: Cleanup returned invalid DOKAN_MUTATION_RESULT "
        "(StructSize=%lu, Flags=0x%lx, Outcome=%lu, NotifyFilter=0x%lx, "
        "EndOfFile=%lld, AllocationSize=%lld); defaulting Outcome to "
        "DOKAN_CLEANUP_OUTCOME_UNKNOWN.\n",
        (unsigned long)Result->StructSize, (unsigned long)Result->Flags,
        (unsigned long)Result->Outcome, (unsigned long)Result->NotifyFilter,
        (long long)Result->EndOfFile.QuadPart,
        (long long)Result->AllocationSize.QuadPart);
    return DOKAN_CLEANUP_OUTCOME_UNKNOWN;
  }
  return Result->Outcome;
}

VOID DispatchCleanup(PDOKAN_IO_EVENT IoEvent) {
  PDOKAN_SHARED_FILENAME fileName = DokanAcquireEventFileNameOrFail(IoEvent);
  if (fileName == NULL) {
    return;
  }

  if (!DokanPrepareDispatchResult(IoEvent, 0, /*UseExtraMemoryPool=*/FALSE,
                                  /*ClearNonPoolBuffer=*/TRUE, fileName)) {
    return;
  }

  IoEvent->EventResult->Status = STATUS_SUCCESS; // return success at any case

  DbgPrint("###Cleanup file handle = 0x%p, eventID = %04d, event Info = 0x%p\n",
           IoEvent->DokanOpenInfo,
           IoEvent->DokanOpenInfo != NULL ? IoEvent->DokanOpenInfo->EventId
                                          : -1,
           IoEvent);

  if (IoEvent->EventContext->FileFlags & DOKAN_DELETE_ON_CLOSE) {
    IoEvent->DokanFileInfo.DeletePending = 1;
  }
  const ULONG cleanupFlags = IoEvent->EventContext->Operation.Cleanup.Flags;
  if ((cleanupFlags & DOKAN_CLEANUP_FLAG_HANDLE_DELETE_ON_CLOSE) != 0u) {
    IoEvent->DokanFileInfo.Flags |= DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE;
  }
  if ((cleanupFlags & DOKAN_CLEANUP_FLAG_OPEN_CANCELLED) != 0u) {
    IoEvent->DokanFileInfo.Flags |= DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED;
  }

  IoEvent->EventResult->Operation.Cleanup.Flags = 0u;
  IoEvent->EventResult->Operation.Cleanup.Outcome =
      DOKAN_CLEANUP_OUTCOME_UNKNOWN;

  if (IoEvent->DokanInstance->DokanOperations->Cleanup) {
    if (IoEvent->DokanOpenInfo != NULL) {
      InterlockedExchange(&IoEvent->DokanOpenInfo->CleanedUp, 1);
    }
    DOKAN_MUTATION_RESULT result;
    RtlZeroMemory(&result, sizeof(result));
    result.StructSize = (ULONG)sizeof(result);
    IoEvent->DokanInstance->DokanOperations->Cleanup(fileName->Buffer, &result,
                                                     &IoEvent->DokanFileInfo);
    IoEvent->EventResult->Operation.Cleanup.Outcome =
        DokanValidateCleanupOutcome(&result);
  }

  DokanFilenameStringRelease(fileName);
  EventCompletion(IoEvent);
}
