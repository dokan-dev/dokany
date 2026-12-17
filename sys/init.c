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
#include "util/irp_buffer_helper.h"
#include "util/mountmgr.h"
#include "util/str.h"

#include <initguid.h>
#include <ntddstor.h>
#include <wdmsec.h>

#ifdef ALLOC_PRAGMA
#pragma alloc_text(PAGE, DokanDeleteDeviceObject)
#endif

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

PDEVICE_ENTRY
InsertDeviceToDelete(PDOKAN_GLOBAL dokanGlobal, PDEVICE_OBJECT DiskDeviceObject,
                     PDEVICE_OBJECT VolumeDeviceObject) {
  PDEVICE_ENTRY deviceEntry;

  ASSERT(DiskDeviceObject != NULL);

  deviceEntry = DokanAllocZero(sizeof(DEVICE_ENTRY));
  if (deviceEntry == NULL) {
    DOKAN_LOG("Allocation failed");
    return NULL;
  }
  deviceEntry->DiskDeviceObject = DiskDeviceObject;
  deviceEntry->VolumeDeviceObject = VolumeDeviceObject;

  InitializeListHead(&deviceEntry->ListEntry);

  KeEnterCriticalRegion();
  ExAcquireResourceExclusiveLite(&dokanGlobal->Resource, TRUE);

  InsertTailList(&dokanGlobal->DeviceDeleteList, &deviceEntry->ListEntry);

  ExReleaseResourceLite(&dokanGlobal->Resource);
  KeLeaveCriticalRegion();
  return deviceEntry;
}

BOOLEAN
InsertMountEntry(__in PDOKAN_GLOBAL DokanGlobal,
                 __in PDOKAN_CONTROL DokanControl) {
  PMOUNT_ENTRY mountEntry = DokanAllocZero(sizeof(MOUNT_ENTRY));
  if (mountEntry == NULL) {
    DOKAN_LOG("Allocation failed");
    return FALSE;
  }
  NTSTATUS status = ExInitializeResourceLite(&mountEntry->Resource);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_("Failed to initialize mount entry resource: 0x%X %s", status,
               DokanGetNTSTATUSStr(status));
    DokanFree(mountEntry);
    return FALSE;
  }
  InitializeListHead(&mountEntry->ListEntry);
  RtlCopyMemory(&mountEntry->MountControl, DokanControl, sizeof(DOKAN_CONTROL));
  KeEnterCriticalRegion();
  ExAcquireResourceExclusiveLite(&DokanGlobal->MountPointListLock, TRUE);
  InsertTailList(&DokanGlobal->MountPointList, &mountEntry->ListEntry);
  ExReleaseResourceLite(&DokanGlobal->MountPointListLock);
  KeLeaveCriticalRegion();
  return TRUE;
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
  UNICODE_STRING MountPoint;
  UNICODE_STRING TargetDeviceName;
} SESSION_MOUNT_POINT_ENTRY, *PSESSION_MOUNT_POINT_ENTRY;

static BOOLEAN IsValidSessionString(__in_opt const UNICODE_STRING *Str) {
  return (BOOLEAN)(Str != NULL && Str->Buffer != NULL && Str->Length > 0 &&
                   Str->Length <= Str->MaximumLength &&
                   (Str->Length % sizeof(WCHAR)) == 0 &&
                   Str->Length <= MAXUSHORT - sizeof(WCHAR));
}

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
    if (AreSidBytesEqual(existing->OwnerSid, existing->OwnerSidLength,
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
      TargetDeviceName == NULL || !IsValidSessionString(MountPoint) ||
      !IsValidSessionString(TargetDeviceName) ||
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
                   AreSidBytesEqual(Entry->OwnerSid, Entry->OwnerSidLength,
                                    Caller->UserSid, Caller->UserSidLength));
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

static BOOLEAN IsRetryableSessionCleanupStatus(__in NTSTATUS Status) {
  return (BOOLEAN)(Status == STATUS_INSUFFICIENT_RESOURCES ||
                   Status == STATUS_NO_MEMORY ||
                   Status == STATUS_QUOTA_EXCEEDED);
}

static BOOLEAN DeleteVerifiedMountPointSymbolicLink(
    __in PUNICODE_STRING MountPoint, __in PUNICODE_STRING ExpectedTarget) {
  ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
  if (!IsValidSessionString(MountPoint) ||
      !IsValidSessionString(ExpectedTarget)) {
    return FALSE;
  }

  // Open without OBJ_FORCE_ACCESS_CHECK (matching IoDeleteSymbolicLink):
  // IoCreateSymbolicLink assigns a protected default security descriptor that
  // omits DELETE for non-elevated users, so forcing a user-mode DELETE check
  // blocks standard users from cleaning up their own stale session links.
  // Authorization is enforced by rejecting sandboxed and
  // sub-SecurityImpersonation callers, matching (SessionId, AuthenticationId,
  // OwnerSid) against a driver-recorded entry, and verifying the target on this
  // same kernel handle before marking it temporary.
  OBJECT_ATTRIBUTES objectAttributes;
  InitializeObjectAttributes(&objectAttributes, MountPoint,
                             OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL,
                             NULL);

  HANDLE linkHandle = NULL;
  NTSTATUS status = ZwOpenSymbolicLinkObject(
      &linkHandle, SYMBOLIC_LINK_QUERY | DELETE, &objectAttributes);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_("Open session mount point \"%wZ\" failed: 0x%X %s", MountPoint,
               status, DokanGetNTSTATUSStr(status));
    return IsRetryableSessionCleanupStatus(status);
  }

  USHORT targetBufferBytes = (USHORT)(ExpectedTarget->Length + sizeof(WCHAR));
  PWSTR targetBuffer = DokanAllocZero(targetBufferBytes);
  if (targetBuffer == NULL) {
    DOKAN_LOG_("Failed to allocate target buffer for \"%wZ\"", MountPoint);
    ZwClose(linkHandle);
    return TRUE;
  }

  UNICODE_STRING linkTarget;
  linkTarget.Buffer = targetBuffer;
  linkTarget.Length = 0;
  linkTarget.MaximumLength = targetBufferBytes;

  BOOLEAN shouldRetry = FALSE;
  status = ZwQuerySymbolicLinkObject(linkHandle, &linkTarget, NULL);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_("Query session mount point \"%wZ\" failed: 0x%X %s", MountPoint,
               status, DokanGetNTSTATUSStr(status));
    shouldRetry = IsRetryableSessionCleanupStatus(status);
  } else if (RtlEqualUnicodeString(&linkTarget, ExpectedTarget,
                                   /*CaseInSensitive=*/TRUE)) {
    // Make the verified handle temporary before closing so a concurrent
    // remount cannot swap the link name between check and deletion.
    status = ZwMakeTemporaryObject(linkHandle);
    if (NT_SUCCESS(status)) {
      DOKAN_LOG_("Deleted session mount point \"%wZ\" -> \"%wZ\"", MountPoint,
                 ExpectedTarget);
    } else {
      DOKAN_LOG_("ZwMakeTemporaryObject failed for \"%wZ\": 0x%X %s",
                 MountPoint, status, DokanGetNTSTATUSStr(status));
      shouldRetry = IsRetryableSessionCleanupStatus(status);
    }
  } else {
    DOKAN_LOG_(
        "Skipping session mount point \"%wZ\": target \"%wZ\" != expected "
        "\"%wZ\"",
        MountPoint, &linkTarget, ExpectedTarget);
  }

  DokanFree(targetBuffer);
  ZwClose(linkHandle);
  return shouldRetry;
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
    if (DeleteVerifiedMountPointSymbolicLink(&entry->MountPoint,
                                             &entry->TargetDeviceName)) {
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

static VOID ClearVpbDeviceObject(__in PDEVICE_OBJECT DiskDeviceObject,
                                 __in_opt PDEVICE_OBJECT ExpectedVolumeDevice) {
  KIRQL vpbIrql;
  IoAcquireVpbSpinLock(&vpbIrql);
  PVPB vpb = DiskDeviceObject->Vpb;
  if (vpb != NULL && (ExpectedVolumeDevice == NULL ||
                      vpb->DeviceObject == ExpectedVolumeDevice)) {
    ClearFlag(vpb->Flags, VPB_MOUNTED);
    SetFlag(vpb->Flags, VPB_REMOVE_PENDING);
    vpb->DeviceObject = NULL;
  }
  IoReleaseVpbSpinLock(vpbIrql);
}

static PDEVICE_OBJECT DeleteReadyVolumeDevice(
    __inout PDEVICE_ENTRY DeviceEntry, __inout PBOOLEAN CanDeleteDiskDevice) {
  PDEVICE_OBJECT volDeviceObject = DeviceEntry->VolumeDeviceObject;
  if (volDeviceObject == NULL) {
    return NULL;
  }
  DOKAN_LOG_("Counter reached the limit. ReferenceCount %lu",
             volDeviceObject->ReferenceCount);
  if (volDeviceObject->ReferenceCount != 0) {
    *CanDeleteDiskDevice = FALSE;
    DOKAN_LOG_(
        "Counter reached the limit. Can't delete the volume "
        "device. ReferenceCount %lu",
        volDeviceObject->ReferenceCount);
    return NULL;
  }
  PDEVICE_OBJECT diskDeviceObject = DeviceEntry->DiskDeviceObject;
  if (!*CanDeleteDiskDevice || diskDeviceObject == NULL) {
    DOKAN_LOG_(
        "Disk device has still some references. "
        "ReferenceCount %lu",
        diskDeviceObject != NULL ? diskDeviceObject->ReferenceCount : 0UL);
    return NULL;
  }

  PDokanVCB vcb = volDeviceObject->DeviceExtension;
  PDEVICE_OBJECT targetDeviceObject = vcb->TargetDeviceObject;

  ClearVpbDeviceObject(diskDeviceObject, volDeviceObject);
  FsRtlTeardownPerStreamContexts(&vcb->VolumeFileHeader);
  FsRtlNotifyUninitializeSync(&vcb->NotifySync);
  ExDeleteResourceLite(&vcb->Resource);

  DOKAN_LOG_("Delete the volume device. ReferenceCount %lu",
             volDeviceObject->ReferenceCount);
  IoDeleteDevice(volDeviceObject);
  DeviceEntry->VolumeDeviceObject = NULL;
  return targetDeviceObject;
}

static VOID DeleteReadyDiskDevice(__inout PDEVICE_ENTRY DeviceEntry,
                                  __in PDEVICE_OBJECT DiskDeviceObject,
                                  __in PDokanDCB Dcb) {
  DOKAN_LOG_("Delete the disk device. ReferenceCount %lu",
             DiskDeviceObject->ReferenceCount);
  if (Dcb->SymbolicLinkName != NULL) {
    DOKAN_LOG_("Delete Symbolic Name: \"%wZ\"", Dcb->SymbolicLinkName);
    NTSTATUS status = IoDeleteSymbolicLink(Dcb->SymbolicLinkName);
    if (!NT_SUCCESS(status)) {
      DOKAN_LOG_("Delete of Symbolic failed Name: %wZ %s",
                 Dcb->SymbolicLinkName, DokanGetNTSTATUSStr(status));
    }
  }
  FreeDcbNames(Dcb);
  if (InterlockedExchange(&Dcb->LogCacheCounted, 0) != 0) {
    DecrementVcbLogCacheCount();
  }
  PIO_WORKITEM deferredWorkItem = (PIO_WORKITEM)InterlockedExchangePointer(
      (PVOID volatile *)&Dcb->DeferredReleaseWorkItem, NULL);
  if (deferredWorkItem != NULL) {
    IoFreeWorkItem(deferredWorkItem);
  }
  DokanReleaseAuthContext(&Dcb->AuthContext);
  ExDeleteResourceLite(&Dcb->Resource);
  ClearVpbDeviceObject(DiskDeviceObject, NULL);
  IoDeleteDevice(DiskDeviceObject);
  DeviceEntry->DiskDeviceObject = NULL;
}

VOID DeleteDeviceDelayed(PDOKAN_GLOBAL dokanGlobal) {
  PLIST_ENTRY listHead = &dokanGlobal->DeviceDeleteList;
  PLIST_ENTRY entry;
  PLIST_ENTRY nextEntry;
  ULONG totalCount = 0;

  KeEnterCriticalRegion();
  if (!ExAcquireResourceExclusiveLite(&dokanGlobal->Resource, FALSE)) {
    KeLeaveCriticalRegion();
    DOKAN_LOG("Not able to acquire dokanGlobal->Resource");
    return;
  }

  if (IsListEmpty(listHead)) {
    ExReleaseResourceLite(&dokanGlobal->Resource);
    KeLeaveCriticalRegion();
    return;
  }

  for (entry = listHead->Flink, nextEntry = entry->Flink; entry != listHead;
       entry = nextEntry, nextEntry = entry->Flink, totalCount++) {
    PDEVICE_ENTRY deviceEntry =
        CONTAINING_RECORD(entry, DEVICE_ENTRY, ListEntry);
    DOKAN_LOG_("There is a device for delayed delete. Counter %lu",
               deviceEntry->Counter);

    BOOLEAN canDeleteDiskDevice = FALSE;
    PDokanDCB dcb = NULL;
    PDEVICE_OBJECT diskDeviceObject = deviceEntry->DiskDeviceObject;
    if (diskDeviceObject != NULL) {
      canDeleteDiskDevice = diskDeviceObject->ReferenceCount == 0;
      dcb = diskDeviceObject->DeviceExtension;
      InterlockedIncrement((LONG *)&deviceEntry->Counter);
    }

    // Ensure that each device waits a minimum number of ticks so pending
    // requests can finish before removal (3 is a heuristic threshold).
    if (deviceEntry->Counter > 3) {
      PDEVICE_OBJECT targetDeviceObject =
          DeleteReadyVolumeDevice(deviceEntry, &canDeleteDiskDevice);
      if (diskDeviceObject != NULL && dcb != NULL && canDeleteDiskDevice) {
        DeleteReadyDiskDevice(deviceEntry, diskDeviceObject, dcb);
      }
      if (targetDeviceObject != NULL) {
        ObDereferenceObject(targetDeviceObject);
      }
    }

    if (deviceEntry->VolumeDeviceObject == NULL &&
        deviceEntry->DiskDeviceObject == NULL) {
      RemoveEntryList(&deviceEntry->ListEntry);
      InitializeListHead(&deviceEntry->ListEntry);
      DokanFree(deviceEntry);
    }
  }

  DOKAN_LOG_("Total devices to delete in the list %lu", totalCount);

  ExReleaseResourceLite(&dokanGlobal->Resource);
  KeLeaveCriticalRegion();
}

KSTART_ROUTINE DokanDeleteDeviceThread;
VOID DokanDeleteDeviceThread(__in PVOID pdokanGlobal)
/*++

Routine Description:

checks wheter pending IRP is timeout or not each DOKAN_CHECK_INTERVAL

--*/
{
  NTSTATUS status;
  KTIMER timer;
  PVOID pollevents[2];
  LARGE_INTEGER timeout = {0};
  BOOLEAN waitObj = TRUE;
  PDOKAN_GLOBAL dokanGlobal = pdokanGlobal;

  DOKAN_LOG("Start");

  KeInitializeTimerEx(&timer, SynchronizationTimer);

  pollevents[0] = (PVOID)&dokanGlobal->KillDeleteDeviceEvent;
  pollevents[1] = (PVOID)&timer;

  KeSetTimerEx(&timer, timeout, DOKAN_CHECK_INTERVAL, NULL);

  while (waitObj) {
    status = KeWaitForMultipleObjects(2, pollevents, WaitAny, Executive,
                                      KernelMode, FALSE, NULL, NULL);

    if (!NT_SUCCESS(status) || status == STATUS_WAIT_0) {
      DOKAN_LOG("Catched KillEvent");
      // KillEvent or something error is occurred
      waitObj = FALSE;
    } else {
      DeleteDeviceDelayed(dokanGlobal);
    }
  }

  KeCancelTimer(&timer);

  DOKAN_LOG("Stop");

  PsTerminateSystemThread(STATUS_SUCCESS);
}

NTSTATUS
DokanStartDeleteDeviceThread(__in PDOKAN_GLOBAL dokanGlobal) {
  return DokanStartSystemThread(
      (PKSTART_ROUTINE)DokanDeleteDeviceThread, dokanGlobal,
      &dokanGlobal->KillDeleteDeviceEvent, &dokanGlobal->DeviceDeleteThread);
}

// Caller must hold DokanGlobal->MountPointListLock exclusively inside a
// critical region. A non-empty MountPoint matches together with SessionId; an
// empty MountPoint matches by DeviceName and ignores SessionId.
// clang-format off
_Ret_maybenull_
_When_(return != NULL && ExclusiveLock,
       _Acquires_exclusive_lock_(return->Resource))
_When_(return != NULL && !ExclusiveLock,
       _Acquires_shared_lock_(return->Resource))
static PMOUNT_ENTRY FindMountEntryLocked(__in PDOKAN_GLOBAL DokanGlobal,
                                         __in PCWSTR MountPoint,
                                         __in ULONG SessionId,
                                         __in PCWSTR DeviceName,
                                         __in BOOLEAN ExclusiveLock) {
  // clang-format on
  PMOUNT_ENTRY mountEntry = NULL;
  PLIST_ENTRY listEntry;
  PMOUNT_ENTRY mountEntryLookup = NULL;
  PDOKAN_CONTROL dokanControlLookup = NULL;
  BOOLEAN useMountPoint = (MountPoint[0] != L'\0');
  BOOLEAN isSessionIdMatch = FALSE;
  DOKAN_INIT_LOGGER(logger, DokanGlobal->DeviceObject->DriverObject, 0);

  ASSERT(KeAreApcsDisabled());
  ASSERT(ExIsResourceAcquiredExclusiveLite(&DokanGlobal->MountPointListLock));

  DokanLogInfo(&logger, L"Finding mount entry; mount point = %s.", MountPoint);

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
          (wcscmp(MountPoint, dokanControlLookup->MountPoint) == 0)) {
        DokanLogInfo(&logger, L"Found entry with matching mount point.");
        mountEntry = mountEntryLookup;
        break;
      }
      DokanLogInfo(&logger, L"Skipping entry with non-matching mount point: %s",
                   dokanControlLookup->MountPoint);
    } else if (wcscmp(DeviceName, dokanControlLookup->DeviceName) == 0) {
      DokanLogInfo(&logger, L"Found entry with matching device name: %s",
                   dokanControlLookup->DeviceName);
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
    DokanLogInfo(&logger, L"Mount entry found: %s -> %s",
                 mountEntry->MountControl.MountPoint,
                 mountEntry->MountControl.DeviceName);
  } else {
    DokanLogInfo(&logger, L"No mount entry found.");
  }

  return mountEntry;
}

VOID RemoveMountEntry(__in PDOKAN_GLOBAL DokanGlobal,
                      __in PDOKAN_CONTROL DokanControl) {
  KeEnterCriticalRegion();
  ExAcquireResourceExclusiveLite(&DokanGlobal->MountPointListLock, TRUE);

  // Refetch under MountPointListLock so removal and deletion observe the
  // canonical MountPointListLock -> MOUNT_ENTRY.Resource lock order without
  // racing a concurrent FindMountEntry caller.
  PMOUNT_ENTRY mountEntry = FindMountEntryLocked(
      DokanGlobal, DokanControl->MountPoint, DokanControl->SessionId,
      DokanControl->DeviceName, /*ExclusiveLock=*/TRUE);
  if (!mountEntry) {
    // Already removed
    ExReleaseResourceLite(&DokanGlobal->MountPointListLock);
    KeLeaveCriticalRegion();
    return;
  }
  RemoveEntryList(&mountEntry->ListEntry);
  InitializeListHead(&mountEntry->ListEntry);
  ExReleaseResourceLite(&mountEntry->Resource);
  ExDeleteResourceLite(&mountEntry->Resource);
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

static BOOLEAN IsVcbVpbMounted(__in PDEVICE_OBJECT DiskDeviceObject) {
  KIRQL oldIrql;
  IoAcquireVpbSpinLock(&oldIrql);
  PVPB vpb = DiskDeviceObject->Vpb;
  BOOLEAN mounted = (vpb != NULL) ? IsFlagOn(vpb->Flags, VPB_MOUNTED) : TRUE;
  IoReleaseVpbSpinLock(oldIrql);
  return mounted;
}

BOOLEAN IsMounted(__in PDEVICE_OBJECT DeviceObject) {
  if (DeviceObject == NULL || DeviceObject->DeviceExtension == NULL)
    return FALSE;

  PDokanDCB dcb = DeviceObject->DeviceExtension;
  if (GetIdentifierType(dcb) == DCB) {
    UCHAR lockTag = 0;
    if (!NT_SUCCESS(IoAcquireRemoveLock(&dcb->RemoveLock, &lockTag))) {
      return FALSE;
    }
    PDokanVCB vcb =
        (PDokanVCB)ReadPointerAcquire((PVOID const volatile *)&dcb->Vcb);
    BOOLEAN mounted = (vcb != NULL && GetIdentifierType(vcb) == VCB &&
                       IsFlagOn(vcb->Flags, VCB_MOUNTED)) &&
                      IsVcbVpbMounted(DeviceObject);
    IoReleaseRemoveLock(&dcb->RemoveLock, &lockTag);
    return mounted;
  }

  PDokanVCB vcb = DeviceObject->DeviceExtension;
  if (GetIdentifierType(vcb) != VCB || !IsFlagOn(vcb->Flags, VCB_MOUNTED)) {
    return FALSE;
  }
  return IsVcbVpbMounted(vcb->Dcb->DeviceObject);
}

BOOLEAN IsDeletePending(__in PDEVICE_OBJECT DeviceObject) {
  PDokanDCB dcb;

  if (DeviceObject == NULL) {
    DOKAN_LOG("DeviceObject is null");
    return TRUE;
  }

  if (DeviceObject->Vpb == NULL && DeviceObject->DeviceExtension == NULL &&
      DeviceObject->Characteristics == 0) {
    DOKAN_LOG("This device seems to be deleted");
    return TRUE;
  }

  dcb = DeviceObject->DeviceExtension;
  if (dcb == NULL)
    return TRUE;

  if (GetIdentifierType(dcb) == DCB) {

    if (IsFlagOn(dcb->Flags, DCB_DELETE_PENDING)) {
      DOKAN_LOG("Delete is pending for this device");
      return TRUE;
    }
  }

  if (DeviceObject->DeviceObjectExtension &&
      DeviceObject->DeviceObjectExtension->ExtensionFlags &
          (DOE_UNLOAD_PENDING | DOE_DELETE_PENDING | DOE_REMOVE_PENDING |
           DOE_REMOVE_PROCESSED)) {
    DOKAN_LOG("This device is deleted");
    return TRUE;
  }

  return FALSE;
}

BOOLEAN IsUnmountPending(__in PDEVICE_OBJECT DeviceObject) {

  PDokanVCB vcb;
  PDokanDCB dcb;

  if (DeviceObject == NULL)
    return FALSE;

  dcb = DeviceObject->DeviceExtension;

  if (dcb == NULL)
    return FALSE;

  if (GetIdentifierType(dcb) == DCB) {
    PDEVICE_OBJECT referencedVol = DokanTryReferenceVcbDevice(dcb);
    if (referencedVol == NULL) {
      return IsDeletePending(DeviceObject);
    }
    BOOLEAN pending = IsDeletePending(DeviceObject) ||
                      IsUnmountPendingVcb(referencedVol->DeviceExtension);
    ObDereferenceObjectDeferDelete(referencedVol);
    return pending;
  }
  vcb = DeviceObject->DeviceExtension;
  return IsDeletePending(DeviceObject) || IsUnmountPendingVcb(vcb);
}

BOOLEAN IsUnmountPendingVcb(__in PDokanVCB vcb) {

  if (vcb == NULL) {
    return FALSE;
  }

  if (GetIdentifierType(vcb) == VCB) {
    if (IsFlagOn(vcb->Flags, VCB_DISMOUNT_PENDING)) {
      DOKAN_LOG("Volume is dismounting");
      return TRUE;
    }
    return IsDeletePending(vcb->Dcb->DeviceObject);
  }

  return FALSE;
}

// clang-format off
_Ret_maybenull_
_When_(return != NULL && ExclusiveLock,
       _Acquires_exclusive_lock_(return->Resource))
_When_(return != NULL && !ExclusiveLock,
       _Acquires_shared_lock_(return->Resource))
PMOUNT_ENTRY FindMountEntry(__in PDOKAN_GLOBAL DokanGlobal,
                            __in PDOKAN_CONTROL DokanControl,
                            __in BOOLEAN ExclusiveLock) {
  // clang-format on
  ASSERT(KeAreApcsDisabled());
  ExAcquireResourceExclusiveLite(&DokanGlobal->MountPointListLock, TRUE);
  PMOUNT_ENTRY mountEntry = FindMountEntryLocked(
      DokanGlobal, DokanControl->MountPoint, DokanControl->SessionId,
      DokanControl->DeviceName, ExclusiveLock);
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
                                  __in PUNICODE_STRING DiskDeviceName,
                                  __in BOOLEAN ExclusiveLock) {
  // clang-format on
  ASSERT(KeAreApcsDisabled());
  if (DiskDeviceName == NULL || DiskDeviceName->Buffer == NULL ||
      DiskDeviceName->Length == 0 ||
      (DiskDeviceName->Length % sizeof(WCHAR)) != 0 ||
      DiskDeviceName->Length >
          RTL_FIELD_SIZE(DOKAN_CONTROL, DeviceName) - sizeof(WCHAR)) {
    return NULL;
  }
  WCHAR deviceName[RTL_FIELD_SIZE(DOKAN_CONTROL, DeviceName) / sizeof(WCHAR)] =
      {0};
  RtlCopyMemory(deviceName, DiskDeviceName->Buffer, DiskDeviceName->Length);
  ExAcquireResourceExclusiveLite(&DokanGlobal->MountPointListLock, TRUE);
  PMOUNT_ENTRY mountEntry = FindMountEntryLocked(
      DokanGlobal, L"", DOKAN_GLOBAL_SESSION_ID, deviceName, ExclusiveLock);
  ExReleaseResourceLite(&DokanGlobal->MountPointListLock);
  return mountEntry;
}

#if DOKAN_ENABLE_OPTIONAL_FSCTLS
static ULONG BoundedWideByteLength(__in PCWSTR Str, __in SIZE_T MaxChars) {
  SIZE_T chars = 0;
  if (!NT_SUCCESS(RtlStringCchLengthW(Str, MaxChars, &chars))) {
    chars = MaxChars;
  }
  return (ULONG)(chars * sizeof(WCHAR));
}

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
  ULONG mpBytes = BoundedWideByteLength(Control->MountPoint,
                                        RTL_NUMBER_OF(Control->MountPoint));
  ULONG uncBytes =
      BoundedWideByteLength(Control->UNCName, RTL_NUMBER_OF(Control->UNCName));
  ULONG devBytes = BoundedWideByteLength(Control->DeviceName,
                                         RTL_NUMBER_OF(Control->DeviceName));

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
  entry->Type = Control->Type;
  entry->SessionId = Control->SessionId;
  entry->MountOptions = Control->MountOptions;
  entry->MountPointOffset = mpOffset;
  entry->MountPointLength = mpBytes;
  entry->UNCNameOffset = uncOffset;
  entry->UNCNameLength = uncBytes;
  entry->DeviceNameOffset = devOffset;
  entry->DeviceNameLength = devBytes;
  if (mpBytes > 0) {
    RtlCopyMemory(entryBase + mpOffset, Control->MountPoint, mpBytes);
  }
  if (uncBytes > 0) {
    RtlCopyMemory(entryBase + uncOffset, Control->UNCName, uncBytes);
  }
  if (devBytes > 0) {
    RtlCopyMemory(entryBase + devOffset, Control->DeviceName, devBytes);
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

  BOOLEAN isAdmin =
      SeSinglePrivilegeCheck(RtlConvertLongToLuid(SE_IMPERSONATE_PRIVILEGE),
                             RequestContext->Irp->RequestorMode);

  ULONG sessionId = GetCurrentSessionId(RequestContext);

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

  status = IoCreateDeviceSecure(DriverObject,         // DriverObject
                                sizeof(DOKAN_GLOBAL), // DeviceExtensionSize
                                &deviceName,          // DeviceName
                                FILE_DEVICE_UNKNOWN,  // DeviceType
                                0,                    // DeviceCharacteristics
                                FALSE,                // Not Exclusive
                                &sddl,                // Default SDDL String
                                NULL,                 // Device Class GUID
                                &deviceObject);       // DeviceObject

  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_("IoCreateDevice returned 0x%x %s", status,
              DokanGetNTSTATUSStr(status));
    return status;
  }
  DOKAN_LOG_("\"%wZ\" created", &deviceName);

  // Create supported file system device types and register them

  status = IoCreateDeviceSecure(DriverObject,      // DriverObject
                                0,                 // DeviceExtensionSize
                                &fsDiskDeviceName, // DeviceName
                                FILE_DEVICE_DISK_FILE_SYSTEM, // DeviceType
                                0,                    // DeviceCharacteristics
                                FALSE,                // Not Exclusive
                                &sddl,                // Default SDDL String
                                NULL,                 // Device Class GUID
                                &fsDiskDeviceObject); // DeviceObject

  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_("IoCreateDevice Disk FileSystem failed: 0x%x %s", status,
              DokanGetNTSTATUSStr(status));
    IoDeleteDevice(deviceObject);
    return status;
  }
  DOKAN_LOG_("DokanDiskFileSystemDevice: \"%wZ\" created", &fsDiskDeviceName);

  status = IoCreateDeviceSecure(DriverObject,    // DriverObject
                                0,               // DeviceExtensionSize
                                &fsCdDeviceName, // DeviceName
                                FILE_DEVICE_CD_ROM_FILE_SYSTEM, // DeviceType
                                0,                  // DeviceCharacteristics
                                FALSE,              // Not Exclusive
                                &sddl,              // Default SDDL String
                                NULL,               // Device Class GUID
                                &fsCdDeviceObject); // DeviceObject

  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_("IoCreateDevice Cd FileSystem failed: 0x%x %s", status,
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

  InitializeListHead(&dokanGlobal->MountPointList);
  InitializeListHead(&dokanGlobal->DeviceDeleteList);
#if DOKAN_ENABLE_OPTIONAL_FSCTLS
  ExInitializeFastMutex(&dokanGlobal->SessionMountPointLock);
  InitializeListHead(&dokanGlobal->SessionMountPointList);
  dokanGlobal->SessionMountPointCount = 0;
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS
  status = ExInitializeResourceLite(&dokanGlobal->Resource);
  BOOLEAN resourceInit = NT_SUCCESS(status);
  BOOLEAN mountPointLockInit = FALSE;
  BOOLEAN mountManagerLockInit = FALSE;
  if (resourceInit) {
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

  KeInitializeEvent(&dokanGlobal->KillDeleteDeviceEvent, NotificationEvent,
                    FALSE);
  status = DokanStartDeleteDeviceThread(dokanGlobal);
  if (!NT_SUCCESS(status)) {
    ExDeleteResourceLite(&dokanGlobal->Resource);
    ExDeleteResourceLite(&dokanGlobal->MountPointListLock);
    ExDeleteResourceLite(&dokanGlobal->MountManagerLock);
    IoDeleteSymbolicLink(&symbolicLinkName);
    IoDeleteDevice(fsDiskDeviceObject);
    IoDeleteDevice(fsCdDeviceObject);
    IoDeleteDevice(deviceObject);
    return status;
  }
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

  //
  // The initialization is complete.
  //
  ClearFlag(fsDiskDeviceObject->Flags, DO_DEVICE_INITIALIZING);
  ClearFlag(fsCdDeviceObject->Flags, DO_DEVICE_INITIALIZING);

  // Register file systems
  IoRegisterFileSystem(fsDiskDeviceObject);
  IoRegisterFileSystem(fsCdDeviceObject);

  *DokanGlobal = dokanGlobal;
  return STATUS_SUCCESS;
}

typedef struct _DOKAN_MOUNT_POINT_SYS_CONTEXT {
  PDokanDCB Dcb;
  PUNICODE_STRING MountPoint;
} DOKAN_MOUNT_POINT_SYS_CONTEXT, *PDOKAN_MOUNT_POINT_SYS_CONTEXT;

KSTART_ROUTINE DokanCreateMountPointSysProc;
VOID DokanCreateMountPointSysProc(__in PVOID Context) {
  PDOKAN_MOUNT_POINT_SYS_CONTEXT ctx = Context;

  if (IsUnmountPending(ctx->Dcb->DeviceObject)) {
    DOKAN_LOG("Device was in meantime deleted");
    return;
  }
  NTSTATUS status =
      IoCreateSymbolicLink(ctx->MountPoint, ctx->Dcb->DiskDeviceName);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_("IoCreateSymbolicLink for mount point \"%wZ\" failed: 0x%X %s",
               ctx->MountPoint, status, DokanGetNTSTATUSStr(status));
  }
}

// This function is deprecated and should not be used if MountManager & ResolveMountConflicts
// semantics are flagged on. The volume arrival notification should be
// sufficient and more correct in that case.
VOID DokanCreateMountPoint(__in PDokanDCB Dcb) {
  DOKAN_INIT_LOGGER(logger, Dcb->DriverObject, IRP_MJ_FILE_SYSTEM_CONTROL);
  PUNICODE_STRING mountPoint = NULL;
  NTSTATUS status = DokanCopyDcbMountPoint(Dcb, &mountPoint);
  if (!NT_SUCCESS(status)) {
    DokanLogError(&logger, status,
                  L"Failed to snapshot mount point for creation.");
    return;
  }
  if (mountPoint == NULL) {
    DokanLogInfo(&logger, L"Mount point string is empty.");
    return;
  }
  if (Dcb->UseMountManager) {
    DokanSendVolumeCreatePoint(Dcb->DriverObject, Dcb->DiskDeviceName,
                               mountPoint);
  } else {
    DokanLogInfo(&logger, L"Not using Mount Manager.");
    DOKAN_MOUNT_POINT_SYS_CONTEXT ctx = {Dcb, mountPoint};
    if (Dcb->MountGlobally) {
      // Run DokanCreateMountPointSysProc synchronously in a system thread.
      RunAsSystem(DokanCreateMountPointSysProc, &ctx);
    } else {
      DokanCreateMountPointSysProc(&ctx);
    }
  }
  DokanFreeUnicodeString(mountPoint);
}

static BOOLEAN DeleteMountPointSymbolicLink(__in PUNICODE_STRING MountPoint) {
  if (MountPoint == NULL || MountPoint->Length <= 0) {
    DOKAN_LOG("Mount Point is null");
    return FALSE;
  }

  DOKAN_LOG_("Delete Mount Point Symbolic Name: %wZ", MountPoint);
  NTSTATUS status = IoDeleteSymbolicLink(MountPoint);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_("Delete Mount Point failed Symbolic Name: %wZ %s", MountPoint,
               DokanGetNTSTATUSStr(status));
    return FALSE;
  }
  return TRUE;
}

KSTART_ROUTINE DokanDeleteMountPointSysProc;
VOID DokanDeleteMountPointSysProc(__in PVOID Context) {
  PDOKAN_MOUNT_POINT_SYS_CONTEXT ctx = Context;
  if (DeleteMountPointSymbolicLink(ctx->MountPoint)) {
    DOKAN_LOG_("Delete Mount Point Symbolic Name: \"%wZ\"", ctx->MountPoint);
    return;
  }
#if DOKAN_ENABLE_OPTIONAL_FSCTLS
  DokanRecordSessionMountPoint(ctx->Dcb->Global, ctx->Dcb->SessionId,
                               &ctx->Dcb->AuthContext, ctx->MountPoint,
                               ctx->Dcb->DiskDeviceName);
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS
}

static VOID DeleteDirectoryReparseMountPoint(
    __in_opt PREQUEST_CONTEXT RequestContext, __in PDokanDCB Dcb,
    __in_opt PUNICODE_STRING MountPoint, __in NTSTATUS CopyStatus,
    __in PDOKAN_LOGGER Logger) {
  if (!NT_SUCCESS(CopyStatus) || MountPoint == NULL) {
    DokanLogError(Logger, CopyStatus,
                  L"Failed to snapshot mount point for deletion.");
  } else {
    // Remove the actual reparse point on our directory mount point.
    ULONG removeReparseInputlength = 0;
    PCHAR removeReparseInput = CreateRemoveReparsePointRequest(
        RequestContext, &removeReparseInputlength);
    if (removeReparseInput != NULL) {
      SendDirectoryFsctl(Dcb->DeviceObject->DriverObject, RequestContext,
                         MountPoint, FSCTL_DELETE_REPARSE_POINT,
                         removeReparseInput, removeReparseInputlength);
      DokanFree(removeReparseInput);
    }
  }
  // Inform MountManager we are removing the reparse point.
  NotifyDirectoryMountPointDeleted(Dcb, MountPoint);
  // Remove the device from MountManager DB that should no longer have a
  // mount point attached.
  DokanSendVolumeDeletePoints(NULL, Dcb->DiskDeviceName);
}

VOID DokanDeleteMountPoint(__in_opt PREQUEST_CONTEXT RequestContext,
                           __in PDokanDCB Dcb) {
  DOKAN_INIT_LOGGER(logger, Dcb->DeviceObject->DriverObject, 0);
  BOOLEAN useMountManager = (BOOLEAN)(Dcb->UseMountManager != 0);
  BOOLEAN hasMountPoint = FALSE;
  BOOLEAN isDriveLetter = FALSE;
  BOOLEAN hasPersistentLink = FALSE;
  BOOLEAN needCopy = FALSE;
  PUNICODE_STRING mountPoint = NULL;
  NTSTATUS copyStatus = STATUS_SUCCESS;

  KeEnterCriticalRegion();
  ExAcquireResourceSharedLite(&Dcb->Resource, TRUE);
  hasMountPoint =
      (BOOLEAN)(Dcb->MountPoint != NULL && Dcb->MountPoint->Length > 0);
  if (hasMountPoint) {
    isDriveLetter = IsMountPointDriveLetter(Dcb->MountPoint);
    hasPersistentLink = (BOOLEAN)(Dcb->PersistentSymbolicLinkName != NULL);
    // Skip duplicating MountPoint for MountManager drive-letter deletion,
    // which only passes immutable DiskDeviceName, so unmount stays OOM-safe.
    needCopy =
        (BOOLEAN)(!useMountManager || (!isDriveLetter && hasPersistentLink));
  }
  if (needCopy) {
    mountPoint = DokanAllocDuplicateString(Dcb->MountPoint);
    if (mountPoint == NULL) {
      copyStatus = STATUS_INSUFFICIENT_RESOURCES;
    }
  }
  ExReleaseResourceLite(&Dcb->Resource);
  KeLeaveCriticalRegion();

  if (!hasMountPoint) {
    return;
  }
  if (useMountManager) {
    Dcb->UseMountManager = FALSE;  // To avoid recursive call
    if (isDriveLetter) {
      DokanLogInfo(&logger,
                   L"Issuing a clean mount manager delete for device \"%wZ\"",
                   Dcb->DiskDeviceName);
      // This is the correct way to do it. It makes the mount manager forget
      // the volume rather than leaving a do-not-assign record.
      DokanSendVolumeDeletePoints(NULL, Dcb->DiskDeviceName);
    } else if (hasPersistentLink) {
      DeleteDirectoryReparseMountPoint(RequestContext, Dcb, mountPoint,
                                       copyStatus, &logger);
    }
    DokanFreeUnicodeString(mountPoint);
    return;
  }
  if (!NT_SUCCESS(copyStatus) || mountPoint == NULL) {
    DokanLogError(&logger, copyStatus,
                  L"Failed to snapshot mount point for deletion.");
    return;
  }
  DOKAN_MOUNT_POINT_SYS_CONTEXT ctx = {Dcb, mountPoint};
  if (Dcb->MountGlobally) {
    // Run DokanDeleteMountPointSysProc synchronously in a system thread.
    RunAsSystem(DokanDeleteMountPointSysProc, &ctx);
  } else {
    DOKAN_LOG(
        "Device mounted for current session only so run "
        "DokanDeleteMountPointSysProc without System thread.");
    DokanDeleteMountPointSysProc(&ctx);
  }
  DokanFreeUnicodeString(mountPoint);
}

//#define DOKAN_NET_PROVIDER

NTSTATUS
DokanSetVolumeSecurity(__in PDEVICE_OBJECT DeviceObject,
                       __in PSECURITY_DESCRIPTOR SecurityDescriptor) {
  NTSTATUS status = STATUS_SUCCESS;
  HANDLE deviceHandle = 0;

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

  isNetworkFileSystem = DokanIsNetworkFileSystem(DeviceType);
  __try {
    DokanLogInfo(&logger,
                 L"Creating disk device; mount point = %s; mount ID = %ul",
                 MountPoint, MountId);
    diskDeviceNameBuf = DokanAllocZero(MAXIMUM_FILENAME_LENGTH * sizeof(WCHAR));
    symbolicLinkNameBuf =
        DokanAllocZero(MAXIMUM_FILENAME_LENGTH * sizeof(WCHAR));
    mountPointBuf = DokanAllocZero(MAXIMUM_FILENAME_LENGTH * sizeof(WCHAR));
    if (diskDeviceNameBuf == NULL || symbolicLinkNameBuf == NULL ||
        mountPointBuf == NULL) {
      status = DokanLogError(&logger, STATUS_INSUFFICIENT_RESOURCES,
          L"Could not allocate buffers while creating disk device.");
      __leave;
    }
    if (!DokanNormalizeMountPoint(MountPoint, mountPointBuf,
                                  MAXIMUM_FILENAME_LENGTH)) {
      status =
          DokanLogError(&logger, STATUS_INVALID_PARAMETER,
                        L"Invalid mount point while creating disk device.");
      __leave;
    }

    // make DeviceName and SymboliLink
    if (isNetworkFileSystem) {
#ifdef DOKAN_NET_PROVIDER
      RtlStringCchCopyW(diskDeviceNameBuf, MAXIMUM_FILENAME_LENGTH,
                        DOKAN_NET_DEVICE_NAME);
      RtlStringCchCopyW(symbolicLinkNameBuf, MAXIMUM_FILENAME_LENGTH,
                        DOKAN_NET_SYMBOLIC_LINK_NAME);
#else
      RtlStringCchCopyW(diskDeviceNameBuf, MAXIMUM_FILENAME_LENGTH,
                        DOKAN_NET_DEVICE_NAME);
      RtlStringCchCatW(diskDeviceNameBuf, MAXIMUM_FILENAME_LENGTH, BaseGuid);
      RtlStringCchCopyW(symbolicLinkNameBuf, MAXIMUM_FILENAME_LENGTH,
                        DOKAN_NET_SYMBOLIC_LINK_NAME);
      RtlStringCchCatW(symbolicLinkNameBuf, MAXIMUM_FILENAME_LENGTH, BaseGuid);
#endif

    } else {
      RtlStringCchCopyW(diskDeviceNameBuf, MAXIMUM_FILENAME_LENGTH,
                        DOKAN_DISK_DEVICE_NAME);
      RtlStringCchCatW(diskDeviceNameBuf, MAXIMUM_FILENAME_LENGTH, BaseGuid);
      RtlStringCchCopyW(symbolicLinkNameBuf, MAXIMUM_FILENAME_LENGTH,
                        DOKAN_SYMBOLIC_LINK_NAME);
      RtlStringCchCatW(symbolicLinkNameBuf, MAXIMUM_FILENAME_LENGTH, BaseGuid);
    }

    RtlInitUnicodeString(&diskDeviceName, diskDeviceNameBuf);

    //
    // Create DeviceObject for the Disk Device
    //
    if (!isNetworkFileSystem) {
      status =
          IoCreateDeviceSecure(DriverObject,          // DriverObject
                               sizeof(DokanDCB),      // DeviceExtensionSize
                               &diskDeviceName,       // DeviceName
                               FILE_DEVICE_DISK,      // DeviceType
                               DeviceCharacteristics, // DeviceCharacteristics
                               FALSE,                 // Not Exclusive
                               &sddl,                 // Default SDDL String
                               NULL,                  // Device Class GUID
                               &diskDeviceObject);    // DeviceObject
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
      DokanLogError(&logger, status,
          (isNetworkFileSystem
              ? L"IoCreateDevice(FILE_DEVICE_UNKNOWN) failed."
              : L"IoCreateDeviceSecure(FILE_DEVICE_DISK) failed."));
      __leave;
    }

    if (VolumeSecurityDescriptor != NULL) {
      status = DokanSetVolumeSecurity(diskDeviceObject,
                                      VolumeSecurityDescriptor);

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
    KeInitializeEvent(&dcb->KillEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&dcb->ForceTimeoutEvent, NotificationEvent, FALSE);
    IoInitializeRemoveLock(&dcb->RemoveLock, TAG, 0, 0);
    ExInitializeRundownProtection(&dcb->CancelWorkRundown);
    //
    // Establish user-buffer access method.
    //
    diskDeviceObject->Flags |= DO_DIRECT_IO;

    // initialize Event and Event queue
    DokanInitIrpList(&dcb->PendingIrp, /*EventEnabled=*/FALSE);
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
    dcb->UseMountManager = UseMountManager;
    if (mountPointBuf[0] != L'\0' && isNetworkFileSystem) {
      dcb->UseMountManager = FALSE;
    }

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
    DokanLogInfo(&logger, L"SymbolicLink: \"%wZ\" -> \"%wZ\" created",
                 dcb->SymbolicLinkName, dcb->DiskDeviceName);

    // Mark devices as initialized
    diskDeviceObject->Flags &= ~DO_DEVICE_INITIALIZING;

    // Prepare the DOKAN_CONTROL struct that the caller will add to the mount
    // list.
    RtlZeroMemory(DokanControl, sizeof(DOKAN_CONTROL));
    RtlStringCchCopyW(DokanControl->DeviceName,
                      sizeof(DokanControl->DeviceName) / sizeof(WCHAR),
                      diskDeviceNameBuf);
    RtlStringCchCopyW(DokanControl->MountPoint,
                      sizeof(DokanControl->MountPoint) / sizeof(WCHAR),
                      mountPointBuf);
    if (UNCName != NULL) {
      RtlStringCchCopyW(DokanControl->UNCName,
                        sizeof(DokanControl->UNCName) / sizeof(WCHAR), UNCName);
    }
    DokanControl->Dcb = dcb;
    DokanControl->DiskDeviceObject = diskDeviceObject;
    DokanControl->Type = DeviceType;
    DokanControl->SessionId = dcb->SessionId;
  } __finally {
    if (!created) {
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

VOID DokanDeleteDeviceObject(__in_opt PREQUEST_CONTEXT RequestContext,
                             __in PDokanDCB Dcb) {
  PDokanVCB vcb;
  DOKAN_CONTROL dokanControl;
  PMOUNT_ENTRY mountEntry = NULL;
  DOKAN_INIT_LOGGER(logger, Dcb->DeviceObject->DriverObject, 0);

  PAGED_CODE();

  UNREFERENCED_PARAMETER(RequestContext);

  vcb = Dcb->Vcb;

  if (Dcb->SymbolicLinkName == NULL) {
    DokanLogInfo(&logger, L"Symbolic name already deleted.");
    return;
  }

  DokanLogInfo(&logger, L"Deleting device object.");
  RtlZeroMemory(&dokanControl, sizeof(DOKAN_CONTROL));
  RtlCopyMemory(dokanControl.DeviceName, Dcb->DiskDeviceName->Buffer,
                Dcb->DiskDeviceName->Length);
  dokanControl.SessionId = Dcb->SessionId;
  KeEnterCriticalRegion();
  mountEntry =
      FindMountEntry(Dcb->Global, &dokanControl, /*ExclusiveLock=*/FALSE);
  if (mountEntry != NULL) {
    ExReleaseResourceLite(&mountEntry->Resource);
    KeLeaveCriticalRegion();
    DokanMaybeDeregisterUncProvider(Dcb);
    DokanLogInfo(&logger, L"Removing mount entry.");
    RemoveMountEntry(Dcb->Global, &dokanControl);
  } else {
    KeLeaveCriticalRegion();
    DOKAN_LOG_FINE_IRP(RequestContext, "Cannot found associated mount entry.");
  }

  if (Dcb->MountedDeviceInterfaceName.Buffer != NULL) {
    DokanLogInfo(&logger,
                 L"Changing interface state to false for mounted device \"%wZ\"",
                 &Dcb->MountedDeviceInterfaceName);
    IoSetDeviceInterfaceState(&Dcb->MountedDeviceInterfaceName, FALSE);

    RtlFreeUnicodeString(&Dcb->MountedDeviceInterfaceName);
    RtlInitUnicodeString(&Dcb->MountedDeviceInterfaceName, NULL);
  }
  if (Dcb->DiskDeviceInterfaceName.Buffer != NULL) {
    DokanLogInfo(&logger,
                 L"Changing interface state to false for disk device \"%wZ\"",
                 &Dcb->DiskDeviceInterfaceName);
    IoSetDeviceInterfaceState(&Dcb->DiskDeviceInterfaceName, FALSE);

    RtlFreeUnicodeString(&Dcb->DiskDeviceInterfaceName);
    RtlInitUnicodeString(&Dcb->DiskDeviceInterfaceName, NULL);
  }

  PDEVICE_OBJECT volumeDeviceObject = NULL;

  if (vcb != NULL) {
    DOKAN_LOG_FINE_IRP(RequestContext, "FCB allocated: %d", vcb->FcbAllocated);
    DOKAN_LOG_FINE_IRP(RequestContext, "FCB     freed: %d", vcb->FcbFreed);
    DOKAN_LOG_FINE_IRP(RequestContext, "CCB allocated: %d", vcb->CcbAllocated);
    DOKAN_LOG_FINE_IRP(RequestContext, "CCB     freed: %d", vcb->CcbFreed);

    CleanDokanLogEntry(vcb);

    DokanLogInfo(&logger, L"Deleting volume device object.");
    volumeDeviceObject = vcb->DeviceObject;
  } else if (InterlockedExchange(&Dcb->LogCacheCounted, 0) != 0) {
    DecrementVcbLogCacheCount();
  }

  InsertDeviceToDelete(Dcb->Global, Dcb->DeviceObject, volumeDeviceObject);

  DokanLogInfo(&logger, L"Finished deleting device.");
}
