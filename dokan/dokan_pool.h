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

#ifndef DOKAN_POOL_H_
#define DOKAN_POOL_H_

#include "dokani.h"

#define DOKAN_PULL_EVENT_TIMEOUT_MS 100
#define DOKAN_MAIN_PULL_THREAD_COUNT_MAX 16
#define DOKAN_MAIN_PULL_THREAD_COUNT_MIN 2
#define BATCH_EVENT_CONTEXT_SIZE (EVENT_CONTEXT_MAX_SIZE * 4)
#define DOKAN_IO_BATCH_SIZE                                                    \
  ((SIZE_T)(FIELD_OFFSET(DOKAN_IO_BATCH, EventContext)) +                      \
   BATCH_EVENT_CONTEXT_SIZE)

#define DOKAN_EVENT_INFO_16K_SIZE                                              \
  (FIELD_OFFSET(EVENT_INFORMATION, Buffer) + (16 * 1024))
#define DOKAN_EVENT_INFO_32K_SIZE                                              \
  (FIELD_OFFSET(EVENT_INFORMATION, Buffer) + (32 * 1024))
#define DOKAN_EVENT_INFO_64K_SIZE                                              \
  (FIELD_OFFSET(EVENT_INFORMATION, Buffer) + (64 * 1024))
#define DOKAN_EVENT_INFO_128K_SIZE                                             \
  (FIELD_OFFSET(EVENT_INFORMATION, Buffer) + (128 * 1024))

PTP_POOL GetThreadPool(VOID);
// Initializes the shared thread pool and buffer pools. On failure, rolls back
// all partially initialized state, sets GetLastError(), and returns
// DOKAN_RESOURCE_ERROR.
int InitializePool(VOID);
VOID CleanupPool(VOID);

PDOKAN_IO_BATCH PopIoBatchBuffer();
DWORD EnsureIoBatchOverlappedEvent(_Inout_ PDOKAN_IO_BATCH IoBatch,
                                   _Out_ PHANDLE Event);
VOID PushIoBatchBuffer(PDOKAN_IO_BATCH IoBatch);
VOID FreeIoBatchBuffer(PDOKAN_IO_BATCH IoBatch);

PDOKAN_IO_EVENT PopIoEventBuffer();
VOID PushIoEventBuffer(PDOKAN_IO_EVENT IoEvent);

// Default Event size. AllocAlignedEventResult allocates 64-byte-aligned
// EVENT_INFORMATION buffers (keeping Buffer at offset 128 64-byte aligned) and
// must be paired with FreeEventResult.
PEVENT_INFORMATION AllocAlignedEventResult(size_t Size);
PEVENT_INFORMATION PopEventResult();
VOID PushEventResult(PEVENT_INFORMATION EventResult);
VOID FreeEventResult(PEVENT_INFORMATION EventResult);

// Event with extra memory allocated for events holding additional data. 
PEVENT_INFORMATION Pop16KEventResult();
VOID Push16KEventResult(PEVENT_INFORMATION EventResult);
PEVENT_INFORMATION Pop32KEventResult();
VOID Push32KEventResult(PEVENT_INFORMATION EventResult);
PEVENT_INFORMATION Pop64KEventResult();
VOID Push64KEventResult(PEVENT_INFORMATION EventResult);
PEVENT_INFORMATION Pop128KEventResult();
VOID Push128KEventResult(PEVENT_INFORMATION EventResult);

PDOKAN_OPEN_INFO PopFileOpenInfo();
VOID PushFileOpenInfo(PDOKAN_OPEN_INFO FileInfo);
VOID FreeFileOpenInfo(PDOKAN_OPEN_INFO FileInfo);

PDOKAN_DIR_LIST PopDirectoryList();
VOID PushDirectoryList(PDOKAN_DIR_LIST DirectoryList);

#endif
