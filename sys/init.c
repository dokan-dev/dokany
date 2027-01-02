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

#include "core/path_rules.h"
#include "dokan.h"
#include "network.h"
#include "util/irp_buffer_helper.h"
#include "util/mountmgr.h"
#include "util/str.h"

#include <initguid.h>
#include <ntddstor.h>
#include <wdmsec.h>

BOOLEAN DokanIsDcbMountPointDriveLetter(__in PDokanDCB Dcb) {
  KeEnterCriticalRegion();
  ExAcquireResourceSharedLite(&Dcb->Resource, TRUE);
  BOOLEAN isDriveLetter = IsMountPointDriveLetter(Dcb->MountPoint);
  ExReleaseResourceLite(&Dcb->Resource);
  KeLeaveCriticalRegion();
  return isDriveLetter;
}

static NTSTATUS DokanCopyDcbMountPoint(
    __in PDokanDCB Dcb, _Outptr_result_maybenull_ PUNICODE_STRING *Out) {
  *Out = NULL;
  NTSTATUS status = STATUS_SUCCESS;
  KeEnterCriticalRegion();
  ExAcquireResourceSharedLite(&Dcb->Resource, TRUE);
  if (Dcb->MountPoint != NULL && Dcb->MountPoint->Length > 0) {
    *Out = DokanAllocDuplicateString(Dcb->MountPoint);
    if (*Out == NULL) {
      status = STATUS_INSUFFICIENT_RESOURCES;
    }
  }
  ExReleaseResourceLite(&Dcb->Resource);
  KeLeaveCriticalRegion();
  return status;
}

static VOID FreeDcbNames(__in PDokanDCB Dcb) {
  if (Dcb->MountPoint != NULL) {
    DokanFreeUnicodeString(Dcb->MountPoint);
    Dcb->MountPoint = NULL;
  }
  if (Dcb->SymbolicLinkName != NULL) {
    DokanFreeUnicodeString(Dcb->SymbolicLinkName);
    Dcb->SymbolicLinkName = NULL;
  }
  if (Dcb->DiskDeviceName != NULL) {
    DokanFreeUnicodeString(Dcb->DiskDeviceName);
    Dcb->DiskDeviceName = NULL;
  }
  if (Dcb->UNCName != NULL) {
    DokanFreeUnicodeString(Dcb->UNCName);
    Dcb->UNCName = NULL;
  }
  if (Dcb->PersistentSymbolicLinkName != NULL) {
    DokanFreeUnicodeString(Dcb->PersistentSymbolicLinkName);
    Dcb->PersistentSymbolicLinkName = NULL;
  }
  if (Dcb->ReparseTeardownMountPoint != NULL) {
    DokanFreeUnicodeString(Dcb->ReparseTeardownMountPoint);
    Dcb->ReparseTeardownMountPoint = NULL;
  }
  if (Dcb->ReparseTeardownTarget != NULL) {
    DokanFreeUnicodeString(Dcb->ReparseTeardownTarget);
    Dcb->ReparseTeardownTarget = NULL;
  }
  if (Dcb->VolumeLabel != NULL) {
    DokanFree(Dcb->VolumeLabel);
    Dcb->VolumeLabel = NULL;
  }
}

VOID DokanInitIrpList(__in PIRP_LIST IrpList, __in BOOLEAN EventEnabled) {
  InitializeListHead(&IrpList->ListHead);
  KeInitializeSpinLock(&IrpList->ListLock);
  KeInitializeEvent(&IrpList->NotEmpty, NotificationEvent, FALSE);
  IrpList->EventEnabled = EventEnabled;
}

VOID DokanFreeControlStrings(__inout_opt PDOKAN_CONTROL DokanControl) {
  if (DokanControl == NULL) {
    return;
  }
  DokanResetUnicodeString(&DokanControl->MountPoint);
  DokanResetUnicodeString(&DokanControl->UNCName);
  DokanResetUnicodeString(&DokanControl->DeviceName);
}

// Deep-copies Src (scalars and owned NUL-terminated UNICODE_STRING fields) into
// an uninitialized/empty Dest distinct from Src. On failure, zeroes Dest (when
// non-NULL and distinct from Src) and returns FALSE.
_Success_(return != FALSE) static BOOLEAN
    DokanDuplicateControl(__out PDOKAN_CONTROL Dest,
                          __in const DOKAN_CONTROL *Src) {
  if (Dest == NULL || Dest == Src) {
    return FALSE;
  }
  RtlZeroMemory(Dest, sizeof(*Dest));
  if (Src == NULL) {
    return FALSE;
  }
  Dest->Type = Src->Type;
  Dest->Dcb = Src->Dcb;
  Dest->DiskDeviceObject = Src->DiskDeviceObject;
  Dest->VolumeDeviceObject = Src->VolumeDeviceObject;
  Dest->SessionId = Src->SessionId;
  Dest->MountOptions = Src->MountOptions;
  if (!DokanDuplicateUnicodeString(&Dest->MountPoint, &Src->MountPoint) ||
      !DokanDuplicateUnicodeString(&Dest->UNCName, &Src->UNCName) ||
      !DokanDuplicateUnicodeString(&Dest->DeviceName, &Src->DeviceName)) {
    DokanFreeControlStrings(Dest);
    RtlZeroMemory(Dest, sizeof(*Dest));
    return FALSE;
  }
  return TRUE;
}

BOOLEAN
InsertMountEntry(__in PDOKAN_GLOBAL DokanGlobal,
                 __in const DOKAN_CONTROL *DokanControl) {
  PMOUNT_ENTRY mountEntry = DokanAllocZero(sizeof(MOUNT_ENTRY));
  if (mountEntry == NULL) {
    DOKAN_LOG("Allocation failed");
    return FALSE;
  }
  if (!DokanDuplicateControl(&mountEntry->MountControl, DokanControl)) {
    DOKAN_LOG("Failed to duplicate mount control strings");
    DokanFree(mountEntry);
    return FALSE;
  }
  NTSTATUS status = ExInitializeResourceLite(&mountEntry->Resource);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_("Failed to initialize mount entry resource: 0x%X %s", status,
               DokanGetNTSTATUSStr(status));
    DokanFreeControlStrings(&mountEntry->MountControl);
    DokanFree(mountEntry);
    return FALSE;
  }
  InitializeListHead(&mountEntry->ListEntry);
  KeEnterCriticalRegion();
  ExAcquireResourceExclusiveLite(&DokanGlobal->MountPointListLock, TRUE);
  InsertTailList(&DokanGlobal->MountPointList, &mountEntry->ListEntry);
  ExReleaseResourceLite(&DokanGlobal->MountPointListLock);
  KeLeaveCriticalRegion();
  return TRUE;
}

static BOOLEAN IsValidLookupUnicodeString(__in_opt const UNICODE_STRING *Str) {
  return (BOOLEAN)(Str != NULL && Str->Buffer != NULL && Str->Length > 0 &&
                   Str->Length <= Str->MaximumLength &&
                   (Str->Length % sizeof(WCHAR)) == 0);
}

static BOOLEAN IsValidSymbolicLinkString(__in_opt const UNICODE_STRING *Str) {
  // Keep explicit Str != NULL before IsValidLookupUnicodeString for PREfast
  // C6011 (nullness is not propagated interprocedurally without SAL).
  return (BOOLEAN)(Str != NULL && IsValidLookupUnicodeString(Str) &&
                   Str->Length <= MAXUSHORT - sizeof(WCHAR));
}

static BOOLEAN IsRetryableSymbolicLinkStatus(__in NTSTATUS Status) {
  return (BOOLEAN)(Status == STATUS_INSUFFICIENT_RESOURCES ||
                   Status == STATUS_NO_MEMORY ||
                   Status == STATUS_QUOTA_EXCEEDED);
}

// Opens MountPoint, verifies its target matches ExpectedTarget (case-
// insensitively) on the same kernel handle, and marks the link temporary.
// Sets *Deleted to TRUE iff the link was verified and marked temporary.
// Returns TRUE if a transient resource failure warrants retry.
static BOOLEAN DeleteVerifiedSymbolicLink(__in PUNICODE_STRING MountPoint,
                                          __in PUNICODE_STRING ExpectedTarget,
                                          __out_opt PBOOLEAN Deleted) {
  ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
  if (Deleted != NULL) {
    *Deleted = FALSE;
  }
  if (!IsValidSymbolicLinkString(MountPoint) ||
      !IsValidSymbolicLinkString(ExpectedTarget)) {
    return FALSE;
  }

  // Open without OBJ_FORCE_ACCESS_CHECK (matching IoDeleteSymbolicLink):
  // IoCreateSymbolicLink assigns a protected default security descriptor that
  // omits DELETE for non-elevated users, so forcing a user-mode DELETE check
  // blocks standard users from cleaning up their own session links. Target
  // verification on this same kernel handle ensures only links pointing to this
  // Dokan device are ever deleted.
  OBJECT_ATTRIBUTES objectAttributes;
  InitializeObjectAttributes(&objectAttributes, MountPoint,
                             OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL,
                             NULL);

  HANDLE linkHandle = NULL;
  NTSTATUS status = ZwOpenSymbolicLinkObject(
      &linkHandle, SYMBOLIC_LINK_QUERY | DELETE, &objectAttributes);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_("Open mount point symbolic link \"%wZ\" failed: 0x%X %s",
               MountPoint, status, DokanGetNTSTATUSStr(status));
    return IsRetryableSymbolicLinkStatus(status);
  }

  USHORT targetBufferBytes = (USHORT)(ExpectedTarget->Length + sizeof(WCHAR));
  // Use stack storage for standard Dokan device names so teardown stays
  // OOM-safe under Low Resources Simulation; fall back to pool only for
  // unexpectedly long targets.
  WCHAR stackTargetBuf[DOKAN_DEVICE_NAME_STACK_CHARS];
  PWSTR heapTargetBuf = NULL;
  PWSTR targetBuffer = stackTargetBuf;
  if (targetBufferBytes <= sizeof(stackTargetBuf)) {
    RtlZeroMemory(stackTargetBuf, targetBufferBytes);
  } else {
    heapTargetBuf = DokanAllocZero(targetBufferBytes);
    if (heapTargetBuf == NULL) {
      DOKAN_LOG_("Failed to allocate target buffer for \"%wZ\"", MountPoint);
      ZwClose(linkHandle);
      return TRUE;
    }
    targetBuffer = heapTargetBuf;
  }

  UNICODE_STRING linkTarget;
  linkTarget.Buffer = targetBuffer;
  linkTarget.Length = 0;
  linkTarget.MaximumLength = targetBufferBytes;

  BOOLEAN shouldRetry = FALSE;
  status = ZwQuerySymbolicLinkObject(linkHandle, &linkTarget, NULL);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_("Query mount point symbolic link \"%wZ\" failed: 0x%X %s",
               MountPoint, status, DokanGetNTSTATUSStr(status));
    shouldRetry = IsRetryableSymbolicLinkStatus(status);
  } else if (RtlEqualUnicodeString(&linkTarget, ExpectedTarget,
                                   /*CaseInSensitive=*/TRUE)) {
    // Make the verified handle temporary before closing so a concurrent
    // remount cannot swap the link name between check and deletion.
    status = ZwMakeTemporaryObject(linkHandle);
    if (NT_SUCCESS(status)) {
      if (Deleted != NULL) {
        *Deleted = TRUE;
      }
      DOKAN_LOG_("Deleted mount point symbolic link \"%wZ\" -> \"%wZ\"",
                 MountPoint, ExpectedTarget);
    } else {
      DOKAN_LOG_("ZwMakeTemporaryObject failed for \"%wZ\": 0x%X %s",
                 MountPoint, status, DokanGetNTSTATUSStr(status));
      shouldRetry = IsRetryableSymbolicLinkStatus(status);
    }
  } else {
    DOKAN_LOG_(
        "Skipping mount point symbolic link \"%wZ\": target \"%wZ\" != "
        "expected \"%wZ\"",
        MountPoint, &linkTarget, ExpectedTarget);
  }

  if (heapTargetBuf != NULL) {
    DokanFree(heapTargetBuf);
  }
  ZwClose(linkHandle);
  return shouldRetry;
}

#if DOKAN_ENABLE_OPTIONAL_FSCTLS
// Bounds retained failed-delete per-session symlinks if no caller invokes
// FSCTL_MOUNTPOINT_CLEANUP. The global budget is shared across logon sessions,
// with a per-logon cap so one logon session cannot crowd out others.
#define DOKAN_MAX_SESSION_MOUNT_POINTS 256u
#define DOKAN_MAX_SESSION_MOUNT_POINTS_PER_LOGON 64u

typedef struct _SESSION_MOUNT_POINT_ENTRY {
  LIST_ENTRY ListEntry;
  ULONG SessionId;
  LUID AuthenticationId;
  DECLSPEC_ALIGN(4) UCHAR OwnerSid[SECURITY_MAX_SID_SIZE];
  ULONG OwnerSidLength;
  BOOLEAN RequiresPrivilegedCaller;
  UNICODE_STRING MountPoint;
  UNICODE_STRING TargetDeviceName;
} SESSION_MOUNT_POINT_ENTRY, *PSESSION_MOUNT_POINT_ENTRY;

static VOID FreeSessionMountPointEntry(
    __in_opt PSESSION_MOUNT_POINT_ENTRY Entry) {
  if (Entry == NULL) {
    return;
  }
  if (Entry->MountPoint.Buffer != NULL) {
    DokanFree(Entry->MountPoint.Buffer);
  }
  if (Entry->TargetDeviceName.Buffer != NULL) {
    DokanFree(Entry->TargetDeviceName.Buffer);
  }
  DokanFree(Entry);
}

static BOOLEAN AreSessionStringsEqualBytes(__in const UNICODE_STRING *Left,
                                           __in const UNICODE_STRING *Right) {
  return (BOOLEAN)(Left->Length == Right->Length &&
                   RtlCompareMemory(Left->Buffer, Right->Buffer,
                                    Left->Length) == Left->Length);
}

static BOOLEAN AreSidBytesEqual(__in_bcount(LeftLength) const UCHAR *Left,
                                __in ULONG LeftLength,
                                __in_bcount(RightLength) const UCHAR *Right,
                                __in ULONG RightLength) {
  return (BOOLEAN)(LeftLength > 0 && LeftLength == RightLength &&
                   RtlCompareMemory(Left, Right, LeftLength) == LeftLength);
}

static BOOLEAN IsSameLogonLocked(__in ULONG LeftSessionId,
                                 __in const LUID *LeftAuthId,
                                 __in ULONG RightSessionId,
                                 __in const LUID *RightAuthId) {
  return (BOOLEAN)(LeftSessionId == RightSessionId &&
                   RtlEqualLuid(LeftAuthId, RightAuthId));
}

static BOOLEAN FindSessionMountPointStateLocked(
    __in PDOKAN_GLOBAL DokanGlobal, __in const SESSION_MOUNT_POINT_ENTRY *Cand,
    __out PULONG SameLogonCount,
    _Outptr_result_maybenull_ PSESSION_MOUNT_POINT_ENTRY *OldestSameLogon) {
  *SameLogonCount = 0;
  *OldestSameLogon = NULL;
  // SessionMountPointLock is a FAST_MUTEX (APC_LEVEL). RtlEqualUnicodeString
  // and RtlEqualSid require PASSIVE_LEVEL, so compare nonpaged bytes here;
  // target verification at PASSIVE_LEVEL compares case-insensitively.
  for (PLIST_ENTRY link = DokanGlobal->SessionMountPointList.Flink;
       link != &DokanGlobal->SessionMountPointList; link = link->Flink) {
    PSESSION_MOUNT_POINT_ENTRY existing =
        CONTAINING_RECORD(link, SESSION_MOUNT_POINT_ENTRY, ListEntry);
    if (!IsSameLogonLocked(existing->SessionId, &existing->AuthenticationId,
                           Cand->SessionId, &Cand->AuthenticationId)) {
      continue;
    }
    if (existing->RequiresPrivilegedCaller == Cand->RequiresPrivilegedCaller &&
        AreSidBytesEqual(existing->OwnerSid, existing->OwnerSidLength,
                         Cand->OwnerSid, Cand->OwnerSidLength) &&
        AreSessionStringsEqualBytes(&existing->MountPoint, &Cand->MountPoint) &&
        AreSessionStringsEqualBytes(&existing->TargetDeviceName,
                                    &Cand->TargetDeviceName)) {
      return TRUE;
    }
    if (*OldestSameLogon == NULL) {
      *OldestSameLogon = existing;
    }
    (*SameLogonCount)++;
  }
  return FALSE;
}

static VOID InsertSessionMountPointLocked(
    __in PDOKAN_GLOBAL DokanGlobal, __in PSESSION_MOUNT_POINT_ENTRY Candidate,
    _Outptr_result_maybenull_ PSESSION_MOUNT_POINT_ENTRY *EntryToFree,
    __out PBOOLEAN Evicted) {
  *EntryToFree = NULL;
  *Evicted = FALSE;
  ULONG sameLogonCount = 0;
  PSESSION_MOUNT_POINT_ENTRY oldestSameLogon = NULL;
  if (FindSessionMountPointStateLocked(DokanGlobal, Candidate, &sameLogonCount,
                                       &oldestSameLogon)) {
    *EntryToFree = Candidate;
    return;
  }

  PSESSION_MOUNT_POINT_ENTRY victim = NULL;
  if (sameLogonCount >= DOKAN_MAX_SESSION_MOUNT_POINTS_PER_LOGON) {
    victim = oldestSameLogon;
  } else if (DokanGlobal->SessionMountPointCount >=
             DOKAN_MAX_SESSION_MOUNT_POINTS) {
    if (oldestSameLogon != NULL) {
      victim = oldestSameLogon;
    } else if (!IsListEmpty(&DokanGlobal->SessionMountPointList)) {
      victim = CONTAINING_RECORD(DokanGlobal->SessionMountPointList.Flink,
                                 SESSION_MOUNT_POINT_ENTRY, ListEntry);
    }
  }
  if (victim != NULL) {
    RemoveEntryList(&victim->ListEntry);
    if (DokanGlobal->SessionMountPointCount > 0) {
      DokanGlobal->SessionMountPointCount--;
    }
    *EntryToFree = victim;
    *Evicted = TRUE;
  }

  InsertTailList(&DokanGlobal->SessionMountPointList, &Candidate->ListEntry);
  DokanGlobal->SessionMountPointCount++;
}

static VOID DokanRecordSessionMountPoint(
    __in PDOKAN_GLOBAL DokanGlobal, __in ULONG SessionId,
    __in const DOKAN_AUTH_CONTEXT *AuthContext,
    __in_opt PUNICODE_STRING MountPoint,
    __in_opt PUNICODE_STRING TargetDeviceName) {
  // DokanCreateMountPoint only creates symlinks for drive-letter paths.
  if (SessionId == DOKAN_GLOBAL_SESSION_ID ||
      ReadAcquire(&AuthContext->HasAuthenticationId) == 0 ||
      ReadAcquire(&AuthContext->HasOwnerSid) == 0 || MountPoint == NULL ||
      TargetDeviceName == NULL || !IsValidSymbolicLinkString(MountPoint) ||
      !IsValidSymbolicLinkString(TargetDeviceName) ||
      !IsMountPointDriveLetter(MountPoint)) {
    return;
  }
  ULONG ownerSidLength = AuthContext->OwnerSidLength;
  if (ownerSidLength == 0 || ownerSidLength > SECURITY_MAX_SID_SIZE) {
    return;
  }

  PSESSION_MOUNT_POINT_ENTRY entry =
      DokanAllocZero(sizeof(SESSION_MOUNT_POINT_ENTRY));
  if (entry == NULL) {
    DOKAN_LOG("Failed to allocate session mount point entry");
    return;
  }
  entry->SessionId = SessionId;
  entry->AuthenticationId = AuthContext->AuthenticationId;
  entry->OwnerSidLength = ownerSidLength;
  entry->RequiresPrivilegedCaller = AuthContext->RequiresPrivilegedCaller;
  RtlCopyMemory(entry->OwnerSid, AuthContext->OwnerSid, ownerSidLength);
  if (!DokanDuplicateUnicodeString(&entry->MountPoint, MountPoint) ||
      !DokanDuplicateUnicodeString(&entry->TargetDeviceName,
                                   TargetDeviceName)) {
    DOKAN_LOG("Failed to copy session mount point strings");
    FreeSessionMountPointEntry(entry);
    return;
  }

  PSESSION_MOUNT_POINT_ENTRY entryToFree = NULL;
  BOOLEAN evicted = FALSE;
  ExAcquireFastMutex(&DokanGlobal->SessionMountPointLock);
  InsertSessionMountPointLocked(DokanGlobal, entry, &entryToFree, &evicted);
  ExReleaseFastMutex(&DokanGlobal->SessionMountPointLock);

  if (evicted && entryToFree != NULL) {
    DOKAN_LOG_(
        "Session mount point retention cap reached; evicted \"%wZ\" "
        "(session %lu) for \"%wZ\"",
        &entryToFree->MountPoint, entryToFree->SessionId, MountPoint);
  }
  FreeSessionMountPointEntry(entryToFree);
}

static BOOLEAN CallerMatchesEntryLocked(
    __in const DOKAN_SESSION_CLEANUP_CALLER *Caller,
    __in const SESSION_MOUNT_POINT_ENTRY *Entry) {
  if (!IsSameLogonLocked(Entry->SessionId, &Entry->AuthenticationId,
                         Caller->SessionId, &Caller->AuthenticationId)) {
    return FALSE;
  }
  return (BOOLEAN)(Caller->IsPrivileged ||
                   (!Entry->RequiresPrivilegedCaller &&
                    AreSidBytesEqual(Entry->OwnerSid, Entry->OwnerSidLength,
                                     Caller->UserSid, Caller->UserSidLength)));
}

static VOID DetachSessionMountPoints(
    __in PDOKAN_GLOBAL DokanGlobal,
    __in_opt const DOKAN_SESSION_CLEANUP_CALLER *Caller,
    __out PLIST_ENTRY DetachedList) {
  InitializeListHead(DetachedList);
  if (Caller != NULL && (Caller->SessionId == DOKAN_GLOBAL_SESSION_ID ||
                         !Caller->HasAuthenticationId ||
                         (!Caller->IsPrivileged &&
                          (Caller->UserSidLength == 0 ||
                           Caller->UserSidLength > SECURITY_MAX_SID_SIZE)))) {
    return;
  }

  ExAcquireFastMutex(&DokanGlobal->SessionMountPointLock);
  PLIST_ENTRY listHead = &DokanGlobal->SessionMountPointList;
  for (PLIST_ENTRY link = listHead->Flink, next = link->Flink; link != listHead;
       link = next, next = link->Flink) {
    PSESSION_MOUNT_POINT_ENTRY entry =
        CONTAINING_RECORD(link, SESSION_MOUNT_POINT_ENTRY, ListEntry);
    if (Caller == NULL || CallerMatchesEntryLocked(Caller, entry)) {
      RemoveEntryList(link);
      InsertTailList(DetachedList, link);
      if (DokanGlobal->SessionMountPointCount > 0) {
        DokanGlobal->SessionMountPointCount--;
      }
    }
  }
  ExReleaseFastMutex(&DokanGlobal->SessionMountPointLock);
}

static VOID ReinsertSessionMountPoints(__in PDOKAN_GLOBAL DokanGlobal,
                                       __inout PLIST_ENTRY RetryList) {
  LIST_ENTRY freeList;
  InitializeListHead(&freeList);

  ExAcquireFastMutex(&DokanGlobal->SessionMountPointLock);
  while (!IsListEmpty(RetryList)) {
    PLIST_ENTRY link = RemoveHeadList(RetryList);
    PSESSION_MOUNT_POINT_ENTRY entry =
        CONTAINING_RECORD(link, SESSION_MOUNT_POINT_ENTRY, ListEntry);
    PSESSION_MOUNT_POINT_ENTRY entryToFree = NULL;
    BOOLEAN evicted = FALSE;
    InsertSessionMountPointLocked(DokanGlobal, entry, &entryToFree, &evicted);
    if (entryToFree != NULL) {
      InsertTailList(&freeList, &entryToFree->ListEntry);
    }
  }
  ExReleaseFastMutex(&DokanGlobal->SessionMountPointLock);

  while (!IsListEmpty(&freeList)) {
    PLIST_ENTRY link = RemoveHeadList(&freeList);
    FreeSessionMountPointEntry(
        CONTAINING_RECORD(link, SESSION_MOUNT_POINT_ENTRY, ListEntry));
  }
}

VOID DokanRemoveSessionMountPoints(
    __in PDOKAN_GLOBAL DokanGlobal,
    __in const DOKAN_SESSION_CLEANUP_CALLER *Caller) {
  ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
  LIST_ENTRY detachedList;
  LIST_ENTRY retryList;
  InitializeListHead(&retryList);
  DetachSessionMountPoints(DokanGlobal, Caller, &detachedList);
  while (!IsListEmpty(&detachedList)) {
    PLIST_ENTRY link = RemoveHeadList(&detachedList);
    PSESSION_MOUNT_POINT_ENTRY entry =
        CONTAINING_RECORD(link, SESSION_MOUNT_POINT_ENTRY, ListEntry);
    if (DeleteVerifiedSymbolicLink(&entry->MountPoint, &entry->TargetDeviceName,
                                   NULL)) {
      InsertTailList(&retryList, &entry->ListEntry);
    } else {
      FreeSessionMountPointEntry(entry);
    }
  }
  if (!IsListEmpty(&retryList)) {
    ReinsertSessionMountPoints(DokanGlobal, &retryList);
  }
}

VOID DokanDrainSessionMountPoints(__in PDOKAN_GLOBAL DokanGlobal) {
  LIST_ENTRY detachedList;
  DetachSessionMountPoints(DokanGlobal, /*Caller=*/NULL, &detachedList);
  while (!IsListEmpty(&detachedList)) {
    PLIST_ENTRY link = RemoveHeadList(&detachedList);
    PSESSION_MOUNT_POINT_ENTRY entry =
        CONTAINING_RECORD(link, SESSION_MOUNT_POINT_ENTRY, ListEntry);
    FreeSessionMountPointEntry(entry);
  }
}
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS

BOOLEAN DokanAdvanceDcbCondition(__inout PDokanDCB Dcb,
                                 __in DOKAN_DCB_CONDITION Target) {
  LONG prev = ReadAcquire(&Dcb->Condition);
  while (prev < (LONG)Target) {
    LONG observed =
        InterlockedCompareExchange(&Dcb->Condition, (LONG)Target, prev);
    if (observed == prev) {
      return TRUE;
    }
    prev = observed;
  }
  return FALSE;
}

VOID DokanDisableDeviceInterfacesAndSymlink(__inout PDokanDCB Dcb) {
  DOKAN_INIT_LOGGER(logger, Dcb->DeviceObject->DriverObject, 0);
  if (Dcb->MountedDeviceInterfaceName.Buffer != NULL) {
    DokanLogInfo(
        &logger,
        L"Changing interface state to false for mounted device \"%wZ\"",
        &Dcb->MountedDeviceInterfaceName);
    NTSTATUS ifaceStatus =
        IoSetDeviceInterfaceState(&Dcb->MountedDeviceInterfaceName, FALSE);
    if (!NT_SUCCESS(ifaceStatus)) {
      DOKAN_LOG_("Disable mounted interface failed: %wZ %s",
                 &Dcb->MountedDeviceInterfaceName,
                 DokanGetNTSTATUSStr(ifaceStatus));
    }
    RtlFreeUnicodeString(&Dcb->MountedDeviceInterfaceName);
    RtlInitUnicodeString(&Dcb->MountedDeviceInterfaceName, NULL);
  }
  if (Dcb->DiskDeviceInterfaceName.Buffer != NULL) {
    DokanLogInfo(&logger,
                 L"Changing interface state to false for disk device \"%wZ\"",
                 &Dcb->DiskDeviceInterfaceName);
    NTSTATUS ifaceStatus =
        IoSetDeviceInterfaceState(&Dcb->DiskDeviceInterfaceName, FALSE);
    if (!NT_SUCCESS(ifaceStatus)) {
      DOKAN_LOG_("Disable disk interface failed: %wZ %s",
                 &Dcb->DiskDeviceInterfaceName,
                 DokanGetNTSTATUSStr(ifaceStatus));
    }
    RtlFreeUnicodeString(&Dcb->DiskDeviceInterfaceName);
    RtlInitUnicodeString(&Dcb->DiskDeviceInterfaceName, NULL);
  }
  if (!Dcb->SymbolicLinkDeleted && Dcb->SymbolicLinkName != NULL) {
    Dcb->SymbolicLinkDeleted = TRUE;
    DOKAN_LOG_("Delete Symbolic Name: \"%wZ\"", Dcb->SymbolicLinkName);
    NTSTATUS status = IoDeleteSymbolicLink(Dcb->SymbolicLinkName);
    if (!NT_SUCCESS(status)) {
      DOKAN_LOG_("Delete of Symbolic failed Name: %wZ %s",
                 Dcb->SymbolicLinkName, DokanGetNTSTATUSStr(status));
    }
  }
}

VOID DokanDeleteDcb(__in_opt PDokanDCB Dcb) {
  if (Dcb == NULL) {
    return;
  }
  if (!DokanAdvanceDcbCondition(Dcb, DcbDeleted)) {
    return;
  }

  if (InterlockedExchange(&Dcb->LogCacheCounted, 0) != 0) {
    DecrementVcbLogCacheCount();
  }
  DokanDisableDeviceInterfacesAndSymlink(Dcb);
  FreeDcbNames(Dcb);
  if (Dcb->VolumeSecurityDescriptor != NULL) {
    DokanFree(Dcb->VolumeSecurityDescriptor);
    Dcb->VolumeSecurityDescriptor = NULL;
  }
  PIO_WORKITEM deferredWorkItem = (PIO_WORKITEM)InterlockedExchangePointer(
      (PVOID volatile *)&Dcb->DeferredReleaseWorkItem, NULL);
  if (deferredWorkItem != NULL) {
    IoFreeWorkItem(deferredWorkItem);
  }
  PIO_WORKITEM mupWorkItem = (PIO_WORKITEM)InterlockedExchangePointer(
      (PVOID volatile *)&Dcb->MupDeregisterWorkItem, NULL);
  if (mupWorkItem != NULL) {
    IoFreeWorkItem(mupWorkItem);
  }
  ASSERT(Dcb->MupHandle == NULL);
  // Fallback for DokanReleaseUnmountedDcb; mounted volumes release cached
  // token handles at PASSIVE_LEVEL in DokanEventRelease so ZwClose never runs
  // if DokanDeleteVcb executes during IRP_MJ_CLOSE at APC_LEVEL.
  ASSERT(IsListEmpty(&Dcb->OrphanedPosixRenames));
  ASSERT(ReadAcquire64(&Dcb->StagedWriteBytes) == 0);
  DokanReleaseAuthContext(&Dcb->AuthContext);
  ExDeleteResourceLite(&Dcb->Resource);

#if DOKAN_ENABLE_OPTIONAL_FSCTLS
  PDOKAN_GLOBAL dokanGlobal = Dcb->Global;
  PDEVICE_OBJECT diskDeviceObject = Dcb->DeviceObject;
  ObReferenceObject(diskDeviceObject);
  IoDeleteDevice(diskDeviceObject);
  LONG remaining = InterlockedDecrement(&Dcb->ActiveRefCount);
  ASSERT(remaining >= 0);
  // ObReferenceObject above keeps diskDeviceObject alive across IoDeleteDevice.
#pragma warning(suppress : 6001)
  ObDereferenceObject(diskDeviceObject);
  if (remaining == 0) {
    LONG disks = InterlockedDecrement(&dokanGlobal->ActiveDiskDevices);
    ASSERT(disks >= 0);
    UNREFERENCED_PARAMETER(disks);
  }
#else
  IoDeleteDevice(Dcb->DeviceObject);
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS
}

VOID DokanReleaseUnmountedDcb(__in PDokanDCB Dcb) {
  if (Dcb == NULL) {
    return;
  }
  UCHAR lockTag = 0;
  if (!NT_SUCCESS(IoAcquireRemoveLock(&Dcb->RemoveLock, &lockTag))) {
    return;
  }

  KIRQL vpbIrql;
  IoAcquireVpbSpinLock(&vpbIrql);
  if (Dcb->DeviceObject->Vpb != NULL) {
    SetFlag(Dcb->DeviceObject->Vpb->Flags, VPB_REMOVE_PENDING);
  }
  IoReleaseVpbSpinLock(vpbIrql);

  KeEnterCriticalRegion();
  ExAcquireResourceExclusiveLite(&Dcb->Resource, TRUE);
  LONG state = ReadAcquire(&Dcb->MountState);
  if (state == DcbMountUnclaimed) {
    InterlockedExchange(&Dcb->MountState, DcbMountFailed);
    (VOID) DokanAdvanceDcbCondition(Dcb, DcbDismounting);
    state = DcbMountFailed;
  }
  ExReleaseResourceLite(&Dcb->Resource);
  KeLeaveCriticalRegion();

  if (state == DcbMountMounting || state == DcbMountMounted) {
    KeWaitForSingleObject(&Dcb->MountAttemptDoneEvent, Executive, KernelMode,
                          FALSE, NULL);
    state = ReadAcquire(&Dcb->MountState);
  }
  if (state == DcbMountMounted) {
    KeSetEvent(&Dcb->MountCompletedEvent, 0, FALSE);
    IoReleaseRemoveLock(&Dcb->RemoveLock, &lockTag);
    DokanUnmount(NULL, Dcb);
    return;
  }

  if (InterlockedCompareExchange(&Dcb->UnmountedReleaseStarted, 1, 0) != 0) {
    IoReleaseRemoveLock(&Dcb->RemoveLock, &lockTag);
    return;
  }
  (VOID) DokanAdvanceDcbCondition(Dcb, DcbDismounting);
  DokanDrainPullIrpQueue(Dcb);
  DokanStopEventNotificationThread(Dcb);
  DokanRemoveMountEntryByDeviceName(Dcb->Global, Dcb->DiskDeviceName);
  KeSetEvent(&Dcb->MountCompletedEvent, 0, FALSE);
  IoReleaseRemoveLockAndWait(&Dcb->RemoveLock, &lockTag);
  DokanDeleteDcb(Dcb);
}

static VOID DokanDeleteVcb(__in PDokanVCB Vcb) {
  PDokanDCB dcb = Vcb->Dcb;
  PDEVICE_OBJECT volDeviceObject = Vcb->DeviceObject;
  PDEVICE_OBJECT targetDeviceObject = Vcb->TargetDeviceObject;

  DOKAN_LOG_("Deleting VCB %p (FCB alloc=%ld free=%ld, CCB alloc=%ld free=%ld)",
             Vcb, Vcb->FcbAllocated, Vcb->FcbFreed, Vcb->CcbAllocated,
             Vcb->CcbFreed);
  ASSERT(Vcb->StreamFcbCount == 0);
  ASSERT(IsListEmpty(&Vcb->FcbGarbageList));
  ASSERT(Vcb->FcbGarbageCount == 0);
  ASSERT(Vcb->FcbGarbageBytes == 0);
  ASSERT(IsListEmpty(&Vcb->ActivePosixRenames));
  ASSERT(Vcb->ActivePosixRenameCount == 0);
  ASSERT(Vcb->ActivePosixRenameBytes == 0);

  CleanDokanLogEntry(Vcb);
  InterlockedExchangePointer((PVOID volatile *)&dcb->Vcb, NULL);
  if (Vcb->DismountWorkItem != NULL) {
    IoFreeWorkItem(Vcb->DismountWorkItem);
    Vcb->DismountWorkItem = NULL;
  }
  FsRtlTeardownPerStreamContexts(&Vcb->PreStartFileHeader);
  FsRtlTeardownPerStreamContexts(&Vcb->VolumeFileHeader);
  FsRtlNotifyUninitializeSync(&Vcb->NotifySync);
  ExDeleteResourceLite(&Vcb->DirNotifyNameLock);
  ExDeleteResourceLite(&Vcb->PosixRenameResource);
  ExDeleteResourceLite(&Vcb->Resource);

  IoDeleteDevice(volDeviceObject);
  DokanDeleteDcb(dcb);
  if (targetDeviceObject != NULL) {
    ObDereferenceObject(targetDeviceObject);
  }
}

// Caller must hold Vcb->Global->VcbListLock exclusively inside a critical
// region. Returns TRUE iff this call transitioned Vcb from VcbDismounted to
// VcbDeleted and unlinked it from VcbList (transferring sole deletion ownership
// to the caller). Otherwise, if OpenFileCount == 0 while Vpb->ReferenceCount is
// still non-zero or VPB teardown is not yet ready, claims the single-shot
// DismountWorkItem into *RetryWorkItem when requested.
static BOOLEAN DokanTryClaimVcbDeletionLocked(
    __in PDokanVCB Vcb,
    _Outptr_opt_result_maybenull_ PIO_WORKITEM *RetryWorkItem) {
  ASSERT(KeAreApcsDisabled());
  ASSERT(ExIsResourceAcquiredExclusiveLite(&Vcb->Global->VcbListLock));
  if (RetryWorkItem != NULL) {
    *RetryWorkItem = NULL;
  }
  if (ReadAcquire(&Vcb->Condition) != VcbDismounted) {
    return FALSE;
  }

  DokanVCBLockRW(Vcb);
  if (ReadAcquire(&Vcb->OpenFileCount) != 0) {
    DokanVCBUnlock(Vcb);
    return FALSE;
  }

  PVPB vpb = Vcb->Vpb;
  ULONG vpbRefs = 0;
  BOOLEAN vpbReady = TRUE;
  if (vpb != NULL) {
    BOOLEAN triggerSerialized =
        (BOOLEAN)(ReadAcquire8((CHAR const volatile *)&Vcb->Dcb
                                   ->MountTriggerSerialized) != FALSE);
    KIRQL vpbIrql;
    IoAcquireVpbSpinLock(&vpbIrql);
    if (vpb->DeviceObject == Vcb->DeviceObject) {
      if (FlagOn(vpb->Flags, VPB_MOUNTED)) {
        Vcb->VpbMountedObserved = TRUE;
        ClearFlag(vpb->Flags, VPB_MOUNTED);
      }
      // Re-assert unconditionally because IopMountInitializeVpb overwrites
      // Vpb->Flags when setting VPB_MOUNTED, clearing an earlier
      // VPB_REMOVE_PENDING even if VPB references are still nonzero.
      SetFlag(vpb->Flags, VPB_REMOVE_PENDING);
      vpbReady = (BOOLEAN)(Vcb->VpbMountedObserved || triggerSerialized);
      vpbRefs = vpb->ReferenceCount;
      if (vpbReady && vpbRefs == 0) {
        vpb->DeviceObject = NULL;
      }
    }
    IoReleaseVpbSpinLock(vpbIrql);
  }
  if (vpbReady && vpbRefs == 0) {
    InterlockedExchange(&Vcb->Condition, VcbDeleted);
    RemoveEntryList(&Vcb->VcbLinks);
    InitializeListHead(&Vcb->VcbLinks);
    DokanVCBUnlock(Vcb);
    return TRUE;
  }
  DokanVCBUnlock(Vcb);

  if (RetryWorkItem != NULL && Vcb->DismountWorkItem != NULL) {
    *RetryWorkItem = Vcb->DismountWorkItem;
    Vcb->DismountWorkItem = NULL;
  }
  return FALSE;
}

static IO_WORKITEM_ROUTINE_EX DokanDismountRetryWorkItem;
static VOID DokanDismountRetryWorkItem(_In_ PVOID IoObject,
                                       _In_opt_ PVOID Context,
                                       _In_ PIO_WORKITEM IoWorkItem) {
  UNREFERENCED_PARAMETER(IoObject);
  PDEVICE_OBJECT volDeviceObject = (PDEVICE_OBJECT)Context;
  IoFreeWorkItem(IoWorkItem);
  if (volDeviceObject == NULL) {
    ASSERT(FALSE);
    return;
  }
  PDOKAN_GLOBAL dokanGlobal =
      ((PDokanVCB)volDeviceObject->DeviceExtension)->Global;
  FsRtlEnterFileSystem();
  DokanCheckForDismount((PDokanVCB)volDeviceObject->DeviceExtension);
  FsRtlExitFileSystem();
  ObDereferenceObject(volDeviceObject);
  DokanReleaseWorkItemRef(dokanGlobal);
}

BOOLEAN DokanCheckForDismount(__in PDokanVCB Vcb) {
  // Lock-free fast path avoids acquiring VcbListLock under Fcb->MainResource
  // if CcPurgeCacheSection triggers a recursive IRP_MJ_CLOSE during
  // VcbDismountInProgress.
  if (ReadAcquire(&Vcb->Condition) != VcbDismounted) {
    return FALSE;
  }

  PDOKAN_GLOBAL dokanGlobal = Vcb->Global;
  PIO_WORKITEM retryWorkItem = NULL;
  PDEVICE_OBJECT volDeviceObject = NULL;

  KeEnterCriticalRegion();
  ExAcquireResourceExclusiveLite(&dokanGlobal->VcbListLock, TRUE);
  BOOLEAN deleteVcb = DokanTryClaimVcbDeletionLocked(Vcb, &retryWorkItem);
  if (!deleteVcb && retryWorkItem != NULL) {
    volDeviceObject = Vcb->DeviceObject;
    ObReferenceObject(volDeviceObject);
    DokanAcquireWorkItemRef(dokanGlobal);
  }
  ExReleaseResourceLite(&dokanGlobal->VcbListLock);
  KeLeaveCriticalRegion();

  if (deleteVcb) {
    DokanDeleteVcb(Vcb);
    return TRUE;
  }
  if (retryWorkItem != NULL) {
    IoQueueWorkItemEx(retryWorkItem, DokanDismountRetryWorkItem,
                      DelayedWorkQueue, volDeviceObject);
  }
  return FALSE;
}

VOID DokanReleaseVcbOpenRef(__in PDokanVCB Vcb) {
  if (Vcb == NULL) {
    return;
  }
  for (;;) {
    LONG cur = ReadAcquire(&Vcb->OpenFileCount);
    ASSERT(cur > 0);
    if (cur <= 0) {
      return;
    }
    if (cur > 1) {
      if (InterlockedCompareExchange(&Vcb->OpenFileCount, cur - 1, cur) ==
          cur) {
        return;
      }
      continue;
    }
    PDEVICE_OBJECT volDeviceObject = Vcb->DeviceObject;
    ObReferenceObject(volDeviceObject);
    if (InterlockedCompareExchange(&Vcb->OpenFileCount, 0, 1) == 1) {
      DokanCheckForDismount(Vcb);
      ObDereferenceObject(volDeviceObject);
      return;
    }
    ObDereferenceObject(volDeviceObject);
  }
}

#define DOKAN_SCAN_VCB_BATCH_SIZE 16

VOID DokanScanForDismountedVcb(__in_opt PDOKAN_GLOBAL DokanGlobal) {
  if (DokanGlobal == NULL) {
    return;
  }
  for (;;) {
    PDokanVCB batch[DOKAN_SCAN_VCB_BATCH_SIZE];
    ULONG count = 0;

    KeEnterCriticalRegion();
    ExAcquireResourceExclusiveLite(&DokanGlobal->VcbListLock, TRUE);
    for (PLIST_ENTRY entry = DokanGlobal->VcbList.Flink, next = entry->Flink;
         entry != &DokanGlobal->VcbList && count < DOKAN_SCAN_VCB_BATCH_SIZE;
         entry = next, next = entry->Flink) {
      PDokanVCB vcb = CONTAINING_RECORD(entry, DokanVCB, VcbLinks);
      if (DokanTryClaimVcbDeletionLocked(vcb, /*RetryWorkItem=*/NULL)) {
        batch[count++] = vcb;
      }
    }
    ExReleaseResourceLite(&DokanGlobal->VcbListLock);
    KeLeaveCriticalRegion();

    for (ULONG i = 0; i < count; ++i) {
      DokanDeleteVcb(batch[i]);
    }
    if (count < DOKAN_SCAN_VCB_BATCH_SIZE) {
      break;
    }
  }
}

// Caller must hold DokanGlobal->MountPointListLock exclusively at
// PASSIVE_LEVEL inside a critical region (RtlEqualUnicodeString requires
// PASSIVE_LEVEL). A non-empty MountPoint matches together with SessionId; a
// NULL or empty MountPoint matches by DeviceName and ignores SessionId.
// clang-format off
_Ret_maybenull_
_When_(return != NULL && ExclusiveLock,
       _Acquires_exclusive_lock_(return->Resource))
_When_(return != NULL && !ExclusiveLock,
       _Acquires_shared_lock_(return->Resource))
static PMOUNT_ENTRY FindMountEntryLocked(
    __in PDOKAN_GLOBAL DokanGlobal,
    __in_opt const UNICODE_STRING *MountPoint,
    __in ULONG SessionId,
    __in_opt const UNICODE_STRING *DeviceName,
    __in BOOLEAN ExclusiveLock) {
  // clang-format on
  PMOUNT_ENTRY mountEntry = NULL;
  PLIST_ENTRY listEntry;
  PMOUNT_ENTRY mountEntryLookup = NULL;
  PDOKAN_CONTROL dokanControlLookup = NULL;
  BOOLEAN useMountPoint =
      (BOOLEAN)(MountPoint != NULL && MountPoint->Length > 0);
  BOOLEAN isSessionIdMatch = FALSE;
  DOKAN_INIT_LOGGER(logger, DokanGlobal->DeviceObject->DriverObject, 0);

  ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
  ASSERT(KeAreApcsDisabled());
  ASSERT(ExIsResourceAcquiredExclusiveLite(&DokanGlobal->MountPointListLock));

  const UNICODE_STRING *lookupKey = useMountPoint ? MountPoint : DeviceName;
  if (lookupKey == NULL || !IsValidLookupUnicodeString(lookupKey)) {
    return NULL;
  }

  DokanLogInfo(&logger, L"Finding mount entry; mount point = %wZ.",
               DokanSafeLogUnicodeString(MountPoint));

  for (listEntry = DokanGlobal->MountPointList.Flink;
       listEntry != &DokanGlobal->MountPointList;
       listEntry = listEntry->Flink) {
    mountEntryLookup = CONTAINING_RECORD(listEntry, MOUNT_ENTRY, ListEntry);
    ExAcquireResourceSharedLite(&mountEntryLookup->Resource, TRUE);
    dokanControlLookup = &mountEntryLookup->MountControl;
    if (useMountPoint) {
      isSessionIdMatch =
          (SessionId == DOKAN_GLOBAL_SESSION_ID) ||
          (dokanControlLookup->SessionId == DOKAN_GLOBAL_SESSION_ID) ||
          (SessionId == dokanControlLookup->SessionId);
      if (isSessionIdMatch &&
          RtlEqualUnicodeString(lookupKey, &dokanControlLookup->MountPoint,
                                /*CaseInSensitive=*/FALSE)) {
        DokanLogInfo(&logger, L"Found entry with matching mount point.");
        mountEntry = mountEntryLookup;
        break;
      }
      DokanLogInfo(&logger,
                   L"Skipping entry with non-matching mount point: %wZ",
                   DokanSafeLogUnicodeString(&dokanControlLookup->MountPoint));
    } else if (RtlEqualUnicodeString(lookupKey, &dokanControlLookup->DeviceName,
                                     /*CaseInSensitive=*/FALSE)) {
      DokanLogInfo(&logger, L"Found entry with matching device name: %wZ",
                   DokanSafeLogUnicodeString(&dokanControlLookup->DeviceName));
      mountEntry = mountEntryLookup;
      break;
    }
    ExReleaseResourceLite(&mountEntryLookup->Resource);
  }

  if (mountEntry) {
    if (ExclusiveLock) {
      // Convert owned Shared lock to Exclusive while MountPointListLock
      // remains held so the entry cannot be removed concurrently.
      ExReleaseResourceLite(&mountEntry->Resource);
      ExAcquireResourceExclusiveLite(&mountEntry->Resource, TRUE);
    }
    DokanLogInfo(
        &logger, L"Mount entry found: %wZ -> %wZ",
        DokanSafeLogUnicodeString(&mountEntry->MountControl.MountPoint),
        DokanSafeLogUnicodeString(&mountEntry->MountControl.DeviceName));
  } else {
    DokanLogInfo(&logger, L"No mount entry found.");
  }

  return mountEntry;
}

VOID DokanRemoveMountEntryByDeviceName(
    __in PDOKAN_GLOBAL DokanGlobal,
    __in_opt const UNICODE_STRING *DiskDeviceName) {
  if (!IsValidLookupUnicodeString(DiskDeviceName)) {
    return;
  }

  KeEnterCriticalRegion();
  ExAcquireResourceExclusiveLite(&DokanGlobal->MountPointListLock, TRUE);

  // Refetch under MountPointListLock so removal and deletion observe the
  // canonical MountPointListLock -> MOUNT_ENTRY.Resource lock order without
  // racing a concurrent FindMountEntry caller.
  PMOUNT_ENTRY mountEntry = FindMountEntryLocked(
      DokanGlobal, NULL, DOKAN_GLOBAL_SESSION_ID, DiskDeviceName,
      /*ExclusiveLock=*/TRUE);
  if (mountEntry == NULL) {
    // Already removed
    ExReleaseResourceLite(&DokanGlobal->MountPointListLock);
    KeLeaveCriticalRegion();
    return;
  }
  RemoveEntryList(&mountEntry->ListEntry);
  InitializeListHead(&mountEntry->ListEntry);
  ExReleaseResourceLite(&mountEntry->Resource);
  ExDeleteResourceLite(&mountEntry->Resource);
  DokanFreeControlStrings(&mountEntry->MountControl);
  DokanFree(mountEntry);

  ExReleaseResourceLite(&DokanGlobal->MountPointListLock);
  KeLeaveCriticalRegion();
}

_Ret_maybenull_ PDEVICE_OBJECT DokanTryReferenceVcbDevice(__in PDokanDCB Dcb) {
  UCHAR lockTag = 0;
  if (!NT_SUCCESS(IoAcquireRemoveLock(&Dcb->RemoveLock, &lockTag))) {
    return NULL;
  }
  PDEVICE_OBJECT volDeviceObject = NULL;
  PDokanVCB vcb =
      (PDokanVCB)ReadPointerAcquire((PVOID const volatile *)&Dcb->Vcb);
  if (vcb != NULL && vcb->DeviceObject != NULL) {
    volDeviceObject = vcb->DeviceObject;
    ObReferenceObject(volDeviceObject);
  }
  IoReleaseRemoveLock(&Dcb->RemoveLock, &lockTag);
  return volDeviceObject;
}

BOOLEAN IsMounted(__in PDEVICE_OBJECT DeviceObject) {
  if (DeviceObject == NULL || DeviceObject->DeviceExtension == NULL) {
    return FALSE;
  }

  FSD_IDENTIFIER_TYPE type = GetIdentifierType(DeviceObject->DeviceExtension);
  if (type == DCB) {
    PDokanDCB dcb = DeviceObject->DeviceExtension;
    if (ReadAcquire(&dcb->Condition) != DcbActive) {
      return FALSE;
    }
    UCHAR lockTag = 0;
    if (!NT_SUCCESS(IoAcquireRemoveLock(&dcb->RemoveLock, &lockTag))) {
      return FALSE;
    }
    PDokanVCB vcb =
        (PDokanVCB)ReadPointerAcquire((PVOID const volatile *)&dcb->Vcb);
    BOOLEAN mounted = (BOOLEAN)(vcb != NULL && GetIdentifierType(vcb) == VCB &&
                                ReadAcquire(&vcb->Condition) == VcbGood);
    IoReleaseRemoveLock(&dcb->RemoveLock, &lockTag);
    return mounted;
  }

  if (type == VCB) {
    PDokanVCB vcb = DeviceObject->DeviceExtension;
    return (BOOLEAN)(ReadAcquire(&vcb->Condition) == VcbGood);
  }
  return FALSE;
}

BOOLEAN IsDeletePending(__in PDEVICE_OBJECT DeviceObject) {
  if (DeviceObject == NULL || DeviceObject->DeviceExtension == NULL) {
    return TRUE;
  }

  FSD_IDENTIFIER_TYPE type = GetIdentifierType(DeviceObject->DeviceExtension);
  if (type == DCB) {
    PDokanDCB dcb = DeviceObject->DeviceExtension;
    return (BOOLEAN)(ReadAcquire(&dcb->Condition) >= DcbDeletePending);
  }
  if (type == VCB) {
    PDokanVCB vcb = DeviceObject->DeviceExtension;
    return (BOOLEAN)(ReadAcquire(&vcb->Condition) >= VcbDismounted);
  }
#if DOKAN_ENABLE_OPTIONAL_FSCTLS
  if (type == DGL) {
    PDOKAN_GLOBAL dokanGlobal = DeviceObject->DeviceExtension;
    return (BOOLEAN)(ReadAcquire(&dokanGlobal->UnloadState) != DglUnloadNone);
  }
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS
  return FALSE;
}

BOOLEAN IsUnmountPending(__in PDEVICE_OBJECT DeviceObject) {
  if (DeviceObject == NULL || DeviceObject->DeviceExtension == NULL) {
    return FALSE;
  }

  FSD_IDENTIFIER_TYPE type = GetIdentifierType(DeviceObject->DeviceExtension);
  if (type == DCB) {
    PDokanDCB dcb = DeviceObject->DeviceExtension;
    return (BOOLEAN)(ReadAcquire(&dcb->Condition) >= DcbDismounting);
  }
  if (type == VCB) {
    return IsUnmountPendingVcb(DeviceObject->DeviceExtension);
  }
  return IsDeletePending(DeviceObject);
}

BOOLEAN IsUnmountPendingVcb(__in PDokanVCB vcb) {
  if (vcb == NULL || GetIdentifierType(vcb) != VCB) {
    return FALSE;
  }
  return (BOOLEAN)(ReadAcquire(&vcb->Condition) >= VcbDismountInProgress);
}

// clang-format off
_Ret_maybenull_
_When_(return != NULL && ExclusiveLock,
       _Acquires_exclusive_lock_(return->Resource))
_When_(return != NULL && !ExclusiveLock,
       _Acquires_shared_lock_(return->Resource))
PMOUNT_ENTRY FindMountEntry(__in PDOKAN_GLOBAL DokanGlobal,
                            __in const DOKAN_CONTROL *DokanControl,
                            __in BOOLEAN ExclusiveLock) {
  // clang-format on
  ASSERT(KeAreApcsDisabled());
  ExAcquireResourceExclusiveLite(&DokanGlobal->MountPointListLock, TRUE);
  PMOUNT_ENTRY mountEntry = FindMountEntryLocked(
      DokanGlobal, &DokanControl->MountPoint, DokanControl->SessionId,
      &DokanControl->DeviceName, ExclusiveLock);
  ExReleaseResourceLite(&DokanGlobal->MountPointListLock);
  return mountEntry;
}

// clang-format off
_Ret_maybenull_
_When_(return != NULL && ExclusiveLock,
       _Acquires_exclusive_lock_(return->Resource))
_When_(return != NULL && !ExclusiveLock,
       _Acquires_shared_lock_(return->Resource))
PMOUNT_ENTRY FindMountEntryByMountPoint(
    __in PDOKAN_GLOBAL DokanGlobal,
    __in_opt const UNICODE_STRING *MountPoint,
    __in ULONG SessionId,
    __in BOOLEAN ExclusiveLock) {
  // clang-format on
  ASSERT(KeAreApcsDisabled());
  if (!IsValidLookupUnicodeString(MountPoint)) {
    return NULL;
  }
  ExAcquireResourceExclusiveLite(&DokanGlobal->MountPointListLock, TRUE);
  PMOUNT_ENTRY mountEntry = FindMountEntryLocked(
      DokanGlobal, MountPoint, SessionId, NULL, ExclusiveLock);
  ExReleaseResourceLite(&DokanGlobal->MountPointListLock);
  return mountEntry;
}

// clang-format off
_Ret_maybenull_
_When_(return != NULL && ExclusiveLock,
       _Acquires_exclusive_lock_(return->Resource))
_When_(return != NULL && !ExclusiveLock,
       _Acquires_shared_lock_(return->Resource))
PMOUNT_ENTRY FindMountEntryByName(__in PDOKAN_GLOBAL DokanGlobal,
                                  __in_opt const UNICODE_STRING *DiskDeviceName,
                                  __in BOOLEAN ExclusiveLock) {
  // clang-format on
  ASSERT(KeAreApcsDisabled());
  if (!IsValidLookupUnicodeString(DiskDeviceName)) {
    return NULL;
  }
  ExAcquireResourceExclusiveLite(&DokanGlobal->MountPointListLock, TRUE);
  PMOUNT_ENTRY mountEntry =
      FindMountEntryLocked(DokanGlobal, NULL, DOKAN_GLOBAL_SESSION_ID,
                           DiskDeviceName, ExclusiveLock);
  ExReleaseResourceLite(&DokanGlobal->MountPointListLock);
  return mountEntry;
}

#if DOKAN_ENABLE_OPTIONAL_FSCTLS
// Three USHORT-bounded UNICODE_STRING slices plus NUL terminators and 8-byte
// alignment cannot overflow a ULONG entry stride.
_Static_assert(sizeof(EVENT_MOUNT_POINT_INFO) <=
                   MAXULONG - 3u * ((ULONG)MAXUSHORT + (ULONG)sizeof(WCHAR)) -
                       7u,
               "EVENT_MOUNT_POINT_INFO stride could overflow ULONG");

static ULONG AppendMountPointSlice(__inout PULONG Cursor, __in ULONG Bytes) {
  if (Bytes == 0) {
    return 0;
  }
  ULONG offset = *Cursor;
  *Cursor += Bytes + (ULONG)sizeof(WCHAR);
  return offset;
}

static BOOLEAN AppendMountPointEntry(__in PIRP Irp,
                                     __in const DOKAN_CONTROL *Control,
                                     __inout PEVENT_MOUNT_POINT_INFO *PrevEntry,
                                     __inout PULONG PrevStride) {
  ULONG mpBytes =
      (Control->MountPoint.Buffer != NULL) ? Control->MountPoint.Length : 0u;
  ULONG uncBytes =
      (Control->UNCName.Buffer != NULL) ? Control->UNCName.Length : 0u;
  ULONG devBytes =
      (Control->DeviceName.Buffer != NULL) ? Control->DeviceName.Length : 0u;

  ULONG cursor = sizeof(EVENT_MOUNT_POINT_INFO);
  ULONG mpOffset = AppendMountPointSlice(&cursor, mpBytes);
  ULONG uncOffset = AppendMountPointSlice(&cursor, uncBytes);
  ULONG devOffset = AppendMountPointSlice(&cursor, devBytes);
  ULONG stride = (cursor + 7u) & ~7u;

  ULONG_PTR entryOffset = Irp->IoStatus.Information;
  if (!ExtendOutputBufferBySize(Irp, stride,
                                /*UpdateInformationOnFailure=*/FALSE)) {
    return FALSE;
  }

  if (*PrevEntry != NULL) {
    (*PrevEntry)->NextEntryOffset = *PrevStride;
  }
  PUCHAR entryBase = (PUCHAR)Irp->AssociatedIrp.SystemBuffer + entryOffset;
  PEVENT_MOUNT_POINT_INFO entry = (PEVENT_MOUNT_POINT_INFO)entryBase;
  entry->StructSize = sizeof(EVENT_MOUNT_POINT_INFO);
  entry->NextEntryOffset = 0;
  entry->Type = (Control->Type == FILE_DEVICE_NETWORK_FILE_SYSTEM)
                    ? DOKAN_NETWORK_FILE_SYSTEM
                    : DOKAN_DISK_FILE_SYSTEM;
  entry->SessionId = Control->SessionId;
  entry->MountOptions = Control->MountOptions;
  entry->MountPointOffset = mpOffset;
  entry->MountPointLength = mpBytes;
  entry->UNCNameOffset = uncOffset;
  entry->UNCNameLength = uncBytes;
  entry->DeviceNameOffset = devOffset;
  entry->DeviceNameLength = devBytes;
  if (mpBytes > 0) {
    RtlCopyMemory(entryBase + mpOffset, Control->MountPoint.Buffer, mpBytes);
  }
  if (uncBytes > 0) {
    RtlCopyMemory(entryBase + uncOffset, Control->UNCName.Buffer, uncBytes);
  }
  if (devBytes > 0) {
    RtlCopyMemory(entryBase + devOffset, Control->DeviceName.Buffer, devBytes);
  }
  *PrevEntry = entry;
  *PrevStride = stride;
  return TRUE;
}

NTSTATUS
DokanGetMountPointList(__in PREQUEST_CONTEXT RequestContext) {
  NTSTATUS status = STATUS_SUCCESS;
  PLIST_ENTRY listEntry;
  PMOUNT_ENTRY mountEntry;
  PEVENT_MOUNT_POINT_INFO prevEntry = NULL;
  ULONG prevStride = 0;

  BOOLEAN isAdmin = FALSE;
  status = DokanAuthorizeMountPointListCaller(RequestContext, &isAdmin);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  ULONG sessionId = GetCurrentSessionId(RequestContext);

  DokanScanForDismountedVcb(RequestContext->DokanGlobal);

  KeEnterCriticalRegion();
  ExAcquireResourceExclusiveLite(
      &RequestContext->DokanGlobal->MountPointListLock, TRUE);

  for (listEntry = RequestContext->DokanGlobal->MountPointList.Flink;
       listEntry != &RequestContext->DokanGlobal->MountPointList;
       listEntry = listEntry->Flink) {
    mountEntry = CONTAINING_RECORD(listEntry, MOUNT_ENTRY, ListEntry);
    ExAcquireResourceSharedLite(&mountEntry->Resource, TRUE);

    // For non-admins, skip drives that are not in same session as requestor.
    // If GetCurrentSessionId failed (DOKAN_GLOBAL_SESSION_ID), this fails
    // closed by skipping all per-session mounts and returning only global ones.
    if (!isAdmin &&
        mountEntry->MountControl.SessionId != DOKAN_GLOBAL_SESSION_ID &&
        mountEntry->MountControl.SessionId != sessionId) {
      ExReleaseResourceLite(&mountEntry->Resource);
      continue;
    }

    BOOLEAN appended =
        AppendMountPointEntry(RequestContext->Irp, &mountEntry->MountControl,
                              &prevEntry, &prevStride);
    ExReleaseResourceLite(&mountEntry->Resource);
    if (!appended) {
      status = STATUS_BUFFER_OVERFLOW;
      break;
    }
  }

  ExReleaseResourceLite(&RequestContext->DokanGlobal->MountPointListLock);
  KeLeaveCriticalRegion();

  return status;
}
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS

NTSTATUS
DokanCreateGlobalDiskDevice(__in PDRIVER_OBJECT DriverObject,
                            __out PDOKAN_GLOBAL *DokanGlobal) {

  NTSTATUS status;
  UNICODE_STRING deviceName;
  UNICODE_STRING symbolicLinkName;
  UNICODE_STRING fsDiskDeviceName;
  UNICODE_STRING fsCdDeviceName;
  PDEVICE_OBJECT deviceObject;
  PDEVICE_OBJECT fsDiskDeviceObject;
  PDEVICE_OBJECT fsCdDeviceObject;
  PDOKAN_GLOBAL dokanGlobal;

  *DokanGlobal = NULL;

  RtlInitUnicodeString(&deviceName, DOKAN_GLOBAL_DEVICE_NAME);
  RtlInitUnicodeString(&symbolicLinkName, DOKAN_GLOBAL_SYMBOLIC_LINK_NAME);
  RtlInitUnicodeString(&fsDiskDeviceName, DOKAN_GLOBAL_FS_DISK_DEVICE_NAME);
  RtlInitUnicodeString(&fsCdDeviceName, DOKAN_GLOBAL_FS_CD_DEVICE_NAME);

  // Set FILE_DEVICE_SECURE_OPEN on the three global control devices so the I/O
  // Manager applies the device security descriptor to trailing-name and
  // relative opens as well as bare opens. Per-mount disk and network volume
  // devices keep this flag gated on an explicit VolumeSecurityDescriptor.
  status =
      DokanCreateSecureDevice(DriverObject,             // DriverObject
                              sizeof(DOKAN_GLOBAL),     // DeviceExtensionSize
                              &deviceName,              // DeviceName
                              FILE_DEVICE_UNKNOWN,      // DeviceType
                              FILE_DEVICE_SECURE_OPEN,  // DeviceCharacteristics
                              &sddl,                    // Default SDDL String
                              &deviceObject);           // DeviceObject

  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_("DokanCreateSecureDevice returned 0x%x %s", status,
               DokanGetNTSTATUSStr(status));
    return status;
  }
  DOKAN_LOG_("\"%wZ\" created", &deviceName);

  // Create supported file system device types; registered after DriverEntry
  // completes all fallible initialization.

  status =
      DokanCreateSecureDevice(DriverObject,       // DriverObject
                              0,                  // DeviceExtensionSize
                              &fsDiskDeviceName,  // DeviceName
                              FILE_DEVICE_DISK_FILE_SYSTEM,  // DeviceType
                              FILE_DEVICE_SECURE_OPEN,  // DeviceCharacteristics
                              &sddl,                    // Default SDDL String
                              &fsDiskDeviceObject);     // DeviceObject

  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_("DokanCreateSecureDevice Disk FileSystem failed: 0x%x %s",
               status, DokanGetNTSTATUSStr(status));
    IoDeleteDevice(deviceObject);
    return status;
  }
  DOKAN_LOG_("DokanDiskFileSystemDevice: \"%wZ\" created", &fsDiskDeviceName);

  status =
      DokanCreateSecureDevice(DriverObject,     // DriverObject
                              0,                // DeviceExtensionSize
                              &fsCdDeviceName,  // DeviceName
                              FILE_DEVICE_CD_ROM_FILE_SYSTEM,  // DeviceType
                              FILE_DEVICE_SECURE_OPEN,  // DeviceCharacteristics
                              &sddl,                    // Default SDDL String
                              &fsCdDeviceObject);       // DeviceObject

  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_("DokanCreateSecureDevice Cd FileSystem failed: 0x%x %s", status,
               DokanGetNTSTATUSStr(status));
    IoDeleteDevice(fsDiskDeviceObject);
    IoDeleteDevice(deviceObject);
    return status;
  }
  DOKAN_LOG_("DokanCdFileSystemDevice: \"%wZ\" created", &fsCdDeviceName);

  status = IoCreateSymbolicLink(&symbolicLinkName, &deviceName);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_("IoCreateSymbolicLink returned 0x%x %s", status,
              DokanGetNTSTATUSStr(status));
    IoDeleteDevice(fsDiskDeviceObject);
    IoDeleteDevice(fsCdDeviceObject);
    IoDeleteDevice(deviceObject);
    return status;
  }
  DOKAN_LOG_("SymbolicLink: \"%wZ\" -> \"%wZ\" created", &deviceName,
            &symbolicLinkName);

  dokanGlobal = deviceObject->DeviceExtension;
  dokanGlobal->DeviceObject = deviceObject;
  dokanGlobal->FsDiskDeviceObject = fsDiskDeviceObject;
  dokanGlobal->FsCdDeviceObject = fsCdDeviceObject;
  dokanGlobal->MountId = 0;
  dokanGlobal->DriverVersion = DOKAN_DRIVER_VERSION;
  dokanGlobal->FsRegistered = FALSE;

  InitializeListHead(&dokanGlobal->MountPointList);
  InitializeListHead(&dokanGlobal->VcbList);
#if DOKAN_ENABLE_OPTIONAL_FSCTLS
  ExInitializeFastMutex(&dokanGlobal->SessionMountPointLock);
  InitializeListHead(&dokanGlobal->SessionMountPointList);
  dokanGlobal->SessionMountPointCount = 0;
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS
  status = ExInitializeResourceLite(&dokanGlobal->Resource);
  BOOLEAN resourceInit = NT_SUCCESS(status);
  BOOLEAN vcbListLockInit = FALSE;
  BOOLEAN mountPointLockInit = FALSE;
  BOOLEAN mountManagerLockInit = FALSE;
  if (resourceInit) {
    status = ExInitializeResourceLite(&dokanGlobal->VcbListLock);
    vcbListLockInit = NT_SUCCESS(status);
  }
  if (vcbListLockInit) {
    status = ExInitializeResourceLite(&dokanGlobal->MountPointListLock);
    mountPointLockInit = NT_SUCCESS(status);
  }
  if (mountPointLockInit) {
    status = ExInitializeResourceLite(&dokanGlobal->MountManagerLock);
    mountManagerLockInit = NT_SUCCESS(status);
  }
  if (!mountManagerLockInit) {
    DOKAN_LOG_("ExInitializeResourceLite failed: 0x%x %s", status,
               DokanGetNTSTATUSStr(status));
    if (mountPointLockInit) {
      ExDeleteResourceLite(&dokanGlobal->MountPointListLock);
    }
    if (vcbListLockInit) {
      ExDeleteResourceLite(&dokanGlobal->VcbListLock);
    }
    if (resourceInit) {
      ExDeleteResourceLite(&dokanGlobal->Resource);
    }
    IoDeleteSymbolicLink(&symbolicLinkName);
    IoDeleteDevice(fsDiskDeviceObject);
    IoDeleteDevice(fsCdDeviceObject);
    IoDeleteDevice(deviceObject);
    return status;
  }

  dokanGlobal->Identifier.Type = DGL;
  dokanGlobal->Identifier.Size = sizeof(DOKAN_GLOBAL);
  //
  // Request direct I/O user-buffer access method.
  //
  SetFlag(fsDiskDeviceObject->Flags, DO_DIRECT_IO);
  SetFlag(fsCdDeviceObject->Flags, DO_DIRECT_IO);
  //
  // Inserted FS next-to-last position in the queue
  // during IoRegisterFileSystem.
  //
  SetFlag(fsDiskDeviceObject->Flags, DO_LOW_PRIORITY_FILESYSTEM);
  SetFlag(fsCdDeviceObject->Flags, DO_LOW_PRIORITY_FILESYSTEM);

  *DokanGlobal = dokanGlobal;
  return STATUS_SUCCESS;
}

VOID DokanRegisterGlobalFileSystems(__inout PDOKAN_GLOBAL DokanGlobal) {
  // Publish g_DokanGlobalDeviceObject before exposing the filesystem devices so
  // control-device handle tracking and DokanUnload can always locate it. Called
  // only after DriverEntry completes all fallible initialization.
  WritePointerRelease((PVOID volatile *)&g_DokanGlobalDeviceObject,
                      DokanGlobal->DeviceObject);

  ClearFlag(DokanGlobal->FsDiskDeviceObject->Flags, DO_DEVICE_INITIALIZING);
  ClearFlag(DokanGlobal->FsCdDeviceObject->Flags, DO_DEVICE_INITIALIZING);

  IoRegisterFileSystem(DokanGlobal->FsDiskDeviceObject);
  IoRegisterFileSystem(DokanGlobal->FsCdDeviceObject);
  DokanGlobal->FsRegistered = TRUE;
}

typedef struct _DOKAN_MOUNT_POINT_SYS_CONTEXT {
  PDokanDCB Dcb;
  PUNICODE_STRING MountPoint;
  NTSTATUS Status;
  BOOLEAN Ran;
} DOKAN_MOUNT_POINT_SYS_CONTEXT, *PDOKAN_MOUNT_POINT_SYS_CONTEXT;

KSTART_ROUTINE DokanCreateMountPointSysProc;
VOID DokanCreateMountPointSysProc(__in PVOID Context) {
  PDOKAN_MOUNT_POINT_SYS_CONTEXT ctx = Context;
  ctx->Ran = TRUE;

  if (IsUnmountPending(ctx->Dcb->DeviceObject)) {
    DOKAN_LOG("Device was in meantime deleted");
    ctx->Status = STATUS_DEVICE_REMOVED;
    return;
  }
  ctx->Status = IoCreateSymbolicLink(ctx->MountPoint, ctx->Dcb->DiskDeviceName);
  if (NT_SUCCESS(ctx->Status)) {
    WriteRelease8((CHAR volatile *)&ctx->Dcb->MountPointLinkCreated,
                  (CHAR)TRUE);
  } else {
    DOKAN_LOG_("IoCreateSymbolicLink for mount point \"%wZ\" failed: 0x%X %s",
               ctx->MountPoint, ctx->Status, DokanGetNTSTATUSStr(ctx->Status));
  }
}

// This function is deprecated and should not be used if MountManager & ResolveMountConflicts
// semantics are flagged on. The volume arrival notification should be
// sufficient and more correct in that case.
NTSTATUS DokanCreateMountPoint(__in PDokanDCB Dcb) {
  DOKAN_INIT_LOGGER(logger, Dcb->DriverObject, IRP_MJ_FILE_SYSTEM_CONTROL);
  PUNICODE_STRING mountPoint = NULL;
  NTSTATUS status = DokanCopyDcbMountPoint(Dcb, &mountPoint);
  if (!NT_SUCCESS(status)) {
    DokanLogError(&logger, status,
                  L"Failed to snapshot mount point for creation.");
    return status;
  }
  if (mountPoint == NULL) {
    DokanLogInfo(&logger, L"Mount point string is empty.");
    return STATUS_SUCCESS;
  }
  if (ReadAcquire8((CHAR const volatile *)&Dcb->UseMountManager) != FALSE) {
    status = DokanSendVolumeCreatePoint(Dcb->DriverObject, Dcb->DiskDeviceName,
                                        mountPoint);
  } else {
    DokanLogInfo(&logger, L"Not using Mount Manager.");
    DOKAN_MOUNT_POINT_SYS_CONTEXT ctx = {Dcb, mountPoint, STATUS_UNSUCCESSFUL,
                                         FALSE};
    if (Dcb->MountGlobally) {
      // Run DokanCreateMountPointSysProc synchronously in a system thread.
      // DokanStartSystemThread waits for the routine before failing if
      // ObReferenceObjectByHandle fails, so prefer ctx.Status once it ran.
      NTSTATUS runStatus = RunAsSystem(DokanCreateMountPointSysProc, &ctx);
      status = ctx.Ran ? ctx.Status : runStatus;
    } else {
      DokanCreateMountPointSysProc(&ctx);
      status = ctx.Status;
    }
  }
  DokanFreeUnicodeString(mountPoint);
  return status;
}

KSTART_ROUTINE DokanDeleteMountPointSysProc;
VOID DokanDeleteMountPointSysProc(__in PVOID Context) {
  PDOKAN_MOUNT_POINT_SYS_CONTEXT ctx = Context;
  BOOLEAN deleted = FALSE;
  DeleteVerifiedSymbolicLink(ctx->MountPoint, ctx->Dcb->DiskDeviceName,
                             &deleted);
  if (deleted) {
    return;
  }
#if DOKAN_ENABLE_OPTIONAL_FSCTLS
  DokanRecordSessionMountPoint(ctx->Dcb->Global, ctx->Dcb->SessionId,
                               &ctx->Dcb->AuthContext, ctx->MountPoint,
                               ctx->Dcb->DiskDeviceName);
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS
}

#define DOKAN_DRIVE_LETTER_SNAPSHOT_CHARS 16u
#define DOKAN_PERSISTENT_LINK_SNAPSHOT_CHARS 64u
// Replacing "\??\" (4 WCHARs) with "\GLOBAL??\" (10 WCHARs) adds 6 WCHARs.
#define DOKAN_GLOBAL_PERSISTENT_LINK_STACK_CHARS 70u
#define DOKAN_SYMLINK_DELETE_MAX_ATTEMPTS 4u
// Relative 10 ms delay in 100-ns units between transient resource retries.
#define DOKAN_SYMLINK_DELETE_RETRY_DELAY_100NS (-10LL * 1000LL * 10LL)

// Direct global DOS devices object directory prefix (distinct from
// DOKAN_GLOBAL_DOS_DEVICES_PREFIX, which traverses \DosDevices\Global).
#define DOKAN_GLOBAL_OBJMGR_PREFIX L"\\GLOBAL??\\"
#define DOKAN_GLOBAL_OBJMGR_PREFIX_BYTES \
  (sizeof(DOKAN_GLOBAL_OBJMGR_PREFIX) - sizeof(WCHAR))

static const UNICODE_STRING kGlobalDosDevicesPrefix =
    RTL_CONSTANT_STRING(DOKAN_GLOBAL_OBJMGR_PREFIX);

_Static_assert(DOKAN_CORE_DOS_DEVICES_PREFIX_CHARS + 2u + 1u <=
                   DOKAN_DRIVE_LETTER_SNAPSHOT_CHARS,
               "DriveLetterBuf must hold \\DosDevices\\X: plus NUL");
_Static_assert(DOKAN_GLOBAL_OBJMGR_PREFIX_BYTES / sizeof(WCHAR) + 2u + 1u <=
                   DOKAN_DRIVE_LETTER_SNAPSHOT_CHARS,
               "Global drive-letter buffer must hold \\GLOBAL??\\X: plus NUL");
_Static_assert(sizeof(L"\\??\\Volume{00000000-0000-0000-0000-000000000000}") /
                       sizeof(WCHAR) <=
                   DOKAN_PERSISTENT_LINK_SNAPSHOT_CHARS,
               "PersistentLinkBuf must hold \\??\\Volume{GUID} plus NUL");
_Static_assert(DOKAN_PERSISTENT_LINK_SNAPSHOT_CHARS -
                       (sizeof(L"\\??\\") / sizeof(WCHAR) - 1u) +
                       (DOKAN_GLOBAL_OBJMGR_PREFIX_BYTES / sizeof(WCHAR)) ==
                   DOKAN_GLOBAL_PERSISTENT_LINK_STACK_CHARS,
               "Global persistent-link buffer must fit any inline snapshot");

typedef struct _MOUNT_POINT_DELETE_SNAPSHOT {
  BOOLEAN HasDriveLetter;
  BOOLEAN HasPersistentLink;
  BOOLEAN HasInlinePersistentLink;
  BOOLEAN ReparsePointCreated;
  BOOLEAN MountPointLinkCreated;
  UNICODE_STRING DriveLetter;
  UNICODE_STRING PersistentLink;
  PUNICODE_STRING ReparseMountPoint;
  PUNICODE_STRING ReparseTarget;
  // Keep inline buffers compact (160 B total) because DokanEventRelease can run
  // on DokanEventStart and DokanDispatchCleanup stacks.
  WCHAR DriveLetterBuf[DOKAN_DRIVE_LETTER_SNAPSHOT_CHARS];
  WCHAR PersistentLinkBuf[DOKAN_PERSISTENT_LINK_SNAPSHOT_CHARS];
} MOUNT_POINT_DELETE_SNAPSHOT;

_Success_(return != FALSE) static BOOLEAN CopyUnicodeStringToInlineBuffer(
    _In_ const UNICODE_STRING *Src, _In_ USHORT CopyBytes,
    _Out_writes_z_(BufferChars) PWCHAR Buffer,
    _In_ _In_range_(1, DOKAN_PERSISTENT_LINK_SNAPSHOT_CHARS) USHORT BufferChars,
    _Out_ PUNICODE_STRING Dest) {
  RtlZeroMemory(Dest, sizeof(*Dest));
  Buffer[0] = L'\0';
  if (Src->Buffer == NULL || CopyBytes == 0 ||
      (CopyBytes % sizeof(WCHAR)) != 0 || CopyBytes > Src->Length ||
      Src->Length > Src->MaximumLength) {
    return FALSE;
  }
  const USHORT copyChars = (USHORT)(CopyBytes / sizeof(WCHAR));
  if (copyChars >= BufferChars) {
    return FALSE;
  }
  RtlCopyMemory(Buffer, Src->Buffer, (SIZE_T)copyChars * sizeof(WCHAR));
  Buffer[copyChars] = L'\0';
  Dest->Buffer = Buffer;
  Dest->Length = CopyBytes;
  Dest->MaximumLength = (USHORT)(CopyBytes + sizeof(WCHAR));
  return TRUE;
}

static VOID DeleteVerifiedSymbolicLinkWithRetry(
    _In_ PUNICODE_STRING MountPoint, _In_ PUNICODE_STRING ExpectedTarget,
    _In_ PDOKAN_LOGGER Logger) {
  BOOLEAN shouldRetry = FALSE;
  for (ULONG attempt = 0; attempt < DOKAN_SYMLINK_DELETE_MAX_ATTEMPTS;
       ++attempt) {
    shouldRetry = DeleteVerifiedSymbolicLink(MountPoint, ExpectedTarget, NULL);
    if (!shouldRetry || attempt + 1u >= DOKAN_SYMLINK_DELETE_MAX_ATTEMPTS) {
      break;
    }
    LARGE_INTEGER delay;
    delay.QuadPart = DOKAN_SYMLINK_DELETE_RETRY_DELAY_100NS;
    (VOID) KeDelayExecutionThread(KernelMode, /*Alertable=*/FALSE, &delay);
  }
  if (shouldRetry) {
    DokanLogError(Logger, STATUS_INSUFFICIENT_RESOURCES,
                  L"Failed to delete symbolic link \"%wZ\" after %lu attempts.",
                  MountPoint, (ULONG)DOKAN_SYMLINK_DELETE_MAX_ATTEMPTS);
  }
}

// Rewrites "\DosDevices\<X>:" to "\GLOBAL??\<X>:" on the stack and deletes it
// inline via same-handle target verification, bypassing the caller's per-logon
// DeviceMap without spawning a system thread.
static DECLSPEC_NOINLINE VOID DeleteVerifiedGlobalDriveLetter(
    _In_ const UNICODE_STRING *DriveLetter, _In_ PUNICODE_STRING ExpectedTarget,
    _In_ PDOKAN_LOGGER Logger) {
  const USHORT minBytes =
      (USHORT)((DOKAN_CORE_DOS_DEVICES_PREFIX_CHARS + 2u) * sizeof(WCHAR));
  if (!IsValidSymbolicLinkString(DriveLetter) ||
      DriveLetter->Length < minBytes || !IsMountPointDriveLetter(DriveLetter)) {
    return;
  }
  const WCHAR driveChar =
      DriveLetter->Buffer[DOKAN_CORE_DOS_DEVICES_PREFIX_CHARS];
  if (driveChar == L'\0' || driveChar == L'\\') {
    return;
  }

  const USHORT prefixBytes = (USHORT)DOKAN_GLOBAL_OBJMGR_PREFIX_BYTES;
  const USHORT prefixChars = (USHORT)(prefixBytes / sizeof(WCHAR));
  WCHAR globalBuf[DOKAN_DRIVE_LETTER_SNAPSHOT_CHARS];
  RtlZeroMemory(globalBuf, sizeof(globalBuf));
  RtlCopyMemory(globalBuf, DOKAN_GLOBAL_OBJMGR_PREFIX, prefixBytes);
  globalBuf[prefixChars] = driveChar;
  globalBuf[prefixChars + 1u] = L':';
  globalBuf[prefixChars + 2u] = L'\0';

  UNICODE_STRING globalLink;
  globalLink.Length = (USHORT)((prefixChars + 2u) * sizeof(WCHAR));
  globalLink.MaximumLength = (USHORT)(globalLink.Length + sizeof(WCHAR));
  globalLink.Buffer = globalBuf;
  DeleteVerifiedSymbolicLinkWithRetry(&globalLink, ExpectedTarget, Logger);
}

static VOID DeleteAndFreeGlobalPersistentLink(
    _In_opt_ PUNICODE_STRING GlobalLink, _In_ PUNICODE_STRING ExpectedTarget,
    _In_ PDOKAN_LOGGER Logger) {
  if (GlobalLink == NULL) {
    DokanLogError(Logger, STATUS_INSUFFICIENT_RESOURCES,
                  L"Failed to rewrite long persistent symbolic link for "
                  L"fallback deletion.");
    return;
  }
  DeleteVerifiedSymbolicLinkWithRetry(GlobalLink, ExpectedTarget, Logger);
  DokanFreeUnicodeString(GlobalLink);
}

// Rewrites "\??\Volume{...}" to "\GLOBAL??\Volume{...}" using stack storage for
// standard names (<= 63 WCHARs, covering 48-WCHAR volume GUID links) and falls
// back to pool allocation only for longer non-standard names.
static DECLSPEC_NOINLINE VOID DeleteVerifiedGlobalPersistentLink(
    _In_ const UNICODE_STRING *PersistentLink,
    _In_ PUNICODE_STRING ExpectedTarget, _In_ PDOKAN_LOGGER Logger) {
  if (!IsValidSymbolicLinkString(PersistentLink) ||
      PersistentLink->Length <= g_ObjectManagerPrefix.Length ||
      !StartsWithVolumeGuidPrefix(PersistentLink)) {
    return;
  }

  const USHORT prefixBytes = (USHORT)DOKAN_GLOBAL_OBJMGR_PREFIX_BYTES;
  const USHORT suffixBytes =
      (USHORT)(PersistentLink->Length - g_ObjectManagerPrefix.Length);
  WCHAR globalBuf[DOKAN_GLOBAL_PERSISTENT_LINK_STACK_CHARS];
  if (suffixBytes <= sizeof(globalBuf) - prefixBytes - sizeof(WCHAR)) {
    RtlZeroMemory(globalBuf, sizeof(globalBuf));
    RtlCopyMemory(globalBuf, DOKAN_GLOBAL_OBJMGR_PREFIX, prefixBytes);
    RtlCopyMemory(
        (PCHAR)globalBuf + prefixBytes,
        (const CHAR *)PersistentLink->Buffer + g_ObjectManagerPrefix.Length,
        suffixBytes);
    const USHORT totalBytes = (USHORT)(prefixBytes + suffixBytes);
    globalBuf[totalBytes / sizeof(WCHAR)] = L'\0';

    UNICODE_STRING globalLink;
    globalLink.Length = totalBytes;
    globalLink.MaximumLength = (USHORT)(totalBytes + sizeof(WCHAR));
    globalLink.Buffer = globalBuf;
    DeleteVerifiedSymbolicLinkWithRetry(&globalLink, ExpectedTarget, Logger);
    return;
  }

  PUNICODE_STRING heapGlobalLink =
      ChangePrefix(PersistentLink, &g_ObjectManagerPrefix, /*HasPrefix=*/TRUE,
                   &kGlobalDosDevicesPrefix);
  DeleteAndFreeGlobalPersistentLink(heapGlobalLink, ExpectedTarget, Logger);
}

static VOID DeleteDirectoryReparseMountPoint(
    __in_opt PREQUEST_CONTEXT RequestContext, __in PDokanDCB Dcb,
    __in_opt PUNICODE_STRING MountPoint,
    __in_opt PUNICODE_STRING PersistentSymbolicLink,
    __in PDOKAN_LOGGER Logger) {
  if (MountPoint == NULL || PersistentSymbolicLink == NULL) {
    DokanLogError(Logger, STATUS_INVALID_PARAMETER,
                  L"Missing pre-allocated mount point snapshot for directory "
                  L"reparse deletion.");
  } else {
    // Verify the directory still points to this Dokan volume before deleting.
    DeleteVerifiedDirectoryReparsePoint(Dcb->DeviceObject->DriverObject,
                                        RequestContext, MountPoint,
                                        PersistentSymbolicLink);
  }
  // Inform MountManager we are removing the reparse point.
  NotifyDirectoryMountPointDeleted(Dcb, MountPoint);
}

static DECLSPEC_NOINLINE VOID DeleteMountManagerPointsWithFallback(
    _In_ PDokanDCB Dcb, _In_ const MOUNT_POINT_DELETE_SNAPSHOT *Snapshot,
    _In_ PDOKAN_LOGGER Logger) {
  // Deleting by DeviceName alone makes Mount Manager forget the volume rather
  // than leaving a do-not-assign record (including when MountPoint is empty,
  // FSCTL_SET_REPARSE_POINT failed, or DcbDismounting raced
  // IOCTL_MOUNTDEV_LINK_CREATED before PersistentSymbolicLinkName was stored).
  NTSTATUS deleteStatus =
      DokanSendVolumeDeletePoints(NULL, Dcb->DiskDeviceName);
  if (NT_SUCCESS(deleteStatus)) {
    return;
  }

  DokanLogError(Logger, deleteStatus,
                L"DokanSendVolumeDeletePoints failed for \"%wZ\": 0x%08X; "
                L"falling back to verified symbolic-link deletion.",
                DokanSafeLogUnicodeString(Dcb->DiskDeviceName),
                (ULONG)deleteStatus);
  if (Dcb->DiskDeviceName == NULL) {
    return;
  }

  if (Snapshot->HasDriveLetter) {
    DeleteVerifiedGlobalDriveLetter(&Snapshot->DriveLetter, Dcb->DiskDeviceName,
                                    Logger);
  }
  if (Snapshot->HasInlinePersistentLink) {
    DeleteVerifiedGlobalPersistentLink(&Snapshot->PersistentLink,
                                       Dcb->DiskDeviceName, Logger);
    return;
  }
  if (Snapshot->ReparseTarget != NULL) {
    DeleteVerifiedGlobalPersistentLink(Snapshot->ReparseTarget,
                                       Dcb->DiskDeviceName, Logger);
    return;
  }
  if (!Snapshot->HasPersistentLink) {
    return;
  }

  // Non-standard >63-WCHAR PersistentSymbolicLinkName on a non-reparse mount:
  // rewrite under Dcb->Resource and perform symbolic-link deletion unlocked.
  PUNICODE_STRING heapGlobalLink = NULL;
  KeEnterCriticalRegion();
  ExAcquireResourceSharedLite(&Dcb->Resource, TRUE);
  if (Dcb->PersistentSymbolicLinkName != NULL &&
      StartsWithVolumeGuidPrefix(Dcb->PersistentSymbolicLinkName)) {
    heapGlobalLink =
        ChangePrefix(Dcb->PersistentSymbolicLinkName, &g_ObjectManagerPrefix,
                     /*HasPrefix=*/TRUE, &kGlobalDosDevicesPrefix);
  }
  ExReleaseResourceLite(&Dcb->Resource);
  KeLeaveCriticalRegion();
  DeleteAndFreeGlobalPersistentLink(heapGlobalLink, Dcb->DiskDeviceName,
                                    Logger);
}

static VOID SnapshotMountPointForDelete(
    __in PDokanDCB Dcb, __in BOOLEAN UseMountManager,
    __out MOUNT_POINT_DELETE_SNAPSHOT *Snapshot) {
  RtlZeroMemory(Snapshot, sizeof(*Snapshot));
  const USHORT driveLetterBytes =
      (USHORT)((DOKAN_CORE_DOS_DEVICES_PREFIX_CHARS + 2u) * sizeof(WCHAR));

  // Acquire exclusively so pre-allocated ReparseTeardown* pointers can be moved
  // out without allocating, and never borrow mutable Dcb->MountPoint across
  // unlock (HandleMountDevLinkCreated may replace it).
  KeEnterCriticalRegion();
  ExAcquireResourceExclusiveLite(&Dcb->Resource, TRUE);
  if (Dcb->MountPoint != NULL && IsMountPointDriveLetter(Dcb->MountPoint)) {
    Snapshot->HasDriveLetter = CopyUnicodeStringToInlineBuffer(
        Dcb->MountPoint, driveLetterBytes, Snapshot->DriveLetterBuf,
        DOKAN_DRIVE_LETTER_SNAPSHOT_CHARS, &Snapshot->DriveLetter);
  }
  if (Dcb->PersistentSymbolicLinkName != NULL &&
      Dcb->PersistentSymbolicLinkName->Length > 0) {
    Snapshot->HasPersistentLink = TRUE;
    Snapshot->HasInlinePersistentLink = CopyUnicodeStringToInlineBuffer(
        Dcb->PersistentSymbolicLinkName,
        Dcb->PersistentSymbolicLinkName->Length, Snapshot->PersistentLinkBuf,
        DOKAN_PERSISTENT_LINK_SNAPSHOT_CHARS, &Snapshot->PersistentLink);
  }
  Snapshot->ReparsePointCreated =
      (BOOLEAN)(ReadAcquire8((CHAR const volatile *)&Dcb
                                 ->DirectoryReparsePointCreated) != FALSE);
  Snapshot->MountPointLinkCreated =
      (BOOLEAN)(ReadAcquire8(
                    (CHAR const volatile *)&Dcb->MountPointLinkCreated) !=
                FALSE);
  if (UseMountManager) {
    Snapshot->ReparseMountPoint = Dcb->ReparseTeardownMountPoint;
    Dcb->ReparseTeardownMountPoint = NULL;
    Snapshot->ReparseTarget = Dcb->ReparseTeardownTarget;
    Dcb->ReparseTeardownTarget = NULL;
  }
  ExReleaseResourceLite(&Dcb->Resource);
  KeLeaveCriticalRegion();
}

VOID DokanDeleteMountPoint(__in_opt PREQUEST_CONTEXT RequestContext,
                           __in PDokanDCB Dcb) {
  ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL && !KeAreAllApcsDisabled());
  DOKAN_INIT_LOGGER(logger, Dcb->DeviceObject->DriverObject, 0);
  BOOLEAN useMountManager =
      (BOOLEAN)(ReadAcquire8((CHAR const volatile *)&Dcb->UseMountManager) !=
                FALSE);
  MOUNT_POINT_DELETE_SNAPSHOT snap;
  SnapshotMountPointForDelete(Dcb, useMountManager, &snap);

  if (useMountManager) {
    WriteRelease8((CHAR volatile *)&Dcb->UseMountManager,
                  (CHAR)FALSE);  // To avoid recursive call
    if (snap.ReparsePointCreated) {
      DeleteDirectoryReparseMountPoint(RequestContext, Dcb,
                                       snap.ReparseMountPoint,
                                       snap.ReparseTarget, &logger);
    } else {
      DokanLogInfo(&logger,
                   L"Issuing a clean mount manager delete for device \"%wZ\"",
                   Dcb->DiskDeviceName);
    }
    DeleteMountManagerPointsWithFallback(Dcb, &snap, &logger);
    // Pair IOCTL_MOUNTMGR_VOLUME_ARRIVAL_NOTIFICATION with removal on build
    // 19041+ so Mount Manager drops its in-memory record for this non-PnP disk
    // device (IOCTL_MOUNTMGR_DELETE_POINTS alone only removes symbolic links).
    if (g_SupportsMountMgrVolumeRemoval) {
      NTSTATUS removalStatus =
          DokanSendVolumeRemovalNotification(Dcb->DiskDeviceName);
      if (!NT_SUCCESS(removalStatus)) {
        DokanLogError(&logger, removalStatus,
                      L"DokanSendVolumeRemovalNotification failed: 0x%08X.",
                      (ULONG)removalStatus);
      }
    }
    DokanFreeUnicodeString(snap.ReparseTarget);
    DokanFreeUnicodeString(snap.ReparseMountPoint);
    return;
  }
  if (!snap.HasDriveLetter || !snap.MountPointLinkCreated) {
    return;
  }
  if (Dcb->MountGlobally) {
    // Delete \GLOBAL??\<X>: inline at PASSIVE_LEVEL instead of calling
    // RunAsSystem so teardown does not depend on PsCreateSystemThread under low
    // memory.
    DeleteVerifiedGlobalDriveLetter(&snap.DriveLetter, Dcb->DiskDeviceName,
                                    &logger);
  } else {
    DOKAN_LOG(
        "Device mounted for current session only so run "
        "DokanDeleteMountPointSysProc without System thread.");
    DOKAN_MOUNT_POINT_SYS_CONTEXT ctx = {Dcb, &snap.DriveLetter, STATUS_SUCCESS,
                                         FALSE};
    DokanDeleteMountPointSysProc(&ctx);
  }
}

//#define DOKAN_NET_PROVIDER

#define DOKAN_MEDIUM_LABEL_SID_SIZE \
  (FIELD_OFFSET(SID, SubAuthority) + sizeof(ULONG))
#define DOKAN_MEDIUM_LABEL_ACE_SIZE                     \
  (FIELD_OFFSET(SYSTEM_MANDATORY_LABEL_ACE, SidStart) + \
   DOKAN_MEDIUM_LABEL_SID_SIZE)
#define DOKAN_MEDIUM_LABEL_SACL_SIZE (sizeof(ACL) + DOKAN_MEDIUM_LABEL_ACE_SIZE)

typedef union _DOKAN_MEDIUM_LABEL_ACE_STORAGE {
  SYSTEM_MANDATORY_LABEL_ACE Ace;
  UCHAR Bytes[DOKAN_MEDIUM_LABEL_ACE_SIZE];
  ULONG Align[DOKAN_MEDIUM_LABEL_ACE_SIZE / sizeof(ULONG)];
} DOKAN_MEDIUM_LABEL_ACE_STORAGE;

typedef union _DOKAN_MEDIUM_LABEL_SACL_STORAGE {
  ACL Acl;
  ULONG Align[DOKAN_MEDIUM_LABEL_SACL_SIZE / sizeof(ULONG)];
} DOKAN_MEDIUM_LABEL_SACL_STORAGE;

_Static_assert(DOKAN_MEDIUM_LABEL_SID_SIZE % sizeof(ULONG) == 0u,
               "Medium mandatory label SID size must be ULONG-aligned");
_Static_assert(FIELD_OFFSET(SYSTEM_MANDATORY_LABEL_ACE, SidStart) %
                       sizeof(ULONG) ==
                   0u,
               "SYSTEM_MANDATORY_LABEL_ACE.SidStart must be ULONG-aligned");
_Static_assert(DOKAN_MEDIUM_LABEL_ACE_SIZE % sizeof(ULONG) == 0u &&
                   DOKAN_MEDIUM_LABEL_ACE_SIZE <= MAXUSHORT,
               "Medium mandatory label ACE size must fit aligned USHORT");
_Static_assert(DOKAN_MEDIUM_LABEL_SACL_SIZE % sizeof(ULONG) == 0u &&
                   DOKAN_MEDIUM_LABEL_SACL_SIZE <= MAXUSHORT,
               "Medium mandatory label SACL size must fit aligned USHORT");
_Static_assert(sizeof(DOKAN_MEDIUM_LABEL_ACE_STORAGE) ==
                   DOKAN_MEDIUM_LABEL_ACE_SIZE,
               "Unexpected padding in DOKAN_MEDIUM_LABEL_ACE_STORAGE");
_Static_assert(sizeof(DOKAN_MEDIUM_LABEL_SACL_STORAGE) ==
                   DOKAN_MEDIUM_LABEL_SACL_SIZE,
               "Unexpected padding in DOKAN_MEDIUM_LABEL_SACL_STORAGE");

// Builds an absolute security descriptor holding O:SY, G:SY, and
// S:(ML;;NW;;;ME) using caller-provided stack storage. The DACL is left absent
// so ZwSetSecurityObject(OWNER | GROUP | LABEL) preserves the existing DACL.
static _IRQL_requires_max_(APC_LEVEL) NTSTATUS
    BuildDefaultDeviceOwnerAndLabelSd(
        _Out_ PISECURITY_DESCRIPTOR Sd,
        _Out_ DOKAN_MEDIUM_LABEL_SACL_STORAGE *SaclStorage) {
  RtlZeroMemory(Sd, sizeof(*Sd));
  RtlZeroMemory(SaclStorage, sizeof(*SaclStorage));
  if (SeExports == NULL || SeExports->SeLocalSystemSid == NULL ||
      SeExports->SeMediumMandatorySid == NULL) {
    return STATUS_UNSUCCESSFUL;
  }

  PSID mediumSid = SeExports->SeMediumMandatorySid;
  if (!RtlValidSid(mediumSid) ||
      RtlLengthSid(mediumSid) != DOKAN_MEDIUM_LABEL_SID_SIZE) {
    return STATUS_INVALID_SID;
  }

  // Copy the SID through the byte-array member rather than &Ace.SidStart (a
  // single ULONG) so the write stays within the declared object bounds.
  const ULONG sidOffset =
      (ULONG)FIELD_OFFSET(SYSTEM_MANDATORY_LABEL_ACE, SidStart);
  const ULONG aceSize = (ULONG)DOKAN_MEDIUM_LABEL_ACE_SIZE;
  DOKAN_MEDIUM_LABEL_ACE_STORAGE aceStorage;
  RtlZeroMemory(&aceStorage, sizeof(aceStorage));
  aceStorage.Ace.Header.AceType = SYSTEM_MANDATORY_LABEL_ACE_TYPE;
  aceStorage.Ace.Header.AceFlags = 0;
  aceStorage.Ace.Header.AceSize = (USHORT)aceSize;
  aceStorage.Ace.Mask = SYSTEM_MANDATORY_LABEL_NO_WRITE_UP;
  RtlCopyMemory(aceStorage.Bytes + sidOffset, mediumSid,
                DOKAN_MEDIUM_LABEL_SID_SIZE);

  NTSTATUS status = RtlCreateAcl(&SaclStorage->Acl, (ULONG)sizeof(*SaclStorage),
                                 ACL_REVISION);
  if (!NT_SUCCESS(status)) {
    return status;
  }
  status = RtlAddAce(&SaclStorage->Acl, ACL_REVISION, MAXULONG,
                     aceStorage.Bytes, aceSize);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  status = RtlCreateSecurityDescriptor(Sd, SECURITY_DESCRIPTOR_REVISION);
  if (!NT_SUCCESS(status)) {
    return status;
  }
  status = RtlSetOwnerSecurityDescriptor(Sd, SeExports->SeLocalSystemSid,
                                         /*OwnerDefaulted=*/FALSE);
  if (!NT_SUCCESS(status)) {
    return status;
  }
  status = RtlSetGroupSecurityDescriptor(Sd, SeExports->SeLocalSystemSid,
                                         /*GroupDefaulted=*/FALSE);
  if (!NT_SUCCESS(status)) {
    return status;
  }
  // Public WDK km/ headers omit RtlSetSaclSecurityDescriptor (unlike
  // RtlSetDaclSecurityDescriptor and RtlGetSaclSecurityDescriptor). Populate
  // the SACL fields directly on the freshly initialized absolute
  // SECURITY_DESCRIPTOR to avoid a manual NTSYSAPI declaration, then validate
  // the completed descriptor with RtlValidSecurityDescriptor.
  ASSERT(Sd->Revision == SECURITY_DESCRIPTOR_REVISION &&
         !FlagOn(Sd->Control, SE_SELF_RELATIVE));
  Sd->Sacl = &SaclStorage->Acl;
  Sd->Control = (SECURITY_DESCRIPTOR_CONTROL)(((ULONG)Sd->Control |
                                               (ULONG)SE_SACL_PRESENT) &
                                              ~(ULONG)SE_SACL_DEFAULTED);
  if (!RtlValidSecurityDescriptor(Sd)) {
    return STATUS_INVALID_SECURITY_DESCR;
  }
  return STATUS_SUCCESS;
}

typedef struct _DOKAN_DEVICE_OWNER_LABEL_CONTEXT {
  PDEVICE_OBJECT DeviceObject;
  NTSTATUS Status;
  BOOLEAN Ran;
} DOKAN_DEVICE_OWNER_LABEL_CONTEXT, *PDOKAN_DEVICE_OWNER_LABEL_CONTEXT;

static _IRQL_requires_(PASSIVE_LEVEL) BOOLEAN
    IsUnimpersonatedSystemThread(VOID) {
  PETHREAD currentThread = PsGetCurrentThread();
  if (PsGetCurrentProcess() != PsInitialSystemProcess ||
      IoThreadToProcess(currentThread) != PsInitialSystemProcess) {
    return FALSE;
  }
  BOOLEAN copyOnOpen = FALSE;
  BOOLEAN effectiveOnly = FALSE;
  SECURITY_IMPERSONATION_LEVEL impersonationLevel = SecurityAnonymous;
  PACCESS_TOKEN impersonationToken = PsReferenceImpersonationToken(
      currentThread, &copyOnOpen, &effectiveOnly, &impersonationLevel);
  if (impersonationToken != NULL) {
    PsDereferenceImpersonationToken(impersonationToken);
    return FALSE;
  }
  return TRUE;
}

static _IRQL_requires_(PASSIVE_LEVEL) _Must_inspect_result_ NTSTATUS
    ApplyDefaultDeviceOwnerAndLabelDirect(_In_ PDEVICE_OBJECT DeviceObject) {
  SECURITY_DESCRIPTOR sd;
  DOKAN_MEDIUM_LABEL_SACL_STORAGE saclStorage;
  NTSTATUS status = BuildDefaultDeviceOwnerAndLabelSd(&sd, &saclStorage);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_("Failed to build default device security descriptor: 0x%x %s",
               status, DokanGetNTSTATUSStr(status));
    return status;
  }

  HANDLE deviceHandle = NULL;
  __try {
    // Pass ObjectType = NULL (valid for KernelMode, matching
    // DokanSetVolumeSecurity) because IoDeviceObjectType is not declared in
    // public WDK headers.
    status =
        ObOpenObjectByPointer(DeviceObject, OBJ_KERNEL_HANDLE, NULL,
                              WRITE_OWNER, NULL, KernelMode, &deviceHandle);
    if (!NT_SUCCESS(status)) {
      DOKAN_LOG_("Failed to open device handle for owner/label: 0x%x %s",
                 status, DokanGetNTSTATUSStr(status));
      __leave;
    }

    status = ZwSetSecurityObject(deviceHandle,
                                 OWNER_SECURITY_INFORMATION |
                                     GROUP_SECURITY_INFORMATION |
                                     LABEL_SECURITY_INFORMATION,
                                 &sd);
    if (!NT_SUCCESS(status)) {
      DOKAN_LOG_("ZwSetSecurityObject(owner/group/label) failed: 0x%x %s",
                 status, DokanGetNTSTATUSStr(status));
      __leave;
    }
  } __finally {
    if (deviceHandle != NULL) {
      ZwClose(deviceHandle);
    }
  }

  return status;
}

static KSTART_ROUTINE DokanApplyDefaultDeviceOwnerAndLabelSysProc;
static VOID DokanApplyDefaultDeviceOwnerAndLabelSysProc(_In_ PVOID Context) {
  PDOKAN_DEVICE_OWNER_LABEL_CONTEXT ctx =
      (PDOKAN_DEVICE_OWNER_LABEL_CONTEXT)Context;
  ctx->Status = ApplyDefaultDeviceOwnerAndLabelDirect(ctx->DeviceObject);
  ctx->Ran = TRUE;
  PsTerminateSystemThread(STATUS_SUCCESS);
}

static _IRQL_requires_(PASSIVE_LEVEL) _Must_inspect_result_ NTSTATUS
    DokanApplyDefaultDeviceOwnerAndLabel(_In_ PDEVICE_OBJECT DeviceObject) {
  ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL && !KeAreAllApcsDisabled());
  if (DeviceObject == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  if (!FlagOn(DeviceObject->Flags, DO_DEVICE_INITIALIZING)) {
    ASSERT(FALSE);
    return STATUS_INVALID_DEVICE_STATE;
  }

  // Even with PreviousMode == KernelMode, ZwSetSecurityObject with
  // OWNER_SECURITY_INFORMATION validates O:SY against the calling thread's
  // effective token and fails with STATUS_INVALID_OWNER unless the caller is
  // LOCAL SYSTEM or has SeRestorePrivilege enabled. Run inline only on an
  // unimpersonated System thread (such as DriverEntry); otherwise run
  // synchronously in a dedicated System thread, which acquires no Dokan locks
  // and does not inherit thread impersonation.
  if (IsUnimpersonatedSystemThread()) {
    return ApplyDefaultDeviceOwnerAndLabelDirect(DeviceObject);
  }

  // DokanStartSystemThread waits for the routine before failing if
  // ObReferenceObjectByHandle fails, so prefer ctx.Status once it ran.
  DOKAN_DEVICE_OWNER_LABEL_CONTEXT ctx = {DeviceObject, STATUS_UNSUCCESSFUL,
                                          FALSE};
  NTSTATUS runStatus =
      RunAsSystem(DokanApplyDefaultDeviceOwnerAndLabelSysProc, &ctx);
  return ctx.Ran ? ctx.Status : runStatus;
}

_IRQL_requires_(PASSIVE_LEVEL) _Must_inspect_result_ NTSTATUS
    DokanCreateSecureDevice(
        _In_ PDRIVER_OBJECT DriverObject, _In_ ULONG DeviceExtensionSize,
        _In_ PUNICODE_STRING DeviceName, _In_ DEVICE_TYPE DeviceType,
        _In_ ULONG DeviceCharacteristics,
        _In_ PCUNICODE_STRING DefaultSddlString,
        _Outptr_result_nullonfailure_ PDEVICE_OBJECT *DeviceObject) {
  ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL && !KeAreAllApcsDisabled());
  *DeviceObject = NULL;
  PDEVICE_OBJECT createdDevice = NULL;
  NTSTATUS status = IoCreateDeviceSecure(
      DriverObject, DeviceExtensionSize, DeviceName, DeviceType,
      DeviceCharacteristics, /*Exclusive=*/FALSE, DefaultSddlString,
      /*DeviceClassGuid=*/NULL, &createdDevice);
  if (!NT_SUCCESS(status)) {
    return status;
  }
  if (createdDevice == NULL) {
    return STATUS_UNSUCCESSFUL;
  }

  status = DokanApplyDefaultDeviceOwnerAndLabel(createdDevice);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_(
        "DokanApplyDefaultDeviceOwnerAndLabel failed for \"%wZ\": 0x%x %s",
        DeviceName, status, DokanGetNTSTATUSStr(status));
    IoDeleteDevice(createdDevice);
    return status;
  }

  *DeviceObject = createdDevice;
  return STATUS_SUCCESS;
}

NTSTATUS
DokanSetVolumeSecurity(__in PDEVICE_OBJECT DeviceObject,
                       __in PSECURITY_DESCRIPTOR SecurityDescriptor) {
  NTSTATUS status = STATUS_SUCCESS;
  HANDLE deviceHandle = 0;

  if (DeviceObject == NULL || SecurityDescriptor == NULL) {
    return STATUS_INVALID_PARAMETER;
  }

  // Only the DACL is applied (Owner, Group, and SACL are accepted and ignored).
  // Defensively enforce the present, non-NULL DACL invariant validated by
  // CopyValidatedStartSecurityDescriptor so a NULL DACL is never applied.
  BOOLEAN daclPresent = FALSE;
  BOOLEAN daclDefaulted = FALSE;
  PACL dacl = NULL;
  status = RtlGetDaclSecurityDescriptor(SecurityDescriptor, &daclPresent, &dacl,
                                        &daclDefaulted);
  if (!NT_SUCCESS(status) || !daclPresent || dacl == NULL) {
    ASSERT(FALSE);
    return STATUS_INVALID_SECURITY_DESCR;
  }

  __try {
    status = ObOpenObjectByPointer(DeviceObject, OBJ_KERNEL_HANDLE, NULL,
                                   WRITE_DAC, 0, KernelMode, &deviceHandle);
    if (!NT_SUCCESS(status)) {
      DOKAN_LOG_("Failed to open volume handle: 0x%x %s", status,
                DokanGetNTSTATUSStr(status));
      __leave;
    }

    status = ZwSetSecurityObject(deviceHandle, DACL_SECURITY_INFORMATION,
                                 SecurityDescriptor);
    if (!NT_SUCCESS(status)) {
      DOKAN_LOG_("ZeSetSecurityObject failed: 0x%x %s", status,
                DokanGetNTSTATUSStr(status));
      __leave;
    }
  }
  __finally {
    if (deviceHandle != 0) {
      ZwClose(deviceHandle);
    }
  }

  return status;
}

static NTSTATUS AllocConcatWideString(
    _In_z_ PCWSTR Prefix, _In_opt_z_ PCWSTR Suffix,
    _Outptr_result_nullonfailure_ PWCHAR *OutBuffer) {
  *OutBuffer = NULL;
  SIZE_T prefixChars = 0;
  if (!NT_SUCCESS(RtlStringCchLengthW(Prefix, NTSTRSAFE_UNICODE_STRING_MAX_CCH,
                                      &prefixChars))) {
    return STATUS_NAME_TOO_LONG;
  }
  SIZE_T suffixChars = 0;
  if (Suffix != NULL &&
      !NT_SUCCESS(RtlStringCchLengthW(Suffix, NTSTRSAFE_UNICODE_STRING_MAX_CCH,
                                      &suffixChars))) {
    return STATUS_NAME_TOO_LONG;
  }
  if (suffixChars > DOKAN_CORE_MAX_NUL_TERM_UTF16_CHARS - prefixChars) {
    return STATUS_NAME_TOO_LONG;
  }

  const SIZE_T totalChars = prefixChars + suffixChars + 1u;
  PWCHAR buf = DokanAllocZero(totalChars * sizeof(WCHAR));
  if (buf == NULL) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  if (prefixChars > 0) {
    RtlCopyMemory(buf, Prefix, prefixChars * sizeof(WCHAR));
  }
  if (suffixChars > 0) {
    RtlCopyMemory(buf + prefixChars, Suffix, suffixChars * sizeof(WCHAR));
  }
  *OutBuffer = buf;
  return STATUS_SUCCESS;
}

static NTSTATUS BuildDiskDeviceNames(
    _In_ BOOLEAN IsNetworkFileSystem, _In_z_ PCWSTR BaseGuid,
    _Outptr_result_nullonfailure_ PWCHAR *OutDiskDeviceName,
    _Outptr_result_nullonfailure_ PWCHAR *OutSymbolicLinkName) {
  *OutDiskDeviceName = NULL;
  *OutSymbolicLinkName = NULL;
  PCWSTR devicePrefix =
      IsNetworkFileSystem ? DOKAN_NET_DEVICE_NAME : DOKAN_DISK_DEVICE_NAME;
  PCWSTR linkPrefix = IsNetworkFileSystem ? DOKAN_NET_SYMBOLIC_LINK_NAME
                                          : DOKAN_SYMBOLIC_LINK_NAME;
  PCWSTR suffix = BaseGuid;
#ifdef DOKAN_NET_PROVIDER
  if (IsNetworkFileSystem) {
    suffix = NULL;
  }
#endif
  PWCHAR diskBuf = NULL;
  NTSTATUS status = AllocConcatWideString(devicePrefix, suffix, &diskBuf);
  if (!NT_SUCCESS(status)) {
    return status;
  }
  PWCHAR linkBuf = NULL;
  status = AllocConcatWideString(linkPrefix, suffix, &linkBuf);
  if (!NT_SUCCESS(status)) {
    DokanFree(diskBuf);
    return status;
  }
  *OutDiskDeviceName = diskBuf;
  *OutSymbolicLinkName = linkBuf;
  return STATUS_SUCCESS;
}

static NTSTATUS PopulateDokanControlNames(_Out_ PDOKAN_CONTROL DokanControl,
                                          _In_z_ PCWSTR DiskDeviceName,
                                          _In_z_ PCWSTR MountPoint,
                                          _In_opt_z_ PCWSTR UNCName) {
  RtlZeroMemory(DokanControl, sizeof(DOKAN_CONTROL));
  NTSTATUS status = DokanCopyWideStringToUnicodeString(
      &DokanControl->DeviceName, DiskDeviceName);
  if (NT_SUCCESS(status)) {
    status = DokanCopyWideStringToUnicodeString(&DokanControl->MountPoint,
                                                MountPoint);
  }
  if (NT_SUCCESS(status) && UNCName != NULL) {
    status =
        DokanCopyWideStringToUnicodeString(&DokanControl->UNCName, UNCName);
  }
  if (!NT_SUCCESS(status)) {
    DokanFreeControlStrings(DokanControl);
    RtlZeroMemory(DokanControl, sizeof(DOKAN_CONTROL));
  }
  return status;
}

NTSTATUS
DokanCreateDiskDevice(__in PDRIVER_OBJECT DriverObject, __in ULONG MountId,
                      __in PWCHAR MountPoint, __in PWCHAR UNCName,
                      __in_opt PSECURITY_DESCRIPTOR VolumeSecurityDescriptor,
                      __in ULONG SessionId, __in PWCHAR BaseGuid,
                      __in PDOKAN_GLOBAL DokanGlobal,
                      __in DEVICE_TYPE DeviceType,
                      __in ULONG DeviceCharacteristics,
                      __in BOOLEAN MountGlobally, __in BOOLEAN UseMountManager,
                      __out PDOKAN_CONTROL DokanControl) {
  WCHAR *diskDeviceNameBuf = NULL;
  WCHAR *symbolicLinkNameBuf = NULL;
  WCHAR *mountPointBuf = NULL;
  PDEVICE_OBJECT diskDeviceObject = NULL;
  PDokanDCB dcb = NULL;
  UNICODE_STRING diskDeviceName;
  BOOLEAN isNetworkFileSystem = FALSE;
  BOOLEAN dcbResourceInitialized = FALSE;
  BOOLEAN created = FALSE;
  NTSTATUS status = STATUS_SUCCESS;
  DOKAN_INIT_LOGGER(logger, DriverObject, 0);

  RtlZeroMemory(DokanControl, sizeof(DOKAN_CONTROL));
  isNetworkFileSystem = DokanIsNetworkFileSystem(DeviceType);
  __try {
    DokanLogInfo(&logger,
                 L"Creating disk device; mount point = %s; mount ID = %ul",
                 MountPoint, MountId);
    status = DokanAllocNormalizedMountPoint(MountPoint, &mountPointBuf, NULL);
    if (!NT_SUCCESS(status)) {
      DokanLogError(&logger, status,
                    L"Could not normalize mount point while creating disk "
                    L"device.");
      __leave;
    }

    // Build DeviceName and SymbolicLinkName dynamically without truncation
    // before creating the device object or symbolic link.
    status = BuildDiskDeviceNames(isNetworkFileSystem, BaseGuid,
                                  &diskDeviceNameBuf, &symbolicLinkNameBuf);
    if (!NT_SUCCESS(status)) {
      DokanLogError(&logger, status,
                    L"Could not build device or symbolic link name.");
      __leave;
    }

    // Allocate and populate DOKAN_CONTROL strings before IoCreateSymbolicLink,
    // created = TRUE, and ActiveDiskDevices++ so a failure cannot strand a
    // MOUNT_ENTRY.
    status = PopulateDokanControlNames(DokanControl, diskDeviceNameBuf,
                                       mountPointBuf, UNCName);
    if (!NT_SUCCESS(status)) {
      DokanLogError(&logger, status,
                    L"Could not populate DOKAN_CONTROL strings.");
      __leave;
    }

    diskDeviceName = DokanControl->DeviceName;

    //
    // Create DeviceObject for the Disk Device
    //
    if (!isNetworkFileSystem) {
      status = DokanCreateSecureDevice(
          DriverObject,           // DriverObject
          sizeof(DokanDCB),       // DeviceExtensionSize
          &diskDeviceName,        // DeviceName
          FILE_DEVICE_DISK,       // DeviceType
          DeviceCharacteristics,  // DeviceCharacteristics
          &sddl,                  // Default SDDL String
          &diskDeviceObject);     // DeviceObject
    } else {
      status = IoCreateDevice(DriverObject,          // DriverObject
                              sizeof(DokanDCB),      // DeviceExtensionSize
                              NULL,                  // DeviceName
                              FILE_DEVICE_DISK,      // DeviceType
                              DeviceCharacteristics, // DeviceCharacteristics
                              FALSE,                 // Not Exclusive
                              &diskDeviceObject);    // DeviceObject
    }

    if (!NT_SUCCESS(status)) {
      DokanLogError(
          &logger, status,
          (isNetworkFileSystem
               ? L"IoCreateDevice(FILE_DEVICE_DISK) failed."
               : L"DokanCreateSecureDevice(FILE_DEVICE_DISK) failed."));
      __leave;
    }

    if (VolumeSecurityDescriptor != NULL && !isNetworkFileSystem) {
      status =
          DokanSetVolumeSecurity(diskDeviceObject, VolumeSecurityDescriptor);

      if (!NT_SUCCESS(status)) {
        DokanLogError(&logger, status,
                      L"Failed to set volume security descriptor.");
        __leave;
      }

      DokanLogInfo(&logger, L"Set volume security descriptor successfully.");
    }

    //
    // Initialize the device extension.
    //
    dcb = diskDeviceObject->DeviceExtension;
    dcb->DeviceObject = diskDeviceObject;
    dcb->DriverObject = DriverObject;
    dcb->Global = DokanGlobal;

    dcb->Identifier.Type = DCB;
    dcb->Identifier.Size = sizeof(DokanDCB);

    dcb->MountId = MountId;
    dcb->VolumeDeviceType = DeviceType;
    dcb->DeviceType = FILE_DEVICE_DISK;
    dcb->DeviceCharacteristics = DeviceCharacteristics;
    dcb->SessionId = SessionId;
    dcb->SectorSize = (USHORT)DOKAN_DEFAULT_SECTOR_SIZE;
    dcb->AllocationUnitSize = DOKAN_DEFAULT_ALLOCATION_UNIT_SIZE;
    DokanSetDeviceSectorSize(diskDeviceObject, dcb->SectorSize);
    dcb->MupRegisterStatus = STATUS_SUCCESS;
    dcb->MountAttemptStatus = STATUS_SUCCESS;
    KeInitializeEvent(&dcb->KillEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&dcb->ForceTimeoutEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&dcb->MountAttemptDoneEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&dcb->MountCompletedEvent, NotificationEvent, FALSE);
    IoInitializeRemoveLock(&dcb->RemoveLock, TAG, 0, 0);
    ExInitializeRundownProtection(&dcb->CancelWorkRundown);
    //
    // Establish user-buffer access method.
    //
    diskDeviceObject->Flags |= DO_DIRECT_IO;

    // initialize Event and Event queue
    DokanInitIrpList(&dcb->PendingIrp, /*EventEnabled=*/FALSE);
    InitializeListHead(&dcb->OrphanedPosixRenames);
    DokanInitIrpList(&dcb->NotifyEvent, /*EventEnabled=*/TRUE);
    DokanInitIrpList(&dcb->PendingRetryIrp, /*EventEnabled=*/TRUE);
    KeInitializeSpinLock(&dcb->KeepAliveLock);
    status = DokanInitPullIrpQueue(dcb);
    if (!NT_SUCCESS(status)) {
      DokanLogError(&logger, status, L"DokanInitPullIrpQueue failed.");
      __leave;
    }

    KeInitializeEvent(&dcb->ReleaseEvent, NotificationEvent, FALSE);
    status = ExInitializeResourceLite(&dcb->Resource);
    if (!NT_SUCCESS(status)) {
      DokanLogError(&logger, status, L"ExInitializeResourceLite failed.");
      __leave;
    }
    dcbResourceInitialized = TRUE;

    dcb->DeferredReleaseWorkItem = IoAllocateWorkItem(diskDeviceObject);
    if (dcb->DeferredReleaseWorkItem == NULL) {
      status = DokanLogError(&logger, STATUS_INSUFFICIENT_RESOURCES,
                             L"IoAllocateWorkItem failed.");
      __leave;
    }

    dcb->CacheManagerNoOpCallbacks.AcquireForLazyWrite = &DokanNoOpAcquire;
    dcb->CacheManagerNoOpCallbacks.ReleaseFromLazyWrite = &DokanNoOpRelease;
    dcb->CacheManagerNoOpCallbacks.AcquireForReadAhead = &DokanNoOpAcquire;
    dcb->CacheManagerNoOpCallbacks.ReleaseFromReadAhead = &DokanNoOpRelease;

    dcb->MountGlobally = MountGlobally;
    BOOLEAN effectiveUseMountManager =
        (BOOLEAN)(UseMountManager && !isNetworkFileSystem);
    WriteRelease8((CHAR volatile *)&dcb->UseMountManager,
                  (CHAR)effectiveUseMountManager);

    dcb->DiskDeviceName = DokanAllocateUnicodeString(diskDeviceNameBuf);
    dcb->SymbolicLinkName = DokanAllocateUnicodeString(symbolicLinkNameBuf);
    dcb->MountPoint = DokanAllocateUnicodeString(mountPointBuf);
    if (UNCName != NULL) {
      dcb->UNCName = DokanAllocateUnicodeString(UNCName);
    }

    if (dcb->DiskDeviceName == NULL || dcb->SymbolicLinkName == NULL ||
        dcb->MountPoint == NULL || (dcb->UNCName == NULL && UNCName != NULL)) {
      DOKAN_LOG("Failed to allocate memory for device naming");
      status = STATUS_INSUFFICIENT_RESOURCES;
      __leave;
    }
    DokanLogInfo(&logger,
                 L"disk device name: \"%wZ\"; symbolic link name: \"%wZ\"; "
                 L"mount point: \"%wZ\"; type: %d",
                 dcb->DiskDeviceName, dcb->SymbolicLinkName, dcb->MountPoint,
                 DeviceType);

    //
    // Create a symbolic link for userapp to interact with the driver.
    //
    status = IoCreateSymbolicLink(dcb->SymbolicLinkName, dcb->DiskDeviceName);

    if (!NT_SUCCESS(status)) {
      DokanLogError(&logger, status, L"IoCreateSymbolicLink failed.");
      __leave;
    }
    created = TRUE;
#if DOKAN_ENABLE_OPTIONAL_FSCTLS
    // Bias ActiveRefCount by 1 once ownership transfers from __finally cleanup
    // to DokanDeleteDcb (including if DokanReleaseUnmountedDcb runs before
    // DO_DEVICE_INITIALIZING is cleared).
    dcb->ActiveRefCount = 1;
    InterlockedIncrement(&DokanGlobal->ActiveDiskDevices);
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS
    DokanLogInfo(&logger, L"SymbolicLink: \"%wZ\" -> \"%wZ\" created",
                 dcb->SymbolicLinkName, dcb->DiskDeviceName);

    // Leave DO_DEVICE_INITIALIZING set until DokanTriggerVolumeMountCallout
    // clears it after DokanEventStart finishes initializing dcb, inserting the
    // mount entry, starting the event notification thread, acquiring
    // RemoveLock, and expanding the kernel stack.

    // Finish the DOKAN_CONTROL struct (strings were already allocated and
    // populated by PopulateDokanControlNames above).
    DokanControl->Dcb = dcb;
    DokanControl->DiskDeviceObject = diskDeviceObject;
    DokanControl->Type = DeviceType;
    DokanControl->SessionId = dcb->SessionId;
  } __finally {
    if (!created) {
      DokanFreeControlStrings(DokanControl);
      RtlZeroMemory(DokanControl, sizeof(DOKAN_CONTROL));
      if (dcb != NULL) {
        if (dcb->DeferredReleaseWorkItem != NULL) {
          IoFreeWorkItem(dcb->DeferredReleaseWorkItem);
          dcb->DeferredReleaseWorkItem = NULL;
        }
        FreeDcbNames(dcb);
        if (dcbResourceInitialized) {
          ExDeleteResourceLite(&dcb->Resource);
        }
      }
      if (diskDeviceObject != NULL) {
        IoDeleteDevice(diskDeviceObject);
      }
    }
    if (diskDeviceNameBuf)
      DokanFree(diskDeviceNameBuf);
    if (symbolicLinkNameBuf)
      DokanFree(symbolicLinkNameBuf);
    if (mountPointBuf)
      DokanFree(mountPointBuf);
  }

  return status;
}
