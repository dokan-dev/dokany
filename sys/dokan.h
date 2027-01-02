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

/*++


--*/

#ifndef DOKAN_H_
#define DOKAN_H_

#ifndef POOL_ZERO_DOWN_LEVEL_SUPPORT
#define POOL_ZERO_DOWN_LEVEL_SUPPORT
#endif

#include <ntifs.h>
#include <ntdddisk.h>
#include <ntstrsafe.h>

#include "public.h"
#include "util/log.h"

// Compile-time feature toggles (both default to 1, all features enabled;
// valid values: 0 or 1). Set to 0 via MSBuild /p:DOKAN_ENABLE_NETWORK_FS=0
// and/or /p:DOKAN_ENABLE_OPTIONAL_FSCTLS=0 for minimal local-disk-only builds.
#ifndef DOKAN_ENABLE_NETWORK_FS
#define DOKAN_ENABLE_NETWORK_FS 1
#endif

#ifndef DOKAN_ENABLE_OPTIONAL_FSCTLS
#define DOKAN_ENABLE_OPTIONAL_FSCTLS 1
#endif

// Standard feature mask reported by this driver build in
// EVENT_DRIVER_INFO.SupportedFeatures. Bits 56..63 (DOKAN_FEATURE_PRIVATE_MASK)
// stay zero in standard builds.
#if DOKAN_ENABLE_NETWORK_FS
#define DOKAN_BUILD_FEATURE_NETWORK_FS DOKAN_FEATURE_NETWORK_FS
#else
#define DOKAN_BUILD_FEATURE_NETWORK_FS 0ULL
#endif

#if DOKAN_ENABLE_OPTIONAL_FSCTLS
#define DOKAN_BUILD_FEATURE_OPTIONAL_FSCTLS DOKAN_FEATURE_OPTIONAL_FSCTLS
#else
#define DOKAN_BUILD_FEATURE_OPTIONAL_FSCTLS 0ULL
#endif

#define DOKAN_BUILD_SUPPORTED_FEATURES \
  (DOKAN_BUILD_FEATURE_NETWORK_FS | DOKAN_BUILD_FEATURE_OPTIONAL_FSCTLS)

_Static_assert(
    (DOKAN_BUILD_SUPPORTED_FEATURES & DOKAN_FEATURE_PRIVATE_MASK) == 0ULL,
    "DOKAN_BUILD_SUPPORTED_FEATURES overlaps DOKAN_FEATURE_PRIVATE_MASK");
#if DOKAN_ENABLE_NETWORK_FS && DOKAN_ENABLE_OPTIONAL_FSCTLS
_Static_assert(DOKAN_BUILD_SUPPORTED_FEATURES == 0x3ULL,
               "Full {1,1} build must report NETWORK_FS | OPTIONAL_FSCTLS");
#elif !DOKAN_ENABLE_NETWORK_FS && !DOKAN_ENABLE_OPTIONAL_FSCTLS
_Static_assert(DOKAN_BUILD_SUPPORTED_FEATURES == 0ULL,
               "Minimal {0,0} build must report zero standard feature bits");
#endif

static inline ULONG64 DokanGetSupportedFeatures(VOID) {
  return DOKAN_BUILD_SUPPORTED_FEATURES;
}

//
// DEFINES
//

extern LOOKASIDE_LIST_EX g_DokanCCBLookasideList;
extern LOOKASIDE_LIST_EX g_DokanFCBLookasideList;
// Global lookaside list for FCB AVL table nodes (opaque RTL_AVL_TABLE node
// header + PDokanFCB payload, probed dynamically in DriverEntry). Kept
// driver-global so late IRP_MJ_CLOSE requests after volume unmount can safely
// delete AVL nodes without racing VCB teardown.
extern LOOKASIDE_LIST_EX g_DokanFcbAvlNodeLookasideList;
extern size_t g_DokanFcbAvlNodeSize;
extern BOOLEAN g_FixFileNameForReparseMountPoint;
// TRUE on Windows 10 2004 (build 19041) and later, where Mount Manager
// releases manually registered non-PnP volume records on
// IOCTL_MOUNTMGR_VOLUME_REMOVAL_NOTIFICATION.
extern BOOLEAN g_SupportsMountMgrVolumeRemoval;
// Resolved via MmGetSystemRoutineAddress in DriverEntry on Windows Server 2022
// (build 20348, NTDDI_WIN10_FE) and later; NULL on older builds. Matches the
// WDK ntifs.h FsRtlOplockBreakH2 declaration (kept dynamic because
// sys/sys.vcxproj targets NTDDI_VERSION=0x0A000000).
typedef _Must_inspect_result_ _IRQL_requires_max_(APC_LEVEL)
NTSTATUS NTAPI DOKAN_FSRTL_OPLOCK_BREAK_H2(
    _In_ POPLOCK Oplock, _In_ PIRP Irp, _In_ ULONG Flags,
    _In_opt_ PVOID Context,
    _In_opt_ POPLOCK_WAIT_COMPLETE_ROUTINE CompletionRoutine,
    _In_opt_ POPLOCK_FS_PREPOST_IRP PostIrpRoutine,
    _In_opt_ PACCESS_MASK GrantedAccess, _In_opt_ PUSHORT ShareAccess);
typedef DOKAN_FSRTL_OPLOCK_BREAK_H2 *PFN_FSRTL_OPLOCK_BREAK_H2;
extern PFN_FSRTL_OPLOCK_BREAK_H2 g_FsRtlOplockBreakH2;
// Global control DEVICE_OBJECT published before clearing DO_DEVICE_INITIALIZING
// on the registered filesystem devices so control-device accounting and
// DokanUnload can locate DOKAN_GLOBAL even after DriverObject->DeviceObject is
// emptied.
extern PDEVICE_OBJECT g_DokanGlobalDeviceObject;

#define DOKAN_GLOBAL_DOS_DEVICES_PREFIX L"\\DosDevices\\Global"
#define DOKAN_DISK_DEVICE_NAME L"\\Device\\Volume"
#define DOKAN_SYMBOLIC_LINK_NAME DOKAN_GLOBAL_DOS_DEVICES_PREFIX L"\\Volume"

#ifndef DOKAN_DEVICE_PREFIX_NAME
#define DOKAN_DEVICE_PREFIX_NAME L"Dokan"
#endif
#ifndef DOKAN_GLOBAL_DEVICE_NAME
#define DOKAN_GLOBAL_DEVICE_NAME \
  L"\\Device\\" DOKAN_DEVICE_PREFIX_NAME L"_" DOKAN_MAJOR_API_VERSION
#endif
#ifndef DOKAN_GLOBAL_SYMBOLIC_LINK_NAME
#define DOKAN_GLOBAL_SYMBOLIC_LINK_NAME                                        \
  L"\\DosDevices\\Global\\" \
    DOKAN_DEVICE_PREFIX_NAME L"_" DOKAN_MAJOR_API_VERSION
#endif
#ifndef DOKAN_GLOBAL_FS_DISK_DEVICE_NAME
#define DOKAN_GLOBAL_FS_DISK_DEVICE_NAME                                       \
  L"\\Device\\" DOKAN_DEVICE_PREFIX_NAME L"Fs" DOKAN_MAJOR_API_VERSION
#endif
#ifndef DOKAN_GLOBAL_FS_CD_DEVICE_NAME
#define DOKAN_GLOBAL_FS_CD_DEVICE_NAME                                         \
  L"\\Device\\" DOKAN_DEVICE_PREFIX_NAME L"CdFs" DOKAN_MAJOR_API_VERSION
#endif
#ifndef DOKAN_NET_DEVICE_NAME
#define DOKAN_NET_DEVICE_NAME                                                  \
  L"\\Device\\" DOKAN_DEVICE_PREFIX_NAME L"Redirector" DOKAN_MAJOR_API_VERSION
#endif
#ifndef DOKAN_NET_SYMBOLIC_LINK_NAME
#define DOKAN_NET_SYMBOLIC_LINK_NAME \
  DOKAN_GLOBAL_DOS_DEVICES_PREFIX L"\\" \
    DOKAN_DEVICE_PREFIX_NAME L"Redirector" DOKAN_MAJOR_API_VERSION
#endif

// Braced GUID string length produced by RtlStringFromGUID (excluding NUL):
// "{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}".
#define DOKAN_GUID_STRING_CHARS 38u

// DokanEventStart copies the leaf starting at the final '\' of
// SymbolicLinkName (for example "\Volume{GUID}", 46 WCHARs including NUL) into
// EVENT_DRIVER_INFO.DeviceName[64].
_Static_assert(sizeof(DOKAN_SYMBOLIC_LINK_NAME) >
                       sizeof(DOKAN_GLOBAL_DOS_DEVICES_PREFIX) &&
                   (sizeof(DOKAN_SYMBOLIC_LINK_NAME) -
                    sizeof(DOKAN_GLOBAL_DOS_DEVICES_PREFIX) +
                    (DOKAN_GUID_STRING_CHARS + 1u) * sizeof(WCHAR)) <=
                       RTL_FIELD_SIZE(EVENT_DRIVER_INFO, DeviceName),
               "Disk symbolic link suffix exceeds "
               "EVENT_DRIVER_INFO.DeviceName capacity");
#if DOKAN_ENABLE_NETWORK_FS
// Default "Dokan" prefix yields 56/64 WCHARs including NUL (at most a 13-WCHAR
// DOKAN_DEVICE_PREFIX_NAME for a 1-digit DOKAN_MAJOR_API_VERSION).
_Static_assert(sizeof(DOKAN_NET_SYMBOLIC_LINK_NAME) >
                       sizeof(DOKAN_GLOBAL_DOS_DEVICES_PREFIX) &&
                   (sizeof(DOKAN_NET_SYMBOLIC_LINK_NAME) -
                    sizeof(DOKAN_GLOBAL_DOS_DEVICES_PREFIX) +
                    (DOKAN_GUID_STRING_CHARS + 1u) * sizeof(WCHAR)) <=
                       RTL_FIELD_SIZE(EVENT_DRIVER_INFO, DeviceName),
               "Network symbolic link suffix exceeds "
               "EVENT_DRIVER_INFO.DeviceName capacity");
#endif  // DOKAN_ENABLE_NETWORK_FS

#ifndef VOLUME_LABEL
#define VOLUME_LABEL L"DOKAN"
#endif

// {9819C768-44BA-4BE7-90F4-FDB87ADD2FDD}
#ifndef DOKAN_BASE_GUID
#define DOKAN_BASE_GUID                                                        \
  {0x9819c768, 0x44ba, 0x4be7, {0x90, 0xf4, 0xfd, 0xb8, 0x7a, 0xdd, 0x2f, 0xdd}}
#endif

#ifndef DOKAN_DIRECTORY_MOUNTING_BASE_GUID
#define DOKAN_DIRECTORY_MOUNTING_BASE_GUID DOKAN_BASE_GUID
#endif

#define TAG (ULONG)'AKOD'

#define DOKAN_MDL_ALLOCATED 0x1
// Set on REQUEST_CONTEXT.Flags when a non-paging FileEndOfFileInformation or
// FileAllocationInformation IRP holds a reference on
// Fcb->PendingOverwriteCount and an entry in Fcb->PendingTruncateList (tracked
// per IRP rather than on DokanCCB so concurrent overlapped truncations on the
// same handle never collide).
#define DOKAN_PENDING_TRUNCATE_COUNTED 0x2

// Kernel-internal CCB->Flags and FCB->Flags bits. Never transmitted in
// EVENT_CONTEXT.FileFlags; kept mutually disjoint from each other and from
// DOKAN_EVENT_FILE_FLAGS_MASK because CCB->Flags shares one ULONG with
// DOKAN_DELETE_ON_CLOSE.
#define DOKAN_FILE_DIRECTORY 1u
#define DOKAN_FILE_OPENED 4u
#define DOKAN_DIR_MATCH_ALL 8u
#define DOKAN_RETRY_CREATE 512u
#define DOKAN_EVER_USED_IN_NOTIFY_LIST 1024u
#define DOKAN_FILE_CHANGE_LAST_WRITE 2048u
#define DOKAN_FCB_STATE_DELETE_PENDING 4096u
#define DOKAN_INTERNAL_FILE_FLAGS_MASK                              \
  (DOKAN_FILE_DIRECTORY | DOKAN_FILE_OPENED | DOKAN_DIR_MATCH_ALL | \
   DOKAN_RETRY_CREATE | DOKAN_EVER_USED_IN_NOTIFY_LIST |            \
   DOKAN_FILE_CHANGE_LAST_WRITE | DOKAN_FCB_STATE_DELETE_PENDING)
_Static_assert((DOKAN_FILE_DIRECTORY + DOKAN_FILE_OPENED + DOKAN_DIR_MATCH_ALL +
                DOKAN_RETRY_CREATE + DOKAN_EVER_USED_IN_NOTIFY_LIST +
                DOKAN_FILE_CHANGE_LAST_WRITE +
                DOKAN_FCB_STATE_DELETE_PENDING) ==
                   DOKAN_INTERNAL_FILE_FLAGS_MASK,
               "Internal CCB/FCB flag bits overlap");
_Static_assert((DOKAN_INTERNAL_FILE_FLAGS_MASK & DOKAN_EVENT_FILE_FLAGS_MASK) ==
                   0u,
               "Internal CCB/FCB flags overlap DOKAN_EVENT_FILE_FLAGS_MASK");

// Per-IRP node linked into DokanFCB.PendingTruncateList (guarded by leaf
// DokanFCB.OverwriteEventLock) while a non-paging FileEndOfFileInformation or
// FileAllocationInformation request is pending in user mode. Tracks the highest
// non-paging write end offset completed during the request so a delayed resize
// reply does not roll cached FileSize back over a concurrent write (mirroring
// DokanCCB.OverwriteConcurrentWriteEnd for destructive creates).
typedef struct _DOKAN_PENDING_TRUNCATE {
  LIST_ENTRY ListEntry;
  LONG64 ConcurrentWriteEnd;
} DOKAN_PENDING_TRUNCATE, *PDOKAN_PENDING_TRUNCATE;

#define DokanAlloc(size) ExAllocatePoolZero(NonPagedPoolNx, size, TAG)
#define DokanFree(ptr) ExFreePoolWithTag(ptr, TAG)

inline PVOID DokanAllocZero(SIZE_T size) {
  return ExAllocatePoolZero(NonPagedPoolNx, size, TAG);
}

#define MmGetSystemAddressForMdlNormalSafe(mdl)                                \
  MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority | MdlMappingNoExecute)

// Pended pull IRPs (IRP_MJ_FILE_SYSTEM_CONTROL) store their monotonic 64-bit
// unbiased interrupt-time deadline (0 = infinite) across DriverContext[0..1];
// WDM IoCsq owns slot 3 (DRIVER_CONTEXT_IRP_ENTRY), and pull IRPs never enter
// PendingIrp lists. DRIVER_CONTEXT_SYNC_WAIT shares slot 0 strictly on
// IRP_MJ_CREATE and IRP_MJ_SET_INFORMATION IRPs (disjoint by MajorFunction),
// holding the originating thread's stack-allocated sync-wait context;
// DokanBuildRequest clears it on entry and DokanBuildRequestForRetry preserves
// it. DRIVER_CONTEXT_EVENT holds a staged large-write PEVENT_CONTEXT on
// IRP_MJ_WRITE IRPs, or a staged PDOKAN_PENDING_RENAME on
// IRP_MJ_SET_INFORMATION rename IRPs (FileRenameInformation / Ex).
#define DRIVER_CONTEXT_PULL_DEADLINE 0
#define DRIVER_CONTEXT_SYNC_WAIT 0
#define DRIVER_CONTEXT_EVENT 2
#define DRIVER_CONTEXT_IRP_ENTRY 3

#define DOKAN_IRP_PENDING_TIMEOUT (1000 * 15)               // in millisecond
#define DOKAN_IRP_PENDING_TIMEOUT_RESET_MAX (1000 * 60 * 5) // in millisecond
#define DOKAN_CHECK_INTERVAL (1000 * 5)                     // in millisecond

// Upper bound on EVENT_START.FcbGarbageCollectionIntervalMs (5 minutes,
// matching DOKAN_IRP_PENDING_TIMEOUT_RESET_MAX). Must stay within a positive
// signed LONG for KeSetTimerEx's Period parameter.
#ifndef MAX_FCB_GARBAGE_COLLECTION_INTERVAL
#define MAX_FCB_GARBAGE_COLLECTION_INTERVAL 300000u
#endif
_Static_assert(MAX_FCB_GARBAGE_COLLECTION_INTERVAL >=
                       MIN_FCB_GARBAGE_COLLECTION_INTERVAL &&
                   MAX_FCB_GARBAGE_COLLECTION_INTERVAL <= (ULONG)MAXLONG,
               "MAX_FCB_GARBAGE_COLLECTION_INTERVAL must be in "
               "[MIN_FCB_GARBAGE_COLLECTION_INTERVAL, MAXLONG]");

// Per-volume bounds on FCBs retained in Vcb->FcbGarbageList. When adding an
// FCB would exceed either cap, the releasing FCB is freed immediately.
#ifndef DOKAN_MAX_FCB_GARBAGE_COUNT
#define DOKAN_MAX_FCB_GARBAGE_COUNT 4096u
#endif
_Static_assert(DOKAN_MAX_FCB_GARBAGE_COUNT <= MAXULONG,
               "DOKAN_MAX_FCB_GARBAGE_COUNT must fit in ULONG");
#ifndef DOKAN_MAX_FCB_GARBAGE_BYTES
#define DOKAN_MAX_FCB_GARBAGE_BYTES (16u * 1024u * 1024u)
#endif

extern LOOKASIDE_LIST_EX DokanIrpEntryLookasideList;
#define DokanAllocateIrpEntry() \
  ExAllocateFromLookasideListEx(&DokanIrpEntryLookasideList)

//
// FSD_IDENTIFIER_TYPE
//
// Identifiers used to mark the structures
//
typedef enum _FSD_IDENTIFIER_TYPE {
  DGL = ':DGL',       // Dokan Global
  DCB = ':D3C',       // Disk Control Block
  VCB = ':VCB',       // Volume Control Block
  FCB = ':FCB',       // File Control Block
  CCB = ':CCB',       // Context Control Block
  FREED_FCB = ':FFC', // FCB that has been freed
} FSD_IDENTIFIER_TYPE;

//
// FSD_IDENTIFIER
//
// Header put in the beginning of every structure
//
typedef struct _FSD_IDENTIFIER {
  FSD_IDENTIFIER_TYPE Type;
  ULONG Size;
} FSD_IDENTIFIER, *PFSD_IDENTIFIER;

#define GetIdentifierType(Obj) (((PFSD_IDENTIFIER)Obj)->Type)

//
// DATA
//

typedef struct _IRP_LIST {
  LIST_ENTRY ListHead;
  BOOLEAN EventEnabled;
  KEVENT NotEmpty;
  KSPIN_LOCK ListLock;
} IRP_LIST, *PIRP_LIST;

#if DOKAN_ENABLE_OPTIONAL_FSCTLS
typedef enum _DOKAN_GLOBAL_UNLOAD_STATE {
  DglUnloadNone = 0,
  DglUnloadInProgress = 1,
  DglGlobalDevicesDeleted = 2,
} DOKAN_GLOBAL_UNLOAD_STATE;
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS

typedef struct _DOKAN_GLOBAL {
  FSD_IDENTIFIER Identifier;
  ERESOURCE Resource;
  PDEVICE_OBJECT DeviceObject;
  PDEVICE_OBJECT FsDiskDeviceObject;
  PDEVICE_OBJECT FsCdDeviceObject;
  ULONG MountId;

  // Guards VcbList and VcbDeleted transition claims. Lock order:
  // DokanGlobal->Resource -> VcbListLock -> Vcb->Resource -> ... ->
  // MountPointListLock -> MOUNT_ENTRY.Resource. Never hold across
  // DokanDeleteVcb or IoDeleteDevice.
  ERESOURCE VcbListLock;
  LIST_ENTRY VcbList;

  ERESOURCE MountPointListLock;
  LIST_ENTRY MountPointList;

  ULONG DriverVersion;
  // TRUE after DokanRegisterGlobalFileSystems registers FsDiskDeviceObject and
  // FsCdDeviceObject via IoRegisterFileSystem.
  BOOLEAN FsRegistered;

  // We try to avoid having race condition when switching the AutoMount flag of
  // the MountManager. Yes, this only guarantee for dokan mount and it is still
  // possible another process conflict with it but that the best we can do.
  ERESOURCE MountManagerLock;

  // Total NonPagedPoolNx bytes currently reserved for staged large-write
  // DRIVER_EVENT_CONTEXT allocations across all mounts. Updated via
  // InterlockedCompareExchange64 / InterlockedExchangeAdd64 at
  // <= DISPATCH_LEVEL; must be 0 in DokanUnload.
  volatile LONG64 StagedWriteBytes;

#if DOKAN_ENABLE_OPTIONAL_FSCTLS
  // Guards SessionMountPointList and SessionMountPointCount. Leaf passive/APC
  // lock ordered after DokanGlobal->Resource, MountPointListLock, and
  // MOUNT_ENTRY.Resource; never hold across symbolic-link Zw*/Io* calls,
  // logging, RtlEqualUnicodeString, or RtlEqualSid.
  FAST_MUTEX SessionMountPointLock;
  LIST_ENTRY SessionMountPointList;
  ULONG SessionMountPointCount;
  // NUL-terminated copy of DriverEntry's RegistryPath passed to ZwUnloadDriver.
  UNICODE_STRING RegistryPath;
  // Lifecycle state (DOKAN_GLOBAL_UNLOAD_STATE): DglUnloadNone ->
  // DglUnloadInProgress (under Resource; rolled back only if a concurrent
  // control handle is open or ZwUnloadDriver fails) -> DglGlobalDevicesDeleted
  // (after deleting the global/filesystem control devices while holding one
  // extra Ob reference on DeviceObject for DokanUnload).
  volatile LONG UnloadState;
  // Open non-FO_STREAM_FILE handles across DokanGlobal, FsDisk, and FsCd.
  volatile LONG ActiveControlHandles;
  // Live DCBs whose ActiveRefCount has not yet transitioned 1 -> 0.
  volatile LONG ActiveDiskDevices;
  // Queued or executing IO_WORKITEM callbacks owned by the driver.
  volatile LONG ActiveWorkItems;
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS
} DOKAN_GLOBAL, *PDOKAN_GLOBAL;

#define DOKAN_KEEPALIVE_FILE_OBJECT_RETIRED ((PVOID)(ULONG_PTR)1)

// Group attribute flag declared in user-mode winnt.h rather than kernel-mode
// ntifs.h/wdm.h.
#ifndef SE_GROUP_USE_FOR_DENY_ONLY
#define SE_GROUP_USE_FOR_DENY_ONLY 0x00000010UL
#endif

// Immutable caller-ownership snapshot and cached fast-path credentials
// captured during FSCTL_EVENT_START. OwnerSid, HasOwnerSid, and
// RequiresPrivilegedCaller (plus, when optional FSCTLs are enabled,
// OwnerSidLength, AuthenticationId, and HasAuthenticationId) stay valid inline
// for the lifetime of the disk DEVICE_OBJECT (read by DokanGlobalEventRelease
// while holding a pointer reference, and by per-session mount point cleanup).
// Process, PrimaryToken, and PrimaryTokenHandle are released idempotently by
// DokanReleaseAuthContext after draining RemoveLock in DokanEventRelease (at
// PASSIVE_LEVEL, with a fallback call in DokanDeleteDcb for unmounted DCBs).
typedef struct _DOKAN_AUTH_CONTEXT {
  DECLSPEC_ALIGN(4) UCHAR OwnerSid[SECURITY_MAX_SID_SIZE];
  LONG HasOwnerSid;
  BOOLEAN RequiresPrivilegedCaller;
#if DOKAN_ENABLE_OPTIONAL_FSCTLS
  ULONG OwnerSidLength;
  LUID AuthenticationId;
  LONG HasAuthenticationId;
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS
  PEPROCESS Process;
  PACCESS_TOKEN PrimaryToken;
  HANDLE PrimaryTokenHandle;
  LONG64 PrimaryTokenModifiedId;
} DOKAN_AUTH_CONTEXT, *PDOKAN_AUTH_CONTEXT;

#if DOKAN_ENABLE_OPTIONAL_FSCTLS
// Validated caller identity captured for FSCTL_MOUNTPOINT_CLEANUP.
typedef struct _DOKAN_SESSION_CLEANUP_CALLER {
  ULONG SessionId;
  LUID AuthenticationId;
  DECLSPEC_ALIGN(4) UCHAR UserSid[SECURITY_MAX_SID_SIZE];
  ULONG UserSidLength;
  BOOLEAN IsPrivileged;
  BOOLEAN HasAuthenticationId;
} DOKAN_SESSION_CLEANUP_CALLER, *PDOKAN_SESSION_CLEANUP_CALLER;
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS

struct _DOKAN_PULL_PEEK_CONTEXT;

typedef enum _DOKAN_DCB_CONDITION {
  DcbActive = 0,
  DcbDismounting = 1,
  DcbDeletePending = 2,
  DcbDeleted = 3,
} DOKAN_DCB_CONDITION;

typedef enum _DOKAN_DCB_MOUNT_STATE {
  DcbMountUnclaimed = 0,
  DcbMountMounting = 1,
  DcbMountMounted = 2,
  DcbMountFailed = 3,
} DOKAN_DCB_MOUNT_STATE;

// make sure Identifier is the top of struct
typedef struct _DokanDiskControlBlock {

  FSD_IDENTIFIER Identifier;

  // Guards VolumeLabel, PersistentSymbolicLinkName, MountPoint,
  // ReparseTeardownMountPoint, ReparseTeardownTarget, MountPointDetermined,
  // and MountState claims. Acquire inside a critical region at <= APC_LEVEL
  // (PASSIVE_LEVEL when calling RtlEqualUnicodeString or logging). Lock order:
  // DokanGlobal->Resource -> VcbListLock -> Vcb->Resource -> Fcb->MainResource
  // -> Fcb->PagingIoResource, and (never nested with Vcb->Resource in either
  // direction) Dcb->Resource -> DokanGlobal->MountPointListLock ->
  // MOUNT_ENTRY.Resource (with DokanGlobal->MountManagerLock ->
  // Dcb->Resource). Never hold across Mount Manager IOCTLs, Zw*/Io*
  // symbolic-link calls, RunAsSystem, or DokanEventRelease.
  ERESOURCE Resource;

  PDOKAN_GLOBAL Global;
  PDRIVER_OBJECT DriverObject;
  PDEVICE_OBJECT DeviceObject;

  PVOID Vcb;

  // Pending IRPs
  IRP_LIST PendingIrp;
  // Canceled or timed-out POSIX node-replacing renames (DOKAN_PENDING_RENAME)
  // retained until their late user-mode reply arrives, ExpireTickCount passes,
  // or DokanEventRelease drains them. Guarded by PendingIrp.ListLock.
  LIST_ENTRY OrphanedPosixRenames;
  // Total NonPagedPoolNx bytes currently reserved for staged large-write
  // DRIVER_EVENT_CONTEXT allocations on this mount. Updated via
  // InterlockedCompareExchange64 / InterlockedExchangeAdd64 at
  // <= DISPATCH_LEVEL; must be 0 in DokanDeleteDcb.
  volatile LONG64 StagedWriteBytes;
  // Pending IRPs waiting to be dispatched to userland
  IRP_LIST NotifyEvent;
  // Exact count of DOKAN_IRP_LOG_MESSAGE entries currently queued in
  // NotifyEvent.ListHead. Guarded by NotifyEvent.ListLock.
  ULONG QueuedLogEventCount;
  // Cancel-safe LIFO queue for pended FSCTL_EVENT_PROCESS_N_PULL IRPs and its
  // earliest-deadline expiry timer/DPC, sharing NotifyEvent.ListLock.
  IO_CSQ PullIrpCsq;
  LIST_ENTRY PullIrpList;
  KTIMER PullTimeoutTimer;
  KDPC PullTimeoutDpc;
  // Earliest unbiased interrupt time deadline (100 ns units), or 0 when
  // unarmed.
  ULONGLONG PullTimerDeadline;
  // Transient delivery context set only while NotifyEvent.ListLock is held
  // inside IoCsqRemoveNextIrp; cleared before CsqReleaseLock drops the lock.
  struct _DOKAN_PULL_PEEK_CONTEXT *ActivePullPeek;
  // IRPs that need to be retried in kernel mode, e.g. due to oplock breaks
  // asynchronously requested on an earlier try. These are IRPs that have never
  // yet been dispatched to user mode. The IRPs are supposed to be added here at
  // the time they become ready to retry.
  IRP_LIST PendingRetryIrp;

  PUNICODE_STRING DiskDeviceName;
  PUNICODE_STRING SymbolicLinkName;
  // MountManager assigned a persistent symbolic link name
  // during IOCTL_MOUNTDEV_LINK_CREATED. Guarded by Dcb->Resource.
  PUNICODE_STRING PersistentSymbolicLinkName;
  // Guarded by Dcb->Resource.
  PUNICODE_STRING MountPoint;
  // Pre-allocated in SetupDirectoryReparseMountPoint before setting the
  // directory reparse point and published under Dcb->Resource exclusive before
  // DirectoryReparsePointCreated becomes TRUE. Consumed without allocation by
  // SnapshotMountPointForDelete under Dcb->Resource exclusive, or freed in
  // FreeDcbNames if unconsumed.
  PUNICODE_STRING ReparseTeardownMountPoint;
  PUNICODE_STRING ReparseTeardownTarget;
  PUNICODE_STRING UNCName;
  LPWSTR VolumeLabel;

  DEVICE_TYPE DeviceType;
  DEVICE_TYPE VolumeDeviceType;
  ULONG DeviceCharacteristics;
  HANDLE MupHandle;
  // Outcome of DokanMaybeRegisterUncProvider (including MupDeregisterWorkItem
  // pre-allocation and RunAsSystem); initialized to STATUS_SUCCESS and written
  // via WriteRelease before MountAttemptDoneEvent is signaled.
  NTSTATUS MupRegisterStatus;
  UNICODE_STRING MountedDeviceInterfaceName;
  UNICODE_STRING DiskDeviceInterfaceName;

  // When timeout is occuerd, KillEvent is triggered.
  KEVENT KillEvent;
  KEVENT ForceTimeoutEvent;
  KEVENT ReleaseEvent;

  // the thread to deal with timeout
  PKTHREAD TimeoutThread;
  PKTHREAD EventNotificationThread;

  // When UseAltStream is 1, use Alternate stream
  USHORT UseAltStream;
  BOOLEAN UseMountManager;
  BOOLEAN SymbolicLinkDeleted;
  // Set via WriteRelease8 under Dcb->Resource exclusive only when
  // FSCTL_SET_REPARSE_POINT succeeds in SetupDirectoryReparseMountPoint;
  // checked via ReadAcquire8 before teardown deletes the reparse point recorded
  // in ReparseTeardownMountPoint.
  BOOLEAN DirectoryReparsePointCreated;
  // Set via WriteRelease8 only when IoCreateSymbolicLink succeeds for a
  // legacy non-MountManager drive-letter mount; checked via ReadAcquire8 before
  // teardown deletes any symbolic link on MountPoint.
  BOOLEAN MountPointLinkCreated;
  USHORT MountGlobally;
  USHORT FileLockInUserMode;

  // Monotonic per-mount unique ID for pending IRPs (updated via
  // InterlockedIncrement64; 0 is skipped).
  volatile LONG64 SerialNumber;

  ULONG MountId;
  // Monotonic DOKAN_DCB_CONDITION state accessed via ReadAcquire and
  // InterlockedCompareExchange.
  volatile LONG Condition;
  // Monotonic DOKAN_DCB_MOUNT_STATE coordinating DokanMountVolume and
  // DokanReleaseUnmountedDcb.
  volatile LONG MountState;
  // Failing NTSTATUS from a claimed DokanMountVolume attempt that exited before
  // publishing dcb->Vcb; initialized to STATUS_SUCCESS and written via
  // WriteRelease strictly before MountState becomes DcbMountFailed and
  // MountAttemptDoneEvent is signaled.
  NTSTATUS MountAttemptStatus;
  // Atomic once-flag claiming standalone unmounted DCB teardown.
  volatile LONG UnmountedReleaseStarted;
  // Signaled once DokanMountVolume's claimed attempt finishes (Mounted or
  // MountFailed) and after any post-publication Mount Manager / MUP handoff.
  KEVENT MountAttemptDoneEvent;
  // Signaled once DokanEventStart finishes its post-mount setup (strictly
  // before releasing RemoveLock) or in DokanReleaseUnmountedDcb.
  KEVENT MountCompletedEvent;
  // Set via WriteRelease8 once DokanTriggerVolumeMountCallout observes a
  // serialized mount completion (NT_SUCCESS from ZwCreateFile or return from
  // IoVerifyVolume), confirming IopMountVolume has finished updating the VPB.
  BOOLEAN MountTriggerSerialized;

  CACHE_MANAGER_CALLBACKS CacheManagerCallbacks;
  CACHE_MANAGER_CALLBACKS CacheManagerNoOpCallbacks;

  ULONG IrpTimeout;
  ULONG SessionId;
  IO_REMOVE_LOCK RemoveLock;
  EX_RUNDOWN_REF CancelWorkRundown;
  // Pre-allocated work item claimed once via InterlockedExchangePointer to
  // defer DokanEventRelease off threads that already hold RemoveLock.
  PIO_WORKITEM DeferredReleaseWorkItem;
  // Pre-allocated in DokanMaybeRegisterUncProvider before
  // FsRtlRegisterUncProvider and claimed once via InterlockedExchangePointer so
  // DokanMaybeDeregisterUncProvider never allocates during teardown. Freed in
  // DokanDeleteDcb when unused (for example, inline System-process teardown or
  // failed registration).
  PIO_WORKITEM MupDeregisterWorkItem;
  // Atomic once-flag set alongside IncrementVcbLogCacheCount so cleanup drops
  // g_DokanVcbDriverLogCacheCount at most once, including on unmounted failure.
  volatile LONG LogCacheCounted;
#if DOKAN_ENABLE_OPTIONAL_FSCTLS
  // Biased reference count initialized to 1 in DokanCreateDiskDevice when the
  // DCB is created (alongside ActiveDiskDevices++). Non-FO_STREAM_FILE
  // IRP_MJ_CREATE CAS-increments strictly from > 0; IRP_MJ_CLOSE and
  // DokanDeleteDcb each decrement once, dropping ActiveDiskDevices on 1 -> 0.
  volatile LONG ActiveRefCount;
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS

  // If true, we know the requested mount point is occupied by a dokan drive we
  // can't remove, so force the mount manager to auto-assign a different drive
  // letter.
  BOOLEAN ForceDriveLetterAutoAssignment;
  // Whether the mount manager has notified us of the actual assigned mount
  // point yet. Guarded by Dcb->Resource.
  BOOLEAN MountPointDetermined;

  // Whether to dispatch the driver logs to userland.
  BOOLEAN DispatchDriverLogs;
  // Allow I/O requests to be conveyed to user mode in batches, rather than
  // strictly one for each DeviceIoControl that the DLL issues to fetch a
  // request.
  BOOLEAN AllowIpcBatching;
  // Per-mount debug toggles snapshotted once in DokanEventStart from
  // EVENT_START.Flags and g_Debug so lock/oplock tracing stays consistent for
  // the lifetime of the mount.
  BOOLEAN LockDebugEnabled;
  BOOLEAN LogOplocks;
  // Mount-immutable opt-in for FILE_RENAME_POSIX_SEMANTICS, snapshotted from
  // EVENT_START.Flags (DOKAN_EVENT_POSIX_UNLINK_RENAME) before
  // DO_DEVICE_INITIALIZING is cleared.
  BOOLEAN PosixUnlinkRename;
  // Mount-immutable resolved volume geometry from EVENT_START (defaulted in
  // DokanCreateDiskDevice, finalized in DokanEventStart before
  // DO_DEVICE_INITIALIZING is cleared). SectorSize is a power of two in
  // [DOKAN_MIN_SECTOR_SIZE, DOKAN_MAX_SECTOR_SIZE]; AllocationUnitSize is a
  // power of two in [SectorSize, DOKAN_MAX_ALLOCATION_UNIT_SIZE].
  USHORT SectorSize;
  ULONG AllocationUnitSize;

  // How often to garbage-collect FCBs. If this is 0, we use the historical
  // default behavior of freeing them on the spot and in the current context
  // when RefCount reaches 0 (no open handles or transient pins remaining).
  // DokanEventStart maps nonzero values below
  // MIN_FCB_GARBAGE_COLLECTION_INTERVAL to 0 and clamps values above
  // MAX_FCB_GARBAGE_COLLECTION_INTERVAL. If this is nonzero, then a background
  // thread frees eligible RefCount == 0 FCBs at this interval, requiring them
  // to have had RefCount == 0 for one whole interval before deleting them;
  // never-opened, detached/unlinked, and over-cap (DOKAN_MAX_FCB_GARBAGE_COUNT
  // or DOKAN_MAX_FCB_GARBAGE_BYTES) FCBs are still freed immediately (see
  // DokanScheduleFcbForGarbageCollection). The advantage of the GC approach is
  // that it prevents filter drivers from exponentially slowing down procedures
  // like zip file extraction due to repeatedly rebuilding state that they
  // attach to the FCB header.
  ULONG FcbGarbageCollectionIntervalMs;

  // Contains mount options from user space. See DOKAN_EVENT_* in public.h
  // for possible values.
  ULONG64 MountOptions;

  // Serializes KeepAliveFileObject transitions against IRP_MJ_CLEANUP on
  // control handles (FsContext2 == NULL) via FO_CLEANUP_COMPLETE.
  KSPIN_LOCK KeepAliveLock;

  // Exact FILE_OBJECT on which FSCTL_ACTIVATE_KEEPALIVE succeeded, NULL before
  // activation, or DOKAN_KEEPALIVE_FILE_OBJECT_RETIRED once retired during
  // cleanup. Explicit activation is required so a filter turning one open into
  // open+close+open does not spuriously unmount the volume. Never dereferenced;
  // compared strictly by pointer identity.
  PFILE_OBJECT KeepAliveFileObject;

  // Ownership snapshot and optional cached primary-token fast-path credentials
  // populated from FSCTL_EVENT_START.
  DOKAN_AUTH_CONTEXT AuthContext;
  // Owned self-relative copy of caller-supplied VolumeSecurityDescriptor
  // transferred from DokanEventStart for DOKAN_NETWORK_FILE_SYSTEM mounts,
  // applied to the named volume device object in DokanMountVolume before
  // publication, and freed in DokanDeleteDcb.
  PSECURITY_DESCRIPTOR VolumeSecurityDescriptor;

} DokanDCB, *PDokanDCB;

// Sentinel SessionId marking a mount visible across all sessions (global), and
// returned by GetCurrentSessionId when IoGetRequestorSessionId fails.
#define DOKAN_GLOBAL_SESSION_ID ((ULONG) - 1)

#ifndef MAX_PATH
#define MAX_PATH 260
#endif

// Stack fast-path capacity (in WCHARs, including trailing NUL) for Dokan disk
// and network device names, covering "\Device\Volume{GUID}\" (54 WCHARs) and
// up to a 13-WCHAR DOKAN_DEVICE_PREFIX_NAME network device name (71 WCHARs)
// without pool allocation; callers fall back to DokanAllocZero for longer
// custom overrides.
#define DOKAN_DEVICE_NAME_STACK_CHARS 80u

typedef struct _DOKAN_CONTROL {
  // File System Type
  ULONG Type;
  // Normalized mount point (e.g. "\DosDevices\M:" or "\DosDevices\C:\mnt").
  // Owned NonPagedPoolNx NUL-terminated buffer when Length > 0 (MaximumLength
  // == Length + sizeof(WCHAR) <= 65534); {0, 0, NULL} when empty.
  UNICODE_STRING MountPoint;
  // UNC name used for network volume (same ownership/NUL invariant).
  UNICODE_STRING UNCName;
  // Disk Device Name (same ownership/NUL invariant).
  UNICODE_STRING DeviceName;
  // Always set on MOUNT_ENTRY
  PDokanDCB Dcb;
  // Always set on MOUNT_ENTRY
  PDEVICE_OBJECT DiskDeviceObject;
  // NULL until fully mounted
  PDEVICE_OBJECT VolumeDeviceObject;
  // Session ID of calling process
  ULONG SessionId;
  // Contains information about the flags on the mount
  ULONG64 MountOptions;
} DOKAN_CONTROL, *PDOKAN_CONTROL;

typedef struct _MOUNT_ENTRY {
  LIST_ENTRY ListEntry;
  // Lock automatically acquired by FindMountEntry which must be released
  // when the object access is no longer required.
  ERESOURCE Resource;
  DOKAN_CONTROL MountControl;
} MOUNT_ENTRY, *PMOUNT_ENTRY;

#define IS_DEVICE_READ_ONLY(DeviceObject)                                      \
  (DeviceObject->Characteristics & FILE_READ_ONLY_DEVICE)

// Information that can be attached to an object whose use is governed by an
// ERESOURCE, to help diagnose locking problems. Fields are guarded by the
// file-static leaf spinlock g_DokanLockDebugSpinLock in sys/dokan.c.
typedef struct _DokanResourceDebugInfo {
  // A description of the call site in the code where the resource was
  // exclusively acquired. If it is not exclusively acquired currently, this is
  // NULL.
  const char* ExclusiveLockSite;

  // The thread in which the lock was exclusively acquired. If it is not
  // exclusively acquired currently, this is NULL.
  PKTHREAD ExclusiveOwnerThread;

  // The number of active acquisitions held by ExclusiveOwnerThread. A value
  // greater than 1 means it has been recursively acquired.
  ULONG ExclusiveLockCount;

  // Numeric thread ID of ExclusiveOwnerThread captured via
  // HandleToULong(PsGetCurrentThreadId()), or 0 when not exclusively acquired.
  // Occupies the existing 4-byte trailing padding on 64-bit targets.
  ULONG ExclusiveOwnerThreadId;
} DokanResourceDebugInfo, *PDokanResourceDebugInfo;

typedef enum _DOKAN_VCB_CONDITION {
  VcbNotMounted = 0,
  VcbGood = 1,
  VcbDismountInProgress = 2,
  VcbDismounted = 3,
  VcbDeleted = 4,
} DOKAN_VCB_CONDITION;

typedef struct _DokanVolumeControlBlock {

  FSD_IDENTIFIER Identifier;

  FSRTL_ADVANCED_FCB_HEADER VolumeFileHeader;
  // Distinct header assigned to succeeded pre-HasEventWait opens so filter
  // drivers observe a valid FSRTL_ADVANCED_FCB_HEADER without IsVolumeOpen
  // matching them.
  FSRTL_ADVANCED_FCB_HEADER PreStartFileHeader;
  SECTION_OBJECT_POINTERS SectionObjectPointers;
  FAST_MUTEX AdvancedFCBHeaderMutex;

  ERESOURCE Resource;
  PDOKAN_GLOBAL Global;
  PDEVICE_OBJECT DeviceObject;
  PVPB Vpb;
  // Reference transferred by IopMountVolume on NT_SUCCESS from
  // DokanMountVolume (IrpSp->Parameters.MountVolume.DeviceObject). Dropped
  // after deleting both the volume and disk device objects.
  PDEVICE_OBJECT TargetDeviceObject;
  PDokanDCB Dcb;

  // Links this VCB into Global->VcbList from VcbGood until VcbDeleted.
  // Guarded by Global->VcbListLock.
  LIST_ENTRY VcbLinks;

  // Avl Table storing the DokanFCB instances.
  RTL_AVL_TABLE FcbTable;
  // FCBs detached from FcbTable (ReplacedByRename == TRUE), guarded by
  // Vcb->Resource. Scanned during dismount cache purge (so displaced FCBs
  // cannot keep standby sections pinning Vpb->ReferenceCount) and by
  // DokanHasOpenDescendantFcb (for active non-Unlinked RenameOutcomeUnknown
  // entries only).
  LIST_ENTRY ReplacedFcbList;
  // Number of FCBs currently in FcbTable (live or GC-queued) whose FileName
  // contains ':' when Dcb->UseAltStream is enabled. Guarded by Vcb->Resource
  // (exclusive on writes, shared or exclusive on reads) so regular-file renames
  // skip alternate-stream eviction in O(1) when no stream FCBs are resident.
  ULONG StreamFcbCount;

  // Strict leaf ERESOURCE guarding ActivePosixRenames and
  // ActivePosixRenameBytes (lock order: Vcb->Resource -> Fcb->MainResource ->
  // Vcb->PosixRenameResource; never held across waits, I/O, or any other lock).
  // Kept as an ERESOURCE rather than a spinlock so case-insensitive
  // RtlEqualUnicodeString runs at PASSIVE_LEVEL.
  ERESOURCE PosixRenameResource;
  // Active in-flight (and orphaned awaiting late reply) POSIX node-replacing
  // rename destination fences (DOKAN_POSIX_RENAME_FENCE).
  LIST_ENTRY ActivePosixRenames;
  // Count of entries in ActivePosixRenames; mutated via Interlocked* under
  // PosixRenameResource RW and read via ReadAcquire for an O(1) lock-free fast
  // path on IRP_MJ_CREATE when zero.
  volatile LONG ActivePosixRenameCount;
  // Sum of DestName.Length bytes across ActivePosixRenames (guarded by
  // PosixRenameResource RW).
  SIZE_T ActivePosixRenameBytes;

  // Serializes post-publication Fcb->FileName updates in DokanRenameFcb
  // (exclusive) against all FsRtlNotify* calls traversing uncopied
  // &Fcb->FileName pointers in DirNotifyList (shared), because PNOTIFY_SYNC is
  // opaque in <ntifs.h>. Lock order: Vcb->Resource -> Fcb->MainResource ->
  // Vcb->DirNotifyNameLock -> Vcb->NotifySync (never nested with
  // PosixRenameResource).
  ERESOURCE DirNotifyNameLock;
  // NotifySync is used by notify directory change
  PNOTIFY_SYNC NotifySync;
  LIST_ENTRY DirNotifyList;

  // Pre-allocated single-shot work item claimed under Global->VcbListLock when
  // OpenFileCount hits 0 while Vpb->ReferenceCount is still non-zero or VPB
  // teardown is not yet ready.
  PIO_WORKITEM DismountWorkItem;

  LONG FcbAllocated;
  LONG FcbFreed;
  LONG CcbAllocated;
  LONG CcbFreed;
  // Monotonic DOKAN_VCB_CONDITION state accessed atomically.
  volatile LONG Condition;
  // Active counted opens (plus in-flight IRP_MJ_CREATEs) against this VCB.
  volatile LONG OpenFileCount;
  BOOLEAN HasEventWait;
  // Immutable snapshot of Dcb->DispatchDriverLogs taken at mount so logging
  // checks on a VCB never dereference Dcb.
  BOOLEAN DispatchDriverLogs;
  // Guarded by IoAcquireVpbSpinLock. Set once VPB_MOUNTED is observed on
  // Vcb->Vpb so deletion never clears Vpb->DeviceObject before IopMountVolume
  // finishes post-mount VPB initialization if a trigger failed before waiting.
  BOOLEAN VpbMountedObserved;
  DokanResourceDebugInfo ResourceDebugInfo;
  DOKAN_LOGGER ResourceLogger;

  // Monotonic per-volume FCB identifier generator (first assigned value is 1).
  volatile LONG64 NextFcbId;
  // A mask that all Fcbs created for this volume match. We update this when we
  // deal each one out. In practice, they all tend to have the same first 40
  // bits on x64.
  LONG64 ValidFcbMask;

  PKTHREAD FcbGarbageCollectorThread;
  KEVENT FcbGarbageCollectorStopEvent;
  LIST_ENTRY FcbGarbageList;
  // Number of FCBs and total tracked non-paged bytes (DokanFCB, NUL-terminated
  // FileName buffer, and FcbTable AVL node) currently in FcbGarbageList.
  // Guarded by Vcb->Resource (exclusive on writes, shared or exclusive on
  // reads).
  ULONG FcbGarbageCount;
  SIZE_T FcbGarbageBytes;
  KEVENT FcbGarbageListNotEmpty;

  VOLUME_METRICS VolumeMetrics;
} DokanVCB, *PDokanVCB;

static __inline BOOLEAN DokanHasEventWait(__in const DokanVCB *Vcb) {
  return ReadAcquire8((CHAR const volatile *)&Vcb->HasEventWait) != FALSE;
}

// Sets DEVICE_OBJECT::SectorSize on a Dokan-owned disk or volume device while
// DO_DEVICE_INITIALIZING is still set. AlignmentRequirement intentionally stays
// at FILE_BYTE_ALIGNMENT (0): it constrains DMA buffer-address alignment rather
// than logical sector size, and Dokan is a software virtual device.
static __inline VOID DokanSetDeviceSectorSize(
    _Inout_ PDEVICE_OBJECT DeviceObject, _In_ USHORT SectorSize) {
  ASSERT(FlagOn(DeviceObject->Flags, DO_DEVICE_INITIALIZING));
  ASSERT(SectorSize >= DOKAN_MIN_SECTOR_SIZE &&
         SectorSize <= DOKAN_MAX_SECTOR_SIZE &&
         (SectorSize & (SectorSize - 1u)) == 0u);
  // Virtual disk and volume devices must set DEVICE_OBJECT::SectorSize before
  // clearing DO_DEVICE_INITIALIZING, and the WDK provides no setter API.
#pragma warning(suppress : 28175)
  DeviceObject->SectorSize = SectorSize;
}

// Captures information about how oplocks have been used with an FCB for the
// whole lifetime of the FCB (and therefore the lifetime of the associated
// OPLOCK struct).
typedef struct _DokanOplockDebugInfo {
  // All of the access masks for all IRP_MJ_CREATEs that have ever targeted this
  // FCB, whether or not they were successful.
  ULONG AccessMask;

  // All of the share access flags from all IRP_MJ_CREATEs that have ever
  // targeted this FCB, whether or not they were successful.
  ULONG ShareAccessMask;

  // All of the IRP major functions that have ever been used with this FCB. If
  // a function has been used then 1 << MajorFunction is 1 in here.
  ULONG MajorFunctionMask;

  // All of the RequestedOplockLevel bits that have ever been used with this FCB
  // ORed together.
  ULONG OplockLevelMask;

  // All of the oplock-related FSCTL minor functions values that have ever been
  // used with this FCB. The functions have bits assigned by
  // GetOplockControlDebugInfoBit.
  ULONG OplockFsctlMask;

  // Pointers to all EPROCESS objects that have ever made oplock-related
  // requests (via an FSCTL or IRP_MJ_CREATE) on this FCB, ORed together.
  ULONG64 OplockProcessMask;

  // The number of FILE_OPEN_REQUIRING_OPLOCK opens that have occurred.
  LONG AtomicRequestCount;

  // The number of IRP_MJ_FILE_SYSTEM_CONTROL requests related to oplocks that
  // have occurred.
  LONG OplockFsctlCount;

  // DOKAN_OPLOCK_DEBUG_* values indicating things that have ever happened in
  // the lifetime of the FCB.
  ULONG Flags;
} DokanOplockDebugInfo, *PDokanOplockDebugInfo;

// Flags indicating oplock-related events that have occurred on an FCB.
#define DOKAN_OPLOCK_DEBUG_ATOMIC_BACKOUT 1
#define DOKAN_OPLOCK_DEBUG_COMPLETE_IF_OPLOCKED 2
#define DOKAN_OPLOCK_DEBUG_EXPLICIT_BREAK_IN_CREATE 4
#define DOKAN_OPLOCK_DEBUG_GENERIC_ACKNOWLEDGEMENT 8
#define DOKAN_OPLOCK_DEBUG_CANCELED_CREATE 16
#define DOKAN_OPLOCK_DEBUG_TIMED_OUT_CREATE 32
#define DOKAN_OPLOCK_DEBUG_CREATE_RETRY_QUEUED 64
#define DOKAN_OPLOCK_DEBUG_CREATE_RETRIED 128

typedef struct _DokanFileControlBlock {
  // Locking: Identifier is read-only, no locks needed.
  FSD_IDENTIFIER Identifier;

  // Locking: FIXME
  FSRTL_ADVANCED_FCB_HEADER AdvancedFCBHeader;
  // Locking: FIXME
  SECTION_OBJECT_POINTERS SectionObjectPointers;

  // Locking: FIXME
  FAST_MUTEX AdvancedFCBHeaderMutex;

  // Locking: Main FCB resource referenced by AdvancedFCBHeader.Resource.
  ERESOURCE MainResource;

  // Locking: Lock for paging io.
  ERESOURCE PagingIoResource;

  // Locking: Vcb pointer is read-only, no locks needed.
  PDokanVCB Vcb;
  // Locking: DokanFCBLock{RO,RW}
  LIST_ENTRY NextCCB;

  // Locking: Atomics - not behind an accessor.
  LONG OpenCount; /* Reference between Create - Close */
  // Total lifetime reference count (OpenCount plus transient kernel pins such
  // as FlushAllCachedFcb). Invariant: RefCount >= OpenCount >= 0; the FCB is
  // deleted or scheduled for GC only when RefCount reaches 0.
  LONG RefCount;
  LONG UncleanCount; /* Reference between Create Success - Cleanup */
  // Locking: DokanFCBLockRW. Creates admitted past share/oplock checks and
  // currently pending in user mode (not yet counted in UncleanCount and not
  // including parked pre-admission oplock retries).
  LONG PendingCreateCount;
  // Locking: DokanFCBLockRW. Subset of (UncleanCount + PendingCreateCount)
  // whose effective create access satisfies DokanCoreIsAttributeOnlyAccess.
  // Invariant: 0 <= AttributeOnlyOpenCount <= UncleanCount +
  // PendingCreateCount.
  LONG AttributeOnlyOpenCount;
  // NotificationEvent signaled iff PendingCreateCount == 0. Cleared on 0 -> 1
  // and set on 1 -> 0 strictly under DokanFCBLockRW(Fcb) so POSIX
  // node-replacing renames can drain already-admitted creates on the target
  // without holding any ERESOURCE.
  KEVENT PendingCreateDoneEvent;
  // Locking: Transitions (and paired OverwriteDoneEvent clear/set) are guarded
  // by leaf OverwriteEventLock; increments also hold DokanFCBLockRW(Fcb) so
  // SyncTypeCreateSection cannot slip between section check/purge and
  // reservation, while decrements may run at <= DISPATCH_LEVEL without
  // MainResource during IRP cancellation. Read atomically via ReadAcquire
  // outside OverwriteEventLock. Counts destructive creates (FILE_OVERWRITE,
  // FILE_OVERWRITE_IF, FILE_SUPERSEDE on non-directory, non-target-directory
  // FCBs) and non-paging FileEndOfFileInformation / FileAllocationInformation
  // requests admitted to user mode and not yet completed. Paired with
  // OverwriteDoneEvent (signaled iff count == 0) so SyncTypeCreateSection waits
  // until the kernel IRP completes. Bound to kernel IRP lifetime (exact parity
  // with PendingCreateCount): if a caller cancels or times out the IRP while
  // user mode is still running, the reservation releases so later section opens
  // cannot hang until dismount (a late user-mode truncation after cancel is
  // therefore not fenced).
  volatile LONG PendingOverwriteCount;
  // Strict leaf spinlock serializing PendingOverwriteCount updates with
  // OverwriteDoneEvent 0 -> 1 KeClearEvent and 1 -> 0 KeSetEvent transitions,
  // as well as PendingTruncateList membership and each node's
  // ConcurrentWriteEnd. Never nest with SizeLock or IrpList->ListLock.
  KSPIN_LOCK OverwriteEventLock;
  // Notification event signaled iff PendingOverwriteCount == 0. Guarded on
  // transitions by OverwriteEventLock.
  KEVENT OverwriteDoneEvent;
  // Active DOKAN_PENDING_TRUNCATE nodes for in-flight non-paging
  // FileEndOfFileInformation / FileAllocationInformation IRPs. Guarded by
  // OverwriteEventLock so cancellation can unlink at <= DISPATCH_LEVEL without
  // acquiring MainResource.
  LIST_ENTRY PendingTruncateList;
  // Strict leaf spinlock guarding DeferredWriteList and
  // DeferredWriteWorkerActive so contended non-paging IRP_MJ_WRITE completions
  // coalesce onto at most one DelayedWorkQueue work item per FCB. Never nest
  // with SizeLock, OverwriteEventLock, or IrpList->ListLock, and never hold
  // across allocations, ERESOURCE waits, IRP completion, or logging.
  KSPIN_LOCK DeferredWriteLock;
  // FIFO queue of detached IRP_ENTRY nodes (linked via IRP_ENTRY.ListEntry)
  // awaiting DokanFinishDeferredWrite in DokanCompleteWriteWorkItem. Each
  // queued entry holds an uncompleted IRP (pinning FileObject/CCB/FCB) and a
  // Dcb->CancelWorkRundown reference (CancelRundownAcquired == TRUE).
  LIST_ENTRY DeferredWriteList;
  // TRUE while a DokanCompleteWriteWorkItem is queued or draining
  // DeferredWriteList. Cleared under DeferredWriteLock before completing the
  // last popped IRP_ENTRY so Fcb is never touched after its final IRP finishes.
  BOOLEAN DeferredWriteWorkerActive;
  // Strict leaf spinlock serializing updates to AdvancedFCBHeader.FileSize,
  // AdvancedFCBHeader.AllocationSize, and SizeEpoch (and the epoch check+store
  // in DokanCompleteQueryInformation). Writers store 64-bit sizes via
  // InterlockedExchange64 inside SizeLock so lock-free readers never observe
  // torn 64-bit loads. Never nest with OverwriteEventLock or IrpList->ListLock,
  // and never hold across Cc*/Mm*, IPC, logging, or notifications.
  KSPIN_LOCK SizeLock;
  // Monotonic counter incremented under SizeLock whenever a kernel-observed
  // size mutation completes (non-paging write advancing cached FileSize or
  // AllocationSize, reporting DOKAN_WRITE_REPLY_EOF_EXTENDED, or recording a
  // concurrent write end while PendingOverwriteCount > 0;
  // FileEndOfFileInformation; FileAllocationInformation; or
  // overwrite/supersede create) or a query reply changes cached FileSize or
  // AllocationSize. Read lock-free via
  // DokanReadFcbSizeEpoch at query dispatch so delayed query replies cannot
  // overwrite newer cached sizes. Among overlapping queries sharing an epoch,
  // the first size-changing reply wins; an external backing-store change seen
  // only by a later overlapping query waits for the next non-overlapping query.
  // SizeEpoch orders query replies only: non-paging writes completing during a
  // pending overwrite/resize are preserved via OverwriteConcurrentWriteEnd /
  // PendingTruncateList, while a write dispatched before a resize/overwrite
  // whose reply arrives after it still advances cached FileSize by max until
  // the next uncontended query.
  volatile LONG64 SizeEpoch;
  // Locking: DokanFCBLockRW. Cleanups dispatched whose `DokanExecuteCleanup`
  // has not run yet (still counted in `UncleanCount`).
  LONG PendingCleanupCount;

  // Locking: Read-only after assignment in DokanGetFCB.
  ULONG64 FcbId;
  // Locking: Use atomic flag operations - DokanFCBFlags*
  ULONG Flags;
  // Locking: Functions are ok to call concurrently.
  SHARE_ACCESS ShareAccess;

  // Locking: DokanFCBLock{RO,RW} - e.g. renames change this field.
  // Post-publication modifications must lock Vcb->Resource RW, then
  // Fcb->MainResource RW, and Vcb->DirNotifyNameLock RW around the assignment
  // (DirNotifyList retains uncopied &Fcb->FileName pointers read by
  // FsRtlNotify* under Vcb->DirNotifyNameLock RO), except teardown in
  // DokanDeleteFcb and the in-place case refresh of a GC-queued FCB in
  // DokanCancelFcbGarbageCollection (both run at RefCount == 0 with no CCBs or
  // DirNotifyList entries under Vcb->Resource RW). Direct reads may lock either
  // Vcb->Resource or Fcb->MainResource.
  UNICODE_STRING FileName;

  // Locking: FsRtl routines should be enough after initialization.
  FILE_LOCK FileLock;

  // uint32 ReferenceCount;
  // uint32 OpenHandleCount;
  DokanResourceDebugInfo ResourceDebugInfo;
  DokanResourceDebugInfo PagingIoResourceDebugInfo;

  // Info that is useful for troubleshooting oplock problems in a debugger.
  DokanOplockDebugInfo OplockDebugInfo;

  // Used only when FCB garbage collection is enabled. This is the entry for
  // this FCB in the VCB's list of FCBs that are ready for garbage collection.
  // If it is in this list, then it is also in the usable FCB list. This is
  // guarded by the VCB lock.
  LIST_ENTRY NextGarbageCollectableFcb;

  // Used only when FCB garbage collection is enabled, to ensure that the FCB
  // has been scheduled for deletion long enough to actually delete it. This is
  // owned by the VCB and guarded by the VCB lock.
  BOOLEAN GarbageCollectionGracePeriodPassed;

  // Sticky TRUE once at least one IRP_MJ_CREATE succeeds on this FCB
  // (DokanFinalizeSuccessfulCreate). Never-opened FCBs from failed creates skip
  // Vcb->FcbGarbageList retention and are freed immediately on final release.
  // Written under Fcb->MainResource exclusive; read in
  // DokanScheduleFcbForGarbageCollection under Vcb->Resource and
  // Fcb->MainResource exclusive at RefCount == 0.
  BOOLEAN EverOpened;

  // Links this FCB into Vcb->ReplacedFcbList while ReplacedByRename is TRUE.
  // Guarded by Vcb->Resource.
  LIST_ENTRY ReplacedFcbLinks;

  // TRUE iff this FCB is detached from Vcb->FcbTable (displaced by another FCB
  // renamed onto its name while handles/sections remained open, removed and
  // detached as a stale descendant or alternate-stream FCB during rename,
  // detached when replaced after Unlinked final delete or RenameOutcomeUnknown,
  // or left outside the table because AVL node allocation failed during
  // rename). Cleared back to FALSE if a subsequent DokanRenameFcb re-inserts
  // the FCB; final close must not remove a detached FCB from Vcb->FcbTable.
  // Writes are guarded by Vcb->Resource exclusive (and, for a live conflicting
  // rename target, also Fcb->MainResource exclusive via
  // DokanDetachConflictingRenameTargetLocked so displacement serializes
  // against DokanDispatchCreate and DokanExecuteCleanup; contended POSIX
  // node-replacing targets defer off the pull thread and fall back to lock-free
  // publication on non-directory/unwatched FCBs only after bounded retries;
  // stale descendant/ADS FCBs without armed directory-change waiters are
  // removed and detached without acquiring Fcb->MainResource so rename
  // completion on a pull thread cannot block on a candidate MainResource held
  // across a user-mode round trip such as NtCreateSection or CcFlushCache);
  // published via WriteRelease8 and read outside Vcb->Resource via
  // ReadAcquire8.
  BOOLEAN ReplacedByRename;
  // TRUE once dokan3.sys processes a successful FileRenameInformationEx node
  // rename reply with FILE_RENAME_REPLACE_IF_EXISTS |
  // FILE_RENAME_POSIX_SEMANTICS that displaces this FCB (or a live
  // alternate-stream FCB under the replaced destination path). Distinct from
  // DOKAN_FCB_STATE_DELETE_PENDING so DokanDispatchCleanup dispatched after
  // this flag is published omits DOKAN_DELETE_ON_CLOSE for the old path (a
  // Cleanup dispatched earlier, or after a canceled/timed-out rename, can still
  // carry DOKAN_DELETE_ON_CLOSE), and distinct from ReplacedByRename so
  // OOM-detached, RenameOutcomeUnknown, and evicted source-ADS FCBs remain
  // renameable. Sticky for the FCB's lifetime and always implies
  // ReplacedByRename == TRUE. Written via WriteRelease8 under Vcb->Resource
  // exclusive (plus Fcb->MainResource exclusive for the base target except on
  // the bounded-retry contended non-directory fallback, and for watched
  // directory-index aliases; without Fcb->MainResource for regular displaced
  // destination ADS FCBs); read via DokanFCBIsPosixUnlinked (ReadAcquire8).
  BOOLEAN PosixUnlinked;
  // TRUE once DokanCompleteCleanup has executed the confirmed user-mode final
  // delete cleanup for this FCB (even if concurrent cleanups complete out of
  // order while UncleanCount is still > 0). Protected by DokanFCBLockRW(Fcb)
  // during open lifetimes and reset by DokanResetFcbOpenLifetimeFlags under
  // Vcb->Resource exclusive when OpenCount == 0.
  BOOLEAN FinalDeleteCompleted;
  // TRUE once DokanExecuteCleanup completes the confirmed user-mode final
  // delete cleanup for this FCB and UncleanCount reaches 0. Written via
  // WriteRelease8 under Fcb->MainResource exclusive; read via ReadAcquire8 in
  // DokanGetFCB (under Vcb->Resource) and DokanDispatchCreate (under
  // Fcb->MainResource) so retried or subsequent opens detach this FCB and
  // allocate a fresh one.
  BOOLEAN Unlinked;
  // Latched TRUE when an in-flight rename IRP for this FCB is canceled or timed
  // out after pending registration (so user mode may still commit MoveFile), or
  // if a STATUS_SUCCESS rename completion finds a missing staged rename buffer.
  // Written lock-free via WriteRelease8 at <= DISPATCH_LEVEL without holding
  // any ERESOURCE; read via ReadAcquire8 in DokanGetFCB,
  // DokanScheduleFcbForGarbageCollection, DokanFCBIsDetachedOrUnlinked, and
  // DokanHasOpenDescendantFcb so subsequent or retried opens of the old path
  // detach this FCB and allocate a fresh one instead of aliasing
  // SectionObjectPointers or colliding on FILE_CREATE, while an active
  // non-Unlinked marked FCB continues to block ancestor directory renames under
  // its recorded FileName even after moving to Vcb->ReplacedFcbList. Sticky for
  // the FCB's lifetime (never cleared, so it survives a later DokanRenameFcb
  // and detaches again on the next open of the new name). Trade-off: if user
  // mode ultimately fails the canceled or timed-out rename, existing handles'
  // ShareAccess, oplock, and byte-range-lock state no longer constrains new
  // opens of the same path because they land on a fresh FCB; conversely, if
  // user mode commits a cross-directory move late, ancestor renames of the old
  // parent stay conservatively blocked until existing handles close (and the
  // untracked destination parent is not blocked).
  BOOLEAN RenameOutcomeUnknown;
  // Set once DokanPurgeVolumeCachedSections schedules this FCB for dismount
  // cache/image purge so stacked batches make guaranteed forward progress.
  BOOLEAN PurgedOnDismount;
  // TRUE iff UncleanCount > 0 || PendingCreateCount > 0. Updated solely under
  // DokanFCBLockRW(Fcb) via DokanUpdateFcbOpenOrPendingCreateLocked
  // (WriteRelease8) and read outside Fcb->MainResource via ReadAcquire8 in
  // DokanHasOpenDescendantFcb so overlapping create admission, completion, and
  // cleanup never expose a torn (0, 0) state.
  BOOLEAN HasOpenOrPendingCreate;
} DokanFCB, *PDokanFCB;

#define DokanResourceLockRO(resource)                                          \
  {                                                                            \
    KeEnterCriticalRegion();                                                   \
    ExAcquireResourceSharedLite(resource, TRUE);                               \
  }

#define DokanResourceLockRW(resource)                                          \
  ExEnterCriticalRegionAndAcquireResourceExclusive(resource)

#define DokanResourceUnlock(resource)                                          \
  ExReleaseResourceAndLeaveCriticalRegion(resource)

// ObjectPointer must point to a non-paged Dokan object beginning with
// FSD_IDENTIFIER (such as DokanFCB or DokanVCB) so System Event Log warnings
// report an object/lock type label instead of raw kernel addresses.
VOID DokanResourceLockWithDebugInfo(__in BOOLEAN Writable,
                                    __in PERESOURCE Resource,
                                    __in PDokanResourceDebugInfo DebugInfo,
                                    __in PDOKAN_LOGGER Logger,
                                    __in const char *Site,
                                    __in_opt const UNICODE_STRING *ObjectName,
                                    __in const void *ObjectPointer);

static __inline BOOLEAN DokanResourceTryLockRW(__in PERESOURCE Resource) {
  KeEnterCriticalRegion();
  if (ExAcquireResourceExclusiveLite(Resource, FALSE)) {
    return TRUE;
  }
  KeLeaveCriticalRegion();
  return FALSE;
}

BOOLEAN DokanResourceTryLockRWWithDebugInfo(
    __in PERESOURCE Resource, __in PDokanResourceDebugInfo DebugInfo,
    __in const char *Site);

// Marked DECLSPEC_NOINLINE in non-paged sys/dokan.c so callers in PAGE sections
// can never inline its KeAcquireSpinLock into pageable code.
DECLSPEC_NOINLINE VOID DokanResourceUnlockWithDebugInfo(
    __in PERESOURCE Resource, __in PDokanResourceDebugInfo DebugInfo);

#define DokanStringizeInternal(x) #x
#define DokanStringize(x) DokanStringizeInternal(x)
#define DokanCallSiteID __FUNCTION__ ":" DokanStringize(__LINE__)

#define DokanOpLockDebugEnabled(dcb) ((dcb)->LogOplocks)

#define DokanLockDebugEnabled(dcb) ((dcb)->LockDebugEnabled)

// Pass NULL rather than mutable &(fcb)->FileName in the FCB and paging-I/O lock
// macros so lock-debug contention warnings never read a torn or freed FileName
// buffer during a concurrent rename (DokanLockWarn formats NULL as <no name>
// alongside the object/lock type label in the System Event Log and the FCB
// pointer in DbgPrintEx).
#define DokanFCBLockRW(fcb)                                                   \
  do {                                                                        \
    if (DokanLockDebugEnabled((fcb)->Vcb->Dcb)) {                             \
      DokanResourceLockWithDebugInfo(                                         \
          TRUE, (fcb)->AdvancedFCBHeader.Resource, &(fcb)->ResourceDebugInfo, \
          &(fcb)->Vcb->ResourceLogger, DokanCallSiteID, NULL, (fcb));         \
    } else {                                                                  \
      DokanResourceLockRW((fcb)->AdvancedFCBHeader.Resource);                 \
    }                                                                         \
  } while (0)

static __inline BOOLEAN DokanFCBTryLockRWAt(__in PDokanFCB Fcb,
                                            __in const char *Site) {
  if (DokanLockDebugEnabled(Fcb->Vcb->Dcb)) {
    return DokanResourceTryLockRWWithDebugInfo(Fcb->AdvancedFCBHeader.Resource,
                                               &Fcb->ResourceDebugInfo, Site);
  }
  return DokanResourceTryLockRW(Fcb->AdvancedFCBHeader.Resource);
}

#define DokanFCBTryLockRW(fcb) DokanFCBTryLockRWAt((fcb), DokanCallSiteID)

#define DokanFCBLockRO(fcb)                                                    \
  do {                                                                         \
    if (DokanLockDebugEnabled((fcb)->Vcb->Dcb)) {                              \
      DokanResourceLockWithDebugInfo(                                          \
          FALSE, (fcb)->AdvancedFCBHeader.Resource, &(fcb)->ResourceDebugInfo, \
          &(fcb)->Vcb->ResourceLogger, DokanCallSiteID, NULL, (fcb));          \
    } else {                                                                   \
      DokanResourceLockRO((fcb)->AdvancedFCBHeader.Resource);                  \
    }                                                                          \
  } while (0)

// Non-blocking shared acquire never waits, warns, or updates exclusive-owner
// debug info; DokanResourceUnlockWithDebugInfo inspects
// ExIsResourceAcquiredExclusiveLite, so pairing with DokanFCBUnlock is
// symmetric whether or not LockDebugEnabled is set.
static __inline BOOLEAN DokanResourceTryLockRO(__in PERESOURCE Resource) {
  KeEnterCriticalRegion();
  if (ExAcquireResourceSharedLite(Resource, FALSE)) {
    return TRUE;
  }
  KeLeaveCriticalRegion();
  return FALSE;
}

#define DokanFCBTryLockRO(fcb) \
  DokanResourceTryLockRO((fcb)->AdvancedFCBHeader.Resource)

#define DokanFCBUnlock(fcb)                                               \
  do {                                                                    \
    if (DokanLockDebugEnabled((fcb)->Vcb->Dcb)) {                         \
      DokanResourceUnlockWithDebugInfo((fcb)->AdvancedFCBHeader.Resource, \
                                       &(fcb)->ResourceDebugInfo);        \
    } else {                                                              \
      DokanResourceUnlock((fcb)->AdvancedFCBHeader.Resource);             \
    }                                                                     \
  } while (0)

#define DokanPagingIoLockRW(fcb)                                             \
  do {                                                                       \
    if (DokanLockDebugEnabled((fcb)->Vcb->Dcb)) {                            \
      DokanResourceLockWithDebugInfo(                                        \
          TRUE, &(fcb)->PagingIoResource, &(fcb)->PagingIoResourceDebugInfo, \
          &(fcb)->Vcb->ResourceLogger, DokanCallSiteID, NULL, (fcb));        \
    } else {                                                                 \
      DokanResourceLockRW(&(fcb)->PagingIoResource);                         \
    }                                                                        \
  } while (0)

#define DokanPagingIoLockRO(fcb)                                              \
  do {                                                                        \
    if (DokanLockDebugEnabled((fcb)->Vcb->Dcb)) {                             \
      DokanResourceLockWithDebugInfo(                                         \
          FALSE, &(fcb)->PagingIoResource, &(fcb)->PagingIoResourceDebugInfo, \
          &(fcb)->Vcb->ResourceLogger, DokanCallSiteID, NULL, (fcb));         \
    } else {                                                                  \
      DokanResourceLockRO(&(fcb)->PagingIoResource);                          \
    }                                                                         \
  } while (0)

#define DokanPagingIoUnlock(fcb)                                           \
  do {                                                                     \
    if (DokanLockDebugEnabled((fcb)->Vcb->Dcb)) {                          \
      DokanResourceUnlockWithDebugInfo(&(fcb)->PagingIoResource,           \
                                       &(fcb)->PagingIoResourceDebugInfo); \
    } else {                                                               \
      DokanResourceUnlock(&(fcb)->PagingIoResource);                       \
    }                                                                      \
  } while (0)

// Pass immutable DiskDeviceName rather than mutable MountPoint so lock-debug
// contention waits never read a freed MountPoint or add a Vcb -> Dcb lock edge.
#define DokanVCBLockRW(vcb)                                                   \
  do {                                                                        \
    if (DokanLockDebugEnabled((vcb)->Dcb)) {                                  \
      DokanResourceLockWithDebugInfo(TRUE, &(vcb)->Resource,                  \
                                     &(vcb)->ResourceDebugInfo,               \
                                     &(vcb)->ResourceLogger, DokanCallSiteID, \
                                     (vcb)->Dcb->DiskDeviceName, (vcb));      \
    } else {                                                                  \
      DokanResourceLockRW(&(vcb)->Resource);                                  \
    }                                                                         \
  } while (0)

#define DokanVCBLockRO(vcb)                                                   \
  do {                                                                        \
    if (DokanLockDebugEnabled((vcb)->Dcb)) {                                  \
      DokanResourceLockWithDebugInfo(FALSE, &(vcb)->Resource,                 \
                                     &(vcb)->ResourceDebugInfo,               \
                                     &(vcb)->ResourceLogger, DokanCallSiteID, \
                                     (vcb)->Dcb->DiskDeviceName, (vcb));      \
    } else {                                                                  \
      DokanResourceLockRO(&(vcb)->Resource);                                  \
    }                                                                         \
  } while (0)

#define DokanVCBUnlock(vcb)                                        \
  do {                                                             \
    if (DokanLockDebugEnabled((vcb)->Dcb)) {                       \
      DokanResourceUnlockWithDebugInfo(&(vcb)->Resource,           \
                                       &(vcb)->ResourceDebugInfo); \
    } else {                                                       \
      DokanResourceUnlock(&(vcb)->Resource);                       \
    }                                                              \
  } while (0)

typedef struct _DokanContextControlBlock {
  // Locking: Read only field. No locking needed.
  FSD_IDENTIFIER Identifier;
  // Locking: Read only field. No locking needed.
  PDokanFCB Fcb;
  // Locking: Modified with the *FCB* lock held.
  LIST_ENTRY NextCCB;

  // Locking: 64-bit interlocked access (read in DokanQueryDirectory, written
  // without Fcb->MainResource in DokanCompleteDirectoryControl and on
  // cancel/timeout/unmount in DokanRewindDirectoryCursorOnCanceledRestart at
  // <= DISPATCH_LEVEL).
  ULONG64 Context;

  // Locking: Written once in DokanCompleteCreate before IRP_MJ_CREATE
  // completes; read-only afterward until DokanFreeCCB (on failed create or
  // IRP_MJ_CLOSE).
  ULONG64 UserContext;

  // Locking: Written once under DokanFCBLockRW(Fcb) in
  // DokanAllocateQueryDirectoryEvent, read under DokanFCBLock{RO,RW}(Fcb), and
  // freed (returning any charged PagedPool quota and releasing the process
  // reference) via DokanFreeSearchPattern in DokanFreeCCB during IRP_MJ_CLOSE.
  PWCHAR SearchPattern;
  PEPROCESS SearchPatternQuotaProcess;
  ULONG SearchPatternLength;
  ULONG SearchPatternQuotaBytes;

  // Locking: Use atomic flag operations - DokanCCBFlags*
  ULONG Flags;

  // Locking: Read only field. No locking needed.
  ULONG MountId;

  // Whether this CCB has a pending IRP_MJ_CREATE with
  // FILE_OPEN_REQUIRING_OPLOCK, which has gotten past the request for the
  // oplock in DokanDispatchCreate. If so, the request needs to be backed out if
  // the IRP_MJ_CREATE does not succeed. The flag is cleared when the oplock
  // request is backed out.
  BOOLEAN AtomicOplockRequestPending;

  // Locking: DokanFCBLockRW(Fcb). TRUE iff this handle's share access has been
  // added to Fcb->ShareAccess (via IoSetShareAccess or IoUpdateShareAccess) and
  // has not yet been removed via IoRemoveShareAccess.
  BOOLEAN ShareAccessAdded;

  // Locking: DokanFCBLockRW(Fcb). TRUE iff this create incremented
  // Fcb->PendingCreateCount before user-mode dispatch and has not yet
  // decremented it on completion or synchronous unwind.
  BOOLEAN PendingCreateCounted;

  // Locking: DokanFCBLockRW(Fcb). TRUE iff this destructive create incremented
  // Fcb->PendingOverwriteCount before user-mode dispatch and has not yet
  // decremented it on completion or synchronous unwind.
  BOOLEAN PendingOverwriteCounted;

  // Maximum non-paging write end offset observed during write completion
  // (DokanTryCompleteWrite / DokanFinishDeferredWrite) while this CCB's
  // PendingOverwriteCounted is TRUE (initialized to 0 at admission under
  // DokanFCBLockRW, updated via CAS under DokanFCBLockRO, and capped by any
  // newer successful truncation under DokanFCBLockRW).
  volatile LONG64 OverwriteConcurrentWriteEnd;

  // Locking: DokanFCBLockRW(Fcb). TRUE when FsRtlCheckOplock returned
  // STATUS_OPLOCK_BREAK_IN_PROGRESS for a FILE_COMPLETE_IF_OPLOCKED create;
  // preserved through DokanCompleteCreate when user mode returns
  // STATUS_SUCCESS.
  BOOLEAN OplockBreakInProgress;

  // Locking: DokanFCBLockRW(Fcb). TRUE when DokanDispatchCleanup determined
  // this cleanup is the final delete cleanup (isLastHandle &&
  // DokanFCBIsPendingDeletion); consumed by DokanExecuteCleanup to emit
  // FILE_ACTION_REMOVED once (while still attached) and mark Fcb->Unlinked when
  // UncleanCount reaches 0.
  BOOLEAN FinalDeleteCleanup;

  // Locking: DokanFCBLockRW(Fcb). TRUE iff this handle or admitted create is
  // counted in Fcb->AttributeOnlyOpenCount. Stays TRUE across
  // DokanFinalizeSuccessfulCreate and clears on create failure unwind or
  // DokanExecuteCleanup. Placed here to reuse tail padding before ProcessId.
  BOOLEAN AttributeOnlyCounted;

  // Locking: written under DokanFCBLockRW(Fcb) in DokanBuildCreateEventContext
  // (reset on every attempt, including oplock-break retries) before
  // DokanRegisterPendingIrp; immutable while the create IRP is pending and read
  // by DokanClassifyCreateSizeEffect and DokanCompleteCreate. TRUE when
  // SeAssignSecurity failed on FILE_OPEN_IF, FILE_OVERWRITE_IF, or
  // FILE_SUPERSEDE, in which case SdAssignStatus holds the failing NTSTATUS
  // used to reject a FILE_CREATED reply. Fills the remaining 5 bytes of padding
  // before ProcessId on 64-bit targets.
  BOOLEAN SdAssignFailed;
  NTSTATUS SdAssignStatus;

  // The process that created the CCB, for debugging purposes.
  HANDLE ProcessId;
} DokanCCB, *PDokanCCB;

// Must be called with DokanFCBLockRW(Ccb->Fcb) held.
static __inline VOID DokanRemoveShareAccessIfAdded(__in PFILE_OBJECT FileObject,
                                                   __in PDokanCCB Ccb) {
  if (Ccb->ShareAccessAdded) {
    Ccb->ShareAccessAdded = FALSE;
    IoRemoveShareAccess(FileObject, &Ccb->Fcb->ShareAccess);
  }
}

// Must be called with DokanFCBLockRW(Fcb) held.
static __inline VOID DokanUpdateFcbOpenOrPendingCreateLocked(
    __inout PDokanFCB Fcb) {
  ASSERT(ExIsResourceAcquiredExclusiveLite(&Fcb->MainResource));
  const BOOLEAN active =
      (BOOLEAN)(Fcb->UncleanCount > 0 || Fcb->PendingCreateCount > 0);
  WriteRelease8((CHAR volatile *)&Fcb->HasOpenOrPendingCreate, (CHAR)active);
}

// Must be called with DokanFCBLockRW(Ccb->Fcb) held whenever
// Ccb->PendingCreateCounted is TRUE.
static __inline VOID DokanReleasePendingCreateIfCounted(__in PDokanCCB Ccb) {
  if (Ccb->PendingCreateCounted) {
    Ccb->PendingCreateCounted = FALSE;
    ASSERT(Ccb->Fcb->PendingCreateCount > 0);
    --Ccb->Fcb->PendingCreateCount;
    if (Ccb->Fcb->PendingCreateCount == 0) {
      KeSetEvent(&Ccb->Fcb->PendingCreateDoneEvent, IO_NO_INCREMENT, FALSE);
    }
    DokanUpdateFcbOpenOrPendingCreateLocked(Ccb->Fcb);
  }
}

// Must be called with DokanFCBLockRW(Ccb->Fcb) held whenever
// Ccb->AttributeOnlyCounted is TRUE.
static __inline VOID DokanReleaseAttributeOnlyIfCounted(__in PDokanCCB Ccb) {
  if (Ccb->AttributeOnlyCounted) {
    ASSERT(ExIsResourceAcquiredExclusiveLite(&Ccb->Fcb->MainResource));
    Ccb->AttributeOnlyCounted = FALSE;
    ASSERT(Ccb->Fcb->AttributeOnlyOpenCount > 0);
    --Ccb->Fcb->AttributeOnlyOpenCount;
  }
}

// Increments/decrements Fcb->PendingOverwriteCount and keeps
// Fcb->OverwriteDoneEvent signaled iff the count is 0 under leaf
// Fcb->OverwriteEventLock. Defined out-of-line and DECLSPEC_NOINLINE in
// non-paged sys/util/fcb.c so callers in PAGE sections (such as
// DokanDispatchCreate) can never inline KeAcquireSpinLock into pageable code.
// Acquire callers must also hold DokanFCBLockRW(Fcb) to serialize against
// SyncTypeCreateSection; release is safe at <= DISPATCH_LEVEL without holding
// Fcb->MainResource. Never nest with SizeLock or IrpList->ListLock.
_IRQL_requires_max_(DISPATCH_LEVEL) _IRQL_requires_same_ DECLSPEC_NOINLINE VOID
    DokanAcquirePendingOverwriteRef(__inout PDokanFCB Fcb);

_IRQL_requires_max_(DISPATCH_LEVEL) _IRQL_requires_same_ DECLSPEC_NOINLINE VOID
    DokanReleasePendingOverwriteRef(__inout PDokanFCB Fcb);

// Inserts PendingTruncate (initializing ConcurrentWriteEnd to 0) into
// Fcb->PendingTruncateList and acquires a PendingOverwriteCount reference under
// a single OverwriteEventLock acquisition. Caller must hold
// DokanFCBLockRW(Fcb).
_IRQL_requires_max_(DISPATCH_LEVEL) _IRQL_requires_same_ DECLSPEC_NOINLINE VOID
    DokanAcquirePendingTruncateRef(
        __inout PDokanFCB Fcb, __inout PDOKAN_PENDING_TRUNCATE PendingTruncate);

// Unlinks PendingTruncate (when non-NULL) from Fcb->PendingTruncateList,
// decrements Fcb->PendingOverwriteCount (signaling OverwriteDoneEvent on
// 1 -> 0) under OverwriteEventLock, and frees PendingTruncate outside the lock.
_IRQL_requires_max_(DISPATCH_LEVEL) _IRQL_requires_same_ DECLSPEC_NOINLINE VOID
    DokanReleasePendingTruncateRef(__inout PDokanFCB Fcb,
                                   __inout_opt PDOKAN_PENDING_TRUNCATE
                                       PendingTruncate);

_IRQL_requires_max_(DISPATCH_LEVEL) _IRQL_requires_same_ DECLSPEC_NOINLINE VOID
    DokanRecordPendingTruncateWriteEnd(__inout PDokanFCB Fcb,
                                       __in LONG64 EndOffset);

_IRQL_requires_max_(DISPATCH_LEVEL) _IRQL_requires_same_
    DECLSPEC_NOINLINE LONG64 DokanReadPendingTruncateWriteEnd(
        __inout PDokanFCB Fcb,
        __in const DOKAN_PENDING_TRUNCATE *PendingTruncate);

_IRQL_requires_max_(DISPATCH_LEVEL) _IRQL_requires_same_ DECLSPEC_NOINLINE VOID
    DokanCapPendingTruncateWriteEnds(
        __inout PDokanFCB Fcb,
        __in_opt const DOKAN_PENDING_TRUNCATE *CompletingTruncate,
        __in LONG64 CapEndOffset);

// Must be called with DokanFCBLockRW(Ccb->Fcb) held whenever
// Ccb->PendingOverwriteCounted is TRUE.
static __inline VOID DokanReleasePendingOverwriteIfCounted(__in PDokanCCB Ccb) {
  if (Ccb->PendingOverwriteCounted) {
    Ccb->PendingOverwriteCounted = FALSE;
    DokanReleasePendingOverwriteRef(Ccb->Fcb);
  }
}

static __inline LONG64 DokanReadFcbSizeEpoch(__in const DokanFCB *Fcb) {
  return ReadAcquire64(&Fcb->SizeEpoch);
}

static __inline LONG64 DokanReadFcbFileSize(__in const DokanFCB *Fcb) {
  return ReadAcquire64(&Fcb->AdvancedFCBHeader.FileSize.QuadPart);
}

static __inline LONG64 DokanReadFcbAllocationSize(__in const DokanFCB *Fcb) {
  return ReadAcquire64(&Fcb->AdvancedFCBHeader.AllocationSize.QuadPart);
}

// Snapshot of a validated non-paging IRP_MJ_WRITE reply's offset/size metadata,
// preserved across contended Fcb->MainResource deferral after
// IrpEntry->EventInfo is cleared. Flags holds the validated
// DOKAN_WRITE_REPLY_* bits with DOKAN_WRITE_REPLY_HAS_END_OFFSET normalized to
// whether EndOffset is a valid resolved end offset (always set for non-append
// writes with BytesWritten > 0; set for append writes only when the reply
// supplied DOKAN_WRITE_REPLY_HAS_END_OFFSET).
typedef struct _DOKAN_DEFERRED_WRITE_RESULT {
  LONG64 EndOffset;
  LONG64 EndOfFile;
  LONG64 AllocationSize;
  ULONG Flags;
} DOKAN_DEFERRED_WRITE_RESULT, *PDOKAN_DEFERRED_WRITE_RESULT;

static __inline VOID DokanInitDeferredWriteResult(
    __in const EVENT_INFORMATION *EventInfo, __in BOOLEAN HasValidEndOffset,
    __in LONG64 ResolvedEndOffset, __out PDOKAN_DEFERRED_WRITE_RESULT Out) {
  const ULONG wireFlags = EventInfo->Operation.Write.Flags;
  Out->Flags = (wireFlags & ~DOKAN_WRITE_REPLY_HAS_END_OFFSET) |
               (HasValidEndOffset ? DOKAN_WRITE_REPLY_HAS_END_OFFSET : 0u);
  Out->EndOffset = HasValidEndOffset ? ResolvedEndOffset : 0;
  if ((wireFlags & DOKAN_WRITE_REPLY_HAS_SIZES) != 0u) {
    Out->EndOfFile = EventInfo->Operation.Write.EndOfFile.QuadPart;
    Out->AllocationSize = EventInfo->Operation.Write.AllocationSize.QuadPart;
  } else {
    Out->EndOfFile = 0;
    Out->AllocationSize = 0;
  }
}

static __inline LONG64 DokanGetWriteResultTargetEof(
    __in const DOKAN_DEFERRED_WRITE_RESULT *Result) {
  const LONG64 endOff = (Result->Flags & DOKAN_WRITE_REPLY_HAS_END_OFFSET) != 0u
                            ? Result->EndOffset
                            : 0;
  const LONG64 eof = (Result->Flags & DOKAN_WRITE_REPLY_HAS_SIZES) != 0u
                         ? Result->EndOfFile
                         : 0;
  return eof > endOff ? eof : endOff;
}

// Returns TRUE when a validated, non-paging, positive-length IRP_MJ_WRITE reply
// may advance cached FCB FileSize/AllocationSize, record a concurrent write end
// for a pending overwrite/resize, bump SizeEpoch, or emit
// FILE_NOTIFY_CHANGE_SIZE. Shared by DokanTryCompleteWrite (sys/write.c) and
// DokanClassifyWriteSizeEffect (sys/event.c) so batch size-barrier
// classification stays in sync with write completion.
static __inline BOOLEAN DokanWriteResultNeedsFcbUpdate(
    __in const DokanFCB *Fcb, __in const DOKAN_DEFERRED_WRITE_RESULT *Result,
    __in BOOLEAN HasPendingOverwrite) {
  const BOOLEAN hasEndOffset =
      (BOOLEAN)((Result->Flags & DOKAN_WRITE_REPLY_HAS_END_OFFSET) != 0u);
  const BOOLEAN hasSizes =
      (BOOLEAN)((Result->Flags & DOKAN_WRITE_REPLY_HAS_SIZES) != 0u);
  if ((Result->Flags & DOKAN_WRITE_REPLY_EOF_EXTENDED) != 0u) {
    return TRUE;
  }
  if (!hasEndOffset && !hasSizes) {
    return FALSE;
  }
  if (HasPendingOverwrite) {
    return TRUE;
  }
  const LONG64 targetEof = DokanGetWriteResultTargetEof(Result);
  if (DokanReadFcbFileSize(Fcb) < targetEof) {
    return TRUE;
  }
  if (hasSizes) {
    const LONG64 targetAlloc =
        Result->AllocationSize > targetEof ? Result->AllocationSize : targetEof;
    if (DokanReadFcbAllocationSize(Fcb) < targetAlloc) {
      return TRUE;
    }
  }
  return FALSE;
}

_Requires_lock_held_(Fcb->SizeLock) static __inline VOID
    DokanBumpFcbSizeEpochLocked(__inout PDokanFCB Fcb) {
  const LONG64 next = (LONG64)((ULONG64)Fcb->SizeEpoch + 1u);
  WriteRelease64(&Fcb->SizeEpoch, next);
}

// Records the highest non-paging write end offset observed while each
// currently pending destructive create or non-paging resize on Fcb is in flight
// in user mode. Caller holds DokanFCBLockRO(Fcb) (guarding Fcb->NextCCB against
// insert/remove and PendingOverwriteCounted against state transitions).
static __inline VOID DokanRecordOverwriteConcurrentWriteEnd(
    __in PDokanFCB Fcb, __in LONG64 EndOffset) {
  for (PLIST_ENTRY entry = Fcb->NextCCB.Flink; entry != &Fcb->NextCCB;
       entry = entry->Flink) {
    PDokanCCB ccb = CONTAINING_RECORD(entry, DokanCCB, NextCCB);
    if (!ccb->PendingOverwriteCounted) {
      continue;
    }
    LONG64 current =
        InterlockedCompareExchange64(&ccb->OverwriteConcurrentWriteEnd, 0, 0);
    while (EndOffset > current) {
      LONG64 prev = InterlockedCompareExchange64(
          &ccb->OverwriteConcurrentWriteEnd, EndOffset, current);
      if (prev == current) {
        break;
      }
      current = prev;
    }
  }
  DokanRecordPendingTruncateWriteEnd(Fcb, EndOffset);
}

// Caps sibling pending destructive-create CCBs' and pending non-paging resize
// IRPs' recorded concurrent-write high-water marks after a successful
// truncation/resize so an older late completion cannot resurrect an earlier
// write superseded by this operation. Caller holds DokanFCBLockRW(Fcb)
// exclusively. Defined out-of-line in non-paged sys/util/fcb.c.
_IRQL_requires_max_(DISPATCH_LEVEL) _IRQL_requires_same_ DECLSPEC_NOINLINE VOID
    DokanCapPendingOverwriteWriteEnds(
        __inout PDokanFCB Fcb, __in_opt const DokanCCB *CompletingCcb,
        __in_opt const DOKAN_PENDING_TRUNCATE *CompletingTruncate,
        __in LONG64 CapEndOffset);

//
//  Retrieves the oplock structure embedded in FSRTL_ADVANCED_FCB_HEADER.
//
#define DokanGetFcbOplock(F) &(F)->AdvancedFCBHeader.Oplock

// Calls FsRtlCheckOplock if oplocks are enabled for the volume associated with
// the given FCB. Otherwise, returns STATUS_SUCCESS.
NTSTATUS DokanCheckOplock(
    __in PDokanFCB Fcb,
    __in PIRP Irp,
    __in_opt PVOID Context,
    __in_opt POPLOCK_WAIT_COMPLETE_ROUTINE CompletionRoutine,
    __in_opt POPLOCK_FS_PREPOST_IRP PostIrpRoutine);

typedef struct _REQUEST_CONTEXT {
  PDEVICE_OBJECT DeviceObject;
  ULONG ProcessId;

  // Following variables are set depending the type of DeviceObject Type.
  // Note: For Vcb, Dcb will also be set to Vcb->Dcb.
  PDOKAN_GLOBAL DokanGlobal;
  PDokanDCB Dcb;
  PDokanVCB Vcb;

  PIRP Irp;
  PIO_STACK_LOCATION IrpSp;
  ULONG Flags;
  // Snapshot of Fcb->SizeEpoch captured before DokanRegisterPendingIrp for
  // size-publishing IRP_MJ_QUERY_INFORMATION classes (FileAllInformation,
  // FileStandardInformation, FileNetworkOpenInformation), copied into
  // IRP_ENTRY.RequestContext and verified under Fcb->SizeLock at completion.
  LONG64 QuerySizeEpoch;
  // Owned per-IRP node in Fcb->PendingTruncateList while
  // DOKAN_PENDING_TRUNCATE_COUNTED is set in Flags (NULL otherwise). Kept here
  // rather than in Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT] to
  // stay disjoint from DokanFreePendingRenameContext.
  PDOKAN_PENDING_TRUNCATE PendingTruncate;

  // The IRP was already recompleted by a FsRtl function or we lost ownership.
  BOOLEAN DoNotComplete;

  // Nullify any logging activity for this request.
  BOOLEAN DoNotLogActivity;

  // The IRP is forced timeout for being properly canceled.
  // See DokanCreateIrpCancelRoutine.
  BOOLEAN ForcedCanceled;

  // Whether if we are the top-level IRP.
  BOOLEAN IsTopLevelIrp;
  // TRUE when this IRP_MJ_CREATE is a post-oplock retry inheriting the
  // Vcb->OpenFileCount reference from its first dispatch attempt.
  BOOLEAN IsRetryCreate;
  // TRUE while this dispatch frame owns a Vcb->OpenFileCount reference that
  // must be released if IRP_MJ_CREATE completes synchronously with an error.
  BOOLEAN OwnsVcbOpenRef;
#if DOKAN_ENABLE_OPTIONAL_FSCTLS
  // TRUE while this dispatch frame owns an ActiveControlHandles or
  // Dcb->ActiveRefCount increment from IRP_MJ_CREATE that must roll back if
  // creation fails.
  BOOLEAN OwnsControlHandleRef;
  BOOLEAN OwnsDiskHandleRef;
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS
} REQUEST_CONTEXT, *PREQUEST_CONTEXT;

// IRP list which has pending status
// this structure is also used to store event notification IRP
typedef struct _IRP_ENTRY {
  LIST_ENTRY ListEntry;
  ULONG64 SerialNumber;
  REQUEST_CONTEXT RequestContext;
  BOOLEAN CancelRoutineFreeMemory;
  NTSTATUS AsyncStatus;
  LARGE_INTEGER TickCount;
  PIRP_LIST IrpList;
  // Transient non-owning pointer into the FSCTL_EVENT_PROCESS_N_PULL input
  // buffer; only valid synchronously during DokanCompleteIrp before
  // DokanFreeIrpEntry.
  PEVENT_INFORMATION EventInfo;
  // Pre-allocated work item for PASSIVE_LEVEL cancellation cleanup of
  // IRP_MJ_CREATE, IRP_MJ_CLEANUP, and POSIX node-replacing
  // IRP_MJ_SET_INFORMATION rename IRPs (also reused for contended POSIX rename
  // completion and expired-orphan cleanup; freed by DokanFreeIrpEntry if
  // unused).
  PIO_WORKITEM CancelWorkItem;
  // TRUE while this IRP_ENTRY holds a reference on
  // RequestContext.Dcb->CancelWorkRundown (released by DokanFreeIrpEntry).
  BOOLEAN CancelRundownAcquired;
  // Validated reply metadata for a contended non-paging IRP_MJ_WRITE completion
  // handed to DokanCompleteWriteWorkItem (unused otherwise).
  DOKAN_DEFERRED_WRITE_RESULT DeferredWriteResult;
} IRP_ENTRY, *PIRP_ENTRY;

typedef struct _DRIVER_EVENT_CONTEXT {
  LIST_ENTRY ListEntry;
  // Snapshot of REQUEST_CONTEXT.Flags at AllocateEventContext time, consumed
  // only by DokanOplockComplete; callers that pass the event context to
  // DokanCheckOplock must set DOKAN_MDL_ALLOCATED before allocation.
  ULONG RequestFlags;
  // Non-zero only on staged large-write payloads (never queued on NotifyEvent).
  // Records the exact NonPagedPoolNx allocation byte count reserved against
  // ChargedStagedWriteDcb and its DOKAN_GLOBAL; refunded once by
  // DokanFreeEventContext after freeing this block. Callers must keep
  // ChargedStagedWriteDcb alive until DokanFreeEventContext returns (via the
  // uncompleted IRP's FileObject or Dcb->RemoveLock).
  SIZE_T ChargedStagedWriteBytes;
  PDokanDCB ChargedStagedWriteDcb;
  EVENT_CONTEXT EventContext;
} DRIVER_EVENT_CONTEXT, *PDRIVER_EVENT_CONTEXT;

// WARN: Undocumented Microsoft struct.
// Extra create parameters (ECPs) for Symbolic link.
// Used to get correct casing name when reparse point is used.
#pragma warning(disable : 4214)
struct SYMLINK_ECP_CONTEXT {
  USHORT UnparsedNameLength;
  union {
    USHORT Flags;
    struct {
      USHORT MountPoint : 1;
    } MountPoint;
  } FlagsMountPoint;
  USHORT DeviceNameLength;
  USHORT Zero;
  struct SYMLINK_ECP_CONTEXT *Reparsed;
  UNICODE_STRING Name;
};
#pragma warning(default : 4214)

DRIVER_INITIALIZE DriverEntry;

// Redefine wdm DRIVER_DISPATCH with APC_LEVEL max level
_Function_class_(DRIVER_DISPATCH)
_IRQL_requires_max_(APC_LEVEL)
_IRQL_requires_same_
typedef NTSTATUS DOKAN_DISPATCH(_In_ struct _DEVICE_OBJECT *DeviceObject,
                   _Inout_ struct _IRP *Irp);
// clang-format off
_Dispatch_type_(IRP_MJ_CREATE)
_Dispatch_type_(IRP_MJ_CLOSE)
_Dispatch_type_(IRP_MJ_READ)
_Dispatch_type_(IRP_MJ_WRITE)
_Dispatch_type_(IRP_MJ_FLUSH_BUFFERS)
_Dispatch_type_(IRP_MJ_CLEANUP)
_Dispatch_type_(IRP_MJ_DEVICE_CONTROL)
_Dispatch_type_(IRP_MJ_FILE_SYSTEM_CONTROL)
_Dispatch_type_(IRP_MJ_DIRECTORY_CONTROL)
_Dispatch_type_(IRP_MJ_QUERY_INFORMATION)
_Dispatch_type_(IRP_MJ_SET_INFORMATION)
_Dispatch_type_(IRP_MJ_QUERY_VOLUME_INFORMATION)
_Dispatch_type_(IRP_MJ_SET_VOLUME_INFORMATION)
_Dispatch_type_(IRP_MJ_SHUTDOWN)
_Dispatch_type_(IRP_MJ_LOCK_CONTROL)
_Dispatch_type_(IRP_MJ_QUERY_SECURITY)
_Dispatch_type_(IRP_MJ_SET_SECURITY)
DOKAN_DISPATCH DokanBuildRequest;
// clang-format on

// Re-dispatches an IRP dequeued from Dcb->PendingRetryIrp, preserving any
// DRIVER_CONTEXT_SYNC_WAIT owned by the originating thread without blocking the
// retry thread.
_IRQL_requires_max_(APC_LEVEL) _IRQL_requires_same_ NTSTATUS
    DokanBuildRequestForRetry(_In_ PDEVICE_OBJECT DeviceObject,
                              _Inout_ PIRP Irp);

// Marks Irp pending unless an originating thread owns an active
// DRIVER_CONTEXT_SYNC_WAIT on it, in which case that thread completes Irp
// inline (still returning STATUS_PENDING if FsRtl marked it pending).
_IRQL_requires_max_(DISPATCH_LEVEL) VOID DokanMarkIrpPending(_Inout_ PIRP Irp);

// Claims any active DRIVER_CONTEXT_SYNC_WAIT on an IRP_MJ_CREATE or
// IRP_MJ_SET_INFORMATION IRP and hands completion to the waiting dispatch
// thread. Returns TRUE when ownership transferred; caller must not touch Irp
// afterward. Status must not be STATUS_PENDING.
_IRQL_requires_max_(DISPATCH_LEVEL) BOOLEAN
    DokanTrySignalSyncWait(_Inout_ PIRP Irp, _In_ NTSTATUS Status);

// Build a REQUEST_CONTEXT that holds the Irp, IrpSp and other device
// information that will be passed during all the context of the request. This
// avoids having us getting incorrect value (like IrpSp) after the IRP gets
// canceled or we lose the ownership.
NTSTATUS DokanBuildRequestContext(_In_ PDEVICE_OBJECT DeviceObject,
                                  _In_ PIRP Irp, BOOLEAN IsTopLevelIrp,
                                  _Out_ PREQUEST_CONTEXT RequestContext);

NTSTATUS
DokanDispatchClose(__in PREQUEST_CONTEXT RequestContext);

NTSTATUS
DokanDispatchCreate(__in PREQUEST_CONTEXT RequestContext);

NTSTATUS
DokanDispatchRead(__in PREQUEST_CONTEXT RequestContext);

NTSTATUS
DokanDispatchWrite(__in PREQUEST_CONTEXT RequestContext);

// Checks kernel byte-range locks for a non-paging IRP_MJ_WRITE without
// modifying IrpSp->Parameters.Write.ByteOffset. Returns TRUE when
// RequestContext->Dcb is NULL, FileLockInUserMode is enabled, WriteToEof is
// TRUE (cached FileSize is not authoritative; #1390, #1555), or no conflicting
// lock is held. Caller must
// hold Fcb->MainResource at least shared (or run inline on a STATUS_SUCCESS
// oplock-break resume under the ACK or cleanup thread's FCB lock).
_IRQL_requires_max_(APC_LEVEL) _Must_inspect_result_ BOOLEAN
    DokanCheckWriteByteRangeLock(__in const REQUEST_CONTEXT *RequestContext,
                                 __in PDokanFCB Fcb,
                                 __in LARGE_INTEGER ResolvedOffset,
                                 __in BOOLEAN WriteToEof);

NTSTATUS
DokanDispatchFlush(__in PREQUEST_CONTEXT RequestContext);

NTSTATUS
DokanDispatchQueryInformation(__in PREQUEST_CONTEXT RequestContext);

NTSTATUS
DokanDispatchSetInformation(__in PREQUEST_CONTEXT RequestContext);

NTSTATUS
DokanDispatchQueryVolumeInformation(__in PREQUEST_CONTEXT RequestContext);

NTSTATUS
DokanDispatchSetVolumeInformation(__in PREQUEST_CONTEXT RequestContext);

NTSTATUS
DokanDispatchDirectoryControl(__in PREQUEST_CONTEXT RequestContext);

NTSTATUS
DokanDispatchFileSystemControl(__in PREQUEST_CONTEXT RequestContext);

NTSTATUS
DokanDispatchDeviceControl(__in PREQUEST_CONTEXT RequestContext);

NTSTATUS
DokanDispatchLock(__in PREQUEST_CONTEXT RequestContext);

NTSTATUS
DokanDispatchCleanup(__in PREQUEST_CONTEXT RequestContext);
VOID DokanExecuteCleanup(__in PREQUEST_CONTEXT RequestContext,
                         __in BOOLEAN UserModeCompleted);

NTSTATUS
DokanDispatchShutdown(__in PREQUEST_CONTEXT RequestContext);

NTSTATUS
DokanDispatchQuerySecurity(__in PREQUEST_CONTEXT RequestContext);

NTSTATUS
DokanDispatchSetSecurity(__in PREQUEST_CONTEXT RequestContext);

DRIVER_UNLOAD DokanUnload;

DRIVER_CANCEL DokanIrpCancelRoutine;

DRIVER_CANCEL DokanCreateIrpCancelRoutine;

VOID DokanOplockComplete(IN PVOID Context, IN PIRP Irp);

// Non-paged oplock-break completion routine for non-Create IRPs (such as
// IRP_MJ_LOCK_CONTROL, MDL-backed staged IRP_MJ_WRITE, and
// FileEndOfFileInformation / FileAllocationInformation) that must be
// re-dispatched via Dcb->PendingRetryIrp instead of acquiring
// Fcb->MainResource or calling Cc/Mm inline on the ACK or cleanup thread.
// Context must be the target PDEVICE_OBJECT; Irp must not carry staged
// DRIVER_CONTEXT_EVENT state or a DOKAN_PENDING_TRUNCATE_COUNTED reservation.
VOID DokanRetryIrpAfterOplockBreak(__in PVOID Context, __in PIRP Irp);

VOID DokanPrePostIrp(IN PVOID Context, IN PIRP Irp);

NTSTATUS
DokanCompleteIrp(__in PREQUEST_CONTEXT RequestContext);

NTSTATUS
DokanDiskUserFsRequest(__in PREQUEST_CONTEXT RequestContext);

NTSTATUS
DokanGetAccessToken(__in PREQUEST_CONTEXT RequestContext);

#if DOKAN_ENABLE_OPTIONAL_FSCTLS
NTSTATUS DokanResetPendingIrpTimeout(__in PREQUEST_CONTEXT RequestContext);

NTSTATUS
DokanGetMountPointList(__in PREQUEST_CONTEXT RequestContext);
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS

NTSTATUS
DokanCheckShareAccess(_In_ PREQUEST_CONTEXT RequestContext,
                      _In_ PFILE_OBJECT FileObject, _In_ PDokanFCB FcbOrDcb,
                      _In_ ACCESS_MASK DesiredAccess, _In_ ULONG ShareAccess);

NTSTATUS
DokanDispatchRequest(__in PDEVICE_OBJECT DeviceObject, __in PIRP Irp,
                     BOOLEAN IsTopLevelIrp);

NTSTATUS
DokanEventRelease(__in_opt PREQUEST_CONTEXT RequestContext,
                  __in PDEVICE_OBJECT DeviceObject);

NTSTATUS
DokanGlobalEventRelease(__in PREQUEST_CONTEXT RequestContext);

// Returns TRUE for KernelMode IRPs, or for UserMode IRPs executing in the
// originating non-System process and originating thread context (rejecting
// cross-process attaches and worker-thread re-dispatch before token capture).
_IRQL_requires_max_(DISPATCH_LEVEL) BOOLEAN
    DokanIsInRequestorContext(_In_ const REQUEST_CONTEXT *RequestContext);

// Returns TRUE when Sid is non-NULL, valid, and carries
// SECURITY_MANDATORY_LABEL_AUTHORITY (S-1-16-*).
_IRQL_requires_max_(APC_LEVEL) BOOLEAN
    DokanIsMandatoryLabelSid(_In_opt_ PSID Sid);

// Queries TokenIntegrityLevel on a TOKEN_QUERY kernel handle and writes the
// trailing sub-authority RID to *RidOut after verifying
// DokanIsMandatoryLabelSid and a non-zero sub-authority count. Returns FALSE
// (fail-closed) on any query or validation failure. Call at PASSIVE_LEVEL with
// special kernel APCs enabled.
_IRQL_requires_(PASSIVE_LEVEL) BOOLEAN
    DokanQueryTokenIntegrityRid(_In_ HANDLE TokenHandle, _Out_ PULONG RidOut);

// Returns TRUE (fail-closed) when Token is restricted or write-restricted, is
// an AppContainer token, runs below Medium integrity level, or any query on
// TokenHandle (opened with TOKEN_QUERY) fails. Call at PASSIVE_LEVEL with
// special kernel APCs enabled.
_IRQL_requires_(PASSIVE_LEVEL) BOOLEAN
    DokanIsSandboxedToken(_In_ PACCESS_TOKEN Token, _In_ HANDLE TokenHandle);

_IRQL_requires_(PASSIVE_LEVEL) BOOLEAN
    DokanIsCallerPrivileged(__in PREQUEST_CONTEXT RequestContext);

_IRQL_requires_(PASSIVE_LEVEL) BOOLEAN
    DokanIsCallerAuthorizedForRelease(__in PREQUEST_CONTEXT RequestContext,
                                      __in_opt PDokanDCB Dcb);

// Validates a caller starting a mount in DokanEventStart (requiring originating
// process/thread context and rejecting sandboxed primary or impersonation
// tokens, sub-SecurityImpersonation tokens, and deny-only TokenUser SIDs with
// STATUS_ACCESS_DENIED), snapshots the immutable TokenOwner SID and
// RequiresPrivilegedCaller flag (TRUE for KernelMode or privileged UserMode
// callers), and caches unsandboxed primary-token fast-path credentials into
// AuthContext. Call at PASSIVE_LEVEL with special kernel APCs enabled.
_IRQL_requires_(PASSIVE_LEVEL) NTSTATUS
    DokanCaptureStartAuthContext(__in PREQUEST_CONTEXT RequestContext,
                                 __out PDOKAN_AUTH_CONTEXT AuthContext);

#if DOKAN_ENABLE_OPTIONAL_FSCTLS
// Validates a caller invoking FSCTL_EVENT_MOUNTPOINT_LIST (requiring
// originating process/thread context and rejecting sandboxed primary or
// impersonation tokens and sub-SecurityImpersonation UserMode callers with
// STATUS_ACCESS_DENIED) and sets *IsPrivileged to TRUE for KernelMode or
// DokanIsCallerPrivileged callers. Call at PASSIVE_LEVEL with special kernel
// APCs enabled.
_IRQL_requires_(PASSIVE_LEVEL) NTSTATUS
    DokanAuthorizeMountPointListCaller(__in PREQUEST_CONTEXT RequestContext,
                                       __out PBOOLEAN IsPrivileged);

// Validates a caller invoking FSCTL_MOUNTPOINT_CLEANUP (requiring originating
// process/thread context and rejecting sandboxed primary or impersonation
// tokens, sub-SecurityImpersonation tokens, and non-privileged deny-only
// TokenUser SIDs with STATUS_ACCESS_DENIED) and captures session ID, logon
// AuthenticationId LUID, privilege state, and TokenUser SID (when
// unprivileged). Call at PASSIVE_LEVEL with special kernel APCs enabled.
_IRQL_requires_(PASSIVE_LEVEL) NTSTATUS DokanCaptureSessionCleanupCaller(
    __in PREQUEST_CONTEXT RequestContext,
    __out PDOKAN_SESSION_CLEANUP_CALLER Caller);
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS

// Moves ownership of a captured DOKAN_AUTH_CONTEXT onto a freshly created DCB
// and clears Source.
VOID DokanCommitDcbAuthContext(__inout PDokanDCB Dcb,
                               __inout PDOKAN_AUTH_CONTEXT Source);

// Idempotently releases the process reference, primary token reference, and
// kernel token handle stored in AuthContext (leaving inline OwnerSid,
// HasOwnerSid, and RequiresPrivilegedCaller intact).
VOID DokanReleaseAuthContext(__inout PDOKAN_AUTH_CONTEXT AuthContext);

// Authorizes a caller invoking a control FSCTL routed to
// DokanDiskUserFsRequest. Expects RequestContext->Vcb to be populated from
// Dcb->Vcb beforehand. Call at PASSIVE_LEVEL with special kernel APCs enabled.
_IRQL_requires_(PASSIVE_LEVEL) NTSTATUS
    DokanAuthorizeDiskControlCaller(__in PREQUEST_CONTEXT RequestContext);

NTSTATUS
DokanExceptionFilter(__in PIRP Irp, __in PEXCEPTION_POINTERS ExceptionPointer);

NTSTATUS
DokanExceptionHandler(__in PDEVICE_OBJECT DeviceObject, __in PIRP Irp,
                      __in NTSTATUS ExceptionCode);

NTSTATUS
DokanEventStart(__in PREQUEST_CONTEXT RequestContext);

NTSTATUS
DokanEventWrite(__in PREQUEST_CONTEXT RequestContext);

NTSTATUS DokanGetVolumeMetrics(__in PREQUEST_CONTEXT RequestContext);

// Computes the 8-byte-aligned EVENT_CONTEXT.Length and total
// DRIVER_EVENT_CONTEXT NonPagedPoolNx allocation size for EventContextLength.
// Returns FALSE if EventContextLength is below sizeof(EVENT_CONTEXT) or would
// overflow ULONG when aligned and combined with DRIVER_EVENT_CONTEXT overhead.
_IRQL_requires_max_(DISPATCH_LEVEL) _Must_inspect_result_ BOOLEAN
    DokanCalcEventContextAllocLength(_In_ ULONG EventContextLength,
                                     _Out_ PULONG OutAlignedEventLength,
                                     _Out_ PULONG OutDriverContextLength);

PEVENT_CONTEXT
AllocateEventContextRaw(__in ULONG EventContextLength);

PEVENT_CONTEXT
AllocateEventContext(__in PREQUEST_CONTEXT RequestContext,
                     __in ULONG EventContextLength, __in_opt PDokanCCB Ccb);

_IRQL_requires_max_(DISPATCH_LEVEL) VOID
    DokanFreeEventContext(__in PEVENT_CONTEXT EventContext);

// NonPagedPoolNx budget for staged large-write DRIVER_EVENT_CONTEXT allocations
// (EventContext.Length > EVENT_CONTEXT_MAX_SIZE), measured in exact
// 8-byte-aligned allocation bytes passed to DokanAllocZero.
// DOKAN_STAGED_WRITE_PAGING_RESERVE_BYTES is reserved inside both the per-DCB
// and global caps for IRP_PAGING_IO so non-paging writes stop at
// (cap - reserve) while total staged bytes never exceed either cap. Single
// non-paging writes whose staged allocation exceeds
// DOKAN_MAX_STAGED_WRITE_IRP_BYTES fail with STATUS_INSUFFICIENT_RESOURCES.
#ifndef DOKAN_MAX_STAGED_WRITE_IRP_BYTES
#define DOKAN_MAX_STAGED_WRITE_IRP_BYTES (64u * 1024u * 1024u)
#endif
#ifndef DOKAN_MAX_STAGED_WRITE_DCB_BYTES
#define DOKAN_MAX_STAGED_WRITE_DCB_BYTES (256u * 1024u * 1024u)
#endif
#ifndef DOKAN_MAX_STAGED_WRITE_GLOBAL_BYTES
#define DOKAN_MAX_STAGED_WRITE_GLOBAL_BYTES (512u * 1024u * 1024u)
#endif
#ifndef DOKAN_STAGED_WRITE_PAGING_RESERVE_BYTES
#define DOKAN_STAGED_WRITE_PAGING_RESERVE_BYTES (64u * 1024u * 1024u)
#endif

_Static_assert(
    (ULONGLONG)(DOKAN_MAX_STAGED_WRITE_IRP_BYTES) >=
        (ULONGLONG)EVENT_CONTEXT_MAX_SIZE + 8ULL +
            (ULONGLONG)(sizeof(DRIVER_EVENT_CONTEXT) - sizeof(EVENT_CONTEXT)),
    "DOKAN_MAX_STAGED_WRITE_IRP_BYTES must fit at least one staged write");
_Static_assert(
    (ULONGLONG)(DOKAN_STAGED_WRITE_PAGING_RESERVE_BYTES) <
        (ULONGLONG)(DOKAN_MAX_STAGED_WRITE_DCB_BYTES),
    "DOKAN_STAGED_WRITE_PAGING_RESERVE_BYTES must be below per-DCB cap");
_Static_assert(
    (ULONGLONG)(DOKAN_MAX_STAGED_WRITE_IRP_BYTES) <=
        (ULONGLONG)(DOKAN_MAX_STAGED_WRITE_DCB_BYTES) -
            (ULONGLONG)(DOKAN_STAGED_WRITE_PAGING_RESERVE_BYTES),
    "DOKAN_MAX_STAGED_WRITE_IRP_BYTES must fit in non-paging per-DCB cap");
_Static_assert((ULONGLONG)(DOKAN_MAX_STAGED_WRITE_DCB_BYTES) <=
                   (ULONGLONG)(DOKAN_MAX_STAGED_WRITE_GLOBAL_BYTES),
               "DOKAN_MAX_STAGED_WRITE_DCB_BYTES must not exceed global cap");
_Static_assert((ULONGLONG)(DOKAN_MAX_STAGED_WRITE_GLOBAL_BYTES) <=
                   (ULONGLONG)MAXLONGLONG,
               "DOKAN_MAX_STAGED_WRITE_GLOBAL_BYTES must fit in signed LONG64");

// Reserves Bytes in order against Dcb->StagedWriteBytes and then
// Dcb->Global->StagedWriteBytes using separate atomic CAS loops (also checking
// the per-IRP cap when IsPagingIo is FALSE). Returns FALSE with no net
// outstanding charge on failure, rolling back the per-DCB charge if the global
// reservation fails (concurrent writers on the same DCB may briefly observe
// the tentative per-DCB charge before rollback).
_IRQL_requires_max_(DISPATCH_LEVEL) _Must_inspect_result_ BOOLEAN
    DokanReserveStagedWriteBytes(_Inout_opt_ PDokanDCB Dcb, _In_ SIZE_T Bytes,
                                 _In_ BOOLEAN IsPagingIo);

// Refunds Bytes previously reserved via DokanReserveStagedWriteBytes from
// Dcb->Global->StagedWriteBytes and Dcb->StagedWriteBytes.
_IRQL_requires_max_(DISPATCH_LEVEL) VOID
    DokanReleaseStagedWriteBytes(_Inout_opt_ PDokanDCB Dcb, _In_ SIZE_T Bytes);

#define DOKAN_MAX_ACTIVE_POSIX_RENAMES 512L
#define DOKAN_MAX_ACTIVE_POSIX_RENAME_BYTES (4u * 1024u * 1024u)
#define DOKAN_POSIX_RENAME_FENCE_WAIT_LIMIT 64u

// Refcounted destination-key fence serializing IRP_MJ_CREATE (and concurrent
// POSIX node-replacing renames) on DestName and its alternate streams against
// an in-flight (or orphaned, awaiting late reply) POSIX node-replacing rename
// without holding any ERESOURCE across user-mode IPC.
typedef struct _DOKAN_POSIX_RENAME_FENCE {
  LIST_ENTRY ListEntry;
  PDokanVCB Vcb;
  // Non-owning view into the owning DOKAN_PENDING_RENAME::Buffer (or the
  // renamed FCB's FileName.Buffer while Vcb->Resource RW is still held); read
  // solely under Vcb->PosixRenameResource while Active is TRUE.
  UNICODE_STRING DestName;
  KEVENT DoneEvent;
  volatile LONG RefCount;
  BOOLEAN Active;
  // Set via WriteRelease8 when orphaned by DokanTimeoutThread expiry (never on
  // caller-initiated cancel) so a new POSIX node-replacing rename (including
  // Windows's automatic FILE_RENAME_REPLACE_IF_EXISTS retry) fails fast with
  // STATUS_INSUFFICIENT_RESOURCES instead of stalling a second IrpTimeout.
  // IRP_MJ_CREATE callers still wait on DoneEvent until reconciliation/expiry.
  BOOLEAN TimedOut;
} DOKAN_POSIX_RENAME_FENCE, *PDOKAN_POSIX_RENAME_FENCE;

// Pre-allocated canonical destination filename staged in
// Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT] for an in-flight
// IRP_MJ_SET_INFORMATION rename (FileRenameInformation / Ex). Buffer is owned
// by this struct until DokanCompleteSetInformation transfers it to
// DokanRenameFcb or DokanDestroyPendingRename / DokanFreePendingRenameContext
// frees it. When a POSIX node-replacing rename is canceled or timed out, this
// struct moves onto Dcb->OrphanedPosixRenames (zero allocation) to reconcile
// the late user-mode reply by SerialNumber.
typedef struct _DOKAN_PENDING_RENAME {
  LIST_ENTRY ListEntry;
  PWCH Buffer;
  USHORT Length;
  BOOLEAN IsPosixNodeReplace;
  BOOLEAN CancelRundownAcquired;
  ULONG64 SerialNumber;
  LARGE_INTEGER ExpireTickCount;
  PDokanDCB Dcb;
  PDokanVCB Vcb;
  PIO_WORKITEM WorkItem;
  PDOKAN_POSIX_RENAME_FENCE Fence;
  // Pinned contended FCB while a POSIX node-replacing rename completion is
  // deferred onto CancelWorkItem.
  PDokanFCB ContendedFcb;
  // Snapshot of EVENT_INFORMATION.Operation.SetFile.{Flags, Outcome} preserved
  // across deferred POSIX rename completion after IrpEntry->EventInfo is
  // cleared.
  ULONG DeferredSetFileFlags;
  ULONG DeferredSetFileOutcome;
} DOKAN_PENDING_RENAME, *PDOKAN_PENDING_RENAME;

// Frees any stashed large-write EVENT_CONTEXT stored in
// Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT] on an IRP_MJ_WRITE IRP
// and refunds its staged-write budget reservation via DokanFreeEventContext.
_IRQL_requires_max_(DISPATCH_LEVEL) VOID
    DokanFreePendingWriteEventContext(__in PIRP Irp);

// Releases PendingRename's active POSIX rename fence (if any) before freeing
// Buffer, frees any transferred WorkItem, frees PendingRename, and releases any
// transferred Dcb->CancelWorkRundown reference. Must be called at <= APC_LEVEL.
_IRQL_requires_max_(APC_LEVEL) VOID
    DokanDestroyPendingRename(__in_opt PDOKAN_PENDING_RENAME PendingRename);

// Frees any staged non-fenced DOKAN_PENDING_RENAME (Fence == NULL, no owned
// WorkItem/rundown) stored in
// Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_EVENT] on an
// IRP_MJ_SET_INFORMATION IRP. When a staged rename was present and
// MarkOutcomeUnknown is TRUE, latches Fcb->RenameOutcomeUnknown via
// WriteRelease8 without acquiring any ERESOURCE. Non-paged; safe at
// <= DISPATCH_LEVEL.
_IRQL_requires_max_(DISPATCH_LEVEL) VOID
    DokanFreePendingRenameContext(__inout PIRP Irp,
                                  __in BOOLEAN MarkOutcomeUnknown);

// Pops and destroys any staged DOKAN_PENDING_RENAME (including releasing an
// active POSIX rename fence) at <= APC_LEVEL. When MarkOutcomeUnknown is TRUE,
// latches Fcb->RenameOutcomeUnknown on the source FCB only; destination FCBs
// are marked only after a late STATUS_SUCCESS reply or orphan timeout expiry.
_IRQL_requires_max_(APC_LEVEL) VOID
    DokanReleasePendingRenameContext(__inout PIRP Irp,
                                     __in BOOLEAN MarkOutcomeUnknown);

// Moves a staged POSIX node-replacing DOKAN_PENDING_RENAME from a canceled or
// timed-out PendingIrp entry onto Dcb->OrphanedPosixRenames (transferring
// CancelWorkItem and CancelRundownAcquired, and latching RenameOutcomeUnknown
// on the source FCB) when the volume is not unmounting. When TimedOut is TRUE,
// marks the active fence TimedOut so overlapping POSIX node-replacing renames
// fail fast with STATUS_INSUFFICIENT_RESOURCES. Caller must hold
// Dcb->PendingIrp.ListLock. Returns TRUE if orphaned.
_IRQL_requires_max_(DISPATCH_LEVEL) BOOLEAN
    DokanTryOrphanPosixRenameLocked(__inout PIRP_ENTRY IrpEntry,
                                    __in BOOLEAN TimedOut);

// Moves expired entries from Dcb->OrphanedPosixRenames onto ExpiredList.
// Caller must hold Dcb->PendingIrp.ListLock.
_IRQL_requires_max_(DISPATCH_LEVEL) VOID
    DokanCollectExpiredOrphanPosixRenamesLocked(
        __inout PDokanDCB Dcb, __in LARGE_INTEGER NowTicks,
        __inout PLIST_ENTRY ExpiredList);

// Dispatches expired or committed late-reply orphan POSIX renames onto their
// pre-allocated work items so destination RenameOutcomeUnknown latching and
// fence release run off DokanTimeoutThread and DokanCompleteIrp at
// PASSIVE_LEVEL.
_IRQL_requires_max_(APC_LEVEL) VOID
    DokanQueueExpiredOrphanPosixRenames(__inout PLIST_ENTRY ExpiredList);

// Drains and frees all remaining entries on Dcb->OrphanedPosixRenames during
// unmount (releasing their fences and CancelWorkRundown references without
// latching destination FCBs). Must run after DcbDeletePending is published and
// before ExWaitForRundownProtectionRelease(&Dcb->CancelWorkRundown).
_IRQL_requires_max_(APC_LEVEL) VOID
    DokanReleaseOrphanedPosixRenames(__inout PDokanDCB Dcb);

// Returns TRUE when IrpEntry represents an IRP_PAGING_IO read, write, or
// set-information request (whose completion/cancellation takes no FCB lock).
BOOLEAN DokanIsPagingIoIrp(__in const IRP_ENTRY *IrpEntry);

// Cancels IrpEntry and takes ownership of it (always freeing it either inline
// or on a worker thread). Defers IRP_MJ_CREATE, IRP_MJ_CLEANUP, and un-orphaned
// POSIX node-replacing IRP_MJ_SET_INFORMATION renames (such as during unmount,
// where the destination fence must be released under PosixRenameResource at
// <= APC_LEVEL; normal cancel/timeout orphans them inline) using the
// pre-allocated CancelWorkItem (holding CancelWorkRundown from
// RegisterPendingIrpMain) so drain loops never block on Fcb->MainResource or
// PosixRenameResource.
VOID DokanQueueAsyncCancelPendingIrp(__in PIRP_ENTRY IrpEntry,
                                     __in NTSTATUS Status);

// Frees an IRP_ENTRY to DokanIrpEntryLookasideList, releasing any unused
// CancelWorkItem and CancelWorkRundown reference. Safe at <= DISPATCH_LEVEL.
VOID DokanFreeIrpEntry(__in PIRP_ENTRY IrpEntry);

// Pre-allocates an IRP_ENTRY with a CancelWorkItem for an oplock-parked
// IRP_MJ_CREATE without acquiring CancelWorkRundown (so unmount cannot deadlock
// waiting on a parked oplock). Returns NULL on OOM.
PIRP_ENTRY DokanAllocateCreateCancelEntry(__in PDEVICE_OBJECT DeviceObject);

// Registers a pending IRP and queues EventContext to user mode. Whenever this
// function does not return STATUS_PENDING, it frees EventContext, any staged
// write EventContext or rename context (without latching RenameOutcomeUnknown),
// any DOKAN_PENDING_TRUNCATE_COUNTED reservation, and any DOKAN_MDL_ALLOCATED
// MDL on RequestContext->Irp.
NTSTATUS
DokanRegisterPendingIrp(__in PREQUEST_CONTEXT RequestContext,
                        __in PEVENT_CONTEXT EventContext);

// Registers an oplock-broken IRP for retry on Dcb->PendingRetryIrp, falling
// back to completion (or async cancellation for IRP_MJ_CREATE) on failure. When
// FallbackCancelEntry is non-NULL (required for IRP_MJ_CREATE, allocated via
// DokanAllocateCreateCancelEntry), this routine unconditionally takes ownership
// of it.
VOID DokanRegisterPendingRetryIrp(__in PREQUEST_CONTEXT RequestContext,
                                  __in_opt PIRP_ENTRY FallbackCancelEntry);

// Defers DokanCancelCreateIrp for a failed/canceled oplock-parked Create IRP
// to a PASSIVE_LEVEL system worker thread; safe at <= DISPATCH_LEVEL or with
// FCB locks held. Unconditionally takes ownership of CancelEntry (which must
// be allocated via DokanAllocateCreateCancelEntry).
VOID DokanRegisterAsyncCreateFailure(__in PREQUEST_CONTEXT RequestContext,
                                     __in PIRP_ENTRY CancelEntry,
                                     __in NTSTATUS Status);

// Initializes PullIrpCsq, PullIrpList, and PullTimeoutTimer/PullTimeoutDpc.
// Must be called after DokanInitIrpList(&Dcb->NotifyEvent, ...).
NTSTATUS DokanInitPullIrpQueue(__inout PDokanDCB Dcb);

// Publishes DcbDeletePending under NotifyEvent.ListLock, drains all pended
// pull IRPs with STATUS_NO_SUCH_DEVICE, cancels the expiry timer, and flushes
// queued DPCs. Must be called at PASSIVE_LEVEL outside NotifyEvent.ListLock.
VOID DokanDrainPullIrpQueue(__inout PDokanDCB Dcb);

// Cancels all pended pull IRPs associated with FileObject using
// STATUS_CANCELLED, completing them outside NotifyEvent.ListLock. Call after
// publishing FO_CLEANUP_COMPLETE on FileObject during IRP_MJ_CLEANUP.
VOID DokanCancelPullIrpsForFileObject(__inout PDokanDCB Dcb,
                                      __in PFILE_OBJECT FileObject);

// Copies queued DRIVER_EVENT_CONTEXT items in strict FIFO order from
// Dcb->NotifyEvent into Irp's SystemBuffer (up to OutputBufferLength bytes, or
// one item when !Dcb->AllowIpcBatching), stopping at the first item that does
// not fit (leaving it at the head) and updating Irp->IoStatus.Information.
// Caller must zero Irp->IoStatus.Information before entry and hold
// Dcb->NotifyEvent.ListLock at DISPATCH_LEVEL.
VOID DokanPullEventsLocked(__in PDokanDCB Dcb, __inout PIRP Irp,
                           __in ULONG OutputBufferLength);

// Requires OutputBufferLength >= EVENT_CONTEXT_MAX_SIZE (else returns
// STATUS_BUFFER_TOO_SMALL) and a non-NULL SystemBuffer (else returns
// STATUS_INVALID_PARAMETER). Atomically verifies unmount state, marks
// Vcb->HasEventWait, pulls immediately if NotifyEvent is non-empty
// (STATUS_SUCCESS, or defensive STATUS_BUFFER_TOO_SMALL if the head frame does
// not fit), or pends Irp LIFO in PullIrpCsq (returning STATUS_PENDING) with an
// optional monotonic WaitTimeoutMs (0 = infinite).
NTSTATUS DokanEnqueueOrPullEvents(__inout PDokanDCB Dcb, __in_opt PDokanVCB Vcb,
                                  __inout PIRP Irp,
                                  __in ULONG OutputBufferLength,
                                  __in ULONG WaitTimeoutMs);

VOID DokanEventNotification(__inout PDokanDCB Dcb,
                            __in PEVENT_CONTEXT EventContext);

VOID DokanCompleteDirectoryControl(__in PREQUEST_CONTEXT RequestContext,
                                   __in PEVENT_INFORMATION EventInfo);

// Rewinds Ccb->Context to 0 when a pended SL_RESTART_SCAN (without
// SL_INDEX_SPECIFIED) IRP_MN_QUERY_DIRECTORY is canceled or timed out after
// registration. Safe at <= DISPATCH_LEVEL without Fcb->MainResource.
_IRQL_requires_max_(DISPATCH_LEVEL) VOID
    DokanRewindDirectoryCursorOnCanceledRestart(
        _In_ const IO_STACK_LOCATION *IrpSp);

// Releases a Ccb->SearchPattern buffer allocated from PagedPool and returns any
// PagedPool quota charged against the referenced QuotaProcess.
_IRQL_requires_max_(APC_LEVEL) VOID
    DokanFreeSearchPattern(_In_opt_ PWCHAR Pattern,
                           _In_opt_ PEPROCESS QuotaProcess,
                           _In_ ULONG QuotaBytes);

VOID DokanCompleteRead(__in PREQUEST_CONTEXT RequestContext,
                       __in PEVENT_INFORMATION EventInfo);

// Validates an IRP_MJ_WRITE reply, populates Irp->IoStatus, and attempts to
// finish size, notification, flag, and file-pointer updates without blocking on
// Fcb->MainResource. Returns TRUE when all completion updates ran inline
// (always TRUE for failed, invalid, zero-byte, and paging replies, and whenever
// MainResource is unneeded or acquired shared without waiting). Returns FALSE
// with *OutDeferredWrite populated when MainResource was contended; the caller
// must then invoke DokanFinishDeferredWrite before completing the IRP.
_IRQL_requires_max_(APC_LEVEL) _Check_return_ BOOLEAN
    DokanTryCompleteWrite(__in PREQUEST_CONTEXT RequestContext,
                          __in const EVENT_INFORMATION *EventInfo,
                          __out PDOKAN_DEFERRED_WRITE_RESULT OutDeferredWrite);

// Finishes a non-paging IRP_MJ_WRITE completion after DokanTryCompleteWrite
// returned FALSE: acquires Fcb->MainResource shared (blocking), applies the
// pending-overwrite/size update and size notification, and updates modified
// flags and (when DOKAN_WRITE_REPLY_HAS_END_OFFSET is set in
// WriteResult->Flags) synchronous CurrentByteOffset. Does not complete the IRP.
_IRQL_requires_max_(APC_LEVEL) VOID DokanFinishDeferredWrite(
    __in PREQUEST_CONTEXT RequestContext,
    __in const DOKAN_DEFERRED_WRITE_RESULT *WriteResult);

VOID DokanCompleteQueryInformation(__in PREQUEST_CONTEXT RequestContext,
                                   __in PEVENT_INFORMATION EventInfo);

VOID DokanCompleteSetInformation(__in PREQUEST_CONTEXT RequestContext,
                                 __in PEVENT_INFORMATION EventInfo);

// Attempts to complete an IRP_MJ_SET_INFORMATION without blocking on a
// contended POSIX-replace source, live target, or watched directory-index alias
// MainResource while holding Vcb->Resource RW. Returns FALSE with a pinned
// *OutContendedFcb (and DOKAN_PENDING_RENAME still staged on the IRP) when the
// caller must wait on *OutContendedFcb outside Vcb->Resource and retry. When
// ForceDetachNonDir is TRUE, contended targets without armed directory-change
// waiters are detached lock-free under Vcb->Resource RW instead of deferring.
BOOLEAN DokanTryCompleteSetInformation(
    __in PREQUEST_CONTEXT RequestContext, __in PEVENT_INFORMATION EventInfo,
    __in BOOLEAN ForceDetachNonDir,
    _Outptr_result_maybenull_ PDokanFCB *OutContendedFcb);

// Invokes DokanCompleteCreate safely to time out an IRP_MJ_CREATE from a thread
// that is not already in the context of a file system request.
VOID DokanCancelCreateIrp(__in PREQUEST_CONTEXT RequestContext,
                          __in NTSTATUS Status);

// Unwinds and completes a pending IRP that has already been removed from its
// IRP_LIST with its cancel routine cleared (for unmount or error teardown).
VOID DokanCancelPendingIrp(__in PREQUEST_CONTEXT RequestContext,
                           __in NTSTATUS Status);

VOID DokanCompleteCreate(__in PREQUEST_CONTEXT RequestContext,
                         __in PEVENT_INFORMATION EventInfo);

VOID DokanCompleteCleanup(__in PREQUEST_CONTEXT RequestContext,
                          __in PEVENT_INFORMATION EventInfo);

VOID DokanCompleteLock(__in PREQUEST_CONTEXT RequestContext,
                       __in PEVENT_INFORMATION EventInfo);

VOID DokanCompleteQueryVolumeInformation(__in PREQUEST_CONTEXT RequestContext,
                                         __in PEVENT_INFORMATION EventInfo);

VOID DokanCompleteFlush(__in PREQUEST_CONTEXT RequestContext,
                        __in PEVENT_INFORMATION EventInfo);

VOID DokanCompleteQuerySecurity(__in PREQUEST_CONTEXT RequestContext,
                                __in PEVENT_INFORMATION EventInfo);

VOID DokanCompleteSetSecurity(__in PREQUEST_CONTEXT RequestContext,
                              __in PEVENT_INFORMATION EventInfo);

VOID DokanNoOpRelease(__in PVOID Fcb);

BOOLEAN
DokanNoOpAcquire(__in PVOID Fcb, __in BOOLEAN Wait);

NTSTATUS
DokanCreateGlobalDiskDevice(__in PDRIVER_OBJECT DriverObject,
                            __out PDOKAN_GLOBAL *DokanGlobal);

VOID DokanRegisterGlobalFileSystems(__inout PDOKAN_GLOBAL DokanGlobal);

VOID DokanTeardownGlobalDevices(__in PDOKAN_GLOBAL DokanGlobal,
                                __in BOOLEAN DeferResourceDelete);

// Creates a non-exclusive named device object via IoCreateDeviceSecure with
// DefaultSddlString and immediately applies explicit LOCAL SYSTEM owner and
// group (O:SY, G:SY) and a Medium integrity NO_WRITE_UP mandatory label
// (S:(ML;;NW;;;ME)) while DO_DEVICE_INITIALIZING is still set, leaving the DACL
// from DefaultSddlString unchanged. Outside an unimpersonated System thread,
// the owner/group/label update runs synchronously via RunAsSystem (the worker
// acquires no Dokan locks); callers must not hold locks that a system
// thread-creation callback could contend on. On failure, deletes any newly
// created device object and sets *DeviceObject to NULL. Call at PASSIVE_LEVEL
// with special kernel APCs enabled.
_IRQL_requires_(PASSIVE_LEVEL) _Must_inspect_result_ NTSTATUS
    DokanCreateSecureDevice(
        _In_ PDRIVER_OBJECT DriverObject, _In_ ULONG DeviceExtensionSize,
        _In_ PUNICODE_STRING DeviceName, _In_ DEVICE_TYPE DeviceType,
        _In_ ULONG DeviceCharacteristics,
        _In_ PCUNICODE_STRING DefaultSddlString,
        _Outptr_result_nullonfailure_ PDEVICE_OBJECT *DeviceObject);

NTSTATUS
DokanSetVolumeSecurity(__in PDEVICE_OBJECT DeviceObject,
                       __in PSECURITY_DESCRIPTOR SecurityDescriptor);

// Creates the disk device object and populates DokanControl. On entry,
// DokanControl must not hold owned string buffers. On success, the caller owns
// DokanControl's string buffers and must release them with
// DokanFreeControlStrings; on failure, DokanControl is zeroed.
NTSTATUS
DokanCreateDiskDevice(__in PDRIVER_OBJECT DriverObject, __in ULONG MountId,
                      __in PWCHAR MountPoint, __in PWCHAR UNCName,
                      __in_opt PSECURITY_DESCRIPTOR VolumeSecurityDescriptor,
                      __in ULONG sessionID, __in PWCHAR BaseGuid,
                      __in PDOKAN_GLOBAL DokanGlobal,
                      __in DEVICE_TYPE DeviceType,
                      __in ULONG DeviceCharacteristics,
                      __in BOOLEAN MountGlobally, __in BOOLEAN UseMountManager,
                      __out PDOKAN_CONTROL DokanControl);

VOID DokanInitVpb(__in PVPB Vpb, __in PDEVICE_OBJECT VolumeDevice);
BOOLEAN DokanAdvanceDcbCondition(__inout PDokanDCB Dcb,
                                 __in DOKAN_DCB_CONDITION Target);
VOID DokanDisableDeviceInterfacesAndSymlink(__inout PDokanDCB Dcb);
VOID DokanDeleteDcb(__in_opt PDokanDCB Dcb);
// Tears down a DCB whose start sequence failed before or during mount. Caller
// must hold an Ob reference on Dcb->DeviceObject and must not hold RemoveLock,
// DokanGlobal->Resource, mountEntry->Resource, or Dcb->Resource.
VOID DokanReleaseUnmountedDcb(__in PDokanDCB Dcb);
// Checks whether a VcbDismounted volume can be unlinked and deleted (or
// schedules its single-shot retry work item if Vpb->ReferenceCount is still
// non-zero or VPB teardown is not yet ready). Caller must hold an Ob reference
// on Vcb->DeviceObject and hold no locks.
BOOLEAN DokanCheckForDismount(__in PDokanVCB Vcb);
// Releases one Vcb->OpenFileCount reference and calls DokanCheckForDismount on
// the 1 -> 0 transition while keeping Vcb->DeviceObject pinned.
VOID DokanReleaseVcbOpenRef(__in PDokanVCB Vcb);
// Reaps all VcbDismounted entries on DokanGlobal->VcbList whose OpenFileCount
// and Vpb->ReferenceCount are both 0 and whose VPB teardown is ready.
VOID DokanScanForDismountedVcb(__in_opt PDOKAN_GLOBAL DokanGlobal);
// Zero-allocation mount entry removal matching DiskDeviceName (best-effort
// DokanLogInfo logging inside FindMountEntryLocked still allocates temporary
// buffers at PASSIVE_LEVEL and ignores allocation failure). Caller must be at
// PASSIVE_LEVEL and must not hold any MountEntry lock.
VOID DokanRemoveMountEntryByDeviceName(
    __in PDOKAN_GLOBAL DokanGlobal,
    __in_opt const UNICODE_STRING *DiskDeviceName);
VOID DokanDeleteMountPoint(__in_opt PREQUEST_CONTEXT RequestContext,
                           __in PDokanDCB Dcb);

// Create FSCTL_SET_REPARSE_POINT payload request to be sent with
// SetDirectoryReparsePoint.
PCHAR CreateSetReparsePointRequest(__in PREQUEST_CONTEXT RequestContext,
                                   __in PUNICODE_STRING SymbolicLinkName,
                                   __out PULONG Length);

// Open a directory synchronously with OBJ_FORCE_ACCESS_CHECK, reject
// pre-existing reparse points, and issue FSCTL_SET_REPARSE_POINT.
NTSTATUS SetDirectoryReparsePoint(__in PDRIVER_OBJECT DriverObject,
                                  __in_opt PREQUEST_CONTEXT RequestContext,
                                  __in PUNICODE_STRING Path, __in PCHAR Input,
                                  __in ULONG Length);

// Open a directory synchronously, verify on the same handle that its mount
// point reparse target matches ExpectedTarget + L"\\", and only then delete
// the reparse point.
NTSTATUS DeleteVerifiedDirectoryReparsePoint(
    __in PDRIVER_OBJECT DriverObject, __in_opt PREQUEST_CONTEXT RequestContext,
    __in PUNICODE_STRING Path, __in PUNICODE_STRING ExpectedTarget);

// Run function as System user and wait that it returns.
NTSTATUS RunAsSystem(_In_ PKSTART_ROUTINE StartRoutine,
                     _In_opt_ PVOID StartContext);

NTSTATUS DokanOplockRequest(__in PREQUEST_CONTEXT RequestContext);
NTSTATUS DokanCommonLockControl(__in PREQUEST_CONTEXT RequestContext);

// Complete the IRP. This can happen at the end of the dispatch routines if
// dispatch to userland is not needed or only happen after we received the
// answer from userland.
VOID DokanCompleteIrpRequest(__in PIRP Irp, __in NTSTATUS Status);

// DokanNotifyReportChange* returns
// - STATUS_OBJECT_NAME_INVALID if there appears to be an invalid name stored
//   in the NotifyList.
// - STATUS_INVALID_PARAMETER if Vcb is NULL, FileName is NULL/empty/odd-length,
//   or the string passed in triggers an access violation.
// - STATUS_SUCCESS otherwise.
NTSTATUS DokanNotifyReportChangeForVcb(__in PREQUEST_CONTEXT RequestContext,
                                       __in PDokanVCB Vcb,
                                       __in PUNICODE_STRING FileName,
                                       __in ULONG FilterMatch,
                                       __in ULONG Action);

NTSTATUS DokanNotifyReportChange0(__in PREQUEST_CONTEXT RequestContext,
                                  __in PDokanFCB Fcb,
                                  __in PUNICODE_STRING FileName,
                                  __in ULONG FilterMatch,
                                  __in ULONG Action);

NTSTATUS DokanNotifyReportChange(__in PREQUEST_CONTEXT RequestContext,
                                 __in PDokanFCB Fcb,
                                 __in ULONG FilterMatch,
                                 __in ULONG Action);

// Ends all pending waits for directory change notifications.
VOID DokanCleanupAllChangeNotificationWaiters(__in PDokanVCB Vcb);

// Backs out an atomic oplock request that was made in DokanDispatchCreate. This
// should be called if the IRP for which the request was made is about to fail.
VOID DokanMaybeBackOutAtomicOplockRequest(__in PDokanCCB Ccb, __in PIRP Irp);

PDokanCCB DokanAllocateCCB(__in PREQUEST_CONTEXT RequestContext, __in PDokanFCB Fcb);

NTSTATUS
DokanFreeCCB(__in PREQUEST_CONTEXT RequestContext, __in PDokanCCB Ccb);

// Creates a system thread (using OBJ_KERNEL_HANDLE) and captures its
// referenced PKTHREAD into *Thread. If ObReferenceObjectByHandle fails, signals
// StopEvent (when provided), waits on the thread handle, and closes it.
NTSTATUS DokanStartSystemThread(_In_ PKSTART_ROUTINE StartRoutine,
                                _In_opt_ PVOID StartContext,
                                _In_opt_ PKEVENT StopEvent,
                                _Outptr_result_nullonfailure_ PKTHREAD *Thread);

// Signals StopEvent, waits for *Thread to terminate (unless called on *Thread
// itself), clears *Thread, and drops the thread object reference.
VOID DokanStopSystemThread(__in PKEVENT StopEvent, __inout PKTHREAD *Thread);

NTSTATUS
DokanStartCheckThread(__in PDokanDCB Dcb);

VOID DokanStopCheckThread(__in PDokanDCB Dcb);

// Whether the Ccb is part of the given mount Dcb.
BOOLEAN IsCcbAndDcbSameMount(__in PREQUEST_CONTEXT RequestContext, __in PDokanCCB Ccb, __in PDokanDCB Dcb);

// Returns TRUE iff FileObject is a non-stream FILE_OBJECT with FsContext2 ==
// NULL whose FsContext matches one of Vcb's two header tags assigned by
// successful VCB IRP_MJ_CREATE exits without a CCB: SetFileObjectForVCB
// (&Vcb->VolumeFileHeader) or DokanHandlePreStartCreate
// (&Vcb->PreStartFileHeader). Does not dereference Vcb->Dcb.
_IRQL_requires_max_(DISPATCH_LEVEL) _Must_inspect_result_
    static __inline BOOLEAN
    DokanIsOwnedVcbHeaderFileObject(_In_ const DokanVCB *Vcb,
                                    _In_opt_ const FILE_OBJECT *FileObject) {
  return (BOOLEAN)(FileObject != NULL &&
                   !FlagOn(FileObject->Flags, FO_STREAM_FILE) &&
                   FileObject->FsContext2 == NULL &&
                   (FileObject->FsContext == &Vcb->VolumeFileHeader ||
                    FileObject->FsContext == &Vcb->PreStartFileHeader));
}

// Returns TRUE and populates OutCcb/OutFcb iff FileObject is a non-stream
// FILE_OBJECT carrying a DokanCCB belonging to RequestContext->Vcb and
// RequestContext->Dcb with FsContext == &Fcb->AdvancedFCBHeader. Does not
// reject unmount-pending VCBs so IRP_MJ_CLEANUP, IRP_MJ_CLOSE, and oplock break
// acknowledgements can still handle same-mount objects. Validates
// Fcb->Vcb == Vcb before calling IsCcbAndDcbSameMount so foreign or cross-mount
// objects never dereference RequestContext->Dcb (a valid same-VCB CCB holds
// Vcb->OpenFileCount >= 1, keeping Vcb->Dcb alive).
_IRQL_requires_max_(APC_LEVEL) _Success_(return != FALSE) _Must_inspect_result_
    static __inline BOOLEAN DokanTryGetOwnedFileObjectCcb(
        _In_ PREQUEST_CONTEXT RequestContext,
        _In_opt_ const FILE_OBJECT *FileObject,
        _Outptr_result_nullonfailure_ PDokanCCB *OutCcb,
        _Outptr_result_nullonfailure_ PDokanFCB *OutFcb) {
  _Static_assert(FIELD_OFFSET(DokanCCB, Identifier) == 0,
                 "DokanCCB must begin with FSD_IDENTIFIER");
  _Static_assert(FIELD_OFFSET(DokanFCB, Identifier) == 0,
                 "DokanFCB must begin with FSD_IDENTIFIER");
  *OutCcb = NULL;
  *OutFcb = NULL;
  if (FileObject == NULL || RequestContext->Vcb == NULL ||
      RequestContext->Dcb == NULL ||
      FlagOn(FileObject->Flags, FO_STREAM_FILE) ||
      FileObject->FsContext == NULL || FileObject->FsContext2 == NULL) {
    return FALSE;
  }
  PDokanCCB ccb = (PDokanCCB)FileObject->FsContext2;
  if (GetIdentifierType(ccb) != CCB) {
    return FALSE;
  }
  PDokanFCB fcb = ccb->Fcb;
  if (fcb == NULL || GetIdentifierType(fcb) != FCB ||
      fcb->Vcb != RequestContext->Vcb ||
      FileObject->FsContext != &fcb->AdvancedFCBHeader) {
    return FALSE;
  }
  if (!IsCcbAndDcbSameMount(RequestContext, ccb, RequestContext->Dcb)) {
    return FALSE;
  }
  *OutCcb = ccb;
  *OutFcb = fcb;
  return TRUE;
}

BOOLEAN
DokanCheckCCB(__in PREQUEST_CONTEXT RequestContext, __in_opt PDokanCCB Ccb);

NTSTATUS
DokanStartEventNotificationThread(__in PDokanDCB Dcb);

VOID DokanStopEventNotificationThread(__in PDokanDCB Dcb);

// Signals Vcb->FcbGarbageCollectorStopEvent, waits for
// Vcb->FcbGarbageCollectorThread to exit, flushes pending FCB garbage, and
// drops the thread reference.
VOID DokanStopFcbGarbageCollectorThread(__in PDokanVCB Vcb);

VOID DokanUpdateTimeout(__out PLARGE_INTEGER KickCount, __in ULONG Timeout);

// Acquires Dcb->RemoveLock briefly with a local tag, reads Dcb->Vcb with
// acquire semantics, and returns an Ob-referenced volume DEVICE_OBJECT (or NULL
// if the DCB is unmounted or RemoveLock is already removed). Safe at
// <= DISPATCH_LEVEL.
_Ret_maybenull_ PDEVICE_OBJECT DokanTryReferenceVcbDevice(__in PDokanDCB Dcb);

VOID DokanUnmount(__in_opt PREQUEST_CONTEXT RequestContext, __in PDokanDCB Dcb);

// Claims Dcb->DeferredReleaseWorkItem and queues an asynchronous
// DokanEventRelease on a system worker thread, pinning the volume device object
// until the call completes. Safe to call while holding Dcb->RemoveLock. Callers
// must keep Dcb and Dcb->DeviceObject alive across the call (for example, via
// Dcb->RemoveLock or DokanTimeoutThread).
VOID DokanQueueDeferredRelease(__in PDokanDCB Dcb);

#if DOKAN_ENABLE_OPTIONAL_FSCTLS
FORCEINLINE VOID DokanAcquireWorkItemRef(__in_opt PDOKAN_GLOBAL DokanGlobal) {
  if (DokanGlobal != NULL) {
    InterlockedIncrement(&DokanGlobal->ActiveWorkItems);
  }
}

// Must remain the final statement of a work-item callback: the IO_WORKITEM
// reference keeps the driver image mapped past return, not DokanGlobal or the
// driver's lookaside lists.
FORCEINLINE VOID DokanReleaseWorkItemRef(__in_opt PDOKAN_GLOBAL DokanGlobal) {
  if (DokanGlobal != NULL) {
    LONG remaining = InterlockedDecrement(&DokanGlobal->ActiveWorkItems);
    ASSERT(remaining >= 0);
    UNREFERENCED_PARAMETER(remaining);
  }
}

FORCEINLINE VOID DokanQueueTrackedWorkItem(__in_opt PDOKAN_GLOBAL DokanGlobal,
                                           __in PIO_WORKITEM WorkItem,
                                           __in PIO_WORKITEM_ROUTINE_EX Routine,
                                           __in WORK_QUEUE_TYPE QueueType,
                                           __in_opt PVOID Context) {
  DokanAcquireWorkItemRef(DokanGlobal);
  IoQueueWorkItemEx(WorkItem, Routine, QueueType, Context);
}

FORCEINLINE VOID DokanReleaseDiskDeviceRef(__in PDOKAN_GLOBAL DokanGlobal,
                                           __inout PDokanDCB Dcb) {
  LONG remaining = InterlockedDecrement(&Dcb->ActiveRefCount);
  ASSERT(remaining >= 0);
  if (remaining == 0) {
    LONG disks = InterlockedDecrement(&DokanGlobal->ActiveDiskDevices);
    ASSERT(disks >= 0);
    UNREFERENCED_PARAMETER(disks);
  }
}
#else
FORCEINLINE VOID DokanAcquireWorkItemRef(__in_opt PDOKAN_GLOBAL DokanGlobal) {
  UNREFERENCED_PARAMETER(DokanGlobal);
}

FORCEINLINE VOID DokanReleaseWorkItemRef(__in_opt PDOKAN_GLOBAL DokanGlobal) {
  UNREFERENCED_PARAMETER(DokanGlobal);
}

FORCEINLINE VOID DokanQueueTrackedWorkItem(__in_opt PDOKAN_GLOBAL DokanGlobal,
                                           __in PIO_WORKITEM WorkItem,
                                           __in PIO_WORKITEM_ROUTINE_EX Routine,
                                           __in WORK_QUEUE_TYPE QueueType,
                                           __in_opt PVOID Context) {
  UNREFERENCED_PARAMETER(DokanGlobal);
  IoQueueWorkItemEx(WorkItem, Routine, QueueType, Context);
}
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS

BOOLEAN IsUnmountPending(__in PDEVICE_OBJECT DeviceObject);

BOOLEAN IsMounted(__in PDEVICE_OBJECT DeviceObject);

BOOLEAN IsDeletePending(__in PDEVICE_OBJECT DeviceObject);

BOOLEAN IsUnmountPendingVcb(__in PDokanVCB vcb);

// Frees any owned string buffers in DokanControl and resets them to
// {0, 0, NULL}. Does not free the DOKAN_CONTROL struct itself.
VOID DokanFreeControlStrings(__inout_opt PDOKAN_CONTROL DokanControl);

// Inserts a new mount entry holding a deep copy of DokanControl (caller retains
// ownership of DokanControl's string buffers). Returns TRUE on success, or
// FALSE if allocation or initialization fails.
BOOLEAN InsertMountEntry(__in PDOKAN_GLOBAL DokanGlobal,
                         __in const DOKAN_CONTROL *DokanControl);

// Returns the mount entry for the given DokanControl if present.
// The mount entry returned has its resource locked
// and must be released when its access is no longer required.
// Caller must be at PASSIVE_LEVEL in a critical region and must not hold any
// MountEntry lock.
// clang-format off
_Ret_maybenull_
_When_(return != NULL && ExclusiveLock,
       _Acquires_exclusive_lock_(return->Resource))
_When_(return != NULL && !ExclusiveLock,
       _Acquires_shared_lock_(return->Resource))
PMOUNT_ENTRY FindMountEntry(__in PDOKAN_GLOBAL DokanGlobal,
                            __in const DOKAN_CONTROL *DokanControl,
                            __in BOOLEAN ExclusiveLock);

// Returns the mount entry matching normalized MountPoint and SessionId (or
// global DOKAN_GLOBAL_SESSION_ID) if present. Compares MountPoint directly as
// a UNICODE_STRING without allocating or borrowing into a DOKAN_CONTROL, so
// the lookup cannot fail with OOM (returns NULL when MountPoint is invalid or
// has no matching entry); best-effort DokanLogInfo logging inside
// FindMountEntryLocked still allocates temporary buffers at PASSIVE_LEVEL and
// ignores allocation failure.
// The mount entry returned has its resource locked
// and must be released when its access is no longer required.
// Caller must be at PASSIVE_LEVEL in a critical region and must not hold any
// MountEntry lock.
_Ret_maybenull_
_When_(return != NULL && ExclusiveLock,
       _Acquires_exclusive_lock_(return->Resource))
_When_(return != NULL && !ExclusiveLock,
       _Acquires_shared_lock_(return->Resource))
PMOUNT_ENTRY FindMountEntryByMountPoint(
    __in PDOKAN_GLOBAL DokanGlobal,
    __in_opt const UNICODE_STRING *MountPoint,
    __in ULONG SessionId,
    __in BOOLEAN ExclusiveLock);

// Returns the mount entry matching DiskDeviceName if present. Compares
// DiskDeviceName directly as a UNICODE_STRING without allocating, so the
// lookup cannot fail with OOM (returns NULL only when DiskDeviceName is invalid
// or has no matching entry); best-effort DokanLogInfo logging inside
// FindMountEntryLocked still allocates temporary buffers at PASSIVE_LEVEL and
// ignores allocation failure.
// The mount entry returned has its resource locked
// and must be released when its access is no longer required.
// Caller must be at PASSIVE_LEVEL in a critical region and must not hold any
// MountEntry lock.
_Ret_maybenull_
_When_(return != NULL && ExclusiveLock,
       _Acquires_exclusive_lock_(return->Resource))
_When_(return != NULL && !ExclusiveLock,
       _Acquires_shared_lock_(return->Resource))
PMOUNT_ENTRY FindMountEntryByName(__in PDOKAN_GLOBAL DokanGlobal,
                                  __in_opt const UNICODE_STRING *DiskDeviceName,
                                  __in BOOLEAN ExclusiveLock);
// clang-format on

NTSTATUS DokanAllocateMdl(__in PREQUEST_CONTEXT RequestContext,
                          __in ULONG Length);

VOID DokanFreeMdl(__in PIRP Irp);

FORCEINLINE VOID
DokanFreeAllocatedMdl(__inout PREQUEST_CONTEXT RequestContext) {
  if (RequestContext->Flags & DOKAN_MDL_ALLOCATED) {
    DokanFreeMdl(RequestContext->Irp);
    RequestContext->Flags &= ~DOKAN_MDL_ALLOCATED;
  }
}

// Releases one DOKAN_PENDING_TRUNCATE_COUNTED reservation (and unlinks/frees
// PendingTruncate) on FileObject's FCB. Safe at <= DISPATCH_LEVEL while the
// owning IRP is still uncompleted (keeping non-paged FILE_OBJECT, DokanCCB,
// and DokanFCB pinned); caller must not hold IrpList->ListLock or
// Fcb->SizeLock.
_IRQL_requires_max_(DISPATCH_LEVEL) static __inline VOID
    DokanReleasePendingTruncateForFileObject(__in_opt PFILE_OBJECT FileObject,
                                             __inout_opt PDOKAN_PENDING_TRUNCATE
                                                 PendingTruncate) {
  NT_ASSERT(PendingTruncate != NULL);
  if (FileObject == NULL || FileObject->FsContext2 == NULL ||
      GetIdentifierType(FileObject->FsContext2) != CCB) {
    NT_ASSERT(FALSE);
    return;
  }
  PDokanFCB fcb = ((PDokanCCB)FileObject->FsContext2)->Fcb;
  if (fcb == NULL || fcb->Identifier.Type != FCB) {
    NT_ASSERT(FALSE);
    return;
  }
  DokanReleasePendingTruncateRef(fcb, PendingTruncate);
}

_IRQL_requires_max_(DISPATCH_LEVEL) static __inline VOID
    DokanReleasePendingTruncateIfCounted(
        __inout PREQUEST_CONTEXT RequestContext) {
  if (!BooleanFlagOn(RequestContext->Flags, DOKAN_PENDING_TRUNCATE_COUNTED)) {
    NT_ASSERT(RequestContext->PendingTruncate == NULL);
    return;
  }
  PDOKAN_PENDING_TRUNCATE pendingTruncate = RequestContext->PendingTruncate;
  RequestContext->PendingTruncate = NULL;
  RequestContext->Flags &= ~DOKAN_PENDING_TRUNCATE_COUNTED;
  PFILE_OBJECT fileObject =
      RequestContext->IrpSp != NULL ? RequestContext->IrpSp->FileObject : NULL;
  DokanReleasePendingTruncateForFileObject(fileObject, pendingTruncate);
}

// Returns TRUE if Dcb->MountPoint is a drive-letter path, reading it under
// Dcb->Resource shared.
BOOLEAN DokanIsDcbMountPointDriveLetter(__in PDokanDCB Dcb);

NTSTATUS DokanCreateMountPoint(__in PDokanDCB Dcb);

VOID DokanFlushAndPurgeFcb(__in PREQUEST_CONTEXT RequestContext,
                           __in PDokanFCB Fcb, __in_opt PFILE_OBJECT FileObject,
                           __in_opt PLARGE_INTEGER FileOffset,
                           __in ULONG Length, __in BOOLEAN Purge,
                           __in BOOLEAN FlushImageSection);

_IRQL_requires_max_(APC_LEVEL) _Check_return_ NTSTATUS
    DokanFlushAndPurgeFcbRange(__in PREQUEST_CONTEXT RequestContext,
                               __in PDokanFCB Fcb,
                               __in_opt PFILE_OBJECT FileObject,
                               __in_opt PLARGE_INTEGER FileOffset,
                               __in ULONG Length, __in BOOLEAN Purge,
                               __in BOOLEAN FlushImageSection);

NTSTATUS DokanFlushAndPurgeFcbChecked(__in PREQUEST_CONTEXT RequestContext,
                                      __in PDokanFCB Fcb);

BOOLEAN
DokanLookasideCreate(__in LOOKASIDE_LIST_EX *pCache, __in size_t cbElement);

ULONG GetCurrentSessionId(__in PREQUEST_CONTEXT RequestContext);

#if DOKAN_ENABLE_OPTIONAL_FSCTLS
// Detaches and removes retained per-session mount point symlinks matching
// Caller's session ID, logon AuthenticationId LUID, and ownership (or any owner
// in that logon session when Caller->IsPrivileged) whose current target still
// matches the recorded device name. Opens with kernel access (matching
// IoDeleteSymbolicLink, since IoCreateSymbolicLink creates protected links
// without DELETE for non-elevated users) and re-inserts entries on transient
// failures. Call at PASSIVE_LEVEL without holding SessionMountPointLock.
VOID DokanRemoveSessionMountPoints(
    __in PDOKAN_GLOBAL DokanGlobal,
    __in const DOKAN_SESSION_CLEANUP_CALLER *Caller);

// Frees all retained per-session mount point entries without modifying
// symbolic links. Call during global device teardown before deleting the
// global device object.
VOID DokanDrainSessionMountPoints(__in PDOKAN_GLOBAL DokanGlobal);
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS

// The WDK wdmsec SDDL subset accepted by IoCreateDeviceSecure supports only a
// DACL (D:P(...)), not O:, G:, or S:. Create named devices through
// DokanCreateSecureDevice so O:SY, G:SY, and S:(ML;;NW;;;ME) are applied while
// DO_DEVICE_INITIALIZING is still set.
static UNICODE_STRING sddl = RTL_CONSTANT_STRING(
    L"D:P(A;;GA;;;SY)(A;;GRGWGX;;;BA)(A;;GRGWGX;;;WD)(A;;GRGX;;;RC)");

#define SetLongFlag(_F, _SF) DokanSetFlag(&(_F), (ULONG)(_SF))
#define ClearLongFlag(_F, _SF) DokanClearFlag(&(_F), (ULONG)(_SF))

// Atomic bit updates; callers may modify bits concurrently without a shared
// lock (for example, Fcb->Flags across write completion, disposition, and
// cleanup).
__inline VOID DokanSetFlag(PULONG Flags, ULONG FlagBit) {
  (VOID) InterlockedOr((PLONG)Flags, (LONG)FlagBit);
}

__inline VOID DokanClearFlag(PULONG Flags, ULONG FlagBit) {
  (VOID) InterlockedAnd((PLONG)Flags, (LONG)~FlagBit);
}

#define IsFlagOn(a, b) ((BOOLEAN)(FlagOn(a, b) == b))

#define DokanFCBFlagsGet(fcb) \
  ((ULONG)ReadAcquire((LONG const volatile *)&(fcb)->Flags))
#define DokanFCBFlagsIsSet(fcb, bit) (DokanFCBFlagsGet(fcb) & (ULONG)(bit))
#define DokanFCBFlagsSetBit(fcb, bit) SetLongFlag((fcb)->Flags, (bit))
#define DokanFCBFlagsClearBit(fcb, bit) ClearLongFlag((fcb)->Flags, (bit))

#define DokanFCBIsPendingDeletion(fcb)                                           \
  (DokanFCBFlagsIsSet(fcb, DOKAN_FCB_STATE_DELETE_PENDING) != 0)

#define DokanFCBIsPosixUnlinked(fcb) \
  (ReadAcquire8((CHAR const volatile *)&(fcb)->PosixUnlinked) != FALSE)

static __inline BOOLEAN DokanFCBIsDetachedOrUnlinked(__in const DokanFCB *Fcb) {
  return (
      BOOLEAN)(ReadAcquire8((CHAR const volatile *)&Fcb->Unlinked) != FALSE ||
               ReadAcquire8(
                   (CHAR const volatile *)&Fcb->RenameOutcomeUnknown) !=
                   FALSE ||
               ReadAcquire8((CHAR const volatile *)&Fcb->ReplacedByRename) !=
                   FALSE ||
               DokanFCBIsPosixUnlinked(Fcb));
}

#define DokanCCBFlagsGet DokanFCBFlagsGet
#define DokanCCBFlagsIsSet DokanFCBFlagsIsSet
#define DokanCCBFlagsSetBit DokanFCBFlagsSetBit
#define DokanCCBFlagsClearBit DokanFCBFlagsClearBit

// Logs the occurrence of the given type of IRP in the oplock debug info of the
// FCB.
void OplockDebugRecordMajorFunction(__in PDokanFCB Fcb,
                                    __in UCHAR MajorFunction);

// Logs the occurrence of an event type indicated by the DOKAN_OPLOCK_DEBUG_*
// constants. The Flag value should be one constant.
void OplockDebugRecordFlag(__in PDokanFCB Fcb, __in ULONG Flag);

// Logs the process doing an oplock-related operation in the oplock debug info
// of the FCB. This is not needed for explicit oplock requests. Use it e.g. for
// an IRP_MJ_CREATE that requests an atomic oplock.
void OplockDebugRecordProcess(__in PDokanFCB Fcb);

// Records debug info about an oplock-related IRP_MJ_FILE_SYSTEM_CONTROL in the
// oplock debug info of the FCB. The OplockLevel is a valid combination of
// Windows OPLOCK_LEVEL_CACHE_* flags indicating the kind of oplock requested,
// if applicable.
void OplockDebugRecordRequest(__in PDokanFCB Fcb,
                              __in ULONG FsControlMinorFunction,
                              __in ULONG OplockLevel);

// Logs the occurrence of an IRP_MJ_CREATE request with the specified access
// flags in the oplock debug info of the FCB. Further information, like the
// presence of an atomic oplock request, should be logged separately.
void OplockDebugRecordCreateRequest(__in PDokanFCB Fcb,
                                    __in ACCESS_MASK AccessMask,
                                    __in ULONG ShareAccess);

// Logs an atomic oplock request within a create operation.
void OplockDebugRecordAtomicRequest(__in PDokanFCB Fcb);

#endif // DOKAN_H_
