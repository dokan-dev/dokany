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
#include "list.h"
#include "dokan_pool.h"
#include "core/path_rules.h"
#include "core/wire_validate.h"

#include <conio.h>
#include <limits.h>
#include <process.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <tchar.h>
#include <strsafe.h>
#include <assert.h>

#define DokanMapKernelBit(dest, src, userBit, kernelBit)                       \
  if (((src) & (kernelBit)) == (kernelBit))                                    \
  (dest) |= (userBit)

#define DOKAN_INIT_FLAG_VALID_MASK \
  (DOKAN_INIT_FLAG_DEBUG | DOKAN_INIT_FLAG_STDERR)

// Standard 3.x feature bits supported by this dokan3.dll build. Intersected
// with caller RequestedFeatures (and checked against RequiredFeatures) so a
// newer 3.x caller running on a 3.0 DLL and a newer 3.x driver cannot activate
// wire or callback features this DLL cannot dispatch; the loaded driver still
// enforces its own compile-time SupportedFeatures mask for
// DOKAN_FEATURE_NETWORK_FS and DOKAN_FEATURE_OPTIONAL_FSCTLS.
#define DOKAN_DLL_SUPPORTED_STANDARD_FEATURES \
  (DOKAN_FEATURE_NETWORK_FS | DOKAN_FEATURE_OPTIONAL_FSCTLS)

C_ASSERT(DOKAN_MAKE_VERSION(3, 0, 0) == 0x00030000u);
C_ASSERT(DOKAN_MINIMUM_COMPATIBLE_VERSION == 0x00030000u);
C_ASSERT(DOKAN_VERSION_MAJOR(DOKAN_VERSION) == 3u);
C_ASSERT(DOKAN_VERSION >= DOKAN_MINIMUM_COMPATIBLE_VERSION);

C_ASSERT(DOKAN_OPTION_POSIX_UNLINK_RENAME == DOKAN_EVENT_POSIX_UNLINK_RENAME);
C_ASSERT(DOKAN_OPTION_PRIVATE_MASK == DOKAN_EVENT_PRIVATE_MASK);
C_ASSERT((DOKAN_OPTION_VALID_STANDARD_MASK & DOKAN_OPTION_PRIVATE_MASK) ==
         0ULL);
C_ASSERT((DOKAN_DLL_SUPPORTED_STANDARD_FEATURES & DOKAN_FEATURE_PRIVATE_MASK) ==
         0ULL);

C_ASSERT(sizeof(DOKAN_INIT_OPTIONS) == DOKAN_INIT_OPTIONS_V3_0_SIZE);
C_ASSERT(sizeof(DOKAN_INIT_OPTIONS) == 8u + 2u * sizeof(PVOID));
C_ASSERT(offsetof(DOKAN_INIT_OPTIONS, LogContext) + sizeof(PVOID) ==
         sizeof(DOKAN_INIT_OPTIONS));

C_ASSERT(sizeof(DOKAN_OPTIONS) == DOKAN_OPTIONS_V3_0_SIZE);
C_ASSERT(sizeof(DOKAN_OPTIONS) == 64u + 6u * sizeof(PVOID));
C_ASSERT((sizeof(DOKAN_OPTIONS) & 7u) == 0u);
C_ASSERT(offsetof(DOKAN_OPTIONS, StructSize) == 0u);
C_ASSERT(offsetof(DOKAN_OPTIONS, Version) == 4u);
C_ASSERT(offsetof(DOKAN_OPTIONS, Options) == 8u);
C_ASSERT(offsetof(DOKAN_OPTIONS, GlobalContext) == 16u);
C_ASSERT(offsetof(DOKAN_OPTIONS, RequestedFeatures) == 24u);
C_ASSERT(offsetof(DOKAN_OPTIONS, RequiredFeatures) == 32u);
C_ASSERT(offsetof(DOKAN_OPTIONS, Timeout) == 40u);
C_ASSERT(offsetof(DOKAN_OPTIONS, AllocationUnitSize) == 44u);
C_ASSERT(offsetof(DOKAN_OPTIONS, SectorSize) == 48u);
C_ASSERT(offsetof(DOKAN_OPTIONS, VolumeSecurityDescriptorLength) == 52u);
C_ASSERT(offsetof(DOKAN_OPTIONS, LogLevel) == 56u);
C_ASSERT(offsetof(DOKAN_OPTIONS, SingleThread) == 60u);
C_ASSERT(offsetof(DOKAN_OPTIONS, Reserved0) == 61u);
C_ASSERT(offsetof(DOKAN_OPTIONS, MountPoint) == 64u);
C_ASSERT(offsetof(DOKAN_OPTIONS, UNCName) == 64u + sizeof(PVOID));
C_ASSERT(offsetof(DOKAN_OPTIONS, VolumeSecurityDescriptor) ==
         64u + 2u * sizeof(PVOID));
C_ASSERT(offsetof(DOKAN_OPTIONS, LogCallback) == 64u + 3u * sizeof(PVOID));
C_ASSERT(offsetof(DOKAN_OPTIONS, LogContext) == 64u + 4u * sizeof(PVOID));
C_ASSERT(offsetof(DOKAN_OPTIONS, ReservedPtr) == 64u + 5u * sizeof(PVOID));
C_ASSERT(offsetof(DOKAN_OPTIONS, ReservedPtr) + sizeof(PVOID) ==
         sizeof(DOKAN_OPTIONS));

C_ASSERT(sizeof(DOKAN_OPERATIONS) == DOKAN_OPERATIONS_V3_0_SIZE);
C_ASSERT(sizeof(DOKAN_OPERATIONS) == 8u + 24u * sizeof(void *));
C_ASSERT(offsetof(DOKAN_OPERATIONS, StructSize) == 0u);
C_ASSERT(offsetof(DOKAN_OPERATIONS, Reserved0) == 4u);
C_ASSERT(offsetof(DOKAN_OPERATIONS, ZwCreateFile) == 8u);
C_ASSERT(offsetof(DOKAN_OPERATIONS, FindStreams) + sizeof(void *) ==
         sizeof(DOKAN_OPERATIONS));

C_ASSERT(DOKAN_DISK_FILE_SYSTEM == 0u);
C_ASSERT(DOKAN_NETWORK_FILE_SYSTEM == 1u);
C_ASSERT(sizeof(DOKAN_MOUNT_POINT_INFO) == DOKAN_MOUNT_POINT_INFO_V3_0_SIZE);
C_ASSERT(sizeof(DOKAN_MOUNT_POINT_INFO) == 24u + 4u * sizeof(PVOID));
C_ASSERT((sizeof(DOKAN_MOUNT_POINT_INFO) & 7u) == 0u);
_Static_assert(_Alignof(DOKAN_MOUNT_POINT_INFO) == 8u,
               "DOKAN_MOUNT_POINT_INFO must be 8-byte aligned");
C_ASSERT(offsetof(DOKAN_MOUNT_POINT_INFO, StructSize) == 0u);
C_ASSERT(offsetof(DOKAN_MOUNT_POINT_INFO, NextEntryOffset) == 4u);
C_ASSERT(offsetof(DOKAN_MOUNT_POINT_INFO, Type) == 8u);
C_ASSERT(offsetof(DOKAN_MOUNT_POINT_INFO, SessionId) == 12u);
C_ASSERT(offsetof(DOKAN_MOUNT_POINT_INFO, MountOptions) == 16u);
C_ASSERT(offsetof(DOKAN_MOUNT_POINT_INFO, MountPoint) == 24u);
C_ASSERT(offsetof(DOKAN_MOUNT_POINT_INFO, UNCName) == 24u + sizeof(PVOID));
C_ASSERT(offsetof(DOKAN_MOUNT_POINT_INFO, DeviceName) ==
         24u + 2u * sizeof(PVOID));
C_ASSERT(offsetof(DOKAN_MOUNT_POINT_INFO, ReservedPtr) ==
         24u + 3u * sizeof(PVOID));
C_ASSERT(offsetof(DOKAN_MOUNT_POINT_INFO, ReservedPtr) + sizeof(PVOID) ==
         sizeof(DOKAN_MOUNT_POINT_INFO));

C_ASSERT(DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED == (1u << 0));
C_ASSERT(DOKAN_FILE_INFO_FLAG_CHILD_PROBE == (1u << 1));
C_ASSERT(DOKAN_FILE_INFO_FLAG_NESTED == (1u << 2));
C_ASSERT(DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE == (1u << 3));
C_ASSERT(sizeof(DOKAN_FILE_INFO) == DOKAN_FILE_INFO_V3_0_SIZE);
C_ASSERT(sizeof(DOKAN_FILE_INFO) == 48u + 2u * sizeof(PVOID));
C_ASSERT((sizeof(DOKAN_FILE_INFO) & 7u) == 0u);
_Static_assert(_Alignof(DOKAN_FILE_INFO) == 8u,
               "DOKAN_FILE_INFO must be 8-byte aligned");
C_ASSERT(offsetof(DOKAN_FILE_INFO, StructSize) == 0u);
C_ASSERT(offsetof(DOKAN_FILE_INFO, Flags) == 4u);
C_ASSERT(offsetof(DOKAN_FILE_INFO, Context) == 8u);
C_ASSERT(offsetof(DOKAN_FILE_INFO, DokanContext) == 16u);
C_ASSERT(offsetof(DOKAN_FILE_INFO, FcbId) == 24u);
C_ASSERT(offsetof(DOKAN_FILE_INFO, ProcessId) == 32u);
C_ASSERT(offsetof(DOKAN_FILE_INFO, LockKey) == 36u);
C_ASSERT(offsetof(DOKAN_FILE_INFO, IsDirectory) == 40u);
C_ASSERT(offsetof(DOKAN_FILE_INFO, DeletePending) == 41u);
C_ASSERT(offsetof(DOKAN_FILE_INFO, PagingIo) == 42u);
C_ASSERT(offsetof(DOKAN_FILE_INFO, SynchronousIo) == 43u);
C_ASSERT(offsetof(DOKAN_FILE_INFO, Nocache) == 44u);
C_ASSERT(offsetof(DOKAN_FILE_INFO, WriteToEndOfFile) == 45u);
C_ASSERT(offsetof(DOKAN_FILE_INFO, CaseSensitive) == 46u);
C_ASSERT(offsetof(DOKAN_FILE_INFO, Reserved0) == 47u);
C_ASSERT(offsetof(DOKAN_FILE_INFO, DokanOptions) == 48u);
C_ASSERT(offsetof(DOKAN_FILE_INFO, ReservedPtr) == 48u + sizeof(PVOID));
C_ASSERT(offsetof(DOKAN_FILE_INFO, ReservedPtr) + sizeof(PVOID) ==
         sizeof(DOKAN_FILE_INFO));
// EVENT_DRIVER_INFO.DeviceName (up to 63 WCHARs + NUL) always fits with
// "\\." (GetRawDeviceName) or "\??" + "\" (CreateMountPoint) in MAX_PATH.
C_ASSERT(ARRAYSIZE(((PEVENT_DRIVER_INFO)0)->DeviceName) + 4u <= MAX_PATH);

// Keep the shared PRIVATE control-export function-pointer typedefs in
// dokan/dokanc.h locked to the exported prototypes across all architectures.
_Static_assert(_Generic(&DokanServiceInstall,
                       DOKAN_SERVICE_INSTALL_FN: 1,
                       default: 0) == 1,
               "DOKAN_SERVICE_INSTALL_FN must match DokanServiceInstall");
_Static_assert(_Generic(&DokanServiceDelete,
                       DOKAN_SERVICE_DELETE_FN: 1,
                       default: 0) == 1,
               "DOKAN_SERVICE_DELETE_FN must match DokanServiceDelete");
_Static_assert(_Generic(&DokanDriverUnload,
                       DOKAN_DRIVER_UNLOAD_FN: 1,
                       default: 0) == 1,
               "DOKAN_DRIVER_UNLOAD_FN must match DokanDriverUnload");
_Static_assert(
    _Generic(&DokanNetworkProviderInstall,
            DOKAN_NETWORK_PROVIDER_INSTALL_FN: 1,
            default: 0) == 1,
    "DOKAN_NETWORK_PROVIDER_INSTALL_FN must match DokanNetworkProviderInstall");
_Static_assert(_Generic(&DokanNetworkProviderUninstall,
                       DOKAN_NETWORK_PROVIDER_UNINSTALL_FN: 1,
                       default: 0) == 1,
               "DOKAN_NETWORK_PROVIDER_UNINSTALL_FN must match "
               "DokanNetworkProviderUninstall");
_Static_assert(_Generic(&DokanSetDebugMode,
                       DOKAN_SET_DEBUG_MODE_FN: 1,
                       default: 0) == 1,
               "DOKAN_SET_DEBUG_MODE_FN must match DokanSetDebugMode");

// Process-wide lifecycle and log sink state.
// Lock order (g_LogLock is a leaf library lock):
//   g_LifecycleLock -> g_InstanceCriticalSection -> g_LogLock
//   openInfo->DirScanLock -> openInfo->CriticalSection -> g_LogLock
// g_LogFlags packs DOKAN_INIT_FLAG_DEBUG and DOKAN_INIT_FLAG_STDERR into one
// LONG updated with a single InterlockedExchange under g_LogLock (preventing
// torn flag pairs across concurrent readers) and read with ReadNoFence so
// disabled process-default DbgPrint sites stay fence-free (inlined in Release
// builds via WholeProgramOptimization).
//
// g_CurrentLogConfig holds the active mount's thread-local DOKAN_LOG_CONFIG
// (set and restored within the referent's lifetime via
// DokanSetThreadLogConfig). DokanIsDebugLogEnabled and DokanLogWrite inspect
// it first; per-instance LogCallback invocations bypass g_LogLock and are
// drained by DeleteDokanInstance's cleanup-group join (and by caller-scoped
// API frames, which must finish before DokanCloseHandle). g_LogLock is held
// shared only across process-default LogCallback invocations so the final
// DokanShutdown (acquiring it exclusive) waits for every in-flight
// process-default callback, including detached DokanBroadcastCallback workers,
// before returning.
static SRWLOCK g_LifecycleLock = SRWLOCK_INIT;
static SRWLOCK g_LogLock = SRWLOCK_INIT;
static volatile LONG g_LogFlags = 0;
static DOKAN_LOG_CALLBACK g_LogCallback = NULL;
static PVOID g_LogContext = NULL;
static __declspec(thread) BOOL g_InLogCallback = FALSE;
static __declspec(thread) const DOKAN_LOG_CONFIG *g_CurrentLogConfig = NULL;

// Dokan DLL critical section (initialized on 0 -> 1 DokanInit, deleted on
// 1 -> 0 DokanShutdown).
CRITICAL_SECTION g_InstanceCriticalSection;

// Global linked list of mounted Dokan instances
LIST_ENTRY g_InstanceList;

// Reference count guarded by g_LifecycleLock for all writes; read atomically in
// DokanCreateFileSystem so uninitialized callers fail without locking.
static volatile LONG g_DokanInitialized = 0;

const DOKAN_LOG_CONFIG *DokanSetThreadLogConfig(
    _In_opt_ const DOKAN_LOG_CONFIG *Config) {
  const DOKAN_LOG_CONFIG *prev = g_CurrentLogConfig;
  g_CurrentLogConfig = Config;
  return prev;
}

BOOL DokanIsDebugLogEnabled(VOID) {
  const DOKAN_LOG_CONFIG *cfg = g_CurrentLogConfig;
  if (cfg != NULL) {
    return cfg->MaxLevel >= DOKAN_LOG_LEVEL_DEBUG;
  }
  return ((ULONG)ReadNoFence(&g_LogFlags) & DOKAN_INIT_FLAG_DEBUG) != 0u;
}

static VOID DokanSetProcessLogFlags(BOOL DebugMode, BOOL UseStdErr) {
  const ULONG flags = (DebugMode ? DOKAN_INIT_FLAG_DEBUG : 0u) |
                      (UseStdErr ? DOKAN_INIT_FLAG_STDERR : 0u);
  (void)InterlockedExchange(&g_LogFlags, (LONG)flags);
}

static VOID DokanSetProcessLogSink(BOOL DebugMode, BOOL UseStdErr,
                                   _In_opt_ DOKAN_LOG_CALLBACK LogCallback,
                                   _In_opt_ PVOID LogContext) {
  AcquireSRWLockExclusive(&g_LogLock);
  g_LogCallback = LogCallback;
  g_LogContext = (LogCallback != NULL) ? LogContext : NULL;
  DokanSetProcessLogFlags(DebugMode, UseStdErr);
  ReleaseSRWLockExclusive(&g_LogLock);
}

static BOOL InvokeLogCallbackFromAnsi(_In_ DOKAN_LOG_CALLBACK Callback,
                                      _In_opt_ PVOID Context, _In_ ULONG Level,
                                      _In_z_ LPCSTR Message) {
  WCHAR stackBuffer[256];
  WCHAR *heapBuffer = NULL;
  int needed = MultiByteToWideChar(CP_ACP, 0, Message, -1, NULL, 0);
  if (needed <= 0) {
    return FALSE;
  }
  WCHAR *target = stackBuffer;
  if ((size_t)needed > ARRAYSIZE(stackBuffer)) {
    if ((size_t)needed > SIZE_MAX / sizeof(WCHAR)) {
      return FALSE;
    }
    heapBuffer = (WCHAR *)malloc((size_t)needed * sizeof(WCHAR));
    if (heapBuffer == NULL) {
      return FALSE;
    }
    target = heapBuffer;
  }
  int written = MultiByteToWideChar(CP_ACP, 0, Message, -1, target, needed);
  if (written > 0) {
    g_InLogCallback = TRUE;
    Callback(Level, target, Context);
    g_InLogCallback = FALSE;
  }
  free(heapBuffer);
  return written > 0;
}

static VOID DokanWriteBuiltInLog(BOOL UseStdErr, _In_opt_z_ LPCSTR MessageA,
                                 _In_opt_z_ LPCWSTR MessageW) {
  if (MessageW != NULL) {
    if (UseStdErr) {
      fputws(MessageW, stderr);
      fflush(stderr);
    } else {
      OutputDebugStringW(MessageW);
    }
    return;
  }
  if (MessageA != NULL) {
    if (UseStdErr) {
      fputs(MessageA, stderr);
      fflush(stderr);
    } else {
      OutputDebugStringA(MessageA);
    }
  }
}

static BOOL InvokeLogCallback(_In_ DOKAN_LOG_CALLBACK Callback,
                              _In_opt_ PVOID Context, _In_ ULONG Level,
                              _In_opt_z_ LPCSTR MessageA,
                              _In_opt_z_ LPCWSTR MessageW) {
  if (MessageW != NULL) {
    g_InLogCallback = TRUE;
    Callback(Level, MessageW, Context);
    g_InLogCallback = FALSE;
    return TRUE;
  }
  if (MessageA != NULL) {
    return InvokeLogCallbackFromAnsi(Callback, Context, Level, MessageA);
  }
  return FALSE;
}

static VOID DokanLogWrite(_In_ ULONG Level, _In_opt_z_ LPCSTR MessageA,
                          _In_opt_z_ LPCWSTR MessageW) {
  if ((MessageA == NULL && MessageW == NULL) || g_InLogCallback) {
    return;
  }
  const DOKAN_LOG_CONFIG *cfg = g_CurrentLogConfig;
  if (cfg != NULL &&
      (Level == DOKAN_LOG_LEVEL_DEFAULT || Level > cfg->MaxLevel)) {
    return;
  }
  const DWORD savedError = GetLastError();
  BOOL handled = FALSE;
  BOOL useStdErr = FALSE;
  if (cfg != NULL && cfg->LogCallback != NULL) {
    // Per-instance callbacks are drained when DeleteDokanInstance joins the
    // instance's threadpool cleanup group (not via g_LogLock).
    useStdErr = cfg->UseStdErr;
    handled = InvokeLogCallback(cfg->LogCallback, cfg->LogContext, Level,
                                MessageA, MessageW);
  } else {
    AcquireSRWLockShared(&g_LogLock);
    const ULONG flags = (ULONG)ReadNoFence(&g_LogFlags);
    if (cfg == NULL && Level == DOKAN_LOG_LEVEL_DEBUG &&
        (flags & DOKAN_INIT_FLAG_DEBUG) == 0u) {
      ReleaseSRWLockShared(&g_LogLock);
      SetLastError(savedError);
      return;
    }
    useStdErr = (cfg != NULL && cfg->UseStdErr) ||
                ((flags & DOKAN_INIT_FLAG_STDERR) != 0u);
    if (g_LogCallback != NULL) {
      handled = InvokeLogCallback(g_LogCallback, g_LogContext, Level, MessageA,
                                  MessageW);
    }
    ReleaseSRWLockShared(&g_LogLock);
  }
  if (!handled) {
    DokanWriteBuiltInLog(useStdErr, MessageA, MessageW);
  }
  SetLastError(savedError);
}

VOID DokanLogWriteA(_In_ ULONG Level, _In_z_ LPCSTR Message) {
  DokanLogWrite(Level, Message, NULL);
}

VOID DokanLogWriteW(_In_ ULONG Level, _In_z_ LPCWSTR Message) {
  DokanLogWrite(Level, NULL, Message);
}

VOID DispatchDriverLogs(PDOKAN_IO_EVENT IoEvent) {
  const EVENT_CONTEXT *eventContext = IoEvent->EventContext;
  const ULONG messageLength = eventContext->Operation.Log.MessageLength;
  const ULONG messageOffset = eventContext->Operation.Log.MessageOffset;
  const VOID *message = NULL;
  if (!DokanResolveEventContextSlice(eventContext, messageOffset, messageLength,
                                     /*Alignment=*/1u, &message) ||
      messageLength > (ULONG)INT_MAX) {
    DbgPrint("Invalid driver log message received.\n");
    return;
  }
  if (messageLength > 0u && message != NULL) {
    DbgPrint("DriverLog: %.*s\n", (int)messageLength, (const char *)message);
  }
}

PDOKAN_INSTANCE
NewDokanInstance(BOOL CaseSensitive, BOOL UseAltStream) {
  PDOKAN_INSTANCE dokanInstance =
      (PDOKAN_INSTANCE)malloc(sizeof(DOKAN_INSTANCE));
  if (dokanInstance == NULL)
    return NULL;

  ZeroMemory(dokanInstance, sizeof(DOKAN_INSTANCE));

  dokanInstance->GlobalDevice = INVALID_HANDLE_VALUE;
  dokanInstance->Device = INVALID_HANDLE_VALUE;
  dokanInstance->NotifyHandle = INVALID_HANDLE_VALUE;
  dokanInstance->KeepaliveHandle = INVALID_HANDLE_VALUE;

  (void)InitializeCriticalSectionAndSpinCount(&dokanInstance->CriticalSection,
                                              0x80000400);

  InitializeListHead(&dokanInstance->ListEntry);
  InitializeSRWLock(&dokanInstance->ThreadInfo.QueueLock);
  DokanFilenameTableInit(&dokanInstance->FileNameTable, CaseSensitive,
                         UseAltStream, DokanGetUpcaseUnicodeCharFn());
  if (!DokanOpenTableInit(&dokanInstance->OpenTable)) {
    DokanDbgPrint(
        "Dokan Error: Cannot create Dokan instance because the "
        "open handle table could not be allocated.\n");
    DeleteCriticalSection(&dokanInstance->CriticalSection);
    free(dokanInstance);
    return NULL;
  }

  dokanInstance->DeviceClosedWaitHandle = CreateEvent(NULL, TRUE, FALSE, NULL);
  if (!dokanInstance->DeviceClosedWaitHandle) {
    DokanDbgPrint("Dokan Error: Cannot create Dokan instance because the "
                  "device closed wait handle could not be created.\n");
    DokanOpenTableDestroy(&dokanInstance->OpenTable, NULL);
    DeleteCriticalSection(&dokanInstance->CriticalSection);
    free(dokanInstance);
    return NULL;
  }

  EnterCriticalSection(&g_InstanceCriticalSection);
  {
    PTP_POOL threadPool = GetThreadPool();
    if (!threadPool) {
      LeaveCriticalSection(&g_InstanceCriticalSection);
      DokanDbgPrint(
          "Dokan Error: Cannot create Dokan instance because the "
          "thread pool hasn't been created.\n");
      DokanOpenTableDestroy(&dokanInstance->OpenTable, NULL);
      DeleteCriticalSection(&dokanInstance->CriticalSection);
      CloseHandle(dokanInstance->DeviceClosedWaitHandle);
      free(dokanInstance);
      return NULL;
    }

    dokanInstance->ThreadInfo.ThreadPool = threadPool;
    dokanInstance->ThreadInfo.CleanupGroup = CreateThreadpoolCleanupGroup();
    if (!dokanInstance->ThreadInfo.CleanupGroup) {
      LeaveCriticalSection(&g_InstanceCriticalSection);
      DokanDbgPrint(
          "Dokan Error: Failed to create thread pool cleanup group.\n");
      DokanOpenTableDestroy(&dokanInstance->OpenTable, NULL);
      DeleteCriticalSection(&dokanInstance->CriticalSection);
      CloseHandle(dokanInstance->DeviceClosedWaitHandle);
      free(dokanInstance);
      return NULL;
    }
    InitializeThreadpoolEnvironment(
        &dokanInstance->ThreadInfo.CallbackEnvironment);
    SetThreadpoolCallbackPool(&dokanInstance->ThreadInfo.CallbackEnvironment,
                              threadPool);
    SetThreadpoolCallbackCleanupGroup(
        &dokanInstance->ThreadInfo.CallbackEnvironment,
        dokanInstance->ThreadInfo.CleanupGroup, NULL);
    InsertTailList(&g_InstanceList, &dokanInstance->ListEntry);
  }
  LeaveCriticalSection(&g_InstanceCriticalSection);
  return dokanInstance;
}

// Reclaim DOKAN_OPEN_INFO entries left without an IRP_MJ_CLOSE or delivered
// DOKAN_IRP_ORPHAN_CREATE (0x21) (for example on forced unmount, kernel
// close-event allocation failure, or an orphaned IRP_MJ_CREATE whose 0x21 was
// not delivered before DcbDeletePending or Unmounted). Do not invoke Cleanup or
// CloseFile here: Unmounted may already have run, DokanCloseHandle and
// DokanShutdown hold g_InstanceCriticalSection, and OpenTable also holds
// accepted handles kept open across forced unmount, so only library state is
// reclaimed.
static VOID DrainOrphanOpenInfos(PDOKAN_INSTANCE DokanInstance) {
  LIST_ENTRY orphans;
  DokanOpenTableDestroy(&DokanInstance->OpenTable, &orphans);
  while (!IsListEmpty(&orphans)) {
    PLIST_ENTRY link = RemoveHeadList(&orphans);
    InitializeListHead(link);
    PDOKAN_OPEN_ENTRY entry =
        CONTAINING_RECORD(link, DOKAN_OPEN_ENTRY, BucketEntry);
    PDOKAN_OPEN_INFO openInfo =
        CONTAINING_RECORD(entry, DOKAN_OPEN_INFO, TableEntry);
    BOOL lastRef = DokanOpenEntryRelease(entry);
    assert(lastRef);
    (void)lastRef;
    DokanFilenameTableDetach(&DokanInstance->FileNameTable,
                             &openInfo->NameSlot);
    PushFileOpenInfo(openInfo);
  }
}

VOID DeleteDokanInstance(PDOKAN_INSTANCE DokanInstance) {
  SetEvent(DokanInstance->DeviceClosedWaitHandle);
  if (DokanInstance->ThreadInfo.CleanupGroup) {
    // Stop new work creation and submission before joining CleanupGroup so
    // every accepted member is already submitted and waited on below.
    AcquireSRWLockExclusive(&DokanInstance->ThreadInfo.QueueLock);
    DokanInstance->ThreadInfo.Stopping = TRUE;
    ReleaseSRWLockExclusive(&DokanInstance->ThreadInfo.QueueLock);
    CloseThreadpoolCleanupGroupMembers(DokanInstance->ThreadInfo.CleanupGroup,
                                       FALSE, DokanInstance);
    CloseThreadpoolCleanupGroup(DokanInstance->ThreadInfo.CleanupGroup);
    DokanInstance->ThreadInfo.CleanupGroup = NULL;
    DestroyThreadpoolEnvironment(
        &DokanInstance->ThreadInfo.CallbackEnvironment);
  }
  DrainOrphanOpenInfos(DokanInstance);
  DokanFilenameTableDestroy(&DokanInstance->FileNameTable);
  if (DokanInstance->NotifyHandle &&
      DokanInstance->NotifyHandle != INVALID_HANDLE_VALUE) {
    CloseHandle(DokanInstance->NotifyHandle);
  }
  if (DokanInstance->KeepaliveHandle &&
      DokanInstance->KeepaliveHandle != INVALID_HANDLE_VALUE) {
    CloseHandle(DokanInstance->KeepaliveHandle);
  }
  if (DokanInstance->Device && DokanInstance->Device != INVALID_HANDLE_VALUE) {
    CloseHandle(DokanInstance->Device);
  }
  if (DokanInstance->GlobalDevice &&
      DokanInstance->GlobalDevice != INVALID_HANDLE_VALUE) {
    CloseHandle(DokanInstance->GlobalDevice);
  }
  DeleteCriticalSection(&DokanInstance->CriticalSection);
  EnterCriticalSection(&g_InstanceCriticalSection);
  { RemoveEntryList(&DokanInstance->ListEntry); }
  LeaveCriticalSection(&g_InstanceCriticalSection);
  CloseHandle(DokanInstance->DeviceClosedWaitHandle);
  free(DokanInstance->DeviceName);
  free(DokanInstance->MountPoint);
  free(DokanInstance->UNCName);
  free(DokanInstance->OwnedMountPoint);
  free(DokanInstance->OwnedUNCName);
  free(DokanInstance->OwnedVolumeSecurityDescriptor);
  free(DokanInstance);
}

BOOL IsMountPointDriveLetter(LPCWSTR mountPoint) {
  size_t mountPointLength;
  if (!mountPoint || *mountPoint == 0 || mountPoint[0] == L'\\' ||
      mountPoint[0] == L'/') {
    return FALSE;
  }
  mountPointLength = wcsnlen(mountPoint, 4u);
  if (mountPointLength == 1 ||
      (mountPointLength == 2 && mountPoint[1] == L':') ||
      (mountPointLength == 3 && mountPoint[1] == L':' &&
       mountPoint[2] == L'\\')) {
    return TRUE;
  }
  return FALSE;
}

BOOL IsValidDriveLetter(WCHAR DriveLetter) {
  return (L'a' <= DriveLetter && DriveLetter <= L'z') ||
         (L'A' <= DriveLetter && DriveLetter <= L'Z');
}

WCHAR ToUpperAsciiDriveLetter(WCHAR DriveLetter) {
  return (DriveLetter >= L'a' && DriveLetter <= L'z')
             ? (WCHAR)(DriveLetter - L'a' + L'A')
             : DriveLetter;
}

BOOL CheckDriveLetterAvailability(WCHAR DriveLetter) {
  DWORD result = 0;
  WCHAR buffer[MAX_PATH];
  WCHAR dosDevice[] = L"\\\\.\\C:";
  WCHAR driveName[] = L"C:";
  WCHAR driveLetter = ToUpperAsciiDriveLetter(DriveLetter);
  HANDLE device = NULL;
  dosDevice[4] = driveLetter;
  driveName[0] = driveLetter;

  DokanMountPointsCleanUp();

  if (!IsValidDriveLetter(driveLetter)) {
    DbgPrintW(L"CheckDriveLetterAvailability failed, bad drive letter %c\n",
              DriveLetter);
    return FALSE;
  }

  device = CreateFile(dosDevice, GENERIC_READ | GENERIC_WRITE,
                      FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                      FILE_FLAG_NO_BUFFERING, NULL);

  if (device != INVALID_HANDLE_VALUE) {
    DbgPrintW(L"CheckDriveLetterAvailability failed, %c: is already used\n",
              DriveLetter);
    CloseHandle(device);
    return FALSE;
  }

  ZeroMemory(buffer, MAX_PATH * sizeof(WCHAR));
  result = QueryDosDevice(driveName, buffer, MAX_PATH);
  if (result > 0) {
    DbgPrintW(L"CheckDriveLetterAvailability failed, QueryDosDevice - Drive "
              L"letter \"%c\" is already used.\n",
              DriveLetter);
    return FALSE;
  }

  DWORD drives = GetLogicalDrives();
  result = (drives >> (DWORD)(driveLetter - L'A') & 0x00000001);
  if (result > 0) {
    DbgPrintW(L"CheckDriveLetterAvailability failed, GetLogicalDrives - Drive "
              L"letter \"%c\" is already used.\n",
              DriveLetter);
    return FALSE;
  }

  return TRUE;
}

static BOOL CheckAllocationUnitSectorSize(const DOKAN_OPTIONS *DokanOptions,
                                          PULONG OutSectorSize,
                                          PULONG OutAllocationUnitSize) {
  uint32_t sectorSize = 0u;
  uint32_t allocationUnitSize = 0u;
  *OutSectorSize = 0;
  *OutAllocationUnitSize = 0;
  if (!DokanCoreResolveMountGeometry((uint32_t)DokanOptions->SectorSize,
                                     (uint32_t)DokanOptions->AllocationUnitSize,
                                     &sectorSize, &allocationUnitSize)) {
    DokanDbgPrintW(
        L"Dokan Error: Invalid mount geometry (SectorSize: %lu, "
        L"AllocationUnitSize: %lu). SectorSize must be 0 or a power of two in "
        L"[%u, %u]; AllocationUnitSize must be 0 or a power of two in [%u, %u] "
        L"and >= SectorSize.\n",
        DokanOptions->SectorSize, DokanOptions->AllocationUnitSize,
        DOKAN_MIN_SECTOR_SIZE, DOKAN_MAX_SECTOR_SIZE,
        DOKAN_MIN_ALLOCATION_UNIT_SIZE, DOKAN_MAX_ALLOCATION_UNIT_SIZE);
    return FALSE;
  }

  *OutSectorSize = (ULONG)sectorSize;
  *OutAllocationUnitSize = (ULONG)allocationUnitSize;

  DbgPrintW(L"AllocationUnitSize: %lu SectorSize: %lu\n",
            *OutAllocationUnitSize, *OutSectorSize);
  return TRUE;
}

// Resolves the main pull-thread count from process affinity and determines
// whether IPC event batching should be enabled without mutating DokanOptions.
static DWORD ResolvePullThreadsAndIpcBatching(const DOKAN_OPTIONS *DokanOptions,
                                              BOOL *OutAllowIpcBatching) {
  DWORD_PTR processAffinityMask = 0;
  DWORD_PTR systemAffinityMask = 0;
  DWORD mainPullThreadCount = 0;
  BOOL allowIpcBatching =
      (DokanOptions->Options & DOKAN_OPTION_ALLOW_IPC_BATCHING) != 0;
  if (GetProcessAffinityMask(GetCurrentProcess(), &processAffinityMask,
                             &systemAffinityMask)) {
    while (processAffinityMask) {
      mainPullThreadCount += (DWORD)(processAffinityMask & 1);
      processAffinityMask >>= 1;
    }
  } else {
    DbgPrintW(L"Dokan Error: GetProcessAffinityMask failed with Error %lu\n",
              GetLastError());
  }
  if (DokanOptions->SingleThread) {
    mainPullThreadCount = 1; // Really not recommended
    allowIpcBatching = FALSE;
  } else if (mainPullThreadCount < DOKAN_MAIN_PULL_THREAD_COUNT_MIN) {
    mainPullThreadCount = DOKAN_MAIN_PULL_THREAD_COUNT_MIN;
  } else if (mainPullThreadCount > DOKAN_MAIN_PULL_THREAD_COUNT_MAX) {
    // Thread pool will allocate more threads when pulling batched events
    allowIpcBatching = TRUE;
    mainPullThreadCount = DOKAN_MAIN_PULL_THREAD_COUNT_MAX;
  }
  if (OutAllowIpcBatching != NULL) {
    *OutAllowIpcBatching = allowIpcBatching;
  }
  return mainPullThreadCount;
}

VOID DispatchEvent(PDOKAN_IO_EVENT IoEvent) {
  if (!DokanSetupIoEventForProcessing(IoEvent)) {
    DokanRejectInvalidOpenId(IoEvent);
    return;
  }
  switch (IoEvent->EventContext->MajorFunction) {
  case IRP_MJ_CREATE:
    DispatchCreate(IoEvent);
    break;
  case IRP_MJ_CLEANUP:
    DispatchCleanup(IoEvent);
    break;
  case IRP_MJ_CLOSE:
    DispatchClose(IoEvent);
    break;
  case IRP_MJ_DIRECTORY_CONTROL:
    DispatchDirectoryInformation(IoEvent);
    break;
  case IRP_MJ_READ:
    DispatchRead(IoEvent);
    break;
  case IRP_MJ_WRITE:
    DispatchWrite(IoEvent);
    break;
  case IRP_MJ_QUERY_INFORMATION:
    DispatchQueryInformation(IoEvent);
    break;
  case IRP_MJ_QUERY_VOLUME_INFORMATION:
    DispatchQueryVolumeInformation(IoEvent);
    break;
  case IRP_MJ_LOCK_CONTROL:
    DispatchLock(IoEvent);
    break;
  case IRP_MJ_SET_INFORMATION:
    DispatchSetInformation(IoEvent);
    break;
  case IRP_MJ_FLUSH_BUFFERS:
    DispatchFlush(IoEvent);
    break;
  case IRP_MJ_QUERY_SECURITY:
    DispatchQuerySecurity(IoEvent);
    break;
  case IRP_MJ_SET_SECURITY:
    DispatchSetSecurity(IoEvent);
    break;
  case DOKAN_IRP_LOG_MESSAGE:
    DispatchDriverLogs(IoEvent);
    break;
  case DOKAN_IRP_ORPHAN_CREATE:
    ReleaseDokanOpenInfo(IoEvent);
    break;
  default:
    HandleUnknownEvent(IoEvent);
    break;
  }
}

VOID OnDeviceIoCtlFailed(PDOKAN_INSTANCE DokanInstance, DWORD Result) {
  if (!DokanInstance->FileSystemStopped) {
    DokanDbgPrintW(
        L"Dokan Fatal: Closing IO processing for dokan instance %s "
        L"with error code 0x%x and unmounting volume.\n",
        DokanInstance->DeviceName != NULL ? DokanInstance->DeviceName : L"",
        Result);
  }

  if (InterlockedAdd(&DokanInstance->UnmountedCalled, 1) == 1) {
    DokanNotifyUnmounted(DokanInstance);
  }

  // set the device to a closed state
  SetEvent(DokanInstance->DeviceClosedWaitHandle);
}

// Don't know what went wrong
// Life will never be the same again
// End it all
VOID HandleProcessIoFatalError(PDOKAN_INSTANCE DokanInstance,
                               PDOKAN_IO_BATCH IoBatch, DWORD Result) {
  PushIoBatchBuffer(IoBatch);
  OnDeviceIoCtlFailed(DokanInstance, Result);
}

VOID FreeIoEventResult(PEVENT_INFORMATION EventResult, ULONG EventResultSize,
                       BOOL PoolAllocated) {
  if (!EventResult) {
    return;
  }
  if (!PoolAllocated) {
    FreeEventResult(EventResult);
  } else if (EventResultSize <= DOKAN_EVENT_INFO_DEFAULT_SIZE) {
    PushEventResult(EventResult);
  } else if (EventResultSize <= DOKAN_EVENT_INFO_16K_SIZE) {
    Push16KEventResult(EventResult);
  } else if (EventResultSize <= DOKAN_EVENT_INFO_32K_SIZE) {
    Push32KEventResult(EventResult);
  } else if (EventResultSize <= DOKAN_EVENT_INFO_64K_SIZE) {
    Push64KEventResult(EventResult);
  } else if (EventResultSize <= DOKAN_EVENT_INFO_128K_SIZE) {
    Push128KEventResult(EventResult);
  } else {
    assert(FALSE);
  }
}

// Creates and submits a threadpool work item under QueueLock. Returns TRUE when
// ownership of IoEvent transfers to the submitted work item. On FALSE, IoEvent
// remains owned by the caller, and *ErrorOut is ERROR_SUCCESS if shutdown has
// begun or a non-zero Win32 error code if CreateThreadpoolWork failed.
static BOOL TrySubmitIoEvent(_In_ PDOKAN_IO_EVENT IoEvent,
                             _In_ PTP_WORK_CALLBACK Callback,
                             _Out_ DWORD *ErrorOut) {
  DOKAN_INSTANCE_THREADINFO *threadInfo = &IoEvent->DokanInstance->ThreadInfo;
  PTP_WORK work = NULL;
  DWORD lastError = ERROR_SUCCESS;
  BOOL stopping = FALSE;

  AcquireSRWLockShared(&threadInfo->QueueLock);
  if (threadInfo->Stopping) {
    stopping = TRUE;
  } else {
    work = CreateThreadpoolWork(Callback, IoEvent,
                                &threadInfo->CallbackEnvironment);
    if (work != NULL) {
      SubmitThreadpoolWork(work);
    } else {
      lastError = GetLastError();
    }
  }
  ReleaseSRWLockShared(&threadInfo->QueueLock);

  if (!stopping && work == NULL && lastError == ERROR_SUCCESS) {
    lastError = ERROR_OUTOFMEMORY;
  }
  *ErrorOut = lastError;
  return work != NULL;
}

// Returns TRUE when ownership of IoEvent transfers to the submitted work item.
// Returns FALSE (leaving IoEvent owned by the caller) if shutdown has begun or
// CreateThreadpoolWork fails (releasing and failing the mounted instance).
static BOOL QueueIoEvent(PDOKAN_IO_EVENT IoEvent, PTP_WORK_CALLBACK Callback) {
  DWORD lastError = ERROR_SUCCESS;
  if (TrySubmitIoEvent(IoEvent, Callback, &lastError)) {
    return TRUE;
  }
  if (lastError != ERROR_SUCCESS) {
    PDOKAN_INSTANCE dokanInstance = IoEvent->DokanInstance;
    DbgPrintW(L"Dokan Error: CreateThreadpoolWork() has returned error "
              L"code %u.\n",
              lastError);
    SendReleaseIRP(dokanInstance->DeviceName);
    OnDeviceIoCtlFailed(dokanInstance, lastError);
  }
  return FALSE;
}

DWORD SendOverlappedDeviceIoControl(
    _In_ HANDLE Device, _In_ DWORD IoControlCode,
    _In_reads_bytes_opt_(InputLength) PVOID InputBuffer, _In_ DWORD InputLength,
    _Out_writes_bytes_opt_(OutputLength) PVOID OutputBuffer,
    _In_ DWORD OutputLength, _Inout_opt_ PDOKAN_IO_BATCH IoBatch,
    _Out_opt_ PDWORD BytesReturned) {
  if (BytesReturned != NULL) {
    *BytesReturned = 0;
  }
  HANDLE event = NULL;
  if (IoBatch != NULL) {
    DWORD eventError = EnsureIoBatchOverlappedEvent(IoBatch, &event);
    if (eventError != ERROR_SUCCESS) {
      return eventError;
    }
  }
  BOOL ownsEvent = FALSE;
  if (event == NULL) {
    event = CreateEventW(NULL, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE,
                         NULL);
    if (event == NULL) {
      return GetLastError();
    }
    ownsEvent = TRUE;
  }

  OVERLAPPED ov;
  ZeroMemory(&ov, sizeof(ov));
  ov.hEvent = event;

  DWORD transferred = 0;
  DWORD lastError = ERROR_SUCCESS;
  BOOL ok = DeviceIoControl(Device, IoControlCode, InputBuffer, InputLength,
                            OutputBuffer, OutputLength, NULL, &ov);
  if (!ok) {
    lastError = GetLastError();
    if (lastError == ERROR_IO_PENDING) {
      ok = GetOverlappedResult(Device, &ov, &transferred, /*bWait=*/TRUE);
      lastError = ok ? ERROR_SUCCESS : GetLastError();
    }
  } else if (!GetOverlappedResult(Device, &ov, &transferred, /*bWait=*/TRUE)) {
    lastError = GetLastError();
  }

  if (ownsEvent) {
    CloseHandle(event);
  }
  if (lastError == ERROR_SUCCESS && BytesReturned != NULL) {
    *BytesReturned = transferred;
  }
  return lastError;
}

static BOOL ValidateEventContextBatch(_In_ const DOKAN_IO_BATCH *IoBatch,
                                      _Out_ PLONG OutBatchCount) {
  *OutBatchCount = 0;
  const EVENT_CONTEXT *context = IoBatch->EventContext;
  size_t remaining = (size_t)IoBatch->NumberOfBytesTransferred;
  LONG count = 0;
  while (remaining > 0u) {
    size_t advance = 0u;
    if (!DokanValidateEventContextFrame(context, remaining, &advance)) {
      return FALSE;
    }
    ++count;
    remaining -= advance;
    context = (const EVENT_CONTEXT *)((const CHAR *)context + advance);
  }
  *OutBatchCount = count;
  return TRUE;
}

static VOID CALLBACK DispatchBatchIoWorkCallback(PTP_CALLBACK_INSTANCE Instance,
                                                 PVOID Parameter,
                                                 PTP_WORK Work);

VOID CALLBACK DispatchBatchIoCallback(PTP_CALLBACK_INSTANCE Instance, PVOID Parameter,
                               PTP_WORK Work) {
  UNREFERENCED_PARAMETER(Instance);
  UNREFERENCED_PARAMETER(Work);

  PDOKAN_IO_EVENT ioEvent = (PDOKAN_IO_EVENT)Parameter;
  assert(ioEvent);
  PDOKAN_INSTANCE dokanInstance = ioEvent->DokanInstance;
  PDOKAN_IO_BATCH ioBatch = NULL;
  BOOL mainPullThread = ioEvent->EventContext == NULL;
  if (mainPullThread) {
    // The startup IoEvent only carries DokanInstance to launch the main pull
    // loop and has no associated IoBatch or EventContext.
    PushIoEventBuffer(ioEvent);
    ioEvent = NULL;
  }

  while (TRUE) {
    // 6 - Process events coming from:
    // - Last event not dispatched to the pool (see bottom of this fct).
    // - New pool thread that just started with a dispatched event.
    // Note: Main pull thread starts with ioEvent == NULL (and resets it to NULL
    // after no-reply or empty-pull cycles).
    if (ioEvent) {
      assert(ioEvent->EventContext != NULL);
      DispatchEvent(ioEvent);
      if (!DokanHasPendingEventReply(ioEvent)) {
        // Some events like Close() do not have event results.
        // Release the resource and terminate here unless we are the main pulling thread.
        PushIoBatchBuffer(ioEvent->IoBatch);
        PushIoEventBuffer(ioEvent);
        if (mainPullThread) {
          ioEvent = NULL;
          continue;
        }
        return;
      }
    }

    ioBatch = PopIoBatchBuffer();
    if (!ioBatch) {
      DokanHandleMissingIoBatch(dokanInstance, ioEvent);
      return;
    }
    ioBatch->MainPullThread = mainPullThread;
    ioBatch->DokanInstance = dokanInstance;

    // 1 - Send event result and pull new events.
    DWORD error = SendAndPullEventInformation(ioEvent, ioBatch, /*ReleaseBatchBuffers=*/TRUE);
    if (error) {
      HandleProcessIoFatalError(dokanInstance, ioBatch, error);
      return;
    }

    // 2 - Terminate thread as nothing needs to be proceed unless we are the mainPullThread.
    if (!ioBatch->NumberOfBytesTransferred) {
      PushIoBatchBuffer(ioBatch);
      if (mainPullThread) {
        ioEvent = NULL;
        continue;
      }
      return;
    }

    LONG eventContextBatchCount = 0;
    if (!ValidateEventContextBatch(ioBatch, &eventContextBatchCount)) {
      // Initiate kernel release so sibling parked pull workers wake up before
      // DeleteDokanInstance waits on the threadpool cleanup group.
      SendReleaseIRP(dokanInstance->DeviceName);
      HandleProcessIoFatalError(dokanInstance, ioBatch, ERROR_INVALID_DATA);
      return;
    }
    ioBatch->EventContextBatchCount = eventContextBatchCount;
    // 3 - Dispatch Events
    PEVENT_CONTEXT context = ioBatch->EventContext;
    while (eventContextBatchCount) {
      ioEvent = PopIoEventBuffer();
      if (!ioEvent) {
        DokanHandleMissingIoEvent(dokanInstance, ioBatch, context,
                                  eventContextBatchCount);
        return;
      }
      ioEvent->DokanInstance = ioBatch->DokanInstance;
      ioEvent->EventContext = context;
      ioEvent->IoBatch = ioBatch;
      --eventContextBatchCount;
      // It is unsafe to access the context from here after Queuing the event.
      context = (PEVENT_CONTEXT)((PCHAR)(context) + context->Length);
      // 4 - All batched events are dispatched to the thread pool except the last event that is executed on the current thread.
      // Note: Single thread mode has batching disabled and therefore only has one event which is executed on the main thread.
      if (eventContextBatchCount &&
          !QueueIoEvent(ioEvent, DispatchBatchIoWorkCallback)) {
        DokanRetireRemainingBatch(ioBatch, ioEvent, eventContextBatchCount);
        return;
      }
    }
  }
}

static VOID CALLBACK DispatchBatchIoWorkCallback(PTP_CALLBACK_INSTANCE Instance,
                                                 PVOID Parameter,
                                                 PTP_WORK Work) {
  PDOKAN_IO_EVENT ioEvent = (PDOKAN_IO_EVENT)Parameter;
  assert(ioEvent != NULL && ioEvent->DokanInstance != NULL);
  const DOKAN_LOG_CONFIG logConfig = ioEvent->DokanInstance->LogConfig;
  const DOKAN_LOG_CONFIG *prevLogConfig = DokanSetThreadLogConfig(&logConfig);
  DispatchBatchIoCallback(Instance, Parameter, Work);
  (void)DokanSetThreadLogConfig(prevLogConfig);
}

VOID CALLBACK DispatchDedicatedIoCallback(PTP_CALLBACK_INSTANCE Instance,
                                          PVOID Parameter, PTP_WORK Work) {
  UNREFERENCED_PARAMETER(Instance);
  UNREFERENCED_PARAMETER(Work);

  PDOKAN_IO_EVENT ioEvent = (PDOKAN_IO_EVENT)Parameter;
  assert(ioEvent);
  PDOKAN_IO_BATCH ioBatch = PopIoBatchBuffer();
  if (!ioBatch) {
    PDOKAN_INSTANCE dokanInstance = ioEvent->DokanInstance;
    DokanHandleMissingIoBatch(dokanInstance, ioEvent);
    return;
  }
  ioBatch->MainPullThread = TRUE;
  ioBatch->DokanInstance = ioEvent->DokanInstance;
  ioEvent->EventContext = ioBatch->EventContext;
  ioEvent->IoBatch = ioBatch;

  while (TRUE) {
    // 1 - Send possible event result and pull new events.
    DWORD error =
        SendAndPullEventInformation(ioEvent, ioBatch, /*ReleaseBatchBuffers=*/FALSE);
    if (error) {
      PushIoEventBuffer(ioEvent);
      HandleProcessIoFatalError(ioBatch->DokanInstance, ioBatch, error);
      return;
    }
    RtlZeroMemory(ioEvent, sizeof(DOKAN_IO_EVENT));
    ioEvent->DokanInstance = ioBatch->DokanInstance;
    ioEvent->EventContext = ioBatch->EventContext;
    ioEvent->IoBatch = ioBatch;
    // 2 - Restart pulling as there is nothing to process.
    if (!ioBatch->NumberOfBytesTransferred) {
      continue;
    }
    LONG eventContextBatchCount = 0;
    if (!ValidateEventContextBatch(ioBatch, &eventContextBatchCount) ||
        eventContextBatchCount != 1) {
      if (eventContextBatchCount > 1) {
        DokanDbgPrintW(
            L"Dokan Error: Unexpected multi-frame EVENT_CONTEXT "
            L"batch (%ld frames) on non-batching mount.\n",
            eventContextBatchCount);
      }
      SendReleaseIRP(ioBatch->DokanInstance->DeviceName);
      PushIoEventBuffer(ioEvent);
      HandleProcessIoFatalError(ioBatch->DokanInstance, ioBatch,
                                ERROR_INVALID_DATA);
      return;
    }
    // 3 - Process event
    DispatchEvent(ioEvent);
  }
}

static VOID CALLBACK DispatchDedicatedIoWorkCallback(
    PTP_CALLBACK_INSTANCE Instance, PVOID Parameter, PTP_WORK Work) {
  PDOKAN_IO_EVENT ioEvent = (PDOKAN_IO_EVENT)Parameter;
  assert(ioEvent != NULL && ioEvent->DokanInstance != NULL);
  const DOKAN_LOG_CONFIG logConfig = ioEvent->DokanInstance->LogConfig;
  const DOKAN_LOG_CONFIG *prevLogConfig = DokanSetThreadLogConfig(&logConfig);
  DispatchDedicatedIoCallback(Instance, Parameter, Work);
  (void)DokanSetThreadLogConfig(prevLogConfig);
}

BOOL DOKANAPI DokanGetActiveFeatures(_In_ DOKAN_HANDLE DokanInstance,
                                     _Out_ PULONG64 ActiveFeatures) {
  if (ActiveFeatures != NULL) {
    *ActiveFeatures = 0ULL;
  }
  const DOKAN_INSTANCE *instance = (const DOKAN_INSTANCE *)DokanInstance;
  if (instance == NULL) {
    SetLastError(ERROR_INVALID_HANDLE);
    return FALSE;
  }
  if (ActiveFeatures == NULL) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
  }
  *ActiveFeatures = instance->ActiveFeatures;
  return TRUE;
}

BOOL DOKANAPI DokanIsFileSystemRunning(_In_ DOKAN_HANDLE DokanInstance) {
  DOKAN_INSTANCE *instance = (DOKAN_INSTANCE *)DokanInstance;
  if (!instance) {
    return FALSE;
  }
  return WaitForSingleObject(instance->DeviceClosedWaitHandle, 0) ==
         WAIT_TIMEOUT;
}

DWORD DOKANAPI DokanWaitForFileSystemClosed(_In_ DOKAN_HANDLE DokanInstance,
                                            _In_ DWORD dwMilliseconds) {
  DOKAN_INSTANCE *instance = (DOKAN_INSTANCE *)DokanInstance;
  if (!instance) {
    SetLastError(ERROR_INVALID_HANDLE);
    return WAIT_FAILED;
  }
  return WaitForSingleObject(instance->DeviceClosedWaitHandle, dwMilliseconds);
}

BOOL DOKANAPI DokanRegisterWaitForFileSystemClosed(
    _In_ DOKAN_HANDLE DokanInstance, _Out_ PHANDLE WaitHandle,
    _In_ WAITORTIMERCALLBACKFUNC Callback, _In_opt_ PVOID Context,
    ULONG dwMilliseconds) {
  DOKAN_INSTANCE *instance = (DOKAN_INSTANCE *)DokanInstance;
  if (!instance) {
    return FALSE;
  }
  return RegisterWaitForSingleObject(
      WaitHandle, instance->DeviceClosedWaitHandle, Callback, Context,
      dwMilliseconds, WT_EXECUTEONLYONCE);
}

BOOL DOKANAPI DokanUnregisterWaitForFileSystemClosed(
    _In_ HANDLE WaitHandle, BOOL WaitForCallbacks) {
  return UnregisterWaitEx(
      WaitHandle, WaitForCallbacks ? INVALID_HANDLE_VALUE : NULL);
}

VOID DOKANAPI DokanCloseHandle(_In_ DOKAN_HANDLE DokanInstance) {
  DOKAN_INSTANCE *instance = (DOKAN_INSTANCE *)DokanInstance;
  if (!instance) {
    return;
  }
  // Keep a stack copy because DeleteDokanInstance frees instance.
  const DOKAN_LOG_CONFIG logConfig = instance->LogConfig;
  const DOKAN_LOG_CONFIG *prevLogConfig = DokanSetThreadLogConfig(&logConfig);
  // make sure the driver is unmounted
  instance->FileSystemStopped = TRUE;
  DokanRemoveMountPoint(instance->MountPoint);
  DokanWaitForFileSystemClosed((DOKAN_HANDLE)instance, INFINITE);
  EnterCriticalSection(&g_InstanceCriticalSection);
  DeleteDokanInstance(instance);
  LeaveCriticalSection(&g_InstanceCriticalSection);
  (void)DokanSetThreadLogConfig(prevLogConfig);
}

int DOKANAPI DokanMain(_In_ const DOKAN_OPTIONS *DokanOptions,
                       _In_ const DOKAN_OPERATIONS *DokanOperations) {
  DOKAN_HANDLE instance = NULL;
  int returnCode;
  returnCode = DokanCreateFileSystem(DokanOptions, DokanOperations, &instance);
  if (returnCode != DOKAN_SUCCESS) {
    return returnCode;
  }
  DokanWaitForFileSystemClosed(instance, INFINITE);
  DOKAN_INSTANCE *dokanInstance = (DOKAN_INSTANCE *)instance;
  const DOKAN_LOG_CONFIG logConfig = dokanInstance->LogConfig;
  const DOKAN_LOG_CONFIG *prevLogConfig = DokanSetThreadLogConfig(&logConfig);
  DeleteDokanInstance(dokanInstance);
  (void)DokanSetThreadLogConfig(prevLogConfig);
  return returnCode;
}

static BOOL ArmEventDispatch(_In_ PDOKAN_INSTANCE DokanInstance) {
  EVENT_INFORMATION probe;
  ZeroMemory(&probe, sizeof(probe));
  probe.Length = sizeof(EVENT_INFORMATION);
  probe.SerialNumber = 0;
  probe.Flags = DOKAN_EVENT_INFO_NONBLOCKING;

  DWORD lastError = SendOverlappedDeviceIoControl(
      DokanInstance->Device, FSCTL_EVENT_PROCESS_N_PULL, &probe, sizeof(probe),
      NULL, 0, /*IoBatch=*/NULL, NULL);
  if (lastError != ERROR_SUCCESS) {
    SetLastError(lastError);
    return FALSE;
  }
  return TRUE;
}

static int ValidateCreateFileSystemMountOptions(
    _In_ const DOKAN_OPTIONS *DokanOptions) {
  if (DokanOptions->MountPoint == NULL ||
      DokanOptions->MountPoint[0] == L'\0') {
    DokanDbgPrintW(L"Dokan Error: MountPoint cannot be empty.\n");
    return DOKAN_MOUNT_POINT_ERROR;
  }

  const BOOL isValidDriveLetter =
      IsMountPointDriveLetter(DokanOptions->MountPoint) &&
      IsValidDriveLetter(DokanOptions->MountPoint[0]);
  const BOOL isNetwork = (DokanOptions->Options & DOKAN_OPTION_NETWORK) != 0;
  const BOOL useMountManager =
      (DokanOptions->Options & DOKAN_OPTION_MOUNT_MANAGER) != 0;
  const BOOL currentSession =
      (DokanOptions->Options & DOKAN_OPTION_CURRENT_SESSION) != 0;

  if (currentSession && useMountManager) {
    DokanDbgPrintW(
        L"Dokan Error: DOKAN_OPTION_CURRENT_SESSION cannot be used with "
        L"DOKAN_OPTION_MOUNT_MANAGER.\n");
    return DOKAN_MOUNT_POINT_ERROR;
  }
  if (currentSession && !isValidDriveLetter) {
    DokanDbgPrintW(
        L"Dokan Error: DOKAN_OPTION_CURRENT_SESSION can only be used with a "
        L"drive letter mount point (\"%s\").\n",
        DokanOptions->MountPoint);
    return DOKAN_MOUNT_POINT_ERROR;
  }
  if (isNetwork && useMountManager) {
    DokanDbgPrintW(
        L"Dokan Error: DOKAN_OPTION_MOUNT_MANAGER cannot be used with "
        L"DOKAN_OPTION_NETWORK.\n");
    return DOKAN_MOUNT_POINT_ERROR;
  }
  if (isNetwork && !isValidDriveLetter) {
    DokanDbgPrintW(
        L"Dokan Error: DOKAN_OPTION_NETWORK requires a drive letter mount "
        L"point (\"%s\").\n",
        DokanOptions->MountPoint);
    return DOKAN_MOUNT_POINT_ERROR;
  }
  if (isNetwork && DokanOptions->UNCName == NULL) {
    DokanDbgPrintW(
        L"Dokan Error: Network filesystem is enabled without UNC name.\n");
    return DOKAN_MOUNT_POINT_ERROR;
  }
  if (!isNetwork && DokanOptions->UNCName != NULL &&
      DokanOptions->UNCName[0] != L'\0') {
    DokanDbgPrintW(
        L"Dokan Error: UNCName cannot be specified without "
        L"DOKAN_OPTION_NETWORK.\n");
    return DOKAN_MOUNT_POINT_ERROR;
  }
  return DOKAN_SUCCESS;
}

static BOOL IsZeroByteRange(const UCHAR *Bytes, size_t Start, size_t End) {
  for (size_t i = Start; i < End; ++i) {
    if (Bytes[i] != 0u) {
      return FALSE;
    }
  }
  return TRUE;
}

// Resolve ntdll.dll exports dynamically (dokan3.dll does not link ntdll.lib),
// matching DokanGetUpcaseUnicodeCharFn in directory.c.
static FARPROC ResolveNtdllProc(_Inout_ PINIT_ONCE InitOnce,
                                _In_z_ LPCSTR ProcName,
                                _Inout_ FARPROC *CachedProc) {
  BOOL pending = FALSE;
  if (InitOnceBeginInitialize(InitOnce, 0, &pending, NULL) && pending) {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll != NULL) {
      *CachedProc = GetProcAddress(ntdll, ProcName);
    }
    InitOnceComplete(InitOnce, 0, NULL);
  }
  return *CachedProc;
}

typedef BOOLEAN(NTAPI *DOKAN_RTL_VALID_RELATIVE_SD_FN)(
    PSECURITY_DESCRIPTOR SecurityDescriptorInput,
    ULONG SecurityDescriptorLength, SECURITY_INFORMATION RequiredInformation);

typedef struct _DOKAN_OWNED_OPTIONS_BUFFERS {
  PWSTR MountPoint;
  PWSTR UNCName;
  PVOID VolumeSecurityDescriptor;
} DOKAN_OWNED_OPTIONS_BUFFERS;

static VOID FreeOwnedOptionsBuffers(
    _Inout_ DOKAN_OWNED_OPTIONS_BUFFERS *Buffers) {
  free(Buffers->MountPoint);
  free(Buffers->UNCName);
  free(Buffers->VolumeSecurityDescriptor);
  ZeroMemory(Buffers, sizeof(*Buffers));
}

static int ValidateAndCopyOptions(_In_ const DOKAN_OPTIONS *Options,
                                  _Out_ PDOKAN_OPTIONS Snapshot) {
  ZeroMemory(Snapshot, sizeof(*Snapshot));
  const ULONG structSize = Options->StructSize;
  if (structSize < DOKAN_OPTIONS_V3_0_SIZE || (structSize & 7u) != 0u) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return DOKAN_INVALID_PARAMETER_ERROR;
  }
  // Copy the 3.0 prefix once before checking fields so caller memory is not
  // re-read after validation (C_ASSERT above pins sizeof == V3_0_SIZE).
  memcpy(Snapshot, Options, DOKAN_OPTIONS_V3_0_SIZE);
  // Check minimum before major so neither operand is redundant at 3.0.0; keep
  // DOKAN_VERSION_ERROR without calling SetLastError (matches prior contract).
  if (Snapshot->Version < DOKAN_MINIMUM_COMPATIBLE_VERSION ||
      DOKAN_VERSION_MAJOR(Snapshot->Version) != 3u) {
    DokanDbgPrintW(
        L"Dokan Error: Incompatible version (0x%08lx), expected major 3 and "
        L"minimum (0x%08lx)\n",
        Snapshot->Version, (ULONG)DOKAN_MINIMUM_COMPATIBLE_VERSION);
    return DOKAN_VERSION_ERROR;
  }
  if (!IsZeroByteRange((const UCHAR *)Options, sizeof(DOKAN_OPTIONS),
                       (size_t)structSize)) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return DOKAN_INVALID_PARAMETER_ERROR;
  }
  const BOOL hasReserved =
      Snapshot->Reserved0[0] != 0u || Snapshot->Reserved0[1] != 0u ||
      Snapshot->Reserved0[2] != 0u || Snapshot->ReservedPtr != NULL;
  const ULONG64 unknownStdOptions =
      (Snapshot->Options & ~DOKAN_OPTION_PRIVATE_MASK) &
      ~DOKAN_OPTION_VALID_STANDARD_MASK;
  const ULONG64 stdReq =
      Snapshot->RequestedFeatures & ~DOKAN_FEATURE_PRIVATE_MASK;
  const ULONG64 stdNeed =
      Snapshot->RequiredFeatures & ~DOKAN_FEATURE_PRIVATE_MASK;
  const BOOL sdMismatch = (Snapshot->VolumeSecurityDescriptor == NULL) !=
                          (Snapshot->VolumeSecurityDescriptorLength == 0u);
  if (hasReserved || Snapshot->LogLevel > DOKAN_LOG_LEVEL_DEBUG ||
      unknownStdOptions != 0ULL || (stdNeed & ~stdReq) != 0ULL || sdMismatch) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return DOKAN_INVALID_PARAMETER_ERROR;
  }
  // Normalize snapshot StructSize so newer 3.x callbacks running on a 3.0 DLL
  // never read past the 3.0 snapshot.
  Snapshot->StructSize = (ULONG)sizeof(*Snapshot);
  return DOKAN_SUCCESS;
}

static BOOL ValidateAndCopyOperations(_In_ const DOKAN_OPERATIONS *Operations,
                                      _Out_ PDOKAN_OPERATIONS Snapshot) {
  ZeroMemory(Snapshot, sizeof(*Snapshot));
  const ULONG structSize = Operations->StructSize;
  if (structSize < DOKAN_OPERATIONS_V3_0_SIZE ||
      ((structSize - 8u) % (ULONG)sizeof(void *)) != 0u) {
    return FALSE;
  }
  // Copy only the 3.0 prefix (C_ASSERT above pins sizeof == V3_0_SIZE);
  // complete unknown trailing 3.x callback pointers are ignored.
  memcpy(Snapshot, Operations, DOKAN_OPERATIONS_V3_0_SIZE);
  if (Snapshot->Reserved0 != 0u) {
    return FALSE;
  }
  Snapshot->StructSize = (ULONG)sizeof(*Snapshot);
  return TRUE;
}

static DOKAN_LOG_CONFIG BuildInstanceLogConfig(
    _In_ const DOKAN_OPTIONS *Options) {
  DOKAN_LOG_CONFIG cfg;
  cfg.UseStdErr = (Options->Options & DOKAN_OPTION_STDERR) != 0ULL;
  cfg.LogCallback = Options->LogCallback;
  cfg.LogContext = (Options->LogCallback != NULL) ? Options->LogContext : NULL;
  if (Options->LogLevel != DOKAN_LOG_LEVEL_DEFAULT) {
    cfg.MaxLevel = Options->LogLevel;
  } else if ((Options->Options & DOKAN_OPTION_DEBUG) != 0ULL) {
    cfg.MaxLevel = DOKAN_LOG_LEVEL_DEBUG;
  } else if (cfg.LogCallback == NULL &&
             ((ULONG)ReadNoFence(&g_LogFlags) & DOKAN_INIT_FLAG_DEBUG) != 0u) {
    cfg.MaxLevel = DOKAN_LOG_LEVEL_DEBUG;
  } else {
    cfg.MaxLevel = DOKAN_LOG_LEVEL_INFO;
  }
  return cfg;
}

static PWSTR DuplicateWideString(_In_reads_(Length) LPCWSTR Source,
                                 _In_ size_t Length) {
  if (Length > (SIZE_MAX / sizeof(WCHAR)) - 1u) {
    return NULL;
  }
  PWSTR copy = (PWSTR)malloc((Length + 1u) * sizeof(WCHAR));
  if (copy == NULL) {
    return NULL;
  }
  if (Length > 0u) {
    memcpy(copy, Source, Length * sizeof(WCHAR));
  }
  copy[Length] = L'\0';
  return copy;
}

static int DuplicateBoundedWideString(
    _In_opt_ LPCWSTR Source, _In_ size_t MaxCharsIncludingNul,
    _In_z_ LPCWSTR FieldName, _Outptr_result_maybenull_ PWSTR *OutCopy) {
  *OutCopy = NULL;
  if (Source == NULL) {
    return DOKAN_SUCCESS;
  }
  const size_t len = wcsnlen(Source, MaxCharsIncludingNul);
  if (len >= MaxCharsIncludingNul) {
    DokanDbgPrintW(
        L"Dokan Error: %s exceeds maximum length of %Iu characters.\n",
        FieldName, MaxCharsIncludingNul - 1u);
    SetLastError(ERROR_FILENAME_EXCED_RANGE);
    return DOKAN_MOUNT_POINT_ERROR;
  }
  PWSTR copy = DuplicateWideString(Source, len);
  if (copy == NULL) {
    SetLastError(ERROR_OUTOFMEMORY);
    return DOKAN_RESOURCE_ERROR;
  }
  *OutCopy = copy;
  return DOKAN_SUCCESS;
}

static int CopyAndValidateVolumeSecurityDescriptor(
    _In_opt_ const VOID *Source, _In_ ULONG Length,
    _Outptr_result_maybenull_ PVOID *OutCopy) {
  static INIT_ONCE initOnce = INIT_ONCE_STATIC_INIT;
  static FARPROC cachedValidSd = NULL;

  *OutCopy = NULL;
  if (Source == NULL || Length == 0u) {
    return DOKAN_SUCCESS;
  }
  if (Length < (ULONG)sizeof(SECURITY_DESCRIPTOR_RELATIVE) ||
      Length > VOLUME_SECURITY_DESCRIPTOR_MAX_SIZE) {
    DokanDbgPrintW(
        L"Dokan Error: Invalid VolumeSecurityDescriptorLength %lu "
        L"(must be in [%Iu, %u]).\n",
        Length, sizeof(SECURITY_DESCRIPTOR_RELATIVE),
        (unsigned int)VOLUME_SECURITY_DESCRIPTOR_MAX_SIZE);
    SetLastError(ERROR_INVALID_SECURITY_DESCR);
    return DOKAN_INVALID_PARAMETER_ERROR;
  }
  PVOID copy = malloc((size_t)Length);
  if (copy == NULL) {
    SetLastError(ERROR_OUTOFMEMORY);
    return DOKAN_RESOURCE_ERROR;
  }
  memcpy(copy, Source, (size_t)Length);

  SECURITY_DESCRIPTOR_RELATIVE header;
  memcpy(&header, copy, sizeof(header));
  if ((header.Control & SE_SELF_RELATIVE) == 0) {
    free(copy);
    DokanDbgPrintW(
        L"Dokan Error: VolumeSecurityDescriptor must be self-relative.\n");
    SetLastError(ERROR_INVALID_SECURITY_DESCR);
    return DOKAN_INVALID_PARAMETER_ERROR;
  }

  FARPROC proc = ResolveNtdllProc(
      &initOnce, "RtlValidRelativeSecurityDescriptor", &cachedValidSd);
  if (proc == NULL) {
    free(copy);
    SetLastError(ERROR_PROC_NOT_FOUND);
    return DOKAN_RESOURCE_ERROR;
  }
  DOKAN_RTL_VALID_RELATIVE_SD_FN validFn = NULL;
  memcpy(&validFn, &proc, sizeof(validFn));

  // Reject both !SE_DACL_PRESENT and a NULL DACL (Dacl == 0); Owner, Group,
  // and SACL remain accepted when structurally valid and ignored by the driver.
  BOOL daclPresent = FALSE;
  BOOL daclDefaulted = FALSE;
  PACL dacl = NULL;
  if (!validFn(copy, Length, DACL_SECURITY_INFORMATION) ||
      !GetSecurityDescriptorDacl(copy, &daclPresent, &dacl, &daclDefaulted) ||
      !daclPresent || dacl == NULL) {
    free(copy);
    DokanDbgPrintW(
        L"Dokan Error: VolumeSecurityDescriptor must be valid and contain a "
        L"present, non-NULL DACL.\n");
    SetLastError(ERROR_INVALID_SECURITY_DESCR);
    return DOKAN_INVALID_PARAMETER_ERROR;
  }
  *OutCopy = copy;
  return DOKAN_SUCCESS;
}

static int PrepareMountSnapshotBuffers(
    _Inout_ PDOKAN_OPTIONS Options,
    _Out_ DOKAN_OWNED_OPTIONS_BUFFERS *Buffers) {
  const size_t kMaxMountPointChars =
      (size_t)DOKAN_CORE_MAX_RAW_MOUNT_POINT_CHARS + 1u;
  const size_t kMaxUncNameChars =
      (size_t)DOKAN_CORE_MAX_NUL_TERM_UTF16_CHARS + 1u;
  ZeroMemory(Buffers, sizeof(*Buffers));

  int status = CopyAndValidateVolumeSecurityDescriptor(
      Options->VolumeSecurityDescriptor,
      Options->VolumeSecurityDescriptorLength,
      &Buffers->VolumeSecurityDescriptor);
  if (status != DOKAN_SUCCESS) {
    return status;
  }
  Options->VolumeSecurityDescriptor = Buffers->VolumeSecurityDescriptor;

  status = DuplicateBoundedWideString(Options->MountPoint, kMaxMountPointChars,
                                      L"MountPoint", &Buffers->MountPoint);
  if (status != DOKAN_SUCCESS) {
    return status;
  }
  Options->MountPoint = Buffers->MountPoint;

  // Validate mount-option combinations before bounding UNCName so a non-network
  // mount with a non-empty UNCName reports ERROR_INVALID_PARAMETER.
  status = ValidateCreateFileSystemMountOptions(Options);
  if (status != DOKAN_SUCCESS) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return status;
  }

  status = DuplicateBoundedWideString(Options->UNCName, kMaxUncNameChars,
                                      L"UNCName", &Buffers->UNCName);
  if (status != DOKAN_SUCCESS) {
    return status;
  }
  Options->UNCName = Buffers->UNCName;
  // Re-check the owned copy in case the caller mutated UNCName between
  // ValidateCreateFileSystemMountOptions and DuplicateBoundedWideString.
  if ((Options->Options & DOKAN_OPTION_NETWORK) == 0ULL &&
      Buffers->UNCName != NULL && Buffers->UNCName[0] != L'\0') {
    SetLastError(ERROR_INVALID_PARAMETER);
    return DOKAN_MOUNT_POINT_ERROR;
  }

  ULONG resolvedSectorSize = 0;
  ULONG resolvedAllocationUnitSize = 0;
  if (!CheckAllocationUnitSectorSize(Options, &resolvedSectorSize,
                                     &resolvedAllocationUnitSize)) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return DOKAN_INVALID_PARAMETER_ERROR;
  }
  // Resolve 0 defaults on the owned snapshot only; caller memory is const.
  Options->SectorSize = resolvedSectorSize;
  Options->AllocationUnitSize = resolvedAllocationUnitSize;
  return DOKAN_SUCCESS;
}

static int InitInstanceMountStrings(_Inout_ PDOKAN_INSTANCE DokanInstance) {
  const DOKAN_OPTIONS *options = &DokanInstance->DokanOptionsSnapshot;
  assert(options->MountPoint != NULL);
  const BOOL isDriveLetter = IsMountPointDriveLetter(options->MountPoint);
  size_t mountPointLen = wcslen(options->MountPoint);
  if (!isDriveLetter) {
    // Strip trailing backslashes on the working directory mount point (keeping
    // DokanOptionsSnapshot.MountPoint intact) so the kernel's exact-match
    // MOUNT_ENTRY key matches DokanRemoveMountPoint and DokanCloseHandle.
    while (mountPointLen > 0u &&
           options->MountPoint[mountPointLen - 1u] == L'\\') {
      --mountPointLen;
    }
    if (mountPointLen < 4u) {
      // The kernel treats any non-empty MountPoint shorter than 4 chars as a
      // drive letter (sys/init.c), whereas no valid directory mount point is
      // shorter than "C:\a" (and "C:\\" must not collapse into drive "C:").
      DokanDbgPrintW(
          L"Dokan Error: Invalid mount point \"%s\" (must be an A-Z drive "
          L"letter or a directory path).\n",
          options->MountPoint);
      SetLastError(ERROR_INVALID_PARAMETER);
      return DOKAN_MOUNT_POINT_ERROR;
    }
  }
  DokanInstance->MountPoint =
      DuplicateWideString(options->MountPoint, mountPointLen);
  if (DokanInstance->MountPoint == NULL) {
    SetLastError(ERROR_OUTOFMEMORY);
    return DOKAN_RESOURCE_ERROR;
  }
  if (isDriveLetter) {
    if (!IsValidDriveLetter(DokanInstance->MountPoint[0])) {
      DokanDbgPrintW(
          L"Dokan Error: Invalid drive letter mount point \"%s\" (must be "
          L"A-Z).\n",
          DokanInstance->MountPoint);
      SetLastError(ERROR_INVALID_PARAMETER);
      return DOKAN_MOUNT_POINT_ERROR;
    }
    // When mount manager is enabled we will try to release the busy letter if
    // we own it or get one assigned; otherwise fail here.
    if ((options->Options & DOKAN_OPTION_MOUNT_MANAGER) == 0ULL &&
        !CheckDriveLetterAvailability(DokanInstance->MountPoint[0])) {
      DokanDbgPrintW(L"Dokan Error: Drive letter \"%c:\" is already in use.\n",
                     ToUpperAsciiDriveLetter(DokanInstance->MountPoint[0]));
      return DOKAN_MOUNT_ERROR;
    }
  }
  if (options->UNCName != NULL) {
    DokanInstance->UNCName =
        DuplicateWideString(options->UNCName, wcslen(options->UNCName));
    if (DokanInstance->UNCName == NULL) {
      SetLastError(ERROR_OUTOFMEMORY);
      return DOKAN_RESOURCE_ERROR;
    }
  }
  return DOKAN_SUCCESS;
}

static VOID AbortStartupPullThreads(_Inout_ PDOKAN_INSTANCE DokanInstance) {
  // Claim UnmountedCalled before releasing so neither this thread nor any
  // already-queued pull thread invokes DokanNotifyUnmounted (including unowned
  // DeleteVolumeMountPoint on legacy directory mounts); DokanMount and Mounted
  // have not run yet. SendReleaseIRP also releases the DokanStart mount (no
  // keepalive handle yet).
  (void)InterlockedAdd(&DokanInstance->UnmountedCalled, 1);
  SendReleaseIRP(DokanInstance->DeviceName);
}

static BOOL StartInstancePullThreads(_Inout_ PDOKAN_INSTANCE DokanInstance,
                                     _In_ DWORD MainPullThreadCount) {
  PTP_WORK_CALLBACK ioCallback = DokanInstance->AllowIpcBatching
                                     ? &DispatchBatchIoWorkCallback
                                     : &DispatchDedicatedIoWorkCallback;
  for (DWORD x = 0; x < MainPullThreadCount; ++x) {
    PDOKAN_IO_EVENT ioEvent = PopIoEventBuffer();
    if (!ioEvent) {
      DokanDbgPrintW(L"Dokan Error: IoEvent allocation failed.");
      AbortStartupPullThreads(DokanInstance);
      return FALSE;
    }
    ioEvent->DokanInstance = DokanInstance;
    DWORD submitError = ERROR_SUCCESS;
    if (!TrySubmitIoEvent(ioEvent, ioCallback, &submitError)) {
      if (submitError != ERROR_SUCCESS) {
        DbgPrintW(
            L"Dokan Error: CreateThreadpoolWork() has returned error "
            L"code %u.\n",
            submitError);
      }
      PushIoEventBuffer(ioEvent);
      AbortStartupPullThreads(DokanInstance);
      return FALSE;
    }
  }
  return TRUE;
}

static VOID OpenInstanceControlHandles(_Inout_ PDOKAN_INSTANCE DokanInstance,
                                       _In_z_ LPCWSTR RawDeviceName) {
  DokanInstance->KeepaliveHandle =
      CreateFile(RawDeviceName,                       // lpFileName
                 0,                                   // dwDesiredAccess
                 FILE_SHARE_READ | FILE_SHARE_WRITE,  // dwShareMode
                 NULL,                                // lpSecurityAttributes
                 OPEN_EXISTING,                       // dwCreationDistribution
                 0,                                   // dwFlagsAndAttributes
                 NULL                                 // hTemplateFile
      );
  if (DokanInstance->KeepaliveHandle == INVALID_HANDLE_VALUE) {
    // Not fatal because the keepalive handle is only needed for abnormal
    // termination cases.
    DbgPrintW(L"Failed to open keepalive handle: %s error %lu\n", RawDeviceName,
              GetLastError());
  } else {
    DWORD keepaliveBytesReturned = 0;
    if (!DeviceIoControl(DokanInstance->KeepaliveHandle,
                         FSCTL_ACTIVATE_KEEPALIVE, NULL, 0, NULL, 0,
                         &keepaliveBytesReturned, NULL)) {
      DbgPrintW(L"Failed to activate keepalive handle.\n");
    }
  }

  DokanInstance->NotifyHandle =
      CreateFile(RawDeviceName,                       // lpFileName
                 0,                                   // dwDesiredAccess
                 FILE_SHARE_READ | FILE_SHARE_WRITE,  // dwShareMode
                 NULL,                                // lpSecurityAttributes
                 OPEN_EXISTING,                       // dwCreationDistribution
                 0,                                   // dwFlagsAndAttributes
                 NULL                                 // hTemplateFile
      );
  if (DokanInstance->NotifyHandle == INVALID_HANDLE_VALUE) {
    DbgPrintW(L"Failed to open notify handle: %s error %lu\n", RawDeviceName,
              GetLastError());
  }
}

static int DokanCreateFileSystemScoped(
    _Inout_ PDOKAN_OPTIONS OptionsSnapshot,
    _In_ const DOKAN_OPERATIONS *OperationsSnapshot,
    _In_ const DOKAN_LOG_CONFIG *LogConfig,
    _Inout_opt_ DOKAN_HANDLE *DokanInstance) {
  WCHAR rawDeviceName[MAX_PATH];

  if ((OptionsSnapshot->Options & DOKAN_OPTION_DEBUG) != 0ULL) {
    DbgPrintW(L"Dokan: debug mode on\n");
  }
  if ((OptionsSnapshot->Options & DOKAN_OPTION_STDERR) != 0ULL) {
    DbgPrintW(L"Dokan: use stderr\n");
  }
  if (OptionsSnapshot->SingleThread) {
    DbgPrintW(L"Dokan Info: Single thread mode enabled.\n");
  }

  DOKAN_OWNED_OPTIONS_BUFFERS owned;
  int prepStatus = PrepareMountSnapshotBuffers(OptionsSnapshot, &owned);
  if (prepStatus != DOKAN_SUCCESS) {
    const DWORD lastError = GetLastError();
    FreeOwnedOptionsBuffers(&owned);
    SetLastError(lastError);
    return prepStatus;
  }

  PDOKAN_INSTANCE dokanInstance = NewDokanInstance(
      (OptionsSnapshot->Options & DOKAN_OPTION_CASE_SENSITIVE) != 0ULL,
      (OptionsSnapshot->Options & DOKAN_OPTION_ALT_STREAM) != 0ULL);
  if (!dokanInstance) {
    FreeOwnedOptionsBuffers(&owned);
    SetLastError(ERROR_OUTOFMEMORY);
    return DOKAN_RESOURCE_ERROR;
  }

  dokanInstance->DokanOptionsSnapshot = *OptionsSnapshot;
  dokanInstance->DokanOperationsSnapshot = *OperationsSnapshot;
  dokanInstance->OwnedMountPoint = owned.MountPoint;
  dokanInstance->OwnedUNCName = owned.UNCName;
  dokanInstance->OwnedVolumeSecurityDescriptor = owned.VolumeSecurityDescriptor;
  dokanInstance->DokanOptions = &dokanInstance->DokanOptionsSnapshot;
  dokanInstance->DokanOperations = &dokanInstance->DokanOperationsSnapshot;
  dokanInstance->LogConfig = *LogConfig;

  dokanInstance->GlobalDevice =
      CreateFile(DOKAN_GLOBAL_DEVICE_NAME,           // lpFileName
                 0,                                  // dwDesiredAccess
                 FILE_SHARE_READ | FILE_SHARE_WRITE, // dwShareMode
                 NULL,                               // lpSecurityAttributes
                 OPEN_EXISTING,                      // dwCreationDistribution
                 0,                                  // dwFlagsAndAttributes
                 NULL                                // hTemplateFile
      );
  if (dokanInstance->GlobalDevice == INVALID_HANDLE_VALUE) {
    DWORD lastError = GetLastError();
    DokanDbgPrintW(L"Dokan Error: CreatFile failed to open %s: %d\n",
                   DOKAN_GLOBAL_DEVICE_NAME, lastError);
    DeleteDokanInstance(dokanInstance);
    return DOKAN_DRIVER_INSTALL_ERROR;
  }

  DbgPrint("Global device opened\n");
  int mountStringStatus = InitInstanceMountStrings(dokanInstance);
  if (mountStringStatus != DOKAN_SUCCESS) {
    const DWORD lastError = GetLastError();
    DeleteDokanInstance(dokanInstance);
    SetLastError(lastError);
    return mountStringStatus;
  }

  // Finalize pull-thread count and IPC batching setting before DokanStart so
  // the kernel receives the same DOKAN_EVENT_ALLOW_IPC_BATCHING setting that
  // userland uses when queueing pull callbacks, without mutating the snapshot.
  DWORD mainPullThreadCount = ResolvePullThreadsAndIpcBatching(
      &dokanInstance->DokanOptionsSnapshot, &dokanInstance->AllowIpcBatching);
  DbgPrintW(L"Dokan: Using %lu main pull threads with ipc batching: %d\n",
            mainPullThreadCount, dokanInstance->AllowIpcBatching);

  int result = DokanStart(dokanInstance);
  if (result != DOKAN_SUCCESS) {
    DWORD lastError = GetLastError();
    DeleteDokanInstance(dokanInstance);
    SetLastError(lastError);
    return result;
  }

  if (!GetRawDeviceName(dokanInstance->DeviceName, rawDeviceName,
                        ARRAYSIZE(rawDeviceName))) {
    const DWORD lastError = GetLastError();
    // Release by mount point (normalized like DokanCloseHandle) because
    // SendReleaseIRP also calls GetRawDeviceName.
    (void)DokanRemoveMountPoint(dokanInstance->MountPoint);
    DeleteDokanInstance(dokanInstance);
    SetLastError(lastError);
    return DOKAN_START_ERROR;
  }
  dokanInstance->Device =
      CreateFile(rawDeviceName,                      // lpFileName
                 0,                                  // dwDesiredAccess
                 FILE_SHARE_READ | FILE_SHARE_WRITE, // dwShareMode
                 NULL,                               // lpSecurityAttributes
                 OPEN_EXISTING,                      // dwCreationDistribution
                 FILE_FLAG_OVERLAPPED,               // dwFlagsAndAttributes
                 NULL                                // hTemplateFile
      );
  if (dokanInstance->Device == INVALID_HANDLE_VALUE) {
    DWORD lastError = GetLastError();
    DokanDbgPrintW(L"Dokan Error: CreatFile failed to open %s: %d\n",
                   rawDeviceName, lastError);
    DeleteDokanInstance(dokanInstance);
    return DOKAN_DRIVER_INSTALL_ERROR;
  }

  if (!StartInstancePullThreads(dokanInstance, mainPullThreadCount)) {
    DeleteDokanInstance(dokanInstance);
    return DOKAN_MOUNT_ERROR;
  }

  if (!DokanMount(dokanInstance, &dokanInstance->DokanOptionsSnapshot)) {
    SendReleaseIRP(dokanInstance->DeviceName);
    DokanDbgPrintW(L"Dokan Error: Failed to mount volume at \"%s\".\n",
                   dokanInstance->MountPoint);
    DeleteDokanInstance(dokanInstance);
    return DOKAN_MOUNT_ERROR;
  }

  OpenInstanceControlHandles(dokanInstance, rawDeviceName);

  // Here we should have been mounted by mountmanager thanks to
  // IOCTL_MOUNTDEV_QUERY_SUGGESTED_LINK_NAME.
  DbgPrintW(L"Dokan Information: mounted: %s -> %s\n",
            dokanInstance->MountPoint, dokanInstance->DeviceName);

  // Arm Vcb->HasEventWait synchronously before invoking Mounted so immediate
  // file opens enter normal event dispatch instead of racing pull-thread start.
  if (!ArmEventDispatch(dokanInstance)) {
    DokanDbgPrintW(
        L"Dokan Error: Failed to arm event dispatch for \"%s\" (error %lu).\n",
        dokanInstance->MountPoint, GetLastError());
    SendReleaseIRP(dokanInstance->DeviceName);
    DeleteDokanInstance(dokanInstance);
    return DOKAN_MOUNT_ERROR;
  }

  // Publish *DokanInstance before invoking Mounted so the callback can query
  // the handle (for example via DokanGetActiveFeatures). No thread may call
  // DokanCloseHandle on it until DokanCreateFileSystem has returned.
  if (DokanInstance) {
    *DokanInstance = (DOKAN_HANDLE)dokanInstance;
  }

  if (dokanInstance->DokanOperationsSnapshot.Mounted) {
    DOKAN_FILE_INFO fileInfo;
    RtlZeroMemory(&fileInfo, sizeof(DOKAN_FILE_INFO));
    fileInfo.StructSize = sizeof(DOKAN_FILE_INFO);
    fileInfo.DokanOptions = &dokanInstance->DokanOptionsSnapshot;
    // Ignore return value
    dokanInstance->DokanOperationsSnapshot.Mounted(dokanInstance->MountPoint,
                                                   &fileInfo);
  }
  return DOKAN_SUCCESS;
}

int DOKANAPI DokanCreateFileSystem(_In_ const DOKAN_OPTIONS *DokanOptions,
                                   _In_ const DOKAN_OPERATIONS *DokanOperations,
                                   _Out_ DOKAN_HANDLE *DokanInstance) {
  if (DokanInstance) {
    *DokanInstance = NULL;
  }

  if (InterlockedCompareExchange(&g_DokanInitialized, 0, 0) <= 0) {
    SetLastError(ERROR_NOT_READY);
    return DOKAN_NOT_INITIALIZED_ERROR;
  }

  // Clear any enclosing mount's thread-local log scope during header validation
  // so malformed or wrong-major nested calls route to the process-default sink
  // instead of an unrelated mount or an unvalidated LogCallback pointer.
  const DOKAN_LOG_CONFIG *prevLogConfig = DokanSetThreadLogConfig(NULL);
  DOKAN_OPTIONS optionsSnapshot = {0};
  DOKAN_OPERATIONS operationsSnapshot = {0};
  int status = DOKAN_INVALID_PARAMETER_ERROR;
  if (DokanOptions == NULL || DokanOperations == NULL) {
    SetLastError(ERROR_INVALID_PARAMETER);
  } else {
    status = ValidateAndCopyOptions(DokanOptions, &optionsSnapshot);
    if (status == DOKAN_SUCCESS &&
        !ValidateAndCopyOperations(DokanOperations, &operationsSnapshot)) {
      SetLastError(ERROR_INVALID_PARAMETER);
      status = DOKAN_INVALID_PARAMETER_ERROR;
    }
  }
  // Keep callLogConfig in the same scope as the restore below so TLS never
  // holds a pointer past its referent's lifetime.
  DOKAN_LOG_CONFIG callLogConfig = {0};
  if (status == DOKAN_SUCCESS) {
    callLogConfig = BuildInstanceLogConfig(&optionsSnapshot);
    (void)DokanSetThreadLogConfig(&callLogConfig);
    status = DokanCreateFileSystemScoped(&optionsSnapshot, &operationsSnapshot,
                                         &callLogConfig, DokanInstance);
  }
  (void)DokanSetThreadLogConfig(prevLogConfig);
  return status;
}

_Success_(return != FALSE) BOOL
    GetRawDeviceName(_In_opt_z_ LPCWSTR DeviceName,
                     _Out_writes_z_(DestinationBufferSizeInElements)
                         LPWSTR DestinationBuffer,
                     _In_ rsize_t DestinationBufferSizeInElements) {
  if (DestinationBuffer == NULL || DestinationBufferSizeInElements == 0u) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
  }
  DestinationBuffer[0] = L'\0';
  if (DeviceName == NULL || DeviceName[0] == L'\0') {
    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
  }
  if (FAILED(StringCchPrintfW(DestinationBuffer,
                              DestinationBufferSizeInElements, L"\\\\.%s",
                              DeviceName))) {
    DestinationBuffer[0] = L'\0';
    SetLastError(ERROR_FILENAME_EXCED_RANGE);
    return FALSE;
  }
  return TRUE;
}

VOID EventCompletion(PDOKAN_IO_EVENT IoEvent) {
  assert(IoEvent->EventResult);
  ReleaseDokanOpenInfo(IoEvent);
}

VOID CheckFileName(LPWSTR FileName) {
  size_t len = wcslen(FileName);
  // if the beginning of file name is "\\",
  // replace it with "\"
  if (len >= 2 && FileName[0] == L'\\' && FileName[1] == L'\\') {
    int i;
    for (i = 0; FileName[i + 1] != L'\0'; ++i) {
      FileName[i] = FileName[i + 1];
    }
    FileName[i] = L'\0';
  }

  // Remove "\" in front of Directory
  len = wcslen(FileName);
  if (len > 2 && FileName[len - 1] == L'\\')
    FileName[len - 1] = '\0';
}

// Matches the volume root L"\\" and its default directory index aliases
// (::$INDEX_ALLOCATION and :$I30:$INDEX_ALLOCATION, with or without a leading
// '\\' for defense-in-depth). Named $DATA streams on the root (e.g. L"\\:ads"
// or L":ads") return FALSE.
BOOL DokanIsVolumeRootPath(_In_opt_ LPCWSTR FileName) {
  if (FileName == NULL) {
    return FALSE;
  }
  if (wcscmp(FileName, L"\\") == 0) {
    return TRUE;
  }
  LPCWSTR stream = (FileName[0] == L'\\') ? (FileName + 1) : FileName;
  return CompareStringOrdinal(stream, -1, L"::$INDEX_ALLOCATION", -1,
                              /*bIgnoreCase=*/TRUE) == CSTR_EQUAL ||
         CompareStringOrdinal(stream, -1, L":$I30:$INDEX_ALLOCATION", -1,
                              /*bIgnoreCase=*/TRUE) == CSTR_EQUAL;
}

PDOKAN_SHARED_FILENAME
DokanAcquireEventFileNameOrFail(PDOKAN_IO_EVENT IoEvent) {
  PDOKAN_SHARED_FILENAME fileName =
      DokanOpenInfoAcquireFileName(IoEvent->DokanOpenInfo);
  if (fileName == NULL) {
    DokanCompleteDispatchError(IoEvent, STATUS_INVALID_PARAMETER);
  }
  return fileName;
}

VOID ReleaseDokanOpenInfo(PDOKAN_IO_EVENT IoEvent) {
  DokanReleaseOpenInfo(IoEvent);
}

// ask driver to release all pending IRP to prepare for Unmount.
BOOL SendReleaseIRP(LPCWSTR DeviceName) {
  ULONG returnedLength;
  WCHAR rawDeviceName[MAX_PATH];

  if (!GetRawDeviceName(DeviceName, rawDeviceName, ARRAYSIZE(rawDeviceName))) {
    return FALSE;
  }

  DbgPrintW(L"send release to %s\n", DeviceName);

  if (!SendToDevice(rawDeviceName, FSCTL_EVENT_RELEASE, NULL, 0, NULL, 0,
                    &returnedLength)) {
    const DWORD lastError = GetLastError();
    DbgPrintW(L"Failed to unmount device: %s\n", DeviceName);
    SetLastError(lastError);
    return FALSE;
  }

  return TRUE;
}

BOOL SendGlobalReleaseIRP(LPCWSTR MountPoint) {
  if (MountPoint == NULL) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
  }
  const size_t maxChars = (size_t)DOKAN_CORE_MAX_RAW_MOUNT_POINT_CHARS;
  const size_t length = wcsnlen(MountPoint, maxChars + 1u);
  if (length == 0u) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
  }
  if (length > maxChars) {
    SetLastError(ERROR_FILENAME_EXCED_RANGE);
    return FALSE;
  }
  const USHORT byteLength = (USHORT)(length * sizeof(WCHAR));
  const USHORT maxByteLength = (USHORT)((length + 1u) * sizeof(WCHAR));
  const ULONG bufferOffset =
      (ULONG)offsetof(DOKAN_UNICODE_STRING_INTERMEDIATE, Buffer);
  const ULONG inputLength = bufferOffset + (ULONG)maxByteLength;
  PDOKAN_UNICODE_STRING_INTERMEDIATE szMountPoint =
      (PDOKAN_UNICODE_STRING_INTERMEDIATE)calloc(1u, inputLength);
  if (szMountPoint == NULL) {
    SetLastError(ERROR_OUTOFMEMORY);
    return FALSE;
  }

  szMountPoint->MaximumLength = maxByteLength;
  szMountPoint->Length = byteLength;
  CopyMemory((PUCHAR)szMountPoint + bufferOffset, MountPoint, byteLength);

  DbgPrintW(L"Send global Release for %s\n", MountPoint);

  ULONG returnedLength = 0;
  if (!SendToDevice(DOKAN_GLOBAL_DEVICE_NAME, FSCTL_EVENT_RELEASE, szMountPoint,
                    inputLength, NULL, 0, &returnedLength)) {
    const DWORD lastError = GetLastError();
    DbgPrintW(L"Failed to unmount: %s\n", MountPoint);
    free(szMountPoint);
    SetLastError(lastError);
    return FALSE;
  }

  free(szMountPoint);
  return TRUE;
}

typedef ULONG(NTAPI *DOKAN_RTL_NTSTATUS_TO_DOS_ERROR_FN)(NTSTATUS Status);

static DWORD DokanNtStatusToDosError(NTSTATUS Status) {
  static INIT_ONCE initOnce = INIT_ONCE_STATIC_INIT;
  static FARPROC cachedConvert = NULL;

  FARPROC proc =
      ResolveNtdllProc(&initOnce, "RtlNtStatusToDosError", &cachedConvert);
  if (proc != NULL) {
    DOKAN_RTL_NTSTATUS_TO_DOS_ERROR_FN convertFn = NULL;
    memcpy(&convertFn, &proc, sizeof(convertFn));
    return (DWORD)convertFn(Status);
  }
  return ERROR_MR_MID_NOT_FOUND;
}

static int HandleDokanStartFailure(_In_ const DOKAN_INSTANCE *DokanInstance,
                                   _In_ const EVENT_DRIVER_INFO *DriverInfo,
                                   _In_ ULONG UserVersion,
                                   _Out_ DWORD *LastErrorOut,
                                   _Out_ BOOL *HasLastErrorOut) {
  *LastErrorOut = ERROR_SUCCESS;
  *HasLastErrorOut = FALSE;
  if (DriverInfo->DetailStatus != 0) {
    *LastErrorOut = DokanNtStatusToDosError(DriverInfo->DetailStatus);
    *HasLastErrorOut = TRUE;
  }
  if (DriverInfo->DriverVersion != UserVersion) {
    DokanDbgPrint(
        "Dokan Error: driver version mismatch, driver %lX, dll %lX "
        "(detail 0x%08lX)\n",
        DriverInfo->DriverVersion, UserVersion,
        (ULONG)DriverInfo->DetailStatus);
    return DOKAN_VERSION_ERROR;
  }
  const BOOL uncFailed =
      (DriverInfo->Flags & DOKAN_DRIVER_INFO_UNC_REGISTER_FAILED) != 0;
  if (uncFailed) {
    DokanDbgPrintW(
        L"Dokan Error: Driver failed to register UNC provider \"%s\" "
        L"(detail 0x%08lX).\n",
        DokanInstance->UNCName != NULL ? DokanInstance->UNCName : L"",
        (ULONG)DriverInfo->DetailStatus);
  }
  if (DriverInfo->Flags & DOKAN_DRIVER_INFO_NO_MOUNT_POINT_ASSIGNED) {
    if (DriverInfo->Flags & DOKAN_DRIVER_INFO_SET_REPARSE_POINT_FAILED) {
      DokanDbgPrintW(
          L"Dokan Error: Driver failed to set reparse point on mount point "
          L"\"%s\" (detail 0x%08lX; ensure it is an existing writable empty "
          L"directory on an NTFS volume without an existing reparse point; "
          L"remove stale junctions with rmdir or fsutil reparsepoint "
          L"delete).\n",
          DokanInstance->MountPoint, (ULONG)DriverInfo->DetailStatus);
    } else {
      DokanDbgPrintW(
          L"Dokan Error: Driver failed to assign mount point \"%s\" "
          L"(detail 0x%08lX).\n",
          DokanInstance->MountPoint, (ULONG)DriverInfo->DetailStatus);
    }
    return DOKAN_MOUNT_ERROR;
  }
  if (!uncFailed) {
    DokanDbgPrint(
        "Dokan Error: driver start error (flags 0x%lX, detail 0x%08lX)\n",
        DriverInfo->Flags, (ULONG)DriverInfo->DetailStatus);
  }
  return DOKAN_START_ERROR;
}

static int ApplyDokanStartResponse(_Inout_ PDOKAN_INSTANCE DokanInstance,
                                   _In_ const EVENT_DRIVER_INFO *DriverInfo,
                                   _In_ ULONG ReturnedLength,
                                   _In_ ULONG UserVersion,
                                   _In_ BOOL UpdateDriveLetter,
                                   _Out_ DWORD *LastErrorOut,
                                   _Out_ BOOL *HasLastErrorOut) {
  *LastErrorOut = ERROR_SUCCESS;
  *HasLastErrorOut = FALSE;

  if (ReturnedLength < DOKAN_EVENT_DRIVER_INFO_V3_0_SIZE ||
      ReturnedLength > sizeof(EVENT_DRIVER_INFO) ||
      DriverInfo->StructSize < DOKAN_EVENT_DRIVER_INFO_V3_0_SIZE ||
      DriverInfo->StructSize > ReturnedLength) {
    DokanDbgPrint(
        "Dokan Error: invalid EVENT_DRIVER_INFO size (returned %lu, "
        "StructSize %lu)\n",
        ReturnedLength, DriverInfo->StructSize);
    *LastErrorOut = ERROR_INVALID_DATA;
    *HasLastErrorOut = TRUE;
    return DOKAN_START_ERROR;
  }
  if (DriverInfo->Status == DOKAN_START_FAILED) {
    return HandleDokanStartFailure(DokanInstance, DriverInfo, UserVersion,
                                   LastErrorOut, HasLastErrorOut);
  }
  if (DriverInfo->DriverVersion != UserVersion) {
    DokanDbgPrint("Dokan Error: driver version mismatch, driver %lX, dll %lX\n",
                  DriverInfo->DriverVersion, UserVersion);
    *LastErrorOut = ERROR_REVISION_MISMATCH;
    *HasLastErrorOut = TRUE;
    return DOKAN_VERSION_ERROR;
  }
  if (DriverInfo->Status != DOKAN_MOUNTED) {
    DokanDbgPrint("Dokan Error: driver didn't mount (status %lu)\n",
                  DriverInfo->Status);
    *LastErrorOut = ERROR_INVALID_DATA;
    *HasLastErrorOut = TRUE;
    return DOKAN_START_ERROR;
  }
  const size_t maxDevChars = sizeof(DriverInfo->DeviceName) / sizeof(WCHAR);
  const size_t devLen = wcsnlen(DriverInfo->DeviceName, maxDevChars);
  if (devLen == 0 || devLen >= maxDevChars) {
    DokanDbgPrint(
        "Dokan Error: empty or unterminated DeviceName in EVENT_DRIVER_INFO\n");
    *LastErrorOut = ERROR_INVALID_DATA;
    *HasLastErrorOut = TRUE;
    return DOKAN_START_ERROR;
  }
  PWSTR deviceNameCopy = DuplicateWideString(DriverInfo->DeviceName, devLen);
  if (deviceNameCopy == NULL) {
    DokanDbgPrint("Dokan Error: failed to allocate DeviceName\n");
    // Release the already-mounted kernel volume (no keepalive handle yet).
    // DriverInfo->DeviceName is verified NUL-terminated above.
    SendReleaseIRP(DriverInfo->DeviceName);
    *LastErrorOut = ERROR_OUTOFMEMORY;
    *HasLastErrorOut = TRUE;
    return DOKAN_RESOURCE_ERROR;
  }
  free(DokanInstance->DeviceName);
  DokanInstance->DeviceName = deviceNameCopy;
  DokanInstance->MountId = DriverInfo->MountId;
  DokanInstance->DeviceNumber = DriverInfo->DeviceNumber;
  DokanInstance->ActiveFeatures = DriverInfo->ActiveFeatures;
  if (UpdateDriveLetter) {
    if (!IsValidDriveLetter(DriverInfo->ActualDriveLetter)) {
      DokanDbgPrint(
          "Dokan Error: invalid ActualDriveLetter (0x%04X) in "
          "EVENT_DRIVER_INFO\n",
          (unsigned int)DriverInfo->ActualDriveLetter);
      // Release the already-mounted kernel volume (no keepalive handle yet).
      SendReleaseIRP(DokanInstance->DeviceName);
      *LastErrorOut = ERROR_INVALID_DATA;
      *HasLastErrorOut = TRUE;
      return DOKAN_START_ERROR;
    }
    DokanInstance->MountPoint[0] = DriverInfo->ActualDriveLetter;
  }
  return DOKAN_SUCCESS;
}

int DokanStart(_In_ PDOKAN_INSTANCE DokanInstance) {
  PEVENT_START eventStart;
  PEVENT_DRIVER_INFO driverInfo;
  ULONG returnedLength = 0;
  BOOL mountManager = FALSE;
  if (DokanInstance->MountPoint == NULL) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return DOKAN_MOUNT_POINT_ERROR;
  }
  BOOL driverLetter = IsMountPointDriveLetter(DokanInstance->MountPoint);
  int status = DOKAN_SUCCESS;

  const ULONG64 stdRequired = DokanInstance->DokanOptions->RequiredFeatures &
                              ~DOKAN_FEATURE_PRIVATE_MASK;
  if ((stdRequired & ~DOKAN_DLL_SUPPORTED_STANDARD_FEATURES) != 0ULL) {
    DokanDbgPrint(
        "Dokan Error: RequiredFeatures 0x%llx requests a standard feature "
        "unsupported by this Dokan library.\n",
        (unsigned long long)stdRequired);
    SetLastError(ERROR_NOT_SUPPORTED);
    return DOKAN_START_ERROR;
  }

  driverInfo = malloc(sizeof(EVENT_DRIVER_INFO));
  if (!driverInfo) {
    DbgPrint("Failed to allocate event driver info\n");
    return DOKAN_ERROR;
  }

  ULONG sdBytes = DokanInstance->DokanOptions->VolumeSecurityDescriptorLength;
  const VOID *sdPtr = DokanInstance->DokanOptions->VolumeSecurityDescriptor;
  const BOOL sdMismatch = (sdBytes == 0u) != (sdPtr == NULL);
  if (sdMismatch || sdBytes > VOLUME_SECURITY_DESCRIPTOR_MAX_SIZE) {
    DokanDbgPrint(
        "Dokan Error: Invalid volume security descriptor length "
        "provided %lu\n",
        sdBytes);
    free(driverInfo);
    SetLastError(sdMismatch ? ERROR_INVALID_PARAMETER
                            : ERROR_INVALID_SECURITY_DESCR);
    return DOKAN_INVALID_PARAMETER_ERROR;
  }

  const size_t mpChars = wcslen(DokanInstance->MountPoint);
  const size_t uncChars =
      (DokanInstance->UNCName != NULL) ? wcslen(DokanInstance->UNCName) : 0u;
  if (mpChars > (size_t)DOKAN_CORE_MAX_RAW_MOUNT_POINT_CHARS ||
      uncChars > (size_t)DOKAN_CORE_MAX_NUL_TERM_UTF16_CHARS) {
    free(driverInfo);
    SetLastError(ERROR_FILENAME_EXCED_RANGE);
    return DOKAN_MOUNT_POINT_ERROR;
  }
  const size_t mpBytes = mpChars * sizeof(WCHAR);
  const size_t uncBytes = uncChars * sizeof(WCHAR);
  size_t totalSize = sizeof(EVENT_START);
  size_t mpOffset = 0;
  size_t uncOffset = 0;
  size_t sdOffset = 0;
  if (mpBytes > 0) {
    mpOffset = totalSize;
    totalSize += mpBytes;
  }
  if (uncBytes > 0) {
    uncOffset = totalSize;
    totalSize += uncBytes;
  }
  if (sdBytes > 0) {
    totalSize = (totalSize + 7u) & ~(size_t)7u;
    sdOffset = totalSize;
    totalSize += sdBytes;
  }

  eventStart = (PEVENT_START)malloc(totalSize);
  if (!eventStart) {
    DbgPrint("Failed to allocate event start info\n");
    free(driverInfo);
    return DOKAN_ERROR;
  }

  ZeroMemory(eventStart, totalSize);
  ZeroMemory(driverInfo, sizeof(EVENT_DRIVER_INFO));

  eventStart->StructSize = sizeof(EVENT_START);
  eventStart->UserVersion = DOKAN_DRIVER_VERSION;
  eventStart->MinorVersion = DOKAN_DRIVER_MINOR_VERSION;
  const ULONG64 options = DokanInstance->DokanOptions->Options;
  if ((options & DOKAN_OPTION_NETWORK) != 0ULL) {
    eventStart->DeviceType = DOKAN_NETWORK_FILE_SYSTEM;
  }
  mountManager = (options & DOKAN_OPTION_MOUNT_MANAGER) != 0ULL;
  const BOOL driveLetterInUse =
      driverLetter && mountManager &&
      !CheckDriveLetterAvailability(DokanInstance->MountPoint[0]);
  eventStart->Flags = DokanBuildEventStartFlags(
      options, DokanInstance->AllowIpcBatching, driveLetterInUse);
  eventStart->RequestedFeatures =
      DokanInstance->DokanOptions->RequestedFeatures &
      (DOKAN_DLL_SUPPORTED_STANDARD_FEATURES | DOKAN_FEATURE_PRIVATE_MASK);
  eventStart->RequiredFeatures = DokanInstance->DokanOptions->RequiredFeatures;

  PUCHAR rawStart = (PUCHAR)eventStart;
  if (mpBytes > 0) {
    eventStart->MountPointOffset = (ULONG)mpOffset;
    eventStart->MountPointLength = (ULONG)mpBytes;
    memcpy(rawStart + mpOffset, DokanInstance->MountPoint, mpBytes);
  }
  if (uncBytes > 0) {
    eventStart->UNCNameOffset = (ULONG)uncOffset;
    eventStart->UNCNameLength = (ULONG)uncBytes;
    memcpy(rawStart + uncOffset, DokanInstance->UNCName, uncBytes);
  }
  if (sdBytes > 0) {
    eventStart->VolumeSecurityDescriptorOffset = (ULONG)sdOffset;
    eventStart->VolumeSecurityDescriptorLength = sdBytes;
    memcpy(rawStart + sdOffset, sdPtr, sdBytes);
  }

  eventStart->IrpTimeout = DokanInstance->DokanOptions->Timeout;
  eventStart->FcbGarbageCollectionIntervalMs = 2000;
  eventStart->SectorSize = DokanInstance->DokanOptions->SectorSize;
  eventStart->AllocationUnitSize =
      DokanInstance->DokanOptions->AllocationUnitSize;

  DWORD lastError = ERROR_SUCCESS;
  BOOL hasLastError = FALSE;
  if (!SendToDevice(DOKAN_GLOBAL_DEVICE_NAME, FSCTL_EVENT_START, eventStart,
                    (ULONG)totalSize, driverInfo, sizeof(EVENT_DRIVER_INFO),
                    &returnedLength)) {
    lastError = GetLastError();
    hasLastError = TRUE;
    DokanDbgPrint("Dokan Error: FSCTL_EVENT_START failed (error %lu)\n",
                  lastError);
    status = DOKAN_START_ERROR;
  } else {
    status = ApplyDokanStartResponse(
        DokanInstance, driverInfo, returnedLength, eventStart->UserVersion,
        driverLetter && mountManager, &lastError, &hasLastError);
  }

  free(driverInfo);
  free(eventStart);
  if (hasLastError) {
    SetLastError(lastError);
  }
  return status;
}

BOOL DOKANAPI DokanSetDebugMode(ULONG Mode) {
  ULONG returnedLength;
  return SendToDevice(DOKAN_GLOBAL_DEVICE_NAME, FSCTL_SET_DEBUG_MODE, &Mode,
                      sizeof(ULONG), NULL, 0, &returnedLength);
}

BOOL DokanMountPointsCleanUp(VOID) {
  ULONG returnedLength;
  return SendToDevice(DOKAN_GLOBAL_DEVICE_NAME, FSCTL_MOUNTPOINT_CLEANUP, NULL,
                      0, NULL, 0, &returnedLength);
}

BOOL SendToDevice(LPCWSTR DeviceName, DWORD IoControlCode, PVOID InputBuffer,
                  ULONG InputLength, PVOID OutputBuffer, ULONG OutputLength,
                  PULONG ReturnedLength) {
  HANDLE device;
  BOOL status;

  device = CreateFile(DeviceName,                         // lpFileName
                      0,                                  // dwDesiredAccess
                      FILE_SHARE_READ | FILE_SHARE_WRITE, // dwShareMode
                      NULL,          // lpSecurityAttributes
                      OPEN_EXISTING, // dwCreationDistribution
                      0,             // dwFlagsAndAttributes
                      NULL           // hTemplateFile
  );

  if (device == INVALID_HANDLE_VALUE) {
    DWORD dwErrorCode = GetLastError();
    DbgPrintW(L"Dokan Error: Failed to open %ws with code %lu\n", DeviceName,
              dwErrorCode);
    SetLastError(dwErrorCode);
    return FALSE;
  }

  status = DeviceIoControl(device,         // Handle to device
                           IoControlCode,  // IO Control code
                           InputBuffer,    // Input Buffer to driver.
                           InputLength,    // Length of input buffer in bytes.
                           OutputBuffer,   // Output Buffer from driver.
                           OutputLength,   // Length of output buffer in bytes.
                           ReturnedLength, // Bytes placed in buffer.
                           NULL            // synchronous call
  );
  DWORD lastError = status ? ERROR_SUCCESS : GetLastError();

  CloseHandle(device);

  if (!status) {
    DbgPrint("DokanError: Ioctl 0x%x failed with code %lu on Device %ws\n",
             IoControlCode, lastError, DeviceName);
    SetLastError(lastError);
    return FALSE;
  }

  return TRUE;
}

PCDOKAN_MOUNT_POINT_INFO DOKANAPI DokanGetMountPointList(_In_ BOOL uncOnly,
                                                         _Out_ PULONG nbRead) {
  ULONG returnedLength = 0u;
  PUCHAR raw = NULL;
  ULONG bufferLength = 16u * 1024u;
  BOOL success = FALSE;

  if (nbRead == NULL) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return NULL;
  }
  *nbRead = 0u;

  do {
    free(raw);
    raw = (PUCHAR)calloc(1u, bufferLength);
    if (raw == NULL) {
      SetLastError(ERROR_OUTOFMEMORY);
      return NULL;
    }

    success =
        SendToDevice(DOKAN_GLOBAL_DEVICE_NAME, FSCTL_EVENT_MOUNTPOINT_LIST,
                     NULL, 0, raw, bufferLength, &returnedLength);

    if (!success) {
      const DWORD lastError = GetLastError();
      if (lastError != ERROR_MORE_DATA || bufferLength > ULONG_MAX / 2u) {
        free(raw);
        SetLastError(lastError);
        return NULL;
      }
      bufferLength *= 2u;
    }
  } while (!success);

  if (returnedLength > bufferLength) {
    free(raw);
    SetLastError(ERROR_INVALID_DATA);
    return NULL;
  }

  PCDOKAN_MOUNT_POINT_INFO result =
      DokanDecodeMountPointList(raw, returnedLength, uncOnly, nbRead);
  const DWORD decodeError = (result == NULL) ? GetLastError() : ERROR_SUCCESS;
  free(raw);
  if (result == NULL) {
    SetLastError(decodeError);
  }
  return result;
}

VOID DOKANAPI
DokanReleaseMountPointList(_In_opt_ const DOKAN_MOUNT_POINT_INFO *list) {
  free((void *)list);
}

BOOL WINAPI DllMain(HINSTANCE Instance, DWORD Reason, LPVOID Reserved) {
  UNREFERENCED_PARAMETER(Reserved);
  UNREFERENCED_PARAMETER(Instance);

  switch (Reason) {
  case DLL_PROCESS_ATTACH: {

  } break;
  case DLL_PROCESS_DETACH: {

  } break;
  default:
    break;
  }
  return TRUE;
}

VOID DOKANAPI DokanMapKernelToUserCreateFileFlags(
    ACCESS_MASK DesiredAccess, ULONG FileAttributes, ULONG CreateOptions,
    ULONG CreateDisposition, ACCESS_MASK *outDesiredAccess,
    DWORD *outFileAttributesAndFlags, DWORD *outCreationDisposition) {
  BOOL genericRead = FALSE, genericWrite = FALSE, genericExecute = FALSE,
       genericAll = FALSE;

  if (outFileAttributesAndFlags) {

    *outFileAttributesAndFlags = FileAttributes;

    DokanMapKernelBit(*outFileAttributesAndFlags, CreateOptions,
                      FILE_FLAG_WRITE_THROUGH, FILE_WRITE_THROUGH);
    DokanMapKernelBit(*outFileAttributesAndFlags, CreateOptions,
                      FILE_FLAG_SEQUENTIAL_SCAN, FILE_SEQUENTIAL_ONLY);
    DokanMapKernelBit(*outFileAttributesAndFlags, CreateOptions,
                      FILE_FLAG_RANDOM_ACCESS, FILE_RANDOM_ACCESS);
    DokanMapKernelBit(*outFileAttributesAndFlags, CreateOptions,
                      FILE_FLAG_NO_BUFFERING, FILE_NO_INTERMEDIATE_BUFFERING);
    DokanMapKernelBit(*outFileAttributesAndFlags, CreateOptions,
                      FILE_FLAG_OPEN_REPARSE_POINT, FILE_OPEN_REPARSE_POINT);
    DokanMapKernelBit(*outFileAttributesAndFlags, CreateOptions,
                      FILE_FLAG_DELETE_ON_CLOSE, FILE_DELETE_ON_CLOSE);
    DokanMapKernelBit(*outFileAttributesAndFlags, CreateOptions,
                      FILE_FLAG_BACKUP_SEMANTICS, FILE_OPEN_FOR_BACKUP_INTENT);
    DokanMapKernelBit(*outFileAttributesAndFlags, CreateOptions,
                      FILE_FLAG_OPEN_NO_RECALL, FILE_OPEN_NO_RECALL);

#if (_WIN32_WINNT >= _WIN32_WINNT_WIN8)
    DokanMapKernelBit(*outFileAttributesAndFlags, CreateOptions,
                      FILE_FLAG_SESSION_AWARE, FILE_SESSION_AWARE);
#endif
  }

  if (outCreationDisposition) {

    switch (CreateDisposition) {
    case FILE_CREATE:
      *outCreationDisposition = CREATE_NEW;
      break;
    case FILE_OPEN:
      *outCreationDisposition = OPEN_EXISTING;
      break;
    case FILE_OPEN_IF:
      *outCreationDisposition = OPEN_ALWAYS;
      break;
    case FILE_OVERWRITE:
      *outCreationDisposition = TRUNCATE_EXISTING;
      break;
    case FILE_SUPERSEDE:
    // Win32 CreateFile has no supersede disposition; this lossy mapping is
    // documented on DokanMapKernelToUserCreateFileFlags in dokan.h.
    case FILE_OVERWRITE_IF:
      *outCreationDisposition = CREATE_ALWAYS;
      break;
    default:
      *outCreationDisposition = 0;
      break;
    }
  }

  if (outDesiredAccess) {

    *outDesiredAccess = DesiredAccess;

    if ((*outDesiredAccess & FILE_GENERIC_READ) == FILE_GENERIC_READ) {
      *outDesiredAccess |= GENERIC_READ;
      genericRead = TRUE;
    }
    if ((*outDesiredAccess & FILE_GENERIC_WRITE) == FILE_GENERIC_WRITE) {
      *outDesiredAccess |= GENERIC_WRITE;
      genericWrite = TRUE;
    }
    if ((*outDesiredAccess & FILE_GENERIC_EXECUTE) == FILE_GENERIC_EXECUTE) {
      *outDesiredAccess |= GENERIC_EXECUTE;
      genericExecute = TRUE;
    }
    if ((*outDesiredAccess & FILE_ALL_ACCESS) == FILE_ALL_ACCESS) {
      *outDesiredAccess |= GENERIC_ALL;
      genericAll = TRUE;
    }

    if (genericRead)
      *outDesiredAccess &= ~FILE_GENERIC_READ;
    if (genericWrite)
      *outDesiredAccess &= ~FILE_GENERIC_WRITE;
    if (genericExecute)
      *outDesiredAccess &= ~FILE_GENERIC_EXECUTE;
    if (genericAll)
      *outDesiredAccess &= ~FILE_ALL_ACCESS;
  }
}

static BOOL ValidateAndCopyInitOptions(
    _In_opt_ const DOKAN_INIT_OPTIONS *Options,
    _Out_ PDOKAN_INIT_OPTIONS Snapshot) {
  ZeroMemory(Snapshot, sizeof(*Snapshot));
  Snapshot->StructSize = (ULONG)sizeof(*Snapshot);
  if (Options == NULL) {
    return TRUE;
  }
  const ULONG structSize = Options->StructSize;
  if (structSize < DOKAN_INIT_OPTIONS_V3_0_SIZE ||
      (structSize % (ULONG)sizeof(PVOID)) != 0u) {
    return FALSE;
  }
  // Copy the 3.0 prefix once before checking Flags so caller fields are not
  // re-read after validation (C_ASSERT above pins sizeof == V3_0_SIZE).
  memcpy(Snapshot, Options, DOKAN_INIT_OPTIONS_V3_0_SIZE);
  if ((Snapshot->Flags & ~DOKAN_INIT_FLAG_VALID_MASK) != 0u) {
    return FALSE;
  }
  if (!IsZeroByteRange((const UCHAR *)Options, sizeof(DOKAN_INIT_OPTIONS),
                       (size_t)structSize)) {
    return FALSE;
  }
  Snapshot->StructSize = (ULONG)sizeof(*Snapshot);
  return TRUE;
}

int DOKANAPI DokanInit(_In_opt_ const DOKAN_INIT_OPTIONS *Options) {
  // Ensure 64-byte Buffer alignment matches AllocAlignedEventResult.
  assert(FIELD_OFFSET(EVENT_INFORMATION, Buffer) == 128);

  DOKAN_INIT_OPTIONS snapshot;
  if (!ValidateAndCopyInitOptions(Options, &snapshot)) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return DOKAN_INVALID_PARAMETER_ERROR;
  }

  AcquireSRWLockExclusive(&g_LifecycleLock);
  const LONG currentRefCount =
      InterlockedCompareExchange(&g_DokanInitialized, 0, 0);
  if (currentRefCount == LONG_MAX) {
    ReleaseSRWLockExclusive(&g_LifecycleLock);
    SetLastError(ERROR_ARITHMETIC_OVERFLOW);
    return DOKAN_RESOURCE_ERROR;
  }
  if (currentRefCount > 0) {
    (void)InterlockedExchange(&g_DokanInitialized, currentRefCount + 1);
    ReleaseSRWLockExclusive(&g_LifecycleLock);
    return DOKAN_SUCCESS;
  }

  if (!InitializeCriticalSectionAndSpinCount(&g_InstanceCriticalSection,
                                             0x80000400)) {
    DWORD lastError = GetLastError();
    ReleaseSRWLockExclusive(&g_LifecycleLock);
    SetLastError(lastError != ERROR_SUCCESS ? lastError : ERROR_OUTOFMEMORY);
    return DOKAN_RESOURCE_ERROR;
  }

  InitializeListHead(&g_InstanceList);
  if (InitializePool() != DOKAN_SUCCESS) {
    DWORD lastError = GetLastError();
    DeleteCriticalSection(&g_InstanceCriticalSection);
    ReleaseSRWLockExclusive(&g_LifecycleLock);
    SetLastError(lastError != ERROR_SUCCESS ? lastError : ERROR_OUTOFMEMORY);
    return DOKAN_RESOURCE_ERROR;
  }

  // Publish the caller's log sink only after resource setup succeeds so a
  // failed DokanInit leaves process-default logging untouched.
  DokanSetProcessLogSink((snapshot.Flags & DOKAN_INIT_FLAG_DEBUG) != 0u,
                         (snapshot.Flags & DOKAN_INIT_FLAG_STDERR) != 0u,
                         snapshot.LogCallback, snapshot.LogContext);
  (void)InterlockedExchange(&g_DokanInitialized, 1);
  ReleaseSRWLockExclusive(&g_LifecycleLock);
  return DOKAN_SUCCESS;
}

int DOKANAPI DokanShutdown(VOID) {
  AcquireSRWLockExclusive(&g_LifecycleLock);
  const LONG currentRefCount =
      InterlockedCompareExchange(&g_DokanInitialized, 0, 0);
  if (currentRefCount <= 0) {
    ReleaseSRWLockExclusive(&g_LifecycleLock);
    SetLastError(ERROR_NOT_READY);
    return DOKAN_NOT_INITIALIZED_ERROR;
  }
  if (currentRefCount > 1) {
    (void)InterlockedExchange(&g_DokanInitialized, currentRefCount - 1);
    ReleaseSRWLockExclusive(&g_LifecycleLock);
    return DOKAN_SUCCESS;
  }

  (void)InterlockedExchange(&g_DokanInitialized, 0);
  EnterCriticalSection(&g_InstanceCriticalSection);
  while (!IsListEmpty(&g_InstanceList)) {
    PLIST_ENTRY entry = RemoveHeadList(&g_InstanceList);
    // Detach the link before DokanCloseHandle -> DeleteDokanInstance runs
    // RemoveEntryList on it.
    InitializeListHead(entry);
    PDOKAN_INSTANCE dokanInstance =
        CONTAINING_RECORD(entry, DOKAN_INSTANCE, ListEntry);
    DokanCloseHandle((DOKAN_HANDLE)dokanInstance);
  }
  CleanupPool();
  LeaveCriticalSection(&g_InstanceCriticalSection);
  DeleteCriticalSection(&g_InstanceCriticalSection);

  // Stop new debug-level emissions first, then clear the sink under g_LogLock
  // exclusive so all in-flight LogCallback calls finish before returning.
  (void)InterlockedAnd(&g_LogFlags, (LONG)(~DOKAN_INIT_FLAG_DEBUG));
  DokanSetProcessLogSink(/*DebugMode=*/FALSE, /*UseStdErr=*/FALSE, NULL, NULL);
  ReleaseSRWLockExclusive(&g_LifecycleLock);
  return DOKAN_SUCCESS;
}

// Matches Prefix (without trailing backslashes) case-insensitively using
// Windows ordinal rules at a path boundary. Returns static L"\\" on an exact
// match, or a slice into FilePath starting at the last leading backslash
// (collapsing redundant leading '\\').
static LPCWSTR StripNormalizedPrefix(LPCWSTR FilePath, size_t FilePathLen,
                                     LPCWSTR Prefix, size_t PrefixLen) {
  if (PrefixLen == 0 || PrefixLen > (size_t)INT_MAX ||
      FilePathLen < PrefixLen) {
    return NULL;
  }
  if (CompareStringOrdinal(FilePath, (int)PrefixLen, Prefix, (int)PrefixLen,
                           /*bIgnoreCase=*/TRUE) != CSTR_EQUAL) {
    return NULL;
  }
  if (FilePath[PrefixLen] == L'\0') {
    return L"\\";
  }
  if (FilePath[PrefixLen] == L'\\') {
    LPCWSTR relativePath = FilePath + PrefixLen;
    while (relativePath[0] == L'\\' && relativePath[1] == L'\\') {
      ++relativePath;
    }
    return relativePath;
  }
  return NULL;
}

static size_t TrimTrailingBackslashes(LPCWSTR Path, size_t Length) {
  while (Length > 0u && Path[Length - 1u] == L'\\') {
    --Length;
  }
  return Length;
}

static LPCWSTR MatchNotifyMountPoint(_In_opt_z_ LPCWSTR MountPoint,
                                     _In_z_ LPCWSTR FilePath,
                                     _In_ size_t FilePathLen,
                                     _In_ BOOL IsExtendedPath) {
  if (MountPoint == NULL || MountPoint[0] == L'\0') {
    return NULL;
  }
  LPCWSTR candidate = IsExtendedPath ? (FilePath + 4) : FilePath;
  size_t candidateLen = IsExtendedPath ? (FilePathLen - 4u) : FilePathLen;
  if (IsMountPointDriveLetter(MountPoint)) {
    WCHAR drivePrefix[3] = {MountPoint[0], L':', L'\0'};
    return StripNormalizedPrefix(candidate, candidateLen, drivePrefix, 2u);
  }
  size_t prefixLen = TrimTrailingBackslashes(MountPoint, wcslen(MountPoint));
  return StripNormalizedPrefix(candidate, candidateLen, MountPoint, prefixLen);
}

static LPCWSTR MatchNotifyUncName(_In_opt_z_ LPCWSTR UncName,
                                  _In_z_ LPCWSTR FilePath,
                                  _In_ size_t FilePathLen,
                                  _In_ BOOL IsExtendedUnc) {
  if (UncName == NULL || UncName[0] == L'\0') {
    return NULL;
  }
  // Normalize 0, 1, or 2 leading backslashes to the bare "server\share" body;
  // reject 3+ leading backslashes or an empty body so a malformed UNCName
  // cannot match arbitrary UNC paths.
  LPCWSTR body = UncName;
  if (body[0] == L'\\') {
    ++body;
    if (body[0] == L'\\') {
      ++body;
    }
  }
  if (body[0] == L'\\') {
    return NULL;
  }
  size_t bodyLen = TrimTrailingBackslashes(body, wcslen(body));
  if (bodyLen == 0u) {
    return NULL;
  }
  LPCWSTR candidate = NULL;
  size_t candidateLen = 0u;
  if (IsExtendedUnc) {
    candidate = FilePath + 8;
    candidateLen = FilePathLen - 8u;
  } else if (FilePathLen >= 2u && FilePath[0] == L'\\' &&
             FilePath[1] == L'\\') {
    candidate = FilePath + 2;
    candidateLen = FilePathLen - 2u;
  } else {
    return NULL;
  }
  return StripNormalizedPrefix(candidate, candidateLen, body, bodyLen);
}

// Resolves FilePath to a volume-relative path starting with L"\\". Handles
// drive-letter, NTFS directory mount, UNC, and Win32 extended-length
// ("\\?\" and "\\?\UNC\") paths without fixed-size path buffers. Checks
// MountPoint before UNCName so both drive-letter and UNC paths work on network
// mounts.
static LPCWSTR ResolveNotifyRelativePath(const DOKAN_INSTANCE *Instance,
                                         LPCWSTR FilePath) {
  size_t filePathLen = wcslen(FilePath);
  BOOL isExtendedUnc = filePathLen >= 8 &&
                       CompareStringOrdinal(FilePath, 8, L"\\\\?\\UNC\\", 8,
                                            /*bIgnoreCase=*/TRUE) == CSTR_EQUAL;
  BOOL isExtendedPath =
      !isExtendedUnc && filePathLen >= 4 &&
      CompareStringOrdinal(FilePath, 4, L"\\\\?\\", 4,
                           /*bIgnoreCase=*/FALSE) == CSTR_EQUAL;

  if (!isExtendedUnc) {
    LPCWSTR relativePath = MatchNotifyMountPoint(Instance->MountPoint, FilePath,
                                                 filePathLen, isExtendedPath);
    if (relativePath != NULL) {
      return relativePath;
    }
  }
  if (!isExtendedPath) {
    return MatchNotifyUncName(Instance->UNCName, FilePath, filePathLen,
                              isExtendedUnc);
  }
  return NULL;
}

static BOOL PrepareNotifyRelativePath(const DOKAN_INSTANCE *Instance,
                                      LPCWSTR FilePath,
                                      LPCWSTR *OutRelativePath,
                                      USHORT *OutByteLength) {
  if (FilePath == NULL || Instance == NULL || Instance->NotifyHandle == NULL ||
      Instance->NotifyHandle == INVALID_HANDLE_VALUE) {
    return FALSE;
  }
  LPCWSTR relativePath = ResolveNotifyRelativePath(Instance, FilePath);
  if (relativePath == NULL) {
    return FALSE;
  }
  size_t relativeLength = wcslen(relativePath);
  while (relativeLength > 1 && relativePath[relativeLength - 1] == L'\\') {
    --relativeLength;
  }
  if (relativeLength == 0 || relativeLength > (USHRT_MAX / sizeof(WCHAR))) {
    return FALSE;
  }
  *OutRelativePath = relativePath;
  *OutByteLength = (USHORT)(relativeLength * sizeof(WCHAR));
  return TRUE;
}

static BOOL SendNotifyRelativePath(const DOKAN_INSTANCE *Instance,
                                   LPCWSTR OriginalFilePath,
                                   LPCWSTR RelativePath, USHORT ByteLength,
                                   ULONG CompletionFilter, ULONG Action) {
  ULONG returnedLength = 0;
  ULONG inputLength =
      (ULONG)(sizeof(DOKAN_NOTIFY_PATH_INTERMEDIATE) + ByteLength);
  PDOKAN_NOTIFY_PATH_INTERMEDIATE pNotifyPath =
      (PDOKAN_NOTIFY_PATH_INTERMEDIATE)malloc(inputLength);
  if (pNotifyPath == NULL) {
    DbgPrint("Failed to allocate NotifyPath\n");
    return FALSE;
  }
  ZeroMemory(pNotifyPath, inputLength);
  pNotifyPath->CompletionFilter = CompletionFilter;
  pNotifyPath->Action = Action;
  pNotifyPath->Length = ByteLength;
  CopyMemory(pNotifyPath->Buffer, RelativePath, ByteLength);
  BOOL result =
      DeviceIoControl(Instance->NotifyHandle, FSCTL_NOTIFY_PATH, pNotifyPath,
                      inputLength, NULL, 0, &returnedLength, NULL);
  if (!result) {
    DbgPrint("Failed to send notify path command:%ws\n", OriginalFilePath);
  }
  free(pNotifyPath);
  return result ? TRUE : FALSE;
}

static BOOL DokanNotifyPath(_In_ DOKAN_HANDLE DokanInstance,
                            _In_ LPCWSTR FilePath, _In_ ULONG CompletionFilter,
                            _In_ ULONG Action) {
  DOKAN_INSTANCE *instance = (DOKAN_INSTANCE *)DokanInstance;
  LPCWSTR relativePath = NULL;
  USHORT byteLength = 0;
  if (!PrepareNotifyRelativePath(instance, FilePath, &relativePath,
                                 &byteLength)) {
    return FALSE;
  }
  const DOKAN_LOG_CONFIG *prevLogConfig =
      DokanSetThreadLogConfig(&instance->LogConfig);
  const BOOL ok = SendNotifyRelativePath(instance, FilePath, relativePath,
                                         byteLength, CompletionFilter, Action);
  (void)DokanSetThreadLogConfig(prevLogConfig);
  return ok;
}

BOOL DOKANAPI DokanNotifyCreate(_In_ DOKAN_HANDLE DokanInstance,
                                _In_ LPCWSTR FilePath, _In_ BOOL IsDirectory) {
  return DokanNotifyPath(DokanInstance, FilePath,
                         IsDirectory ? FILE_NOTIFY_CHANGE_DIR_NAME
                                     : FILE_NOTIFY_CHANGE_FILE_NAME,
                         FILE_ACTION_ADDED);
}

BOOL DOKANAPI DokanNotifyDelete(_In_ DOKAN_HANDLE DokanInstance,
                                _In_ LPCWSTR FilePath, _In_ BOOL IsDirectory) {
  return DokanNotifyPath(DokanInstance, FilePath,
                         IsDirectory ? FILE_NOTIFY_CHANGE_DIR_NAME
                                     : FILE_NOTIFY_CHANGE_FILE_NAME,
                         FILE_ACTION_REMOVED);
}

BOOL DOKANAPI DokanNotifyUpdate(_In_ DOKAN_HANDLE DokanInstance,
                                _In_ LPCWSTR FilePath) {
  return DokanNotifyPath(DokanInstance, FilePath, FILE_NOTIFY_CHANGE_ATTRIBUTES,
                         FILE_ACTION_MODIFIED);
}

BOOL DOKANAPI DokanNotifyXAttrUpdate(_In_ DOKAN_HANDLE DokanInstance,
                                     _In_ LPCWSTR FilePath) {
  return DokanNotifyPath(DokanInstance, FilePath, FILE_NOTIFY_CHANGE_EA,
                         FILE_ACTION_MODIFIED);
}

BOOL DOKANAPI DokanNotifyRename(_In_ DOKAN_HANDLE DokanInstance,
                                _In_ LPCWSTR OldPath, _In_ LPCWSTR NewPath,
                                _In_ BOOL IsDirectory,
                                _In_ BOOL IsInSameDirectory) {
  DOKAN_INSTANCE *instance = (DOKAN_INSTANCE *)DokanInstance;
  LPCWSTR oldRelativePath = NULL;
  LPCWSTR newRelativePath = NULL;
  USHORT oldByteLength = 0;
  USHORT newByteLength = 0;
  if (!PrepareNotifyRelativePath(instance, OldPath, &oldRelativePath,
                                 &oldByteLength) ||
      !PrepareNotifyRelativePath(instance, NewPath, &newRelativePath,
                                 &newByteLength)) {
    return FALSE;
  }
  ULONG completionFilter =
      IsDirectory ? FILE_NOTIFY_CHANGE_DIR_NAME : FILE_NOTIFY_CHANGE_FILE_NAME;
  const DOKAN_LOG_CONFIG *prevLogConfig =
      DokanSetThreadLogConfig(&instance->LogConfig);
  BOOL ok = SendNotifyRelativePath(
      instance, OldPath, oldRelativePath, oldByteLength, completionFilter,
      IsInSameDirectory ? FILE_ACTION_RENAMED_OLD_NAME : FILE_ACTION_REMOVED);
  if (ok) {
    ok = SendNotifyRelativePath(
        instance, NewPath, newRelativePath, newByteLength, completionFilter,
        IsInSameDirectory ? FILE_ACTION_RENAMED_NEW_NAME : FILE_ACTION_ADDED);
  }
  (void)DokanSetThreadLogConfig(prevLogConfig);
  return ok;
}
