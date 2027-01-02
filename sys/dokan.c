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
#include "util/str.h"

#include <mountmgr.h>

static RTL_AVL_COMPARE_ROUTINE DokanProbeFcbAvlCompare;
static RTL_AVL_ALLOCATE_ROUTINE DokanProbeFcbAvlAllocate;
static RTL_AVL_FREE_ROUTINE DokanProbeFcbAvlFree;
static size_t DokanProbeFcbAvlNodeSize();
static BOOLEAN DokanIsAtLeastWin10Build(
    __in const RTL_OSVERSIONINFOW *OsVersion, __in ULONG MinBuild);
static PFN_FSRTL_OPLOCK_BREAK_H2 DokanResolveFsRtlOplockBreakH2(
    __in const RTL_OSVERSIONINFOW *OsVersion);
#if DOKAN_ENABLE_OPTIONAL_FSCTLS
static ULONG DokanGenerateInitialMountId(VOID);
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS

#ifdef ALLOC_PRAGMA
#pragma alloc_text(INIT, DriverEntry)
#pragma alloc_text(INIT, DokanProbeFcbAvlCompare)
#pragma alloc_text(INIT, DokanProbeFcbAvlAllocate)
#pragma alloc_text(INIT, DokanProbeFcbAvlFree)
#pragma alloc_text(INIT, DokanProbeFcbAvlNodeSize)
#pragma alloc_text(INIT, DokanIsAtLeastWin10Build)
#pragma alloc_text(INIT, DokanResolveFsRtlOplockBreakH2)
#if DOKAN_ENABLE_OPTIONAL_FSCTLS
#pragma alloc_text(INIT, DokanGenerateInitialMountId)
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS
#pragma alloc_text(PAGE, DokanUnload)
#endif

LOOKASIDE_LIST_EX g_DokanCCBLookasideList;
LOOKASIDE_LIST_EX g_DokanFCBLookasideList;
LOOKASIDE_LIST_EX g_DokanFcbAvlNodeLookasideList;
size_t g_DokanFcbAvlNodeSize = 0;
BOOLEAN g_FixFileNameForReparseMountPoint;
BOOLEAN g_SupportsMountMgrVolumeRemoval;
PFN_FSRTL_OPLOCK_BREAK_H2 g_FsRtlOplockBreakH2 = NULL;
PDEVICE_OBJECT g_DokanGlobalDeviceObject = NULL;

static BOOLEAN DokanIsAtLeastWin10Build(
    __in const RTL_OSVERSIONINFOW *OsVersion, __in ULONG MinBuild) {
  return (BOOLEAN)(OsVersion->dwMajorVersion > 10 ||
                   (OsVersion->dwMajorVersion == 10 &&
                    (OsVersion->dwMinorVersion > 0 ||
                     OsVersion->dwBuildNumber >= MinBuild)));
}

static PFN_FSRTL_OPLOCK_BREAK_H2 DokanResolveFsRtlOplockBreakH2(
    __in const RTL_OSVERSIONINFOW *OsVersion) {
  // WDK ntifs.h declares FsRtlOplockBreakH2 and
  // OPLOCK_FLAG_BREAKING_FOR_SHARING_VIOLATION under NTDDI_WIN10_FE
  // (Windows Server 2022, build 20348).
  if (!DokanIsAtLeastWin10Build(OsVersion, 20348)) {
    return NULL;
  }
  UNICODE_STRING routineName;
  RtlInitUnicodeString(&routineName, L"FsRtlOplockBreakH2");
#pragma warning(push)
#pragma warning(disable : 4055)  // PVOID to function pointer
  PFN_FSRTL_OPLOCK_BREAK_H2 routine =
      (PFN_FSRTL_OPLOCK_BREAK_H2)MmGetSystemRoutineAddress(&routineName);
#pragma warning(pop)
  return routine;
}

// Strict leaf spinlock guarding DokanResourceDebugInfo fields when
// LockDebugEnabled is TRUE, so DokanLockWarn snapshots a coherent
// (ExclusiveOwnerThread, ExclusiveOwnerThreadId, ExclusiveLockSite) tuple
// without adding per-FCB/VCB storage. Never call logging, ERESOURCE, or
// pageable routines while held.
static KSPIN_LOCK g_DokanLockDebugSpinLock;

LOOKASIDE_LIST_EX DokanIrpEntryLookasideList;

FAST_IO_DISPATCH FastIoDispatch;
FAST_IO_CHECK_IF_POSSIBLE DokanFastIoCheckIfPossible;

BOOLEAN
DokanFastIoCheckIfPossible(__in PFILE_OBJECT FileObject,
                           __in PLARGE_INTEGER FileOffset, __in ULONG Length,
                           __in BOOLEAN Wait, __in ULONG LockKey,
                           __in BOOLEAN CheckForReadOperation,
                           __out PIO_STATUS_BLOCK IoStatus,
                           __in PDEVICE_OBJECT DeviceObject) {
  UNREFERENCED_PARAMETER(FileObject);
  UNREFERENCED_PARAMETER(FileOffset);
  UNREFERENCED_PARAMETER(Length);
  UNREFERENCED_PARAMETER(Wait);
  UNREFERENCED_PARAMETER(LockKey);
  UNREFERENCED_PARAMETER(CheckForReadOperation);
  UNREFERENCED_PARAMETER(IoStatus);
  UNREFERENCED_PARAMETER(DeviceObject);

  DOKAN_LOG_("FileObject=%p", FileObject);
  return FALSE;
}

BOOLEAN
DokanFastIoRead(__in PFILE_OBJECT FileObject, __in PLARGE_INTEGER FileOffset,
                __in ULONG Length, __in BOOLEAN Wait, __in ULONG LockKey,
                __in PVOID Buffer, __out PIO_STATUS_BLOCK IoStatus,
                __in PDEVICE_OBJECT DeviceObject) {
  UNREFERENCED_PARAMETER(FileObject);
  UNREFERENCED_PARAMETER(FileOffset);
  UNREFERENCED_PARAMETER(Length);
  UNREFERENCED_PARAMETER(Wait);
  UNREFERENCED_PARAMETER(LockKey);
  UNREFERENCED_PARAMETER(Buffer);
  UNREFERENCED_PARAMETER(IoStatus);
  UNREFERENCED_PARAMETER(DeviceObject);

  DOKAN_LOG_("FileObject=%p", FileObject);
  return FALSE;
}

// Acquires Fcb->MainResource exclusively for section synchronization. When
// WaitForPendingOverwrite is TRUE (SyncTypeCreateSection), releases
// MainResource while waiting for any in-flight destructive create
// (FILE_OVERWRITE / FILE_OVERWRITE_IF / FILE_SUPERSEDE) or non-paging
// FileEndOfFileInformation / FileAllocationInformation request to complete so
// new sections cannot be created over pre-truncation file contents.
static VOID DokanAcquireFcbForSectionSync(
    __in PDokanFCB Fcb, __in BOOLEAN WaitForPendingOverwrite) {
  DokanFCBLockRW(Fcb);
  if (WaitForPendingOverwrite) {
    while (ReadAcquire(&Fcb->PendingOverwriteCount) > 0) {
      DokanFCBUnlock(Fcb);
      KeWaitForSingleObject(&Fcb->OverwriteDoneEvent, Executive, KernelMode,
                            /*Alertable=*/FALSE, /*Timeout=*/NULL);
      DokanFCBLockRW(Fcb);
    }
  }
  KeLeaveCriticalRegion();
}

FAST_IO_ACQUIRE_FILE DokanAcquireForCreateSection;
VOID DokanAcquireForCreateSection(__in PFILE_OBJECT FileObject) {
  PDokanCCB ccb = (PDokanCCB)FileObject->FsContext2;
  if (ccb != NULL) {
    DokanAcquireFcbForSectionSync(ccb->Fcb, /*WaitForPendingOverwrite=*/TRUE);
  }
  DOKAN_LOG_("FileObject=%p CCB=%p", FileObject, ccb);
}

FAST_IO_RELEASE_FILE DokanReleaseForCreateSection;
VOID DokanReleaseForCreateSection(__in PFILE_OBJECT FileObject) {
  PDokanCCB ccb = (PDokanCCB)FileObject->FsContext2;
  if (ccb != NULL) {
    KeEnterCriticalRegion();
    DokanFCBUnlock(ccb->Fcb);
  }

  DOKAN_LOG_("FileObject=%p CCB=%p", FileObject, ccb);
}

FAST_IO_ACQUIRE_FOR_CCFLUSH DokanAcquireForCcFlush;
NTSTATUS DokanAcquireForCcFlush(__in PFILE_OBJECT FileObject,
                                __in PDEVICE_OBJECT DeviceObject) {
  // This does the same locking that the FsRtlAcquireFileForCcFlushEx call
  // within CcFlushCache would be doing, if we did not bother implementing
  // this function. The only point of implementing it is because our specific
  // incantation for acquiring the same locks will get this instrumented when
  // enable lock debugging is on. In places where we need the FCB lock more
  // broadly, we acquire it at the CcFlushCache call site.
  UNREFERENCED_PARAMETER(DeviceObject);
  PDokanCCB ccb = (PDokanCCB)FileObject->FsContext2;
  if (ccb != NULL) {
    if (ExIsResourceAcquiredSharedLite(ccb->Fcb->AdvancedFCBHeader.Resource)) {
      DokanFCBLockRO(ccb->Fcb);
    } else {
      DokanFCBLockRW(ccb->Fcb);
    }
    DokanPagingIoLockRO(ccb->Fcb);
    // Both of the lock acquisition calls above enter a critical region. We want
    // to leave the critical region index at the value we had on entry.
    KeLeaveCriticalRegion();
    KeLeaveCriticalRegion();
  }
  return STATUS_SUCCESS;
}

FAST_IO_RELEASE_FOR_CCFLUSH DokanReleaseForCcFlush;
NTSTATUS DokanReleaseForCcFlush(__in PFILE_OBJECT FileObject,
                                __in PDEVICE_OBJECT DeviceObject) {
  // See the comment in DokanAcquireForCcFlush.
  UNREFERENCED_PARAMETER(DeviceObject);
  PDokanCCB ccb = (PDokanCCB)FileObject->FsContext2;
  if (ccb != NULL) {
    // Both of the unlock calls below expect to be in their own critical region
    // index.
    KeEnterCriticalRegion();
    KeEnterCriticalRegion();
    DokanPagingIoUnlock(ccb->Fcb);
    DokanFCBUnlock(ccb->Fcb);
  }
  return STATUS_SUCCESS;
}

NTSTATUS
DokanFilterCallbackAcquireForCreateSection(__in PFS_FILTER_CALLBACK_DATA
                                               CallbackData,
                                           __out PVOID *CompletionContext) {
  PDokanCCB ccb;

  UNREFERENCED_PARAMETER(CompletionContext);


  ccb = CallbackData->FileObject->FsContext2;
  DOKAN_LOG_("CCB=%p", ccb);
  BOOLEAN isCreateSection =
      (BOOLEAN)(CallbackData->Parameters.AcquireForSectionSynchronization
                    .SyncType == SyncTypeCreateSection);
  if (ccb != NULL) {
    DokanAcquireFcbForSectionSync(ccb->Fcb, isCreateSection);
  }

  if (ccb == NULL || !isCreateSection) {
    return STATUS_FSFILTER_OP_COMPLETED_SUCCESSFULLY;
  } else if (ccb->Fcb->ShareAccess.Writers == 0) {
    return STATUS_FILE_LOCKED_WITH_ONLY_READERS;
  } else {
    return STATUS_FILE_LOCKED_WITH_WRITERS;
  }
}

BOOLEAN
DokanLookasideCreate(__in LOOKASIDE_LIST_EX *pCache, __in size_t cbElement) {
  NTSTATUS Status = ExInitializeLookasideListEx(
      pCache, NULL, NULL, NonPagedPoolNx, 0, cbElement, TAG, 0);

  if (!NT_SUCCESS(Status)) {
    DOKAN_LOG_("ExInitializeLookasideListEx failed, Status (0x%x) %s", Status,
               DokanGetNTSTATUSStr(Status));
    return FALSE;
  }

  return TRUE;
}

static VOID DokanDeleteGlobalResources(__inout PDOKAN_GLOBAL DokanGlobal) {
  InterlockedExchangePointer((PVOID volatile *)&g_DokanGlobalDeviceObject,
                             NULL);
#if DOKAN_ENABLE_OPTIONAL_FSCTLS
  DokanDrainSessionMountPoints(DokanGlobal);
  if (DokanGlobal->RegistryPath.Buffer != NULL) {
    DokanFree(DokanGlobal->RegistryPath.Buffer);
    RtlInitUnicodeString(&DokanGlobal->RegistryPath, NULL);
  }
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS

  // Delete ERESOURCEs embedded in deviceObject->DeviceExtension before
  // IoDeleteDevice or ObDereferenceObject can free dokanGlobal.
  ExDeleteResourceLite(&DokanGlobal->VcbListLock);
  ExDeleteResourceLite(&DokanGlobal->Resource);
  ExDeleteResourceLite(&DokanGlobal->MountPointListLock);
  ExDeleteResourceLite(&DokanGlobal->MountManagerLock);
}

VOID DokanTeardownGlobalDevices(__in PDOKAN_GLOBAL DokanGlobal,
                                __in BOOLEAN DeferResourceDelete) {
  WCHAR symbolicLinkBuf[] = DOKAN_GLOBAL_SYMBOLIC_LINK_NAME;
  UNICODE_STRING symbolicLinkName;
  PDEVICE_OBJECT fsDiskDeviceObject = DokanGlobal->FsDiskDeviceObject;
  PDEVICE_OBJECT fsCdDeviceObject = DokanGlobal->FsCdDeviceObject;
  PDEVICE_OBJECT deviceObject = DokanGlobal->DeviceObject;

  RtlInitUnicodeString(&symbolicLinkName, symbolicLinkBuf);
  IoDeleteSymbolicLink(&symbolicLinkName);

  if (DokanGlobal->FsRegistered) {
    IoUnregisterFileSystem(fsDiskDeviceObject);
    IoUnregisterFileSystem(fsCdDeviceObject);
    DokanGlobal->FsRegistered = FALSE;
  }

  IoDeleteDevice(fsDiskDeviceObject);
  IoDeleteDevice(fsCdDeviceObject);

#if DOKAN_ENABLE_OPTIONAL_FSCTLS
  if (DeferResourceDelete) {
    // Pin deviceObject across the final control-handle close so DokanUnload can
    // delete DokanGlobal's embedded ERESOURCEs before dropping this reference.
    ObReferenceObject(deviceObject);
    InterlockedExchange(&DokanGlobal->UnloadState, DglGlobalDevicesDeleted);
    IoDeleteDevice(deviceObject);
    return;
  }
#else
  UNREFERENCED_PARAMETER(DeferResourceDelete);
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS

  DokanDeleteGlobalResources(DokanGlobal);
  IoDeleteDevice(deviceObject);
}

VOID CleanupGlobalDiskDevice(PDOKAN_GLOBAL dokanGlobal) {
  DokanTeardownGlobalDevices(dokanGlobal, FALSE);
}

static RTL_GENERIC_COMPARE_RESULTS
DokanProbeFcbAvlCompare(struct _RTL_AVL_TABLE *Table, PVOID FirstStruct,
                        PVOID SecondStruct) {
  UNREFERENCED_PARAMETER(Table);
  UNREFERENCED_PARAMETER(FirstStruct);
  UNREFERENCED_PARAMETER(SecondStruct);
  return GenericEqual;
}

static PVOID DokanProbeFcbAvlAllocate(struct _RTL_AVL_TABLE *Table,
                                      CLONG ByteSize) {
  if (Table->TableContext != NULL) {
    *(size_t *)Table->TableContext = (size_t)ByteSize;
  }
  return NULL;
}

static VOID DokanProbeFcbAvlFree(struct _RTL_AVL_TABLE *Table, PVOID Buffer) {
  UNREFERENCED_PARAMETER(Table);
  UNREFERENCED_PARAMETER(Buffer);
}

// Probes the opaque RTL_AVL_TABLE node allocation size from the running kernel
// once at driver load so g_DokanFcbAvlNodeLookasideList never depends on an
// undocumented TABLE_ENTRY_HEADER layout.
static size_t DokanProbeFcbAvlNodeSize() {
  RTL_AVL_TABLE probeTable;
  size_t nodeSize = 0;
  PDokanFCB dummyFcb = NULL;
  BOOLEAN newElement = FALSE;

  RtlInitializeGenericTableAvl(&probeTable, DokanProbeFcbAvlCompare,
                               DokanProbeFcbAvlAllocate, DokanProbeFcbAvlFree,
                               &nodeSize);
  (VOID) RtlInsertElementGenericTableAvl(&probeTable, &dummyFcb,
                                         sizeof(PDokanFCB), &newElement);
  return nodeSize;
}

#if DOKAN_ENABLE_OPTIONAL_FSCTLS
// Mix a fresh UUID and performance counter into the starting MountId on every
// load when rebootless unload is compiled in. This prevents a same-boot reload
// from reusing a prior volume GUID against Mount Manager records retained on
// builds before Windows 10 2004 (build 19041) or after a failed removal
// notification, as well as stale per-session symbolic links left behind when
// FSCTL_UNLOAD drains SessionMountPointList.
static ULONG DokanGenerateInitialMountId(VOID) {
  GUID seed;
  RtlZeroMemory(&seed, sizeof(seed));
  (VOID) ExUuidCreate(&seed);
  LARGE_INTEGER counter = KeQueryPerformanceCounter(NULL);
  ULONG words[6];
  RtlCopyMemory(words, &seed, sizeof(seed));
  RtlCopyMemory(&words[4], &counter.QuadPart, sizeof(counter.QuadPart));
  ULONG hash = 2166136261u;
  for (ULONG i = 0; i < RTL_NUMBER_OF(words); ++i) {
    hash ^= words[i];
    hash *= 16777619u;
  }
  // Keep MountId well below MAXULONG so increments do not wrap to the zero
  // sentinel written into EVENT_DRIVER_INFO on mount failure.
  return hash & 0x7FFFFFFFu;
}
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS

NTSTATUS
DriverEntry(__in PDRIVER_OBJECT DriverObject, __in PUNICODE_STRING RegistryPath)

/*++

Routine Description:

        This routine gets called by the system to initialize the driver.

Arguments:

        DriverObject    - the system supplied driver object.
        RegistryPath    - the system supplied registry path for this driver.

Return Value:

        NTSTATUS

--*/

{
  NTSTATUS status;
  FS_FILTER_CALLBACKS filterCallbacks;
  PDOKAN_GLOBAL dokanGlobal = NULL;

#if !DOKAN_ENABLE_OPTIONAL_FSCTLS
  UNREFERENCED_PARAMETER(RegistryPath);
#endif  // !DOKAN_ENABLE_OPTIONAL_FSCTLS

  // Initialize driver runtime first so ExAllocatePoolZero detects native pool
  // zeroing support before any pool allocation or logging occurs.
  ExInitializeDriverRuntime(DrvRtPoolNxOptIn);
  KeInitializeSpinLock(&g_DokanLockDebugSpinLock);

  // Initialize log entry list first before any log.
  InitializeListHead(&g_DokanLogEntryList.Log);
  status = ExInitializeResourceLite(&g_DokanLogEntryList.Resource);
  if (!NT_SUCCESS(status)) {
    DOKAN_NO_CACHE_LOG("ExInitializeResourceLite failed for log cache");
    return status;
  }

#if DBG
  DOKAN_LOG_("ver.%x, %s %s", DOKAN_DRIVER_VERSION, __DATE__,
            __TIME__);
#endif

#if DOKAN_ENABLE_OPTIONAL_FSCTLS
  if (RegistryPath == NULL || RegistryPath->Buffer == NULL ||
      RegistryPath->Length == 0 ||
      RegistryPath->Length > RegistryPath->MaximumLength ||
      (RegistryPath->Length % sizeof(WCHAR)) != 0 ||
      RegistryPath->Length > 0xFFFFu - sizeof(WCHAR)) {
    DOKAN_LOG("Invalid RegistryPath supplied to DriverEntry");
    DokanShutdownLogCache();
    return STATUS_INVALID_PARAMETER;
  }
  USHORT registryPathMaxLength = (USHORT)(RegistryPath->Length + sizeof(WCHAR));
  PWCH registryPathBuffer = DokanAllocZero(registryPathMaxLength);
  if (registryPathBuffer == NULL) {
    DOKAN_LOG("Failed to allocate RegistryPath copy");
    DokanShutdownLogCache();
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  RtlCopyMemory(registryPathBuffer, RegistryPath->Buffer, RegistryPath->Length);
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS

  // Detect OS build capabilities before creating devices or seeding MountId.
  // RtlIsNtDdiVersionAvailable rejects any nonzero SPVERSION_MASK or
  // SUBVERSION_MASK byte and therefore returns FALSE for NTDDI_WIN10_RS4+
  // constants (0x0A000005 and later).
  RTL_OSVERSIONINFOW osVersion;
  RtlZeroMemory(&osVersion, sizeof(osVersion));
  osVersion.dwOSVersionInfoSize = sizeof(osVersion);
  if (NT_SUCCESS(RtlGetVersion(&osVersion))) {
    g_FixFileNameForReparseMountPoint =
        (BOOLEAN)(osVersion.dwMajorVersion < 10 ||
                  (osVersion.dwMajorVersion == 10 &&
                   osVersion.dwMinorVersion == 0 &&
                   osVersion.dwBuildNumber < 17134));
    // Require Windows 10 2004 (build 19041) or later. Although WDK mountmgr.h
    // declares IOCTL_MOUNTMGR_VOLUME_REMOVAL_NOTIFICATION under
    // NTDDI_WIN10_RS5 (17763), Server 2019 (17763.3650) does not release the
    // Mount Manager record for manually registered non-PnP volumes.
    g_SupportsMountMgrVolumeRemoval =
        DokanIsAtLeastWin10Build(&osVersion, 19041);
    g_FsRtlOplockBreakH2 = DokanResolveFsRtlOplockBreakH2(&osVersion);
  } else {
    g_FixFileNameForReparseMountPoint = TRUE;
    g_SupportsMountMgrVolumeRemoval = FALSE;
    g_FsRtlOplockBreakH2 = NULL;
  }

  status = DokanCreateGlobalDiskDevice(DriverObject, &dokanGlobal);

  if (!NT_SUCCESS(status)) {
#if DOKAN_ENABLE_OPTIONAL_FSCTLS
    DokanFree(registryPathBuffer);
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS
    DokanShutdownLogCache();
    return status;
  }

#if DOKAN_ENABLE_OPTIONAL_FSCTLS
  dokanGlobal->RegistryPath.Buffer = registryPathBuffer;
  dokanGlobal->RegistryPath.Length = RegistryPath->Length;
  dokanGlobal->RegistryPath.MaximumLength = registryPathMaxLength;
  dokanGlobal->MountId = DokanGenerateInitialMountId();
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS
  //
  // Set up dispatch entry points for the driver.
  //
  DriverObject->DriverUnload = DokanUnload;

  DriverObject->MajorFunction[IRP_MJ_CREATE] = DokanBuildRequest;
  DriverObject->MajorFunction[IRP_MJ_CLOSE] = DokanBuildRequest;
  DriverObject->MajorFunction[IRP_MJ_CLEANUP] = DokanBuildRequest;

  DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = DokanBuildRequest;
  DriverObject->MajorFunction[IRP_MJ_FILE_SYSTEM_CONTROL] = DokanBuildRequest;
  DriverObject->MajorFunction[IRP_MJ_DIRECTORY_CONTROL] = DokanBuildRequest;

  DriverObject->MajorFunction[IRP_MJ_QUERY_INFORMATION] = DokanBuildRequest;
  DriverObject->MajorFunction[IRP_MJ_SET_INFORMATION] = DokanBuildRequest;

  DriverObject->MajorFunction[IRP_MJ_QUERY_VOLUME_INFORMATION] =
      DokanBuildRequest;
  DriverObject->MajorFunction[IRP_MJ_SET_VOLUME_INFORMATION] =
      DokanBuildRequest;

  DriverObject->MajorFunction[IRP_MJ_READ] = DokanBuildRequest;
  DriverObject->MajorFunction[IRP_MJ_WRITE] = DokanBuildRequest;
  DriverObject->MajorFunction[IRP_MJ_FLUSH_BUFFERS] = DokanBuildRequest;

  DriverObject->MajorFunction[IRP_MJ_SHUTDOWN] = DokanBuildRequest;

  DriverObject->MajorFunction[IRP_MJ_LOCK_CONTROL] = DokanBuildRequest;

  DriverObject->MajorFunction[IRP_MJ_QUERY_SECURITY] = DokanBuildRequest;
  DriverObject->MajorFunction[IRP_MJ_SET_SECURITY] = DokanBuildRequest;

  RtlZeroMemory(&FastIoDispatch, sizeof(FAST_IO_DISPATCH));

  // Dokan is an uncached FSD (it never calls CcInitializeCacheMap, so
  // FileObject->PrivateCacheMap is always NULL). Leave the Cache Manager
  // FastIoRead, FastIoWrite, MdlRead, MdlReadComplete, PrepareMdlWrite, and
  // MdlWriteComplete slots NULL so callers fall back to the IRP path instead of
  // invoking FsRtl* helpers that expect an initialized cache map.
  FastIoDispatch.SizeOfFastIoDispatch = sizeof(FAST_IO_DISPATCH);
  FastIoDispatch.FastIoCheckIfPossible = DokanFastIoCheckIfPossible;
  FastIoDispatch.AcquireFileForNtCreateSection = DokanAcquireForCreateSection;
  FastIoDispatch.ReleaseFileForNtCreateSection = DokanReleaseForCreateSection;
  FastIoDispatch.AcquireForCcFlush = DokanAcquireForCcFlush;
  FastIoDispatch.ReleaseForCcFlush = DokanReleaseForCcFlush;

  DriverObject->FastIoDispatch = &FastIoDispatch;

  RtlZeroMemory(&filterCallbacks, sizeof(FS_FILTER_CALLBACKS));

  // only be used by filter driver?
  filterCallbacks.SizeOfFsFilterCallbacks = sizeof(FS_FILTER_CALLBACKS);
  filterCallbacks.PreAcquireForSectionSynchronization =
      DokanFilterCallbackAcquireForCreateSection;

  status =
      FsRtlRegisterFileSystemFilterCallbacks(DriverObject, &filterCallbacks);

  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_("  FsRtlRegisterFileSystemFilterCallbacks returned 0x%x %s",
              status, DokanGetNTSTATUSStr(status));
    CleanupGlobalDiskDevice(dokanGlobal);
    DokanShutdownLogCache();
    return status;
  }

  g_DokanFcbAvlNodeSize = DokanProbeFcbAvlNodeSize();
  if (g_DokanFcbAvlNodeSize == 0) {
    DOKAN_LOG("DokanProbeFcbAvlNodeSize failed");
    CleanupGlobalDiskDevice(dokanGlobal);
    DokanShutdownLogCache();
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  struct {
    PLOOKASIDE_LIST_EX List;
    size_t ElementSize;
    PCSTR Name;
  } lookasideLists[] = {
      {&DokanIrpEntryLookasideList, sizeof(IRP_ENTRY),
       "DokanIrpEntryLookasideList"},
      {&g_DokanCCBLookasideList, sizeof(DokanCCB), "g_DokanCCBLookasideList"},
      {&g_DokanFCBLookasideList, sizeof(DokanFCB), "g_DokanFCBLookasideList"},
      {&g_DokanFcbAvlNodeLookasideList, g_DokanFcbAvlNodeSize,
       "g_DokanFcbAvlNodeLookasideList"},
  };
  for (size_t i = 0; i < RTL_NUMBER_OF(lookasideLists); ++i) {
    if (!DokanLookasideCreate(lookasideLists[i].List,
                              lookasideLists[i].ElementSize)) {
      DOKAN_LOG_("DokanLookasideCreate %s failed", lookasideLists[i].Name);
      for (size_t j = i; j > 0; --j) {
        ExDeleteLookasideListEx(lookasideLists[j - 1].List);
      }
      CleanupGlobalDiskDevice(dokanGlobal);
      DokanShutdownLogCache();
      return STATUS_INSUFFICIENT_RESOURCES;
    }
  }

  DOKAN_LOG_(
      "%s FixFileNameForReparseMountPoint=%d SupportsMountMgrVolumeRemoval=%d "
      "HasFsRtlOplockBreakH2=%d",
      DokanGetNTSTATUSStr(status), g_FixFileNameForReparseMountPoint,
      g_SupportsMountMgrVolumeRemoval, g_FsRtlOplockBreakH2 != NULL);

  DokanRegisterGlobalFileSystems(dokanGlobal);

  return (status);
}

VOID DokanUnload(__in PDRIVER_OBJECT DriverObject)
/*++

Routine Description:

        This routine gets called to remove the driver from the system.

Arguments:

        DriverObject    - the system supplied driver object.

Return Value:

        NTSTATUS

--*/

{
  PAGED_CODE();

  PDEVICE_OBJECT deviceObject = (PDEVICE_OBJECT)ReadPointerAcquire(
      (PVOID const volatile *)&g_DokanGlobalDeviceObject);
  if (deviceObject == NULL) {
    for (PDEVICE_OBJECT cur = DriverObject->DeviceObject; cur != NULL;
         cur = cur->NextDevice) {
      if (cur->DeviceExtension != NULL &&
          GetIdentifierType(cur->DeviceExtension) == DGL) {
        deviceObject = cur;
        break;
      }
    }
  }
  if (deviceObject != NULL) {
    PDOKAN_GLOBAL dokanGlobal = deviceObject->DeviceExtension;
    DokanScanForDismountedVcb(dokanGlobal);
    ASSERT(ReadAcquire64(&dokanGlobal->StagedWriteBytes) == 0);
#if DOKAN_ENABLE_OPTIONAL_FSCTLS
    if (ReadAcquire(&dokanGlobal->UnloadState) == DglGlobalDevicesDeleted) {
      ASSERT(ReadAcquire(&dokanGlobal->ActiveWorkItems) == 0);
      ASSERT(ReadAcquire(&dokanGlobal->ActiveDiskDevices) == 0);
      ASSERT(ReadAcquire(&dokanGlobal->ActiveControlHandles) == 0);
      DOKAN_LOG("Release already-deleted Global DeviceObject");
      DokanDeleteGlobalResources(dokanGlobal);
      ObDereferenceObject(deviceObject);
    } else
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS
    {
      DOKAN_LOG("Delete Global DeviceObject");
      CleanupGlobalDiskDevice(dokanGlobal);
    }
  }

  ExDeleteLookasideListEx(&DokanIrpEntryLookasideList);

  ExDeleteLookasideListEx(&g_DokanCCBLookasideList);
  ExDeleteLookasideListEx(&g_DokanFCBLookasideList);
  ExDeleteLookasideListEx(&g_DokanFcbAvlNodeLookasideList);

  DokanShutdownLogCache();
  DOKAN_NO_CACHE_LOG("All resources released");
}

NTSTATUS
DokanDispatchShutdown(__in PREQUEST_CONTEXT RequestContext) {
  // PAGED_CODE();

  UNREFERENCED_PARAMETER(RequestContext);

  // A driver does not receive an IRP_MJ_SHUTDOWN request for a device
  // object unless it registers to do so with either
  // IoRegisterShutdownNotification or
  // IoRegisterLastChanceShutdownNotification. We do not call those
  // functions and therefore should not get the IRP

  return STATUS_SUCCESS;
}

BOOLEAN
DokanNoOpAcquire(__in PVOID Fcb, __in BOOLEAN Wait) {
  UNREFERENCED_PARAMETER(Fcb);
  UNREFERENCED_PARAMETER(Wait);

  ASSERT(IoGetTopLevelIrp() == NULL);

  IoSetTopLevelIrp((PIRP)FSRTL_CACHE_TOP_LEVEL_IRP);

  DOKAN_LOG("ToplevelIrp changed to FSRTL_CACHE_TOP_LEVEL_IRP");

  return TRUE;
}

VOID DokanNoOpRelease(__in PVOID Fcb) {
  ASSERT(IoGetTopLevelIrp() == (PIRP)FSRTL_CACHE_TOP_LEVEL_IRP);

  IoSetTopLevelIrp(NULL);

  UNREFERENCED_PARAMETER(Fcb);

  DOKAN_LOG("ToplevelIrp restored to NULL");
}

NTSTATUS DokanCheckOplock(
    __in PDokanFCB Fcb,
    __in PIRP Irp,
    __in_opt PVOID Context,
    __in_opt POPLOCK_WAIT_COMPLETE_ROUTINE CompletionRoutine,
    __in_opt POPLOCK_FS_PREPOST_IRP PostIrpRoutine) {
  // FsRtlCheckOplock may raise expected NTSTATUS exceptions (such as
  // STATUS_INSUFFICIENT_RESOURCES when allocating an oplock wait record).
  // FsRtl allocates the wait record before invoking PostIrpRoutine or queuing
  // the IRP, so the caller retains ownership of Irp and Context on a caught
  // exception. Convert those to a failure status while letting unexpected
  // exceptions (such as STATUS_ACCESS_VIOLATION) continue searching.
  NTSTATUS status = STATUS_UNSUCCESSFUL;
  __try {
    status = FsRtlCheckOplock(DokanGetFcbOplock(Fcb), Irp, Context,
                              CompletionRoutine, PostIrpRoutine);
  } __except (FsRtlIsNtstatusExpected((NTSTATUS)GetExceptionCode())
                  ? EXCEPTION_EXECUTE_HANDLER
                  : EXCEPTION_CONTINUE_SEARCH) {
    status = (NTSTATUS)GetExceptionCode();
    if (NT_SUCCESS(status)) {
      status = STATUS_UNSUCCESSFUL;
    }
  }
  return status;
}

VOID DokanCompleteIrpRequest(__in PIRP Irp, __in NTSTATUS Status) {
  if (Status == STATUS_PENDING) {
    return;
  }
  Irp->IoStatus.Status = Status;
  if (DokanTrySignalSyncWait(Irp, Status)) {
    return;
  }
  IoCompleteRequest(Irp, IO_NO_INCREMENT);
}

NTSTATUS DokanNotifyReportChangeForVcb(__in PREQUEST_CONTEXT RequestContext,
                                       __in PDokanVCB Vcb,
                                       __in PUNICODE_STRING FileName,
                                       __in ULONG FilterMatch,
                                       __in ULONG Action) {
  USHORT nameOffset;

  if (Vcb == NULL || FileName == NULL || FileName->Buffer == NULL ||
      FileName->Length < sizeof(WCHAR) ||
      (FileName->Length % sizeof(WCHAR)) != 0) {
    return STATUS_INVALID_PARAMETER;
  }

  // Alternate streams are supposed to use a different set of action
  // and filter values, but we do not expect the caller to be aware of this.
  if (DokanSearchUnicodeStringChar(FileName, L':') != -1) {  // FileStream

    // Convert file action to stream action
    switch (Action) {
      case FILE_ACTION_ADDED:
        Action = FILE_ACTION_ADDED_STREAM;
        break;
      case FILE_ACTION_REMOVED:
        Action = FILE_ACTION_REMOVED_STREAM;
        break;
      case FILE_ACTION_MODIFIED:
        Action = FILE_ACTION_MODIFIED_STREAM;
        break;
      default:
        break;
    }

    // Convert file flag to stream flag
    if (FlagOn(FilterMatch,
               FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_FILE_NAME))
      SetFlag(FilterMatch, FILE_NOTIFY_CHANGE_STREAM_NAME);
    if (FlagOn(FilterMatch, FILE_NOTIFY_CHANGE_SIZE))
      SetFlag(FilterMatch, FILE_NOTIFY_CHANGE_STREAM_SIZE);
    if (FlagOn(FilterMatch, FILE_NOTIFY_CHANGE_LAST_WRITE))
      SetFlag(FilterMatch, FILE_NOTIFY_CHANGE_STREAM_WRITE);

    // Cleanup file flag converted
    ClearFlag(FilterMatch, ~(FILE_NOTIFY_CHANGE_STREAM_NAME |
                             FILE_NOTIFY_CHANGE_STREAM_SIZE |
                             FILE_NOTIFY_CHANGE_STREAM_WRITE));
  }

  const size_t fileNameChars = FileName->Length / sizeof(WCHAR);

  // Search the last "\" before the final code unit and calculate the byte
  // offset of the leaf component.
  nameOffset = (USHORT)DokanCoreFindLastUtf16Char(
      (const uint16_t *)FileName->Buffer, FileName->Length, (uint16_t)'\\',
      fileNameChars - 1u, /*after_match=*/true);
  nameOffset *= sizeof(WCHAR);  // Offset is in bytes

  __try {
    // Hold DirNotifyNameLock shared while FsRtlNotifyFullReportChange walks
    // uncopied &Fcb->FileName entries in DirNotifyList. Release in an inner
    // __finally before __except logs or returns STATUS_OBJECT_NAME_INVALID so
    // callers such as DokanHandleNotifyPath can acquire Vcb->Resource RW
    // without inverting lock order.
    DokanResourceLockRO(&Vcb->DirNotifyNameLock);
    __try {
      FsRtlNotifyFullReportChange(Vcb->NotifySync, &Vcb->DirNotifyList,
                                  (PSTRING)FileName, nameOffset,
                                  NULL,  // StreamName
                                  NULL,  // NormalizedParentName
                                  FilterMatch, Action,
                                  NULL);  // TargetContext
    } __finally {
      DokanResourceUnlock(&Vcb->DirNotifyNameLock);
    }
  } __except (GetExceptionCode() == STATUS_ACCESS_VIOLATION
                  ? EXCEPTION_EXECUTE_HANDLER
                  : EXCEPTION_CONTINUE_SEARCH) {
    DOKAN_INIT_LOGGER(logger, Vcb->Dcb->DriverObject, 0);
    try {
      // This case is attested in the wild but very rare. We don't know why it
      // happens.
      return DokanLogError(
          &logger, STATUS_OBJECT_NAME_INVALID,
          L"Access violation in file change notification for \"%wZ\".",
          FileName);
    } __except (GetExceptionCode() == STATUS_ACCESS_VIOLATION
                    ? EXCEPTION_EXECUTE_HANDLER
                    : EXCEPTION_CONTINUE_SEARCH) {
      // This is not a case we think ever happens, but we may as well not
      // crash if it does.
      return DokanLogError(
          &logger, STATUS_INVALID_PARAMETER,
          L"Access violation on the file name passed in a notification.");
    }
  }
  DOKAN_LOG_FINE_IRP(RequestContext,
                     "VCB=%p NameOffset=%x FilterMatch=%x Action=%x Success",
                     Vcb, nameOffset, FilterMatch, Action);
  return STATUS_SUCCESS;
}

NTSTATUS DokanNotifyReportChange0(__in PREQUEST_CONTEXT RequestContext,
                                  __in PDokanFCB Fcb,
                                  __in PUNICODE_STRING FileName,
                                  __in ULONG FilterMatch, __in ULONG Action) {
  ASSERT(Fcb != NULL);
  return DokanNotifyReportChangeForVcb(RequestContext, Fcb->Vcb, FileName,
                                       FilterMatch, Action);
}

// DokanNotifyReportChange should be called with the Fcb at least share-locked.
// due to the ro access to the FileName field.
NTSTATUS DokanNotifyReportChange(__in PREQUEST_CONTEXT RequestContext,
                                 __in PDokanFCB Fcb,
                                 __in ULONG FilterMatch,
                                 __in ULONG Action) {
  ASSERT(Fcb != NULL);
  if (Fcb == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  // A POSIX-displaced FCB retains its old FileName after another object took
  // the path; suppress notifications so writes, metadata updates, and cleanup
  // on the unlinked handle are never reported against the replacement.
  if (DokanFCBIsPosixUnlinked(Fcb)) {
    return STATUS_SUCCESS;
  }
  return DokanNotifyReportChange0(RequestContext, Fcb, &Fcb->FileName,
                                  FilterMatch,
                                  Action);
}

BOOLEAN IsCcbAndDcbSameMount(__in PREQUEST_CONTEXT RequestContext, __in PDokanCCB Ccb, __in PDokanDCB Dcb) {
    if (Ccb->MountId == Dcb->MountId) {
        return TRUE;
    }
    DOKAN_LOG_FINE_IRP(RequestContext, "MountId is different: Ccb=%d Dcb=%d",
        Ccb->MountId, Dcb->MountId);
    return FALSE;
}

BOOLEAN
DokanCheckCCB(__in PREQUEST_CONTEXT RequestContext,
              __in_opt PDokanCCB Ccb) {
  UNREFERENCED_PARAMETER(RequestContext);

  ASSERT(RequestContext->Dcb != NULL);
  if (!RequestContext->Dcb) {
    return FALSE;
  }

  if (Ccb == NULL) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Ccb is NULL");
    return FALSE;
  }

  if (!IsCcbAndDcbSameMount(RequestContext, Ccb, RequestContext->Dcb)){
    return FALSE;
  }

  if (!RequestContext->Vcb || IsUnmountPendingVcb(RequestContext->Vcb)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Not mounted");
    return FALSE;
  }

  return TRUE;
}

NTSTATUS
DokanAllocateMdl(__in PREQUEST_CONTEXT RequestContext, __in ULONG Length) {
  if (RequestContext->Irp->MdlAddress == NULL) {
    if (Length == 0 || RequestContext->Irp->UserBuffer == NULL) {
      DOKAN_LOG_FINE_IRP(RequestContext,
                         "Invalid MDL buffer (UserBuffer=%p, Length=%lu)",
                         RequestContext->Irp->UserBuffer, Length);
      return STATUS_INVALID_PARAMETER;
    }
    RequestContext->Irp->MdlAddress =
        IoAllocateMdl(RequestContext->Irp->UserBuffer, Length, FALSE, FALSE,
                      RequestContext->Irp);

    if (RequestContext->Irp->MdlAddress == NULL) {
      DOKAN_LOG_FINE_IRP(RequestContext, "IoAllocateMdl returned NULL");
      return STATUS_INSUFFICIENT_RESOURCES;
    }
    __try {
      MmProbeAndLockPages(RequestContext->Irp->MdlAddress,
                          RequestContext->Irp->RequestorMode, IoWriteAccess);

    } __except (EXCEPTION_EXECUTE_HANDLER) {
      const NTSTATUS ex = (NTSTATUS)GetExceptionCode();
      DOKAN_LOG_FINE_IRP(RequestContext, "MmProbeAndLockPages error 0x%08lX",
                         (ULONG)ex);
      IoFreeMdl(RequestContext->Irp->MdlAddress);
      RequestContext->Irp->MdlAddress = NULL;
      return NT_SUCCESS(ex) ? STATUS_INVALID_USER_BUFFER : ex;
    }
  }
  return STATUS_SUCCESS;
}

VOID DokanFreeMdl(__in PIRP Irp) {
  if (Irp->MdlAddress != NULL) {
    MmUnlockPages(Irp->MdlAddress);
    IoFreeMdl(Irp->MdlAddress);
    Irp->MdlAddress = NULL;
  }
}

#define DOKAN_RESOURCE_LOCK_DEBUG_INTERVAL_MSEC 10
#define DOKAN_RESOURCE_LOCK_WARNING_USEC 1000000  // 1 sec

static const UNICODE_STRING noName = RTL_CONSTANT_STRING(L"<no name>");

static PCWSTR DokanGetLockDebugLabel(__in_opt const void *ObjectPointer,
                                     __in const ERESOURCE *Resource) {
  _Static_assert(FIELD_OFFSET(DokanFCB, Identifier) == 0,
                 "DokanFCB must begin with FSD_IDENTIFIER");
  _Static_assert(FIELD_OFFSET(DokanVCB, Identifier) == 0,
                 "DokanVCB must begin with FSD_IDENTIFIER");
  if (ObjectPointer == NULL) {
    return L"unknown.ERESOURCE";
  }
  const FSD_IDENTIFIER *id = (const FSD_IDENTIFIER *)ObjectPointer;
  if (id->Type == FCB) {
    const DokanFCB *fcb = (const DokanFCB *)ObjectPointer;
    if (Resource == &fcb->PagingIoResource) {
      return L"FCB.PagingIoResource";
    }
    if (Resource == &fcb->MainResource) {
      return L"FCB.MainResource";
    }
    return L"FCB.ERESOURCE";
  }
  if (id->Type == VCB) {
    const DokanVCB *vcb = (const DokanVCB *)ObjectPointer;
    if (Resource == &vcb->Resource) {
      return L"VCB.Resource";
    }
    return L"VCB.ERESOURCE";
  }
  return L"unknown.ERESOURCE";
}

// Marked DECLSPEC_NOINLINE in non-paged code so PAGE callers of the lock-debug
// macros can never inline KeAcquireSpinLock into a pageable section.
static DECLSPEC_NOINLINE VOID DokanLockWarn(
    __in const ERESOURCE *Resource,
    __in const DokanResourceDebugInfo *DebugInfo, __in PDOKAN_LOGGER Logger,
    __in const char *Site, __in_opt const UNICODE_STRING *ObjectName,
    __in const void *ObjectPointer) {
  if (ObjectName == NULL || ObjectName->Length == 0) {
    ObjectName = &noName;
  }

  PCWSTR lockLabel = DokanGetLockDebugLabel(ObjectPointer, Resource);
  ULONG currentThreadId = HandleToULong(PsGetCurrentThreadId());

  // Snapshot owner, TID, and call site once and release the leaf spinlock
  // before formatting so both sinks log the same coherent tuple at the
  // caller's IRQL.
  KIRQL oldIrql;
  KeAcquireSpinLock(&g_DokanLockDebugSpinLock, &oldIrql);
  PKTHREAD ownerThread = DebugInfo->ExclusiveOwnerThread;
  ULONG ownerThreadId = DebugInfo->ExclusiveOwnerThreadId;
  const char *ownerSite = DebugInfo->ExclusiveLockSite;
  KeReleaseSpinLock(&g_DokanLockDebugSpinLock, oldIrql);

  if (ownerThread != NULL) {
    if (ownerSite == NULL) {
      ownerSite = "<unknown>";
    }
    // Emit only object/lock labels and numeric TIDs to the System Event Log;
    // keep raw kernel pointers restricted to DbgPrintEx below.
    DokanLogInfo(Logger,
                 L"Stuck trying to lock \"%wZ\" (%ls)"
                 L" in thread %lu at %S."
                 L" Current exclusive owner is thread %lu"
                 L" with outermost lock at %S.",
                 ObjectName, lockLabel, currentThreadId, Site, ownerThreadId,
                 ownerSite);
    // This is like DDbgPrint but gets written "unconditionally" as long as you
    // have the Debug Print Filter set up in the registry. Normal DDbgPrint
    // calls are utterly stripped from release builds. We know that
    // DokanLockWarn doesn't get invoked unless lock debugging is enabled,
    // so this is OK. WDK permits Unicode format codes (%wZ) in DbgPrintEx only
    // at PASSIVE_LEVEL (matching DokanPrintToSysLog's guard for DokanLogInfo).
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
      DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_TRACE_LEVEL,
                 "Stuck trying to lock \"%wZ\" (%p with ERESOURCE %p)"
                 " in thread %p at %s."
                 " Current exclusive owner is thread %p"
                 " with outermost lock at %s.\n",
                 ObjectName, ObjectPointer, Resource, KeGetCurrentThread(),
                 Site, ownerThread, ownerSite);
    }
  } else {
    DokanLogInfo(Logger,
                 L"Stuck trying to lock \"%wZ\" (%ls)"
                 L" in thread %lu at %S."
                 L" This resource has an unknown shared lock.",
                 ObjectName, lockLabel, currentThreadId, Site);
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
      DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_TRACE_LEVEL,
                 "Stuck trying to lock \"%wZ\" (%p with ERESOURCE %p)"
                 " in thread %p at %s."
                 " This resource has an unknown shared lock.\n",
                 ObjectName, ObjectPointer, Resource, KeGetCurrentThread(),
                 Site);
    }
  }
}

static VOID DokanLockNotifyResolved(__in const ERESOURCE *Resource,
                                    __in PDOKAN_LOGGER Logger,
                                    __in const void *ObjectPointer) {
  PCWSTR lockLabel = DokanGetLockDebugLabel(ObjectPointer, Resource);
  ULONG currentThreadId = HandleToULong(PsGetCurrentThreadId());
  DokanLogInfo(Logger, L"Blocking on ERESOURCE %ls has resolved on thread %lu",
               lockLabel, currentThreadId);
  DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_TRACE_LEVEL,
             "Blocking on ERESOURCE %p has resolved on thread %p\n", Resource,
             KeGetCurrentThread());
}

static DECLSPEC_NOINLINE VOID DokanRecordExclusiveLockDebugInfo(
    __in PERESOURCE Resource, __in PDokanResourceDebugInfo DebugInfo,
    __in const char *Site) {
  // ExIsResourceAcquiredSharedLite returns the current thread's exclusive
  // acquisition count (LockDebugEnabled is snapshotted per mount). Update the
  // fields together under g_DokanLockDebugSpinLock so a concurrent
  // DokanLockWarn observes a coherent (owner, TID, site) tuple.
  ULONG acquiredCount = ExIsResourceAcquiredSharedLite(Resource);
  PKTHREAD currentThread = KeGetCurrentThread();
  ULONG currentThreadId = HandleToULong(PsGetCurrentThreadId());
  KIRQL oldIrql;
  KeAcquireSpinLock(&g_DokanLockDebugSpinLock, &oldIrql);
  if (acquiredCount <= 1 || DebugInfo->ExclusiveLockCount == 0 ||
      DebugInfo->ExclusiveOwnerThread != currentThread) {
    DebugInfo->ExclusiveLockSite = Site;
    DebugInfo->ExclusiveOwnerThread = currentThread;
    DebugInfo->ExclusiveOwnerThreadId = currentThreadId;
  }
  DebugInfo->ExclusiveLockCount = acquiredCount;
  KeReleaseSpinLock(&g_DokanLockDebugSpinLock, oldIrql);
}

BOOLEAN DokanResourceTryLockRWWithDebugInfo(
    __in PERESOURCE Resource, __in PDokanResourceDebugInfo DebugInfo,
    __in const char *Site) {
  if (!DokanResourceTryLockRW(Resource)) {
    return FALSE;
  }
  DokanRecordExclusiveLockDebugInfo(Resource, DebugInfo, Site);
  return TRUE;
}

VOID DokanResourceLockWithDebugInfo(__in BOOLEAN Writable,
                                    __in PERESOURCE Resource,
                                    __in PDokanResourceDebugInfo DebugInfo,
                                    __in PDOKAN_LOGGER Logger,
                                    __in const char *Site,
                                    __in_opt const UNICODE_STRING *ObjectName,
                                    __in const void *ObjectPointer) {
  // The wait is in 100ns units (10,000 ticks per millisecond). Negative means
  // "from now" as opposed to an absolute wake up time.
  LARGE_INTEGER wait = RtlConvertLongToLargeInteger(
      -DOKAN_RESOURCE_LOCK_DEBUG_INTERVAL_MSEC * 10000);
  LARGE_INTEGER lastWarnTime = {0};
  LARGE_INTEGER systemTime = {0};
  BOOLEAN warned = FALSE;
  BOOLEAN result = FALSE;
  for (;;) {
    KeEnterCriticalRegion();
    if (Writable) {
      result = ExAcquireResourceExclusiveLite(Resource, FALSE);
    } else {
      result = ExAcquireResourceSharedLite(Resource, FALSE);
    }
    if (result) {
      break;
    }
    KeLeaveCriticalRegion();
    KeQuerySystemTime(&systemTime);
    if (lastWarnTime.QuadPart == 0) {
      lastWarnTime = systemTime;
    } else if ((systemTime.QuadPart - lastWarnTime.QuadPart) / 10 >=
               DOKAN_RESOURCE_LOCK_WARNING_USEC) {
      DokanLockWarn(Resource, DebugInfo, Logger, Site, ObjectName,
                    ObjectPointer);
      warned = TRUE;
      lastWarnTime = systemTime;
    }
    // Stay non-alertable so polling does not consume a pending kernel-mode
    // cancellation or thread-termination alert.
    KeDelayExecutionThread(KernelMode, /*Alertable=*/FALSE, &wait);
  }

  if (ExIsResourceAcquiredExclusiveLite(Resource)) {
    DokanRecordExclusiveLockDebugInfo(Resource, DebugInfo, Site);
  }
  if (warned) {
    DokanLockNotifyResolved(Resource, Logger, ObjectPointer);
  }
}

DECLSPEC_NOINLINE VOID DokanResourceUnlockWithDebugInfo(
    __in PERESOURCE Resource, __in PDokanResourceDebugInfo DebugInfo) {
  if (ExIsResourceAcquiredExclusiveLite(Resource)) {
    ULONG acquiredCount = ExIsResourceAcquiredSharedLite(Resource);
    KIRQL oldIrql;
    KeAcquireSpinLock(&g_DokanLockDebugSpinLock, &oldIrql);
    if (acquiredCount <= 1) {
      DebugInfo->ExclusiveOwnerThread = NULL;
      DebugInfo->ExclusiveOwnerThreadId = 0;
      DebugInfo->ExclusiveLockSite = NULL;
      DebugInfo->ExclusiveLockCount = 0;
    } else {
      DebugInfo->ExclusiveLockCount = acquiredCount - 1;
    }
    // Release the leaf spinlock before releasing Resource so a subsequent owner
    // cannot race this clear and no ERESOURCE call runs under the spinlock.
    KeReleaseSpinLock(&g_DokanLockDebugSpinLock, oldIrql);
  }
  ExReleaseResourceLite(Resource);
  KeLeaveCriticalRegion();
}

ULONG GetOplockControlDebugInfoBit(ULONG FsControlCode) {
  switch (FsControlCode) {
  case FSCTL_REQUEST_OPLOCK_LEVEL_1:
    return 1;
  case FSCTL_REQUEST_OPLOCK_LEVEL_2:
    return 2;
  case FSCTL_REQUEST_BATCH_OPLOCK:
    return 4;
  case FSCTL_OPLOCK_BREAK_ACKNOWLEDGE:
    return 8;
  case FSCTL_OPBATCH_ACK_CLOSE_PENDING:
    return 16;
  case FSCTL_OPLOCK_BREAK_NOTIFY:
    return 32;
  case FSCTL_OPLOCK_BREAK_ACK_NO_2:
    return 64;
  case FSCTL_REQUEST_FILTER_OPLOCK:
    return 128;
  case FSCTL_REQUEST_OPLOCK:
    return 256;
  default:
    return 65536;
  }
}

void OplockDebugRecordMajorFunction(__in PDokanFCB Fcb, UCHAR MajorFunction) {
  InterlockedOr((PLONG)&Fcb->OplockDebugInfo.MajorFunctionMask,
                (1 << MajorFunction));
}

void OplockDebugRecordFlag(__in PDokanFCB Fcb, ULONG Flag) {
  InterlockedOr((PLONG)&Fcb->OplockDebugInfo.Flags, Flag);
}

void OplockDebugRecordProcess(__in PDokanFCB Fcb) {
  InterlockedOr64((PLONG64)&Fcb->OplockDebugInfo.OplockProcessMask,
                  (LONG64)PsGetCurrentProcess());
}

void OplockDebugRecordRequest(__in PDokanFCB Fcb,
                              __in ULONG FsControlMinorFunction,
                              __in ULONG OplockLevel) {
  OplockDebugRecordMajorFunction(Fcb, IRP_MJ_FILE_SYSTEM_CONTROL);
  InterlockedOr((PLONG)&Fcb->OplockDebugInfo.OplockFsctlMask,
                GetOplockControlDebugInfoBit(FsControlMinorFunction));
  InterlockedOr((PLONG)&Fcb->OplockDebugInfo.OplockLevelMask, OplockLevel);
  InterlockedIncrement(&Fcb->OplockDebugInfo.OplockFsctlCount);
  OplockDebugRecordProcess(Fcb);
}

void OplockDebugRecordCreateRequest(__in PDokanFCB Fcb,
                                    __in ACCESS_MASK AccessMask,
                                    __in ULONG ShareAccess) {
  OplockDebugRecordMajorFunction(Fcb, IRP_MJ_CREATE);
  InterlockedOr((PLONG)&Fcb->OplockDebugInfo.AccessMask, (LONG)AccessMask);
  InterlockedOr((PLONG)&Fcb->OplockDebugInfo.ShareAccessMask,
                (LONG)ShareAccess);
}

void OplockDebugRecordAtomicRequest(PDokanFCB Fcb) {
  OplockDebugRecordProcess(Fcb);
  InterlockedIncrement(&Fcb->OplockDebugInfo.AtomicRequestCount);
}

NTSTATUS DokanStartSystemThread(
    _In_ PKSTART_ROUTINE StartRoutine, _In_opt_ PVOID StartContext,
    _In_opt_ PKEVENT StopEvent,
    _Outptr_result_nullonfailure_ PKTHREAD *Thread) {
  *Thread = NULL;
  HANDLE handle = NULL;
  OBJECT_ATTRIBUTES objectAttribs;
  InitializeObjectAttributes(&objectAttribs, NULL, OBJ_KERNEL_HANDLE, NULL,
                             NULL);
  NTSTATUS status =
      PsCreateSystemThread(&handle, THREAD_ALL_ACCESS, &objectAttribs, NULL,
                           NULL, StartRoutine, StartContext);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_("PsCreateSystemThread failed: 0x%X %s", status,
               DokanGetNTSTATUSStr(status));
    return status;
  }

  PKTHREAD threadObject = NULL;
  status = ObReferenceObjectByHandle(handle, THREAD_ALL_ACCESS, *PsThreadType,
                                     KernelMode, (PVOID *)&threadObject, NULL);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_("ObReferenceObjectByHandle failed: 0x%X %s", status,
               DokanGetNTSTATUSStr(status));
    if (StopEvent != NULL) {
      KeSetEvent(StopEvent, 0, FALSE);
    }
    (VOID) ZwWaitForSingleObject(handle, FALSE, NULL);
    ZwClose(handle);
    return status;
  }

  ZwClose(handle);
  *Thread = threadObject;
  return STATUS_SUCCESS;
}

NTSTATUS RunAsSystem(_In_ PKSTART_ROUTINE StartRoutine,
                     _In_opt_ PVOID StartContext) {
  PKTHREAD thread = NULL;
  NTSTATUS status =
      DokanStartSystemThread(StartRoutine, StartContext, NULL, &thread);
  if (!NT_SUCCESS(status)) {
    return status;
  }
  KeWaitForSingleObject(thread, Executive, KernelMode, FALSE, NULL);
  ObDereferenceObject(thread);
  return STATUS_SUCCESS;
}

VOID DokanStopSystemThread(__in PKEVENT StopEvent, __inout PKTHREAD *Thread) {
  DOKAN_LOG("Stopping Thread");
  KeSetEvent(StopEvent, 0, FALSE);
  PKTHREAD thread = *Thread;
  if (thread != NULL) {
    if (KeGetCurrentThread() != thread) {
      DOKAN_LOG("Waiting for thread to terminate");
      ASSERT(KeGetCurrentIrql() <= APC_LEVEL);
      KeWaitForSingleObject(thread, Executive, KernelMode, FALSE, NULL);
      DOKAN_LOG("Thread successfully terminated");
    }
    *Thread = NULL;
    ObDereferenceObject(thread);
  }
}
