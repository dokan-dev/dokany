/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2016 Keith Newton
  Copyright (C) 2022 - 2025 Google, Inc.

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

#include "dokan_pool.h"
#include "dokan_vector.h"

#include <assert.h>
#include <malloc.h>
#include <stdint.h>
#include <threadpoolapiset.h>

#define DOKAN_IO_BATCH_POOL_SIZE 1024
#define DOKAN_IO_EVENT_POOL_SIZE 1024
#define DOKAN_IO_EXTRA_EVENT_POOL_SIZE 128
#define DOKAN_DIRECTORY_LIST_POOL_SIZE 128

// Global thread pool
PTP_POOL g_ThreadPool = NULL;

// Global vector of event buffers
PDOKAN_VECTOR g_IoBatchBufferPool = NULL;
CRITICAL_SECTION g_IoBatchBufferCriticalSection;

PDOKAN_VECTOR g_IoEventBufferPool = NULL;
CRITICAL_SECTION g_IoEventBufferCriticalSection;

PDOKAN_VECTOR g_EventResultPool = NULL;
CRITICAL_SECTION g_EventResultCriticalSection;

PDOKAN_VECTOR g_16KEventResultPool = NULL;
CRITICAL_SECTION g_16KEventResultCriticalSection;

PDOKAN_VECTOR g_32KEventResultPool = NULL;
CRITICAL_SECTION g_32KEventResultCriticalSection;

PDOKAN_VECTOR g_64KEventResultPool = NULL;
CRITICAL_SECTION g_64KEventResultCriticalSection;

PDOKAN_VECTOR g_128KEventResultPool = NULL;
CRITICAL_SECTION g_128KEventResultCriticalSection;

PDOKAN_VECTOR g_FileInfoPool = NULL;
CRITICAL_SECTION g_FileInfoCriticalSection;

PDOKAN_VECTOR g_DirectoryListPool = NULL;
CRITICAL_SECTION g_DirectoryListCriticalSection;

static CRITICAL_SECTION *const kPoolCriticalSections[] = {
    &g_IoBatchBufferCriticalSection,   &g_IoEventBufferCriticalSection,
    &g_EventResultCriticalSection,     &g_16KEventResultCriticalSection,
    &g_32KEventResultCriticalSection,  &g_64KEventResultCriticalSection,
    &g_128KEventResultCriticalSection, &g_FileInfoCriticalSection,
    &g_DirectoryListCriticalSection,
};

typedef struct _DOKAN_POOL_VECTOR_SPEC {
  PDOKAN_VECTOR *Pool;
  size_t Capacity;
} DOKAN_POOL_VECTOR_SPEC;

static const DOKAN_POOL_VECTOR_SPEC kPoolVectors[] = {
    {&g_IoBatchBufferPool, DOKAN_IO_BATCH_POOL_SIZE},
    {&g_IoEventBufferPool, DOKAN_IO_EVENT_POOL_SIZE},
    {&g_EventResultPool, DOKAN_IO_EVENT_POOL_SIZE},
    {&g_16KEventResultPool, DOKAN_IO_EXTRA_EVENT_POOL_SIZE},
    {&g_32KEventResultPool, DOKAN_IO_EXTRA_EVENT_POOL_SIZE},
    {&g_64KEventResultPool, DOKAN_IO_EXTRA_EVENT_POOL_SIZE},
    {&g_128KEventResultPool, DOKAN_IO_EXTRA_EVENT_POOL_SIZE},
    {&g_FileInfoPool, DOKAN_IO_EVENT_POOL_SIZE},
    {&g_DirectoryListPool, DOKAN_DIRECTORY_LIST_POOL_SIZE},
};

static VOID DeletePoolCriticalSections(size_t Count) {
  for (size_t i = 0; i < Count; ++i) {
    DeleteCriticalSection(kPoolCriticalSections[i]);
  }
}

static VOID FreeEmptyPoolVectors(VOID) {
  for (size_t i = 0; i < ARRAYSIZE(kPoolVectors); ++i) {
    DokanVector_Free(*kPoolVectors[i].Pool);
    *kPoolVectors[i].Pool = NULL;
  }
}

PTP_POOL GetThreadPool(VOID) { return g_ThreadPool; }

VOID FreeIoEventBuffer(PDOKAN_IO_EVENT IoEvent) {
  if (IoEvent) {
    free(IoEvent);
  }
}

int InitializePool(VOID) {
  if (g_ThreadPool != NULL) {
    DokanDbgPrint("Dokan Error: Thread pool has already been created.\n");
    SetLastError(ERROR_ALREADY_INITIALIZED);
    return DOKAN_RESOURCE_ERROR;
  }

  for (size_t i = 0; i < ARRAYSIZE(kPoolCriticalSections); ++i) {
    if (!InitializeCriticalSectionAndSpinCount(kPoolCriticalSections[i],
                                               0x80000400)) {
      DWORD lastError = GetLastError();
      DeletePoolCriticalSections(i);
      SetLastError(lastError != ERROR_SUCCESS ? lastError : ERROR_OUTOFMEMORY);
      return DOKAN_RESOURCE_ERROR;
    }
  }

  // It seems this is only needed if LoadLibrary() and FreeLibrary() are used and it should be called by the exe
  // SetThreadpoolCallbackLibrary(&g_ThreadPoolCallbackEnvironment, hModule);
  g_ThreadPool = CreateThreadpool(NULL);
  if (!g_ThreadPool) {
    DWORD lastError = GetLastError();
    DokanDbgPrint("Dokan Error: Failed to create thread pool.\n");
    DeletePoolCriticalSections(ARRAYSIZE(kPoolCriticalSections));
    SetLastError(lastError != ERROR_SUCCESS ? lastError : ERROR_OUTOFMEMORY);
    return DOKAN_RESOURCE_ERROR;
  }

  for (size_t i = 0; i < ARRAYSIZE(kPoolVectors); ++i) {
    *kPoolVectors[i].Pool =
        DokanVector_AllocWithCapacity(sizeof(PVOID), kPoolVectors[i].Capacity);
    if (*kPoolVectors[i].Pool == NULL) {
      DokanDbgPrint("Dokan Error: Failed to allocate object pool.\n");
      FreeEmptyPoolVectors();
      CloseThreadpool(g_ThreadPool);
      g_ThreadPool = NULL;
      DeletePoolCriticalSections(ARRAYSIZE(kPoolCriticalSections));
      SetLastError(ERROR_OUTOFMEMORY);
      return DOKAN_RESOURCE_ERROR;
    }
  }
  return DOKAN_SUCCESS;
}

VOID CleanupPool(VOID) {
  if (g_ThreadPool) {
    CloseThreadpool(g_ThreadPool);
    g_ThreadPool = NULL;
  }
  //////////////////// IO batch buffer object pool ////////////////////
  {
    EnterCriticalSection(&g_IoBatchBufferCriticalSection);
    {
      for (size_t i = 0; i < DokanVector_GetCount(g_IoBatchBufferPool); ++i) {
        FreeIoBatchBuffer(
            *(PDOKAN_IO_BATCH *)DokanVector_GetItem(g_IoBatchBufferPool, i));
      }
      DokanVector_Free(g_IoBatchBufferPool);
      g_IoBatchBufferPool = NULL;
    }
    LeaveCriticalSection(&g_IoBatchBufferCriticalSection);
    DeleteCriticalSection(&g_IoBatchBufferCriticalSection);
  }

  //////////////////// IO event buffer object pool ////////////////////
  {
    EnterCriticalSection(&g_IoEventBufferCriticalSection);
    {
      for (size_t i = 0; i < DokanVector_GetCount(g_IoEventBufferPool); ++i) {
        FreeIoEventBuffer(
            *(PDOKAN_IO_EVENT *)DokanVector_GetItem(g_IoEventBufferPool, i));
      }
      DokanVector_Free(g_IoEventBufferPool);
      g_IoEventBufferPool = NULL;
    }
    LeaveCriticalSection(&g_IoEventBufferCriticalSection);
    DeleteCriticalSection(&g_IoEventBufferCriticalSection);
  }

  //////////////////// Event result object pool ////////////////////
  {
    EnterCriticalSection(&g_EventResultCriticalSection);
    {
      for (size_t i = 0; i < DokanVector_GetCount(g_EventResultPool); ++i) {
        FreeEventResult(
            *(PEVENT_INFORMATION *)DokanVector_GetItem(g_EventResultPool, i));
      }
      DokanVector_Free(g_EventResultPool);
      g_EventResultPool = NULL;
    }
    LeaveCriticalSection(&g_EventResultCriticalSection);
    DeleteCriticalSection(&g_EventResultCriticalSection);
  }

  {
    EnterCriticalSection(&g_16KEventResultCriticalSection);
    {
      for (size_t i = 0; i < DokanVector_GetCount(g_16KEventResultPool); ++i) {
        FreeEventResult(*(PEVENT_INFORMATION *)DokanVector_GetItem(
            g_16KEventResultPool, i));
      }
      DokanVector_Free(g_16KEventResultPool);
      g_16KEventResultPool = NULL;
    }
    LeaveCriticalSection(&g_16KEventResultCriticalSection);
    DeleteCriticalSection(&g_16KEventResultCriticalSection);
  }

  {
    EnterCriticalSection(&g_32KEventResultCriticalSection);
    {
      for (size_t i = 0; i < DokanVector_GetCount(g_32KEventResultPool); ++i) {
        FreeEventResult(*(PEVENT_INFORMATION *)DokanVector_GetItem(
            g_32KEventResultPool, i));
      }
      DokanVector_Free(g_32KEventResultPool);
      g_32KEventResultPool = NULL;
    }
    LeaveCriticalSection(&g_32KEventResultCriticalSection);
    DeleteCriticalSection(&g_32KEventResultCriticalSection);
  }

  {
    EnterCriticalSection(&g_64KEventResultCriticalSection);
    {
      for (size_t i = 0; i < DokanVector_GetCount(g_64KEventResultPool); ++i) {
        FreeEventResult(*(PEVENT_INFORMATION *)DokanVector_GetItem(
            g_64KEventResultPool, i));
      }
      DokanVector_Free(g_64KEventResultPool);
      g_64KEventResultPool = NULL;
    }
    LeaveCriticalSection(&g_64KEventResultCriticalSection);
    DeleteCriticalSection(&g_64KEventResultCriticalSection);
  }

  {
    EnterCriticalSection(&g_128KEventResultCriticalSection);
    {
      for (size_t i = 0; i < DokanVector_GetCount(g_128KEventResultPool); ++i) {
        FreeEventResult(*(PEVENT_INFORMATION *)DokanVector_GetItem(
            g_128KEventResultPool, i));
      }
      DokanVector_Free(g_128KEventResultPool);
      g_128KEventResultPool = NULL;
    }
    LeaveCriticalSection(&g_128KEventResultCriticalSection);
    DeleteCriticalSection(&g_128KEventResultCriticalSection);
  }

  //////////////////// File info object pool ////////////////////
  {
    EnterCriticalSection(&g_FileInfoCriticalSection);
    {
      for (size_t i = 0; i < DokanVector_GetCount(g_FileInfoPool); ++i) {
        FreeFileOpenInfo(
            *(PDOKAN_OPEN_INFO *)DokanVector_GetItem(g_FileInfoPool, i));
      }
      DokanVector_Free(g_FileInfoPool);
      g_FileInfoPool = NULL;
    }
    LeaveCriticalSection(&g_FileInfoCriticalSection);
    DeleteCriticalSection(&g_FileInfoCriticalSection);
  }

  //////////////////// Directory list pool ////////////////////
  {
    EnterCriticalSection(&g_DirectoryListCriticalSection);
    {
      for (size_t i = 0; i < DokanVector_GetCount(g_DirectoryListPool); ++i) {
        DokanDirList_Free(
            *(PDOKAN_DIR_LIST *)DokanVector_GetItem(g_DirectoryListPool, i));
      }
      DokanVector_Free(g_DirectoryListPool);
      g_DirectoryListPool = NULL;
    }
    LeaveCriticalSection(&g_DirectoryListCriticalSection);
    DeleteCriticalSection(&g_DirectoryListCriticalSection);
  }

  //////////////////// Object pool cleanup finished ////////////////////
}

/////////////////// DOKAN_IO_BATCH ///////////////////
C_ASSERT(FIELD_OFFSET(DOKAN_IO_BATCH, EventContext) == 64);

PDOKAN_IO_BATCH PopIoBatchBuffer() {
  PDOKAN_IO_BATCH ioBatch = NULL;
  HANDLE overlappedEvent = NULL;
  EnterCriticalSection(&g_IoBatchBufferCriticalSection);
  {
    if (DokanVector_GetCount(g_IoBatchBufferPool) > 0) {
      ioBatch =
          *(PDOKAN_IO_BATCH *)DokanVector_GetLastItem(g_IoBatchBufferPool);
      DokanVector_PopBack(g_IoBatchBufferPool);
      overlappedEvent = ioBatch->OverlappedEvent;
    }
  }
  LeaveCriticalSection(&g_IoBatchBufferCriticalSection);
  if (!ioBatch) {
    ioBatch = (PDOKAN_IO_BATCH)_aligned_malloc(DOKAN_IO_BATCH_SIZE,
                                               DOKAN_IO_BATCH_ALIGNMENT);
  }
  if (ioBatch) {
    assert(((uintptr_t)&ioBatch->EventContext[0] % DOKAN_IO_BATCH_ALIGNMENT) ==
           0u);
    RtlZeroMemory(ioBatch, FIELD_OFFSET(DOKAN_IO_BATCH, EventContext));
    ioBatch->PoolAllocated = TRUE;
    ioBatch->OverlappedEvent = overlappedEvent;
  }
  return ioBatch;
}

DWORD EnsureIoBatchOverlappedEvent(_Inout_ PDOKAN_IO_BATCH IoBatch,
                                   _Out_ PHANDLE Event) {
  *Event = NULL;
  if (!IoBatch->PoolAllocated) {
    return ERROR_SUCCESS;
  }
  if (IoBatch->OverlappedEvent == NULL) {
    IoBatch->OverlappedEvent = CreateEventW(NULL, /*bManualReset=*/TRUE,
                                            /*bInitialState=*/FALSE, NULL);
    if (IoBatch->OverlappedEvent == NULL) {
      return GetLastError();
    }
  }
  *Event = IoBatch->OverlappedEvent;
  return ERROR_SUCCESS;
}

VOID FreeIoBatchBuffer(PDOKAN_IO_BATCH IoBatch) {
  if (IoBatch) {
    if (IoBatch->OverlappedEvent != NULL) {
      CloseHandle(IoBatch->OverlappedEvent);
    }
    _aligned_free(IoBatch);
  }
}

VOID PushIoBatchBuffer(PDOKAN_IO_BATCH IoBatch) {
  assert(IoBatch);
  LONG currentEventContextBatchCount =
      InterlockedDecrement(&IoBatch->EventContextBatchCount);
  if (currentEventContextBatchCount > 0) {
    return;
  }
  if (!IoBatch->PoolAllocated) {
    FreeIoBatchBuffer(IoBatch);
    return;
  }
  EnterCriticalSection(&g_IoBatchBufferCriticalSection);
  {
    if (DokanVector_GetCount(g_IoBatchBufferPool) < DOKAN_IO_BATCH_POOL_SIZE) {
      DokanVector_PushBack(g_IoBatchBufferPool, &IoBatch);
      IoBatch = NULL;
    }
  }
  LeaveCriticalSection(&g_IoBatchBufferCriticalSection);
  if (IoBatch) {
    FreeIoBatchBuffer(IoBatch);
  }
}

/////////////////// DOKAN_IO_EVENT ///////////////////
PDOKAN_IO_EVENT PopIoEventBuffer() {
  PDOKAN_IO_EVENT ioEvent = NULL;
  EnterCriticalSection(&g_IoEventBufferCriticalSection);
  {
    if (DokanVector_GetCount(g_IoEventBufferPool) > 0) {
      ioEvent =
          *(PDOKAN_IO_EVENT *)DokanVector_GetLastItem(g_IoEventBufferPool);
      DokanVector_PopBack(g_IoEventBufferPool);
    }
  }
  LeaveCriticalSection(&g_IoEventBufferCriticalSection);
  if (!ioEvent) {
    ioEvent = (PDOKAN_IO_EVENT)malloc(sizeof(DOKAN_IO_EVENT));
  }
  if (ioEvent) {
    RtlZeroMemory(ioEvent, sizeof(DOKAN_IO_EVENT));
  }
  return ioEvent;
}

VOID PushIoEventBuffer(PDOKAN_IO_EVENT IoEvent) {
  assert(IoEvent);
  assert(IoEvent->FillFindContext == NULL);
  assert(IoEvent->FillStreamContext == NULL);
  EnterCriticalSection(&g_IoEventBufferCriticalSection);
  {
    if (DokanVector_GetCount(g_IoEventBufferPool) < DOKAN_IO_EVENT_POOL_SIZE) {
      DokanVector_PushBack(g_IoEventBufferPool, &IoEvent);
      IoEvent = NULL;
    }
  }
  LeaveCriticalSection(&g_IoEventBufferCriticalSection);
  if (IoEvent) {
    FreeIoEventBuffer(IoEvent);
  }
}

/////////////////// EVENT_INFORMATION ///////////////////
PEVENT_INFORMATION AllocAlignedEventResult(size_t Size) {
  if (Size == 0) {
    return NULL;
  }
  PEVENT_INFORMATION eventResult =
      (PEVENT_INFORMATION)_aligned_malloc(Size, 64);
  if (eventResult != NULL) {
    assert(((uintptr_t)&eventResult->Buffer[0] % 64) == 0);
  }
  return eventResult;
}

PEVENT_INFORMATION PopEventResult() {
  PEVENT_INFORMATION eventResult = NULL;
  EnterCriticalSection(&g_EventResultCriticalSection);
  {
    if (DokanVector_GetCount(g_EventResultPool) > 0) {
      eventResult =
          *(PEVENT_INFORMATION *)DokanVector_GetLastItem(g_EventResultPool);
      DokanVector_PopBack(g_EventResultPool);
    }
  }
  LeaveCriticalSection(&g_EventResultCriticalSection);
  if (!eventResult) {
    eventResult = AllocAlignedEventResult(DOKAN_EVENT_INFO_DEFAULT_SIZE);
  }
  if (eventResult) {
    RtlZeroMemory(eventResult, DOKAN_EVENT_INFO_DEFAULT_SIZE);
  }
  return eventResult;
}

VOID FreeEventResult(PEVENT_INFORMATION EventResult) {
  if (EventResult) {
    _aligned_free(EventResult);
  }
}

VOID PushEventResult(PEVENT_INFORMATION EventResult) {
  assert(EventResult);
  EnterCriticalSection(&g_EventResultCriticalSection);
  {
    if (DokanVector_GetCount(g_EventResultPool) < DOKAN_IO_EVENT_POOL_SIZE) {
      DokanVector_PushBack(g_EventResultPool, &EventResult);
      EventResult = NULL;
    }
  }
  LeaveCriticalSection(&g_EventResultCriticalSection);
  if (EventResult) {
    FreeEventResult(EventResult);
  }
}

/////////////////// EVENT_INFORMATION 16K ///////////////////
PEVENT_INFORMATION Pop16KEventResult() {
  PEVENT_INFORMATION eventResult = NULL;
  EnterCriticalSection(&g_16KEventResultCriticalSection);
  {
    if (DokanVector_GetCount(g_16KEventResultPool) > 0) {
      eventResult =
          *(PEVENT_INFORMATION *)DokanVector_GetLastItem(g_16KEventResultPool);
      DokanVector_PopBack(g_16KEventResultPool);
    }
  }
  LeaveCriticalSection(&g_16KEventResultCriticalSection);
  if (!eventResult) {
    eventResult = AllocAlignedEventResult(DOKAN_EVENT_INFO_16K_SIZE);
  }
  if (eventResult) {
    RtlZeroMemory(eventResult, FIELD_OFFSET(EVENT_INFORMATION, Buffer));
  }
  return eventResult;
}

VOID Push16KEventResult(PEVENT_INFORMATION EventResult) {
  assert(EventResult);
  EnterCriticalSection(&g_16KEventResultCriticalSection);
  {
    if (DokanVector_GetCount(g_16KEventResultPool) <
        DOKAN_IO_EXTRA_EVENT_POOL_SIZE) {
      DokanVector_PushBack(g_16KEventResultPool, &EventResult);
      EventResult = NULL;
    }
  }
  LeaveCriticalSection(&g_16KEventResultCriticalSection);
  if (EventResult) {
    FreeEventResult(EventResult);
  }
}

/////////////////// EVENT_INFORMATION 32K ///////////////////
PEVENT_INFORMATION Pop32KEventResult() {
  PEVENT_INFORMATION eventResult = NULL;
  EnterCriticalSection(&g_32KEventResultCriticalSection);
  {
    if (DokanVector_GetCount(g_32KEventResultPool) > 0) {
      eventResult =
          *(PEVENT_INFORMATION *)DokanVector_GetLastItem(g_32KEventResultPool);
      DokanVector_PopBack(g_32KEventResultPool);
    }
  }
  LeaveCriticalSection(&g_32KEventResultCriticalSection);
  if (!eventResult) {
    eventResult = AllocAlignedEventResult(DOKAN_EVENT_INFO_32K_SIZE);
  }
  if (eventResult) {
    RtlZeroMemory(eventResult, FIELD_OFFSET(EVENT_INFORMATION, Buffer));
  }
  return eventResult;
}

VOID Push32KEventResult(PEVENT_INFORMATION EventResult) {
  assert(EventResult);
  EnterCriticalSection(&g_32KEventResultCriticalSection);
  {
    if (DokanVector_GetCount(g_32KEventResultPool) <
        DOKAN_IO_EXTRA_EVENT_POOL_SIZE) {
      DokanVector_PushBack(g_32KEventResultPool, &EventResult);
      EventResult = NULL;
    }
  }
  LeaveCriticalSection(&g_32KEventResultCriticalSection);
  if (EventResult) {
    FreeEventResult(EventResult);
  }
}

/////////////////// EVENT_INFORMATION 64K ///////////////////
PEVENT_INFORMATION Pop64KEventResult() {
  PEVENT_INFORMATION eventResult = NULL;
  EnterCriticalSection(&g_64KEventResultCriticalSection);
  {
    if (DokanVector_GetCount(g_64KEventResultPool) > 0) {
      eventResult =
          *(PEVENT_INFORMATION *)DokanVector_GetLastItem(g_64KEventResultPool);
      DokanVector_PopBack(g_64KEventResultPool);
    }
  }
  LeaveCriticalSection(&g_64KEventResultCriticalSection);
  if (!eventResult) {
    eventResult = AllocAlignedEventResult(DOKAN_EVENT_INFO_64K_SIZE);
  }
  if (eventResult) {
    RtlZeroMemory(eventResult, FIELD_OFFSET(EVENT_INFORMATION, Buffer));
  }
  return eventResult;
}

VOID Push64KEventResult(PEVENT_INFORMATION EventResult) {
  assert(EventResult);
  EnterCriticalSection(&g_64KEventResultCriticalSection);
  {
    if (DokanVector_GetCount(g_64KEventResultPool) <
        DOKAN_IO_EXTRA_EVENT_POOL_SIZE) {
      DokanVector_PushBack(g_64KEventResultPool, &EventResult);
      EventResult = NULL;
    }
  }
  LeaveCriticalSection(&g_64KEventResultCriticalSection);
  if (EventResult) {
    FreeEventResult(EventResult);
  }
}

/////////////////// EVENT_INFORMATION 128K ///////////////////
PEVENT_INFORMATION Pop128KEventResult() {
  PEVENT_INFORMATION eventResult = NULL;
  EnterCriticalSection(&g_128KEventResultCriticalSection);
  {
    if (DokanVector_GetCount(g_128KEventResultPool) > 0) {
      eventResult =
          *(PEVENT_INFORMATION *)DokanVector_GetLastItem(g_128KEventResultPool);
      DokanVector_PopBack(g_128KEventResultPool);
    }
  }
  LeaveCriticalSection(&g_128KEventResultCriticalSection);
  if (!eventResult) {
    eventResult = AllocAlignedEventResult(DOKAN_EVENT_INFO_128K_SIZE);
  }
  if (eventResult) {
    RtlZeroMemory(eventResult, FIELD_OFFSET(EVENT_INFORMATION, Buffer));
  }
  return eventResult;
}

VOID Push128KEventResult(PEVENT_INFORMATION EventResult) {
  assert(EventResult);
  EnterCriticalSection(&g_128KEventResultCriticalSection);
  {
    if (DokanVector_GetCount(g_128KEventResultPool) <
        DOKAN_IO_EXTRA_EVENT_POOL_SIZE) {
      DokanVector_PushBack(g_128KEventResultPool, &EventResult);
      EventResult = NULL;
    }
  }
  LeaveCriticalSection(&g_128KEventResultCriticalSection);
  if (EventResult) {
    FreeEventResult(EventResult);
  }
}

/////////////////// DOKAN_OPEN_INFO ///////////////////
PDOKAN_OPEN_INFO PopFileOpenInfo() {
  PDOKAN_OPEN_INFO fileInfo = NULL;
  EnterCriticalSection(&g_FileInfoCriticalSection);
  {
    if (DokanVector_GetCount(g_FileInfoPool) > 0) {
      fileInfo = *(PDOKAN_OPEN_INFO *)DokanVector_GetLastItem(g_FileInfoPool);
      DokanVector_PopBack(g_FileInfoPool);
    }
  }
  LeaveCriticalSection(&g_FileInfoCriticalSection);
  if (!fileInfo) {
    fileInfo = (PDOKAN_OPEN_INFO)malloc(sizeof(DOKAN_OPEN_INFO));
    if (!fileInfo) {
      DokanDbgPrint("Dokan Error: Failed to allocate DOKAN_OPEN_INFO.\n");
      return NULL;
    }
    RtlZeroMemory(fileInfo, sizeof(DOKAN_OPEN_INFO));
    InitializeCriticalSection(&fileInfo->CriticalSection);
    InitializeCriticalSection(&fileInfo->DirScanLock);
  }
  if (fileInfo) {
    fileInfo->DokanInstance = NULL;
    fileInfo->DirList = NULL;
    fileInfo->DirListSearchPattern = NULL;
    fileInfo->UnimplementedFindFilesWithPattern = FALSE;
    fileInfo->HasManageVolumePrivilege = FALSE;
    fileInfo->MoreItems = FALSE;
    fileInfo->BaseIndex = 0;
    fileInfo->UserContext = 0;
    fileInfo->FcbId = 0;
    fileInfo->EventId = 0;
    fileInfo->CreateProcessId = 0;
    fileInfo->CleanedUp = 0;
    fileInfo->IsDirectory = FALSE;
    fileInfo->NameSlot = NULL;
    DokanOpenEntryInit(&fileInfo->TableEntry);
    fileInfo->EventContext = NULL;
  }
  return fileInfo;
}

VOID CleanupFileOpenInfo(PDOKAN_OPEN_INFO FileInfo) {
  assert(FileInfo);
  assert(FileInfo->NameSlot == NULL);
  assert(IsListEmpty(&FileInfo->TableEntry.BucketEntry));
  assert(FileInfo->TableEntry.RefCount == 0);
  PDOKAN_DIR_LIST dirList = NULL;
  EnterCriticalSection(&FileInfo->CriticalSection);
  {
    if (FileInfo->DirListSearchPattern) {
      free(FileInfo->DirListSearchPattern);
      FileInfo->DirListSearchPattern = NULL;
    }

    if (FileInfo->DirList) {
      dirList = FileInfo->DirList;
      FileInfo->DirList = NULL;
    }
    DokanOpenEntryInit(&FileInfo->TableEntry);
    FileInfo->FcbId = 0;
    FileInfo->CreateProcessId = 0;
    FileInfo->CleanedUp = 0;
    FileInfo->MoreItems = FALSE;
    FileInfo->BaseIndex = 0;
  }
  LeaveCriticalSection(&FileInfo->CriticalSection);
  if (dirList) {
    PushDirectoryList(dirList);
  }
}

VOID FreeFileOpenInfo(PDOKAN_OPEN_INFO FileInfo) {
  if (FileInfo) {
    CleanupFileOpenInfo(FileInfo);
    DeleteCriticalSection(&FileInfo->DirScanLock);
    DeleteCriticalSection(&FileInfo->CriticalSection);
    free(FileInfo);
  }
}

VOID PushFileOpenInfo(PDOKAN_OPEN_INFO FileInfo) {
  assert(FileInfo);
  CleanupFileOpenInfo(FileInfo);
  EnterCriticalSection(&g_FileInfoCriticalSection);
  {
    if (DokanVector_GetCount(g_FileInfoPool) < DOKAN_IO_EVENT_POOL_SIZE) {
      DokanVector_PushBack(g_FileInfoPool, &FileInfo);
      FileInfo = NULL;
    }
  }
  LeaveCriticalSection(&g_FileInfoCriticalSection);
  if (FileInfo) {
    FreeFileOpenInfo(FileInfo);
  }
}

/////////////////// Directory list ///////////////////
PDOKAN_DIR_LIST PopDirectoryList() {
  PDOKAN_DIR_LIST directoryList = NULL;
  EnterCriticalSection(&g_DirectoryListCriticalSection);
  {
    if (DokanVector_GetCount(g_DirectoryListPool) > 0) {
      directoryList =
          *(PDOKAN_DIR_LIST *)DokanVector_GetLastItem(g_DirectoryListPool);
      DokanVector_PopBack(g_DirectoryListPool);
    }
  }
  LeaveCriticalSection(&g_DirectoryListCriticalSection);
  if (!directoryList) {
    directoryList = DokanDirList_Alloc();
  }
  if (directoryList) {
    DokanDirList_Clear(directoryList);
  }
  return directoryList;
}

VOID PushDirectoryList(PDOKAN_DIR_LIST DirectoryList) {
  assert(DirectoryList);
  if (!DokanDirList_IsOversized(DirectoryList)) {
    DokanDirList_Clear(DirectoryList);
    EnterCriticalSection(&g_DirectoryListCriticalSection);
    {
      if (DokanVector_GetCount(g_DirectoryListPool) <
          DOKAN_DIRECTORY_LIST_POOL_SIZE) {
        DokanVector_PushBack(g_DirectoryListPool, &DirectoryList);
        DirectoryList = NULL;
      }
    }
    LeaveCriticalSection(&g_DirectoryListCriticalSection);
  }
  if (DirectoryList) {
    DokanDirList_Free(DirectoryList);
  }
}

/////////////////// Push/Pop pattern finished ///////////////////