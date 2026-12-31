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

C_ASSERT(sizeof(DOKAN_INIT_OPTIONS) == DOKAN_INIT_OPTIONS_V3_0_SIZE);
C_ASSERT(sizeof(DOKAN_INIT_OPTIONS) == 8u + 2u * sizeof(PVOID));
C_ASSERT(offsetof(DOKAN_INIT_OPTIONS, LogContext) + sizeof(PVOID) ==
         sizeof(DOKAN_INIT_OPTIONS));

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
// LONG updated with a single InterlockedExchange (preventing torn flag pairs
// across concurrent callers) and read with ReadNoFence so disabled DbgPrint
// sites stay a single fence-free load (inlined in Release builds via
// WholeProgramOptimization) and flag-only updates never block on an active
// LogCallback. g_LogLock is held shared across LogCallback invocations so the
// final DokanShutdown (acquiring it exclusive) waits for every in-flight
// callback, including detached DokanBroadcastCallback workers, before
// returning.
static SRWLOCK g_LifecycleLock = SRWLOCK_INIT;
static SRWLOCK g_LogLock = SRWLOCK_INIT;
static volatile LONG g_LogFlags = 0;
static DOKAN_LOG_CALLBACK g_LogCallback = NULL;
static PVOID g_LogContext = NULL;
static __declspec(thread) BOOL g_InLogCallback = FALSE;

// Dokan DLL critical section (initialized on 0 -> 1 DokanInit, deleted on
// 1 -> 0 DokanShutdown).
CRITICAL_SECTION g_InstanceCriticalSection;

// Global linked list of mounted Dokan instances
LIST_ENTRY g_InstanceList;

// Reference count guarded by g_LifecycleLock for all writes; read atomically in
// DokanCreateFileSystem so uninitialized callers fail without locking.
static volatile LONG g_DokanInitialized = 0;

BOOL DokanIsDebugLogEnabled(VOID) {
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

static VOID DokanLogWrite(_In_ ULONG Level, _In_opt_z_ LPCSTR MessageA,
                          _In_opt_z_ LPCWSTR MessageW) {
  if ((MessageA == NULL && MessageW == NULL) || g_InLogCallback) {
    return;
  }
  const DWORD savedError = GetLastError();
  BOOL handled = FALSE;
  AcquireSRWLockShared(&g_LogLock);
  const ULONG flags = (ULONG)ReadNoFence(&g_LogFlags);
  if (Level == DOKAN_LOG_LEVEL_DEBUG && (flags & DOKAN_INIT_FLAG_DEBUG) == 0u) {
    ReleaseSRWLockShared(&g_LogLock);
    SetLastError(savedError);
    return;
  }
  const BOOL useStdErr = (flags & DOKAN_INIT_FLAG_STDERR) != 0u;
  DOKAN_LOG_CALLBACK callback = g_LogCallback;
  PVOID context = g_LogContext;
  if (callback != NULL) {
    if (MessageW != NULL) {
      g_InLogCallback = TRUE;
      callback(Level, MessageW, context);
      g_InLogCallback = FALSE;
      handled = TRUE;
    } else {
      handled = InvokeLogCallbackFromAnsi(callback, context, Level, MessageA);
    }
  }
  ReleaseSRWLockShared(&g_LogLock);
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
  free(DokanInstance);
}

BOOL IsMountPointDriveLetter(LPCWSTR mountPoint) {
  size_t mountPointLength;
  if (!mountPoint || *mountPoint == 0 || mountPoint[0] == L'\\' ||
      mountPoint[0] == L'/') {
    return FALSE;
  }
  mountPointLength = wcslen(mountPoint);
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
    DokanDbgPrintW(L"Dokan Fatal: Closing IO processing for dokan instance %s "
                   L"with error code 0x%x and unmounting volume.\n",
                   DokanInstance->DeviceName, Result);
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

// Returns TRUE when ownership of IoEvent transfers to the submitted work item.
// Returns FALSE (leaving IoEvent owned by the caller) if shutdown has begun or
// CreateThreadpoolWork fails.
static BOOL QueueIoEvent(PDOKAN_IO_EVENT IoEvent, PTP_WORK_CALLBACK Callback) {
  PDOKAN_INSTANCE dokanInstance = IoEvent->DokanInstance;
  DOKAN_INSTANCE_THREADINFO *threadInfo = &dokanInstance->ThreadInfo;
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

  if (stopping) {
    return FALSE;
  }
  if (work == NULL) {
    DbgPrintW(L"Dokan Error: CreateThreadpoolWork() has returned error "
              L"code %u.\n",
              lastError);
    SendReleaseIRP(dokanInstance->DeviceName);
    OnDeviceIoCtlFailed(dokanInstance, lastError);
    return FALSE;
  }
  return TRUE;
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
          !QueueIoEvent(ioEvent, DispatchBatchIoCallback)) {
        DokanRetireRemainingBatch(ioBatch, ioEvent, eventContextBatchCount);
        return;
      }
    }
  }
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
  // make sure the driver is unmounted
  instance->FileSystemStopped = TRUE;
  DokanRemoveMountPoint(instance->MountPoint);
  DokanWaitForFileSystemClosed((DOKAN_HANDLE)instance, INFINITE);
  EnterCriticalSection(&g_InstanceCriticalSection);
  DeleteDokanInstance(instance);
  LeaveCriticalSection(&g_InstanceCriticalSection);
}

int DOKANAPI DokanMain(PDOKAN_OPTIONS DokanOptions,
                       PDOKAN_OPERATIONS DokanOperations) {
  DOKAN_HANDLE instance = NULL;
  int returnCode;
  returnCode = DokanCreateFileSystem(DokanOptions, DokanOperations, &instance);
  if (returnCode != DOKAN_SUCCESS) {
    return returnCode;
  }
  DokanWaitForFileSystemClosed(instance, INFINITE);
  DeleteDokanInstance((DOKAN_INSTANCE *)instance);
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

int DOKANAPI DokanCreateFileSystem(_In_ PDOKAN_OPTIONS DokanOptions,
                                   _In_ PDOKAN_OPERATIONS DokanOperations,
                                   _Out_ DOKAN_HANDLE *DokanInstance) {
  PDOKAN_INSTANCE dokanInstance;
  WCHAR rawDeviceName[MAX_PATH];

  if (DokanInstance) {
    *DokanInstance = NULL;
  }

  if (InterlockedCompareExchange(&g_DokanInitialized, 0, 0) <= 0) {
    SetLastError(ERROR_NOT_READY);
    return DOKAN_NOT_INITIALIZED_ERROR;
  }

  // Keep legacy DOKAN_OPTION_DEBUG/DOKAN_OPTION_STDERR updates on the
  // process-default sink until per-instance DOKAN_OPTIONS logging replaces
  // them; any LogCallback registered in DokanInit stays intact.
  const BOOL debugMode = (DokanOptions->Options & DOKAN_OPTION_DEBUG) != 0;
  const BOOL useStdErr = (DokanOptions->Options & DOKAN_OPTION_STDERR) != 0;
  DokanSetProcessLogFlags(debugMode, useStdErr);

  if (debugMode) {
    DbgPrintW(L"Dokan: debug mode on\n");
  }

  if (useStdErr) {
    DbgPrintW(L"Dokan: use stderr\n");
    DokanSetProcessLogFlags(/*DebugMode=*/TRUE, /*UseStdErr=*/TRUE);
  }

  int optionStatus = ValidateCreateFileSystemMountOptions(DokanOptions);
  if (optionStatus != DOKAN_SUCCESS) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return optionStatus;
  }

  if (DokanOptions->Version < DOKAN_MINIMUM_COMPATIBLE_VERSION) {
    DokanDbgPrintW(
        L"Dokan Error: Incompatible version (%d), minimum is (%d) \n",
        DokanOptions->Version, DOKAN_MINIMUM_COMPATIBLE_VERSION);
    return DOKAN_VERSION_ERROR;
  }

  if (DokanOptions->SingleThread) {
    DbgPrintW(L"Dokan Info: Single thread mode enabled.\n");
  }

  const ULONG callerSectorSize = DokanOptions->SectorSize;
  const ULONG callerAllocationUnitSize = DokanOptions->AllocationUnitSize;
  ULONG resolvedSectorSize = 0;
  ULONG resolvedAllocationUnitSize = 0;
  if (!CheckAllocationUnitSectorSize(DokanOptions, &resolvedSectorSize,
                                     &resolvedAllocationUnitSize)) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return DOKAN_ERROR;
  }
  dokanInstance = NewDokanInstance(
      (DokanOptions->Options & DOKAN_OPTION_CASE_SENSITIVE) != 0,
      (DokanOptions->Options & DOKAN_OPTION_ALT_STREAM) != 0);
  if (!dokanInstance) {
    return DOKAN_DRIVER_INSTALL_ERROR;
  }

  dokanInstance->DokanOptions = DokanOptions;
  dokanInstance->DokanOperations = DokanOperations;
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
  if (DokanOptions->MountPoint != NULL) {
    wcscpy_s(dokanInstance->MountPoint,
             sizeof(dokanInstance->MountPoint) / sizeof(WCHAR),
             DokanOptions->MountPoint);
    size_t mountPointLen = wcslen(dokanInstance->MountPoint);
    if (IsMountPointDriveLetter(dokanInstance->MountPoint)) {
      if (!IsValidDriveLetter(dokanInstance->MountPoint[0])) {
        DokanDbgPrintW(
            L"Dokan Error: Invalid drive letter mount point \"%s\" (must be "
            L"A-Z).\n",
            dokanInstance->MountPoint);
        DeleteDokanInstance(dokanInstance);
        SetLastError(ERROR_INVALID_PARAMETER);
        return DOKAN_MOUNT_POINT_ERROR;
      }
      // When mount manager is enabled we will try to release the busy letter if
      // we own it or get one assigned but otherwise we just fail here.
      if (!(DokanOptions->Options & DOKAN_OPTION_MOUNT_MANAGER) &&
          !CheckDriveLetterAvailability(dokanInstance->MountPoint[0])) {
        DokanDbgPrintW(
            L"Dokan Error: Drive letter \"%c:\" is already in use.\n",
            ToUpperAsciiDriveLetter(dokanInstance->MountPoint[0]));
        DeleteDokanInstance(dokanInstance);
        return DOKAN_MOUNT_ERROR;
      }
    } else if (mountPointLen > 0 && mountPointLen < 4) {
      // The kernel treats any non-empty MountPoint shorter than 4 chars as a
      // drive letter (sys/init.c), whereas no valid directory mount point is
      // shorter than "C:\a". Reject malformed short strings here so userland
      // and kernel never disagree on mount-point type.
      DokanDbgPrintW(
          L"Dokan Error: Invalid mount point \"%s\" (must be an A-Z drive "
          L"letter or a directory path).\n",
          dokanInstance->MountPoint);
      DeleteDokanInstance(dokanInstance);
      SetLastError(ERROR_INVALID_PARAMETER);
      return DOKAN_MOUNT_POINT_ERROR;
    }
  }

  if (DokanOptions->UNCName != NULL) {
    wcscpy_s(dokanInstance->UNCName, sizeof(dokanInstance->UNCName) / sizeof(WCHAR),
             DokanOptions->UNCName);
  }

  // Finalize pull-thread count and IPC batching setting before DokanStart so
  // the kernel receives the same DOKAN_EVENT_ALLOW_IPC_BATCHING setting that
  // userland uses when queueing pull callbacks, without mutating DokanOptions.
  DWORD mainPullThreadCount = ResolvePullThreadsAndIpcBatching(
      DokanOptions, &dokanInstance->AllowIpcBatching);
  DbgPrintW(L"Dokan: Using %lu main pull threads with ipc batching: %d\n",
            mainPullThreadCount, dokanInstance->AllowIpcBatching);

  int result = DokanStart(dokanInstance);
  if (result != DOKAN_SUCCESS) {
    DWORD lastError = GetLastError();
    DeleteDokanInstance(dokanInstance);
    SetLastError(lastError);
    return result;
  }

  GetRawDeviceName(dokanInstance->DeviceName, rawDeviceName, MAX_PATH);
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

  // Commit resolved geometry defaults only after DokanStart and opening the raw
  // device succeed, and before pull threads read FileInfo->DokanOptions.
  // Restore caller values after DeleteDokanInstance joins the thread pool on
  // any remaining failure path below.
  DokanOptions->SectorSize = resolvedSectorSize;
  DokanOptions->AllocationUnitSize = resolvedAllocationUnitSize;

  PTP_WORK_CALLBACK ioCallback = &DispatchDedicatedIoCallback;
  if (dokanInstance->AllowIpcBatching) {
    ioCallback = &DispatchBatchIoCallback;
  }
  for (DWORD x = 0; x < mainPullThreadCount; ++x) {
    PDOKAN_IO_EVENT ioEvent = PopIoEventBuffer();
    if (!ioEvent) {
      DokanDbgPrintW(L"Dokan Error: IoEvent allocation failed.");
      // Claim UnmountedCalled before releasing so woken pull threads skip
      // DokanNotifyUnmounted (including unowned DeleteVolumeMountPoint on
      // legacy directory mounts); DokanMount and Mounted have not run yet.
      // SendReleaseIRP also releases the DokanStart mount (no keepalive yet).
      (void)InterlockedAdd(&dokanInstance->UnmountedCalled, 1);
      SendReleaseIRP(dokanInstance->DeviceName);
      DeleteDokanInstance(dokanInstance);
      DokanOptions->SectorSize = callerSectorSize;
      DokanOptions->AllocationUnitSize = callerAllocationUnitSize;
      return DOKAN_MOUNT_ERROR;
    }
    ioEvent->DokanInstance = dokanInstance;
    if (!QueueIoEvent(ioEvent, ioCallback)) {
      PushIoEventBuffer(ioEvent);
      DeleteDokanInstance(dokanInstance);
      DokanOptions->SectorSize = callerSectorSize;
      DokanOptions->AllocationUnitSize = callerAllocationUnitSize;
      return DOKAN_MOUNT_ERROR;
    }
  }

  if (!DokanMount(dokanInstance, DokanOptions)) {
    SendReleaseIRP(dokanInstance->DeviceName);
    DokanDbgPrintW(L"Dokan Error: Failed to mount volume at \"%s\".\n",
                   dokanInstance->MountPoint);
    DeleteDokanInstance(dokanInstance);
    DokanOptions->SectorSize = callerSectorSize;
    DokanOptions->AllocationUnitSize = callerAllocationUnitSize;
    return DOKAN_MOUNT_ERROR;
  }

  dokanInstance->KeepaliveHandle =
      CreateFile(rawDeviceName,                       // lpFileName
                 0,                                   // dwDesiredAccess
                 FILE_SHARE_READ | FILE_SHARE_WRITE,  // dwShareMode
                 NULL,                                // lpSecurityAttributes
                 OPEN_EXISTING,                       // dwCreationDistribution
                 0,                                   // dwFlagsAndAttributes
                 NULL                                 // hTemplateFile
      );
  if (dokanInstance->KeepaliveHandle == INVALID_HANDLE_VALUE) {
    // We don't consider this a fatal error because the keepalive handle is only
    // needed for abnormal termination cases anyway.
    DbgPrintW(L"Failed to open keepalive handle: %s error %d\n", rawDeviceName,
              GetLastError());
  } else {
    DWORD keepalive_bytes_returned = 0;
    if (!DeviceIoControl(dokanInstance->KeepaliveHandle,
                         FSCTL_ACTIVATE_KEEPALIVE, NULL, 0, NULL, 0,
                         &keepalive_bytes_returned, NULL)) {
      DbgPrintW(L"Failed to activate keepalive handle.\n");
    }
  }

  dokanInstance->NotifyHandle =
      CreateFile(rawDeviceName,                       // lpFileName
                 0,                                   // dwDesiredAccess
                 FILE_SHARE_READ | FILE_SHARE_WRITE,  // dwShareMode
                 NULL,                                // lpSecurityAttributes
                 OPEN_EXISTING,                       // dwCreationDistribution
                 0,                                   // dwFlagsAndAttributes
                 NULL                                 // hTemplateFile
      );
  if (dokanInstance->NotifyHandle == INVALID_HANDLE_VALUE) {
    DbgPrintW(L"Failed to open notify handle: %s error %d\n", rawDeviceName,
              GetLastError());
  }

  // Here we should have been mounter by mountmanager thanks to
  // IOCTL_MOUNTDEV_QUERY_SUGGESTED_LINK_NAME
  DbgPrintW(L"Dokan Information: mounted: %s -> %s\n", dokanInstance->MountPoint,
            dokanInstance->DeviceName);

  // Arm Vcb->HasEventWait synchronously before invoking Mounted so immediate
  // file opens enter normal event dispatch instead of racing pull-thread start.
  if (!ArmEventDispatch(dokanInstance)) {
    DokanDbgPrintW(
        L"Dokan Error: Failed to arm event dispatch for \"%s\" (error %lu).\n",
        dokanInstance->MountPoint, GetLastError());
    SendReleaseIRP(dokanInstance->DeviceName);
    DeleteDokanInstance(dokanInstance);
    DokanOptions->SectorSize = callerSectorSize;
    DokanOptions->AllocationUnitSize = callerAllocationUnitSize;
    return DOKAN_MOUNT_ERROR;
  }

  if (DokanOperations->Mounted) {
    DOKAN_FILE_INFO fileInfo;
    RtlZeroMemory(&fileInfo, sizeof(DOKAN_FILE_INFO));
    fileInfo.DokanOptions = DokanOptions;
    // Ignore return value
    DokanOperations->Mounted(dokanInstance->MountPoint, &fileInfo);
  }

  if (DokanInstance) {
    *DokanInstance = (DOKAN_HANDLE)dokanInstance;
  }
  return DOKAN_SUCCESS;
}

VOID GetRawDeviceName(LPCWSTR DeviceName, LPWSTR DestinationBuffer,
                      rsize_t DestinationBufferSizeInElements) {
  if (DeviceName && DestinationBuffer && DestinationBufferSizeInElements > 0) {
    wcscpy_s(DestinationBuffer, DestinationBufferSizeInElements, L"\\\\.");
    wcscat_s(DestinationBuffer, DestinationBufferSizeInElements, DeviceName);
  }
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

  DbgPrintW(L"send release to %s\n", DeviceName);

  GetRawDeviceName(DeviceName, rawDeviceName, MAX_PATH);
  if (!SendToDevice(rawDeviceName, FSCTL_EVENT_RELEASE, NULL, 0, NULL, 0,
                    &returnedLength)) {

    DbgPrintW(L"Failed to unmount device: %s\n", DeviceName);
    return FALSE;
  }

  return TRUE;
}

BOOL SendGlobalReleaseIRP(LPCWSTR MountPoint) {
  if (MountPoint == NULL) {
    return FALSE;
  }
  size_t length = wcslen(MountPoint);
  if (length == 0 || length > MAX_PATH) {
    return FALSE;
  }
  ULONG returnedLength = 0;
  ULONG inputLength =
      sizeof(DOKAN_UNICODE_STRING_INTERMEDIATE) + (MAX_PATH * sizeof(WCHAR));
  PDOKAN_UNICODE_STRING_INTERMEDIATE szMountPoint = malloc(inputLength);
  if (szMountPoint == NULL) {
    return FALSE;
  }

  ZeroMemory(szMountPoint, inputLength);
  szMountPoint->MaximumLength = MAX_PATH * sizeof(WCHAR);
  szMountPoint->Length = (USHORT)(length * sizeof(WCHAR));
  CopyMemory(szMountPoint->Buffer, MountPoint, szMountPoint->Length);

  DbgPrintW(L"Send global Release for %s\n", MountPoint);

  if (!SendToDevice(DOKAN_GLOBAL_DEVICE_NAME, FSCTL_EVENT_RELEASE, szMountPoint,
                    inputLength, NULL, 0, &returnedLength)) {
    DbgPrintW(L"Failed to unmount: %s\n", MountPoint);
    free(szMountPoint);
    return FALSE;
  }

  free(szMountPoint);
  return TRUE;
}

typedef ULONG(NTAPI *DOKAN_RTL_NTSTATUS_TO_DOS_ERROR_FN)(NTSTATUS Status);

// Resolve RtlNtStatusToDosError dynamically from ntdll.dll (since dokan3.dll
// does not link ntdll.lib), matching DokanGetUpcaseUnicodeCharFn in
// directory.c.
static DWORD DokanNtStatusToDosError(NTSTATUS Status) {
  static INIT_ONCE initOnce = INIT_ONCE_STATIC_INIT;
  static DOKAN_RTL_NTSTATUS_TO_DOS_ERROR_FN convertFn = NULL;

  BOOL pending = FALSE;
  if (InitOnceBeginInitialize(&initOnce, 0, &pending, NULL) && pending) {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll != NULL) {
      FARPROC proc = GetProcAddress(ntdll, "RtlNtStatusToDosError");
      if (proc != NULL) {
        memcpy(&convertFn, &proc, sizeof(convertFn));
      }
    }
    InitOnceComplete(&initOnce, 0, NULL);
  }
  if (convertFn != NULL) {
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
        DokanInstance->UNCName, (ULONG)DriverInfo->DetailStatus);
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
  _Static_assert(
      sizeof(DokanInstance->DeviceName) >= sizeof(DriverInfo->DeviceName),
      "DOKAN_INSTANCE.DeviceName must hold "
      "EVENT_DRIVER_INFO.DeviceName");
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
  DokanInstance->MountId = DriverInfo->MountId;
  DokanInstance->DeviceNumber = DriverInfo->DeviceNumber;
  memcpy(DokanInstance->DeviceName, DriverInfo->DeviceName,
         devLen * sizeof(WCHAR));
  DokanInstance->DeviceName[devLen] = L'\0';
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
  BOOL driverLetter = IsMountPointDriveLetter(DokanInstance->MountPoint);
  int status = DOKAN_SUCCESS;

  driverInfo = malloc(sizeof(EVENT_DRIVER_INFO));
  if (!driverInfo) {
    DbgPrint("Failed to allocate event driver info\n");
    return DOKAN_ERROR;
  }

  ULONG sdBytes = DokanInstance->DokanOptions->VolumeSecurityDescriptorLength;
  if (sdBytes > VOLUME_SECURITY_DESCRIPTOR_MAX_SIZE) {
    DokanDbgPrint(
        "Dokan Error: Invalid volume security descriptor length "
        "provided %lu\n",
        sdBytes);
    free(driverInfo);
    return DOKAN_START_ERROR;
  }

  size_t mpBytes = wcsnlen(DokanInstance->MountPoint,
                           sizeof(DokanInstance->MountPoint) / sizeof(WCHAR)) *
                   sizeof(WCHAR);
  size_t uncBytes = wcsnlen(DokanInstance->UNCName,
                            sizeof(DokanInstance->UNCName) / sizeof(WCHAR)) *
                    sizeof(WCHAR);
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
  if (DokanInstance->DokanOptions->Options & DOKAN_OPTION_ALT_STREAM) {
    eventStart->Flags |= DOKAN_EVENT_ALTERNATIVE_STREAM_ON;
  }
  if (DokanInstance->DokanOptions->Options & DOKAN_OPTION_NETWORK) {
    eventStart->DeviceType = DOKAN_NETWORK_FILE_SYSTEM;
  }
  if (DokanInstance->DokanOptions->Options & DOKAN_OPTION_REMOVABLE) {
    eventStart->Flags |= DOKAN_EVENT_REMOVABLE;
  }
  if (DokanInstance->DokanOptions->Options & DOKAN_OPTION_WRITE_PROTECT) {
    eventStart->Flags |= DOKAN_EVENT_WRITE_PROTECT;
  }
  if (DokanInstance->DokanOptions->Options & DOKAN_OPTION_MOUNT_MANAGER) {
    eventStart->Flags |= DOKAN_EVENT_MOUNT_MANAGER;
    mountManager = TRUE;
  }
  if (DokanInstance->DokanOptions->Options & DOKAN_OPTION_CURRENT_SESSION) {
    eventStart->Flags |= DOKAN_EVENT_CURRENT_SESSION;
  }
  if (DokanInstance->DokanOptions->Options & DOKAN_OPTION_FILELOCK_USER_MODE) {
    eventStart->Flags |= DOKAN_EVENT_FILELOCK_USER_MODE;
  }
  if (DokanInstance->DokanOptions->Options &
      DOKAN_OPTION_ENABLE_UNMOUNT_NETWORK_DRIVE) {
    eventStart->Flags |= DOKAN_EVENT_ENABLE_NETWORK_UNMOUNT;
  }
  if (DokanInstance->DokanOptions->Options & DOKAN_OPTION_CASE_SENSITIVE) {
    eventStart->Flags |= DOKAN_EVENT_CASE_SENSITIVE;
  }
  if (DokanInstance->DokanOptions->Options &
      DOKAN_OPTION_DISPATCH_DRIVER_LOGS) {
    eventStart->Flags |= DOKAN_EVENT_DISPATCH_DRIVER_LOGS;
  }
  if (DokanInstance->AllowIpcBatching) {
    eventStart->Flags |= DOKAN_EVENT_ALLOW_IPC_BATCHING;
  }
  if (driverLetter && mountManager &&
      !CheckDriveLetterAvailability(DokanInstance->MountPoint[0])) {
    eventStart->Flags |= DOKAN_EVENT_DRIVE_LETTER_IN_USE;
  }
  // Interim 3.0 bridge (#1659): opt dokan3.dll mounts into POSIX rename until
  // DOKAN_OPTION_POSIX_UNLINK_RENAME is added to dokan/dokan.h in a follow-up
  // change, at which point this becomes conditional on that option bit.
  eventStart->Flags |= DOKAN_EVENT_POSIX_UNLINK_RENAME;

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
    memcpy(rawStart + sdOffset,
           DokanInstance->DokanOptions->VolumeSecurityDescriptor, sdBytes);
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

static BOOL ValidateMountPointSlice(_In_ const UCHAR *EntryBytes,
                                    ULONG HeaderSize, ULONG EntryLimit,
                                    ULONG Offset, ULONG Length,
                                    _Out_writes_opt_(DestChars) PWCHAR Dest,
                                    size_t DestChars) {
  if (Length == 0) {
    return Offset == 0;
  }
  if ((Length % sizeof(WCHAR)) != 0 || Offset < HeaderSize ||
      Offset > EntryLimit || Length > EntryLimit - Offset) {
    return FALSE;
  }
  if ((size_t)(Length / sizeof(WCHAR)) >= DestChars) {
    return FALSE;
  }
  if (Dest != NULL) {
    memcpy(Dest, EntryBytes + Offset, Length);
    Dest[Length / sizeof(WCHAR)] = L'\0';
  }
  return TRUE;
}

static BOOL DecodeSingleMountPointEntry(_In_reads_bytes_(Remaining)
                                            const UCHAR *EntryBytes,
                                        ULONG Remaining, BOOL UncOnly,
                                        _Out_opt_ PDOKAN_MOUNT_POINT_INFO Dest,
                                        _Out_ PBOOL Kept,
                                        _Out_ PULONG NextEntryOffset) {
  const size_t kMountPointChars =
      sizeof(((PDOKAN_MOUNT_POINT_INFO)0)->MountPoint) / sizeof(WCHAR);
  const size_t kUncNameChars =
      sizeof(((PDOKAN_MOUNT_POINT_INFO)0)->UNCName) / sizeof(WCHAR);
  const size_t kDeviceNameChars =
      sizeof(((PDOKAN_MOUNT_POINT_INFO)0)->DeviceName) / sizeof(WCHAR);
  *Kept = FALSE;
  *NextEntryOffset = 0;
  if (Remaining < DOKAN_EVENT_MOUNT_POINT_INFO_V3_0_SIZE) {
    return FALSE;
  }
  ULONG wireStructSize = 0;
  ULONG wireNextOffset = 0;
  memcpy(&wireStructSize,
         EntryBytes + offsetof(EVENT_MOUNT_POINT_INFO, StructSize),
         sizeof(wireStructSize));
  memcpy(&wireNextOffset,
         EntryBytes + offsetof(EVENT_MOUNT_POINT_INFO, NextEntryOffset),
         sizeof(wireNextOffset));
  ULONG entryLimit = Remaining;
  if (wireNextOffset != 0) {
    if ((wireNextOffset & 7u) != 0 || wireNextOffset > Remaining ||
        wireNextOffset < DOKAN_EVENT_MOUNT_POINT_INFO_V3_0_SIZE) {
      return FALSE;
    }
    entryLimit = wireNextOffset;
  }
  if (wireStructSize < DOKAN_EVENT_MOUNT_POINT_INFO_V3_0_SIZE ||
      wireStructSize > entryLimit) {
    return FALSE;
  }
  EVENT_MOUNT_POINT_INFO hdr = {0};
  const size_t copyLen =
      wireStructSize > sizeof(hdr) ? sizeof(hdr) : (size_t)wireStructSize;
  memcpy(&hdr, EntryBytes, copyLen);
  BOOL keep = !UncOnly || hdr.UNCNameLength > 0;
  PDOKAN_MOUNT_POINT_INFO dst = keep ? Dest : NULL;
  if (dst != NULL) {
    dst->Type = hdr.Type;
    dst->SessionId = hdr.SessionId;
    dst->MountOptions = hdr.MountOptions;
  }
  if (!ValidateMountPointSlice(EntryBytes, hdr.StructSize, entryLimit,
                               hdr.MountPointOffset, hdr.MountPointLength,
                               dst ? dst->MountPoint : NULL,
                               kMountPointChars) ||
      !ValidateMountPointSlice(EntryBytes, hdr.StructSize, entryLimit,
                               hdr.UNCNameOffset, hdr.UNCNameLength,
                               dst ? dst->UNCName : NULL, kUncNameChars) ||
      !ValidateMountPointSlice(EntryBytes, hdr.StructSize, entryLimit,
                               hdr.DeviceNameOffset, hdr.DeviceNameLength,
                               dst ? dst->DeviceName : NULL,
                               kDeviceNameChars)) {
    return FALSE;
  }
  *Kept = keep;
  *NextEntryOffset = hdr.NextEntryOffset;
  return TRUE;
}

static BOOL DecodeMountPointEntries(_In_reads_bytes_(ReturnedLength)
                                        const UCHAR *Raw,
                                    ULONG ReturnedLength, BOOL UncOnly,
                                    _Out_writes_opt_(OutCapacity)
                                        PDOKAN_MOUNT_POINT_INFO OutArray,
                                    ULONG OutCapacity, _Out_ PULONG OutCount) {
  *OutCount = 0;
  if (ReturnedLength == 0) {
    return TRUE;
  }
  ULONG pos = 0;
  for (;;) {
    PDOKAN_MOUNT_POINT_INFO slot = (OutArray != NULL && *OutCount < OutCapacity)
                                       ? &OutArray[*OutCount]
                                       : NULL;
    BOOL kept = FALSE;
    ULONG nextOffset = 0;
    if (!DecodeSingleMountPointEntry(Raw + pos, ReturnedLength - pos, UncOnly,
                                     slot, &kept, &nextOffset)) {
      return FALSE;
    }
    if (kept) {
      if (OutArray != NULL && *OutCount >= OutCapacity) {
        return FALSE;
      }
      ++(*OutCount);
    }
    if (nextOffset == 0) {
      break;
    }
    pos += nextOffset;
  }
  return TRUE;
}

PDOKAN_MOUNT_POINT_INFO DOKANAPI DokanGetMountPointList(BOOL uncOnly,
                                                        PULONG nbRead) {
  ULONG returnedLength = 0;
  PUCHAR raw = NULL;
  ULONG bufferLength = 32 * (ULONG)sizeof(DOKAN_MOUNT_POINT_INFO);
  BOOL success;

  if (nbRead == NULL) {
    return NULL;
  }
  *nbRead = 0;

  do {
    free(raw);
    raw = (PUCHAR)malloc(bufferLength);
    if (raw == NULL) {
      return NULL;
    }
    ZeroMemory(raw, bufferLength);

    success =
        SendToDevice(DOKAN_GLOBAL_DEVICE_NAME, FSCTL_EVENT_MOUNTPOINT_LIST,
                     NULL, 0, raw, bufferLength, &returnedLength);

    if (!success) {
      if (GetLastError() != ERROR_MORE_DATA || bufferLength > ULONG_MAX / 2) {
        free(raw);
        return NULL;
      }
      bufferLength *= 2;
    }
  } while (!success);

  ULONG matchCount = 0;
  if (returnedLength > bufferLength ||
      !DecodeMountPointEntries(raw, returnedLength, uncOnly, NULL, 0,
                               &matchCount)) {
    free(raw);
    SetLastError(ERROR_INVALID_DATA);
    return NULL;
  }

  ULONG allocCount = matchCount > 0 ? matchCount : 1;
  if ((size_t)allocCount > SIZE_MAX / sizeof(DOKAN_MOUNT_POINT_INFO)) {
    free(raw);
    SetLastError(ERROR_OUTOFMEMORY);
    return NULL;
  }
  PDOKAN_MOUNT_POINT_INFO result = (PDOKAN_MOUNT_POINT_INFO)calloc(
      allocCount, sizeof(DOKAN_MOUNT_POINT_INFO));
  if (result == NULL) {
    free(raw);
    return NULL;
  }

  if (matchCount > 0) {
    ULONG writtenCount = 0;
    if (!DecodeMountPointEntries(raw, returnedLength, uncOnly, result,
                                 allocCount, &writtenCount) ||
        writtenCount != matchCount) {
      free(result);
      free(raw);
      SetLastError(ERROR_INVALID_DATA);
      return NULL;
    }
  }

  free(raw);
  *nbRead = matchCount;
  return result;
}

VOID DOKANAPI DokanReleaseMountPointList(PDOKAN_MOUNT_POINT_INFO list) {
  free(list);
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
  const UCHAR *bytes = (const UCHAR *)Options;
  for (ULONG i = (ULONG)sizeof(DOKAN_INIT_OPTIONS); i < structSize; ++i) {
    if (bytes[i] != 0u) {
      return FALSE;
    }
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

static size_t StripTrailingBackslashes(LPWSTR Path, size_t Length) {
  while (Length > 0 && Path[Length - 1] == L'\\') {
    --Length;
  }
  Path[Length] = L'\0';
  return Length;
}

// Resolves FilePath to a volume-relative path starting with L"\\". Handles
// drive-letter, NTFS directory mount, UNC, and Win32 extended-length
// ("\\?\" and "\\?\UNC\") paths. Checks MountPoint before UNCName so both
// drive-letter and UNC paths work on network mounts.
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

  if (!isExtendedUnc && Instance->MountPoint[0] != L'\0') {
    LPCWSTR mountFilePath = isExtendedPath ? (FilePath + 4) : FilePath;
    size_t mountFilePathLen = isExtendedPath ? (filePathLen - 4) : filePathLen;
    WCHAR mountPrefix[ARRAYSIZE(Instance->MountPoint) + 2];
    mountPrefix[0] = L'\0';
    size_t prefixLen = 0;
    if (IsMountPointDriveLetter(Instance->MountPoint)) {
      mountPrefix[0] = Instance->MountPoint[0];
      mountPrefix[1] = L':';
      mountPrefix[2] = L'\0';
      prefixLen = 2;
    } else if (SUCCEEDED(StringCchCopyW(mountPrefix, ARRAYSIZE(mountPrefix),
                                        Instance->MountPoint))) {
      prefixLen = StripTrailingBackslashes(mountPrefix, wcslen(mountPrefix));
    }
    if (prefixLen > 0) {
      LPCWSTR relativePath = StripNormalizedPrefix(
          mountFilePath, mountFilePathLen, mountPrefix, prefixLen);
      if (relativePath != NULL) {
        return relativePath;
      }
    }
  }

  if (!isExtendedPath && Instance->UNCName[0] != L'\0') {
    WCHAR uncPrefix[ARRAYSIZE(Instance->UNCName) + 3];
    uncPrefix[0] = L'\0';
    HRESULT hr;
    if (Instance->UNCName[0] == L'\\' && Instance->UNCName[1] == L'\\') {
      hr = StringCchCopyW(uncPrefix, ARRAYSIZE(uncPrefix), Instance->UNCName);
    } else if (Instance->UNCName[0] == L'\\') {
      hr = StringCchPrintfW(uncPrefix, ARRAYSIZE(uncPrefix), L"\\%s",
                            Instance->UNCName);
    } else {
      hr = StringCchPrintfW(uncPrefix, ARRAYSIZE(uncPrefix), L"\\\\%s",
                            Instance->UNCName);
    }
    if (SUCCEEDED(hr)) {
      size_t prefixLen = StripTrailingBackslashes(uncPrefix, wcslen(uncPrefix));
      // Require more than the leading "\\" so a malformed UNCName cannot match
      // arbitrary UNC paths.
      if (prefixLen > 2 && uncPrefix[2] != L'\\') {
        LPCWSTR uncFilePath = isExtendedUnc ? (FilePath + 8) : FilePath;
        size_t uncFilePathLen = isExtendedUnc ? (filePathLen - 8) : filePathLen;
        LPCWSTR matchPrefix = isExtendedUnc ? (uncPrefix + 2) : uncPrefix;
        size_t matchPrefixLen = isExtendedUnc ? (prefixLen - 2) : prefixLen;
        LPCWSTR relativePath = StripNormalizedPrefix(
            uncFilePath, uncFilePathLen, matchPrefix, matchPrefixLen);
        if (relativePath != NULL) {
          return relativePath;
        }
      }
    }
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
  return SendNotifyRelativePath(instance, FilePath, relativePath, byteLength,
                                CompletionFilter, Action);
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
  if (!SendNotifyRelativePath(instance, OldPath, oldRelativePath, oldByteLength,
                              completionFilter,
                              IsInSameDirectory ? FILE_ACTION_RENAMED_OLD_NAME
                                                : FILE_ACTION_REMOVED)) {
    return FALSE;
  }
  return SendNotifyRelativePath(
      instance, NewPath, newRelativePath, newByteLength, completionFilter,
      IsInSameDirectory ? FILE_ACTION_RENAMED_NEW_NAME : FILE_ACTION_ADDED);
}
