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
#include "fileinfo.h"

static ULONG DokanTranslateLockFlags(UCHAR IrpFlags) {
  ULONG lockFlags = 0u;
  // WDK SL_FAIL_IMMEDIATELY (0x01) and SL_EXCLUSIVE_LOCK (0x02) have the
  // opposite bit order from DOKAN_LOCK_EXCLUSIVE (1u) and
  // DOKAN_LOCK_FAIL_IMMEDIATELY (2u); translate explicitly so raw SL_* bits
  // never leak into callbacks.
  if ((IrpFlags & SL_EXCLUSIVE_LOCK) != 0u) {
    lockFlags |= DOKAN_LOCK_EXCLUSIVE;
  }
  if ((IrpFlags & SL_FAIL_IMMEDIATELY) != 0u) {
    lockFlags |= DOKAN_LOCK_FAIL_IMMEDIATELY;
  }
  return lockFlags;
}

static NTSTATUS DokanNormalizeLockStatus(NTSTATUS Status) {
  // Reject STATUS_PENDING (reserved for future async completion, #1386) and any
  // other non-zero NT_SUCCESS status before sending the reply to the driver.
  if (NT_SUCCESS(Status) && Status != STATUS_SUCCESS) {
    return STATUS_INVALID_PARAMETER;
  }
  return Status;
}

VOID DispatchLock(PDOKAN_IO_EVENT IoEvent) {
  NTSTATUS status = STATUS_NOT_IMPLEMENTED;

  PDOKAN_SHARED_FILENAME fileName = DokanAcquireEventFileNameOrFail(IoEvent);
  if (fileName == NULL) {
    return;
  }

  if (!DokanPrepareDispatchResult(IoEvent, 0, /*UseExtraMemoryPool=*/FALSE,
                                  /*ClearNonPoolBuffer=*/TRUE, fileName)) {
    return;
  }

  DbgPrint("###Lock file handle = 0x%p, eventID = %04d, event Info = 0x%p\n",
           IoEvent->DokanOpenInfo,
           IoEvent->DokanOpenInfo != NULL ? IoEvent->DokanOpenInfo->EventId
                                            : -1,
           IoEvent);

  const ULONGLONG byteOffset = IoEvent->EventContext->Operation.Lock.ByteOffset;
  const ULONGLONG length = IoEvent->EventContext->Operation.Lock.Length;
  const ULONG key = IoEvent->EventContext->Operation.Lock.Key;

  switch (IoEvent->EventContext->MinorFunction) {
  case IRP_MN_LOCK:
    if (IoEvent->DokanInstance->DokanOperations->LockFile) {
      const ULONG lockFlags =
          DokanTranslateLockFlags(IoEvent->EventContext->Flags);
      IoEvent->DokanFileInfo.LockKey = key;
      status = DokanNormalizeLockStatus(
          IoEvent->DokanInstance->DokanOperations->LockFile(
              fileName->Buffer, byteOffset, length, key, lockFlags,
              &IoEvent->DokanFileInfo));
    }
    break;
  case IRP_MN_UNLOCK_ALL:
    break;
  case IRP_MN_UNLOCK_ALL_BY_KEY:
    break;
  case IRP_MN_UNLOCK_SINGLE:
    if (IoEvent->DokanInstance->DokanOperations->UnlockFile) {
      IoEvent->DokanFileInfo.LockKey = key;
      status = DokanNormalizeLockStatus(
          IoEvent->DokanInstance->DokanOperations->UnlockFile(
              fileName->Buffer, byteOffset, length, key,
              &IoEvent->DokanFileInfo));
    }
    break;
  default:
    DbgPrint("unknown lock function %d\n",
             IoEvent->EventContext->MinorFunction);
  }

  IoEvent->EventResult->Status = status;
  DokanFilenameStringRelease(fileName);
  EventCompletion(IoEvent);
}
