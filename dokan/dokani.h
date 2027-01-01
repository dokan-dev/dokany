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

#ifndef DOKANI_H_
#define DOKANI_H_

#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <stdio.h>
#include <stddef.h>

#include "dokan.h"
#include "fileinfo.h"
#include "public.h"
#include "dokanc.h"
#include "list.h"
#include "dokan_dir_list.h"
#include "dokan_filename.h"
#include "dokan_open_table.h"
#include "dokan_vector.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct _DOKAN_LOG_CONFIG {
  ULONG MaxLevel;
  BOOL UseStdErr;
  DOKAN_LOG_CALLBACK LogCallback;
  PVOID LogContext;
} DOKAN_LOG_CONFIG;

typedef struct _DOKAN_INSTANCE_THREADINFO {
  PTP_POOL ThreadPool;
  PTP_CLEANUP_GROUP CleanupGroup;
  TP_CALLBACK_ENVIRON CallbackEnvironment;
  /**
   * Synchronizes CreateThreadpoolWork/SubmitThreadpoolWork (shared) against
   * setting Stopping before CloseThreadpoolCleanupGroupMembers (exclusive).
   */
  SRWLOCK QueueLock;
  /** TRUE once DeleteDokanInstance begins closing CleanupGroup members. */
  BOOL Stopping;
} DOKAN_INSTANCE_THREADINFO;

/**
 * \struct DOKAN_INSTANCE
 * \brief Dokan mount instance informations
 *
 * This struct is build from the information provided by the user at DokanMain call.
 * \see DokanMain
 * \see DOKAN_OPTIONS
 * \see DOKAN_OPERATIONS
 */
typedef struct _DOKAN_INSTANCE {
  /** to ensure that unmount dispatch is called at once */
  CRITICAL_SECTION CriticalSection;
  /**
   * Owned, NUL-terminated current DeviceName (allocated in DokanStart, or NULL
   * before mount completes). When there are many mounts, each mount uses a
   * different DeviceName.
   */
  PWSTR DeviceName;
  /**
   * Owned, NUL-terminated mount point (for example "M:\" or
   * "C:\mount\dokan"), or NULL before InitInstanceMountStrings. Kept distinct
   * from OwnedMountPoint because Mount Manager may reassign MountPoint[0] and
   * trailing backslashes are stripped from directory mount points.
   */
  PWSTR MountPoint;
  /** Owned, NUL-terminated UNC name used for a network volume, or NULL. */
  PWSTR UNCName;
  /** Device number */
  ULONG DeviceNumber;
  /** Mount ID */
  ULONG MountId;
  /** Points to DokanOptionsSnapshot (owned by this instance). */
  PDOKAN_OPTIONS DokanOptions;
  /** Points to DokanOperationsSnapshot (owned by this instance). */
  PDOKAN_OPERATIONS DokanOperations;
  /** Owned deep-copy snapshot of caller DOKAN_OPTIONS (StructSize normalized).
   */
  DOKAN_OPTIONS DokanOptionsSnapshot;
  /** Owned snapshot of caller DOKAN_OPERATIONS (StructSize normalized). */
  DOKAN_OPERATIONS DokanOperationsSnapshot;
  /** Owned copy of caller DOKAN_OPTIONS.MountPoint (or NULL). */
  PWSTR OwnedMountPoint;
  /** Owned copy of caller DOKAN_OPTIONS.UNCName (or NULL). */
  PWSTR OwnedUNCName;
  /** Owned copy of caller DOKAN_OPTIONS.VolumeSecurityDescriptor (or NULL). */
  PVOID OwnedVolumeSecurityDescriptor;
  /** Immutable per-instance log sink configuration (set before worker start).
   */
  DOKAN_LOG_CONFIG LogConfig;
  /** Negotiated feature bitmask returned in EVENT_DRIVER_INFO.ActiveFeatures.
   */
  ULONG64 ActiveFeatures;
  /** Current list entry informations */
  LIST_ENTRY ListEntry;
  /** Global Dokan Kernel device handle */
  HANDLE GlobalDevice;
  /** Device handle used to communicate with the kernel mount instance */
  HANDLE Device;
  /** Device unmount event. It is set when the device is stopped */
  HANDLE DeviceClosedWaitHandle;
  /** Thread pool context of the mount instance */
  DOKAN_INSTANCE_THREADINFO ThreadInfo;
  /** Control handle on the raw device used for FSCTL_NOTIFY_PATH */
  HANDLE NotifyHandle;
  /** Control handle on the raw device used for FSCTL_ACTIVATE_KEEPALIVE */
  HANDLE KeepaliveHandle;
  /** Whether the filesystem was intentionally stopped */
  BOOL FileSystemStopped;
  /** Whether IPC event batching is enabled for this mount instance */
  BOOL AllowIpcBatching;
  /**
   * Whether the Unmounted notification was called (or suppressed on a
   * pre-mount abort). Only the caller transitioning 0 to 1 in
   * OnDeviceIoCtlFailed invokes DokanNotifyUnmounted.
   */
  LONG UnmountedCalled;
  /** Non-zero once CachedVolumeSerialNumber holds a valid volume serial. */
  volatile LONG VolumeSerialCached;
  /**
   * Cached 64-bit volume serial number populated from GetVolumeInformation.
   * Accessed via Interlocked*64, so DOKAN_INSTANCE must be 8-byte aligned
   * (guaranteed by malloc in NewDokanInstance; stack callers on Win32 must
   * explicitly align or heap-allocate).
   */
  volatile LONG64 CachedVolumeSerialNumber;
  /** Shared per-mount table tracking current cached paths for open handles. */
  DOKAN_FILENAME_TABLE FileNameTable;
  /** Per-mount sharded table mapping opaque OpenIds to live DOKAN_OPEN_INFO. */
  DOKAN_OPEN_TABLE OpenTable;
} DOKAN_INSTANCE, *PDOKAN_INSTANCE;

/**
 * \struct DOKAN_OPEN_INFO
 * \brief Dokan open file informations
 *
 * This is created in CreateFile and will be freed in CloseFile.
 */
typedef struct _DOKAN_OPEN_INFO {
  CRITICAL_SECTION CriticalSection;
  /** Serializes directory enumeration dispatches on this open handle (lock order: DirScanLock -> CriticalSection). */
  CRITICAL_SECTION DirScanLock;
  /** Dokan instance linked to the open */
  PDOKAN_INSTANCE DokanInstance;
  /** Cached directory enumeration entries for the current scan window. */
  PDOKAN_DIR_LIST DirList;
  PWCHAR DirListSearchPattern;
  /** Whether the FindFilesWithPattern has returned STATUS_NOT_IMPLEMENTED */
  BOOLEAN UnimplementedFindFilesWithPattern;
  /** Whether the opener token held enabled SeManageVolumePrivilege at create time */
  BOOLEAN HasManageVolumePrivilege;
  /** Whether the filesystem returned STATUS_MORE_ENTRIES and has more directory chunks */
  BOOLEAN MoreItems;
  /** Logical 0-based directory index of DirList[0] for chunked directory streaming */
  ULONG BaseIndex;
  /**
   * User context (see DOKAN_FILE_INFO.Context). Written once in DispatchCreate
   * before publishing this open and immutable until recycled.
   */
  ULONG64 UserContext;
  /**
   * Kernel FCB identifier from IRP_MJ_CREATE (see DOKAN_FILE_INFO.FcbId).
   * Written once in DispatchCreate before publishing this open and immutable
   * until recycled.
   */
  ULONG64 FcbId;
  /** Event Id */
  ULONG EventId;
  /** ProcessId from the originating IRP_MJ_CREATE, used on orphan teardown. */
  ULONG CreateProcessId;
  /** Non-zero once DispatchCleanup has begun invoking Cleanup on this open. */
  volatile LONG CleanedUp;
  /** DOKAN_OPTIONS linked to the mount */
  BOOL IsDirectory;
  /** Shared filename slot tracking this handle's current cached path. */
  PDOKAN_FILENAME_SLOT NameSlot;
  /** Intrusive OpenTable entry owning OpenId, RefCount, and close state. */
  DOKAN_OPEN_ENTRY TableEntry;
  /** Event context */
  PEVENT_CONTEXT EventContext;
} DOKAN_OPEN_INFO, *PDOKAN_OPEN_INFO;

// Alignment (in bytes) of DOKAN_IO_BATCH allocations and of
// DOKAN_IO_BATCH.EventContext[0]. Paired with
// DOKAN_EVENT_CONTEXT_V3_0_SIZE == 128, the first inline write payload in a
// batch (and every staged FSCTL_EVENT_WRITE payload) starts at offset 192
// (64-byte aligned). Subsequent batched frames advance by 8-byte-aligned
// EVENT_CONTEXT.Length.
#define DOKAN_IO_BATCH_ALIGNMENT 64u

/**
 * \struct DOKAN_IO_BATCH
 * \brief Dokan IO batch buffer
 *
 * This is used to pull batch of events from the kernel.
 * 
 * For each EVENT_CONTEXT that is pulled from the kernel, a DOKAN_IO_EVENT is allocated with its EventContext pointer placed to the IoBatch buffer.
 * DOKAN_IO_EVENT will be dispatched for being processed by a pool thread (or the main pull thread).
 * When the event is processed, the DOKAN_IO_EVENT will be freed and the EventContextBatchCount will be decremented.
 * When it reaches 0, the buffer is free or pushed to the memory pool.
 */
typedef struct _DOKAN_IO_BATCH {
  /** Dokan instance linked to the batch */
  PDOKAN_INSTANCE DokanInstance;
  /** Size read from kernel that is hold in EventContext */
  DWORD NumberOfBytesTransferred;
  /** Whether it is used by the Main pull thread that wait indefinitely in kernel compared to volatile pool threads */
  BOOL MainPullThread;
  /**
   * Whether this object was allocated from the memory pool.
   * Large Write events will allocate a specific buffer that will not come from the memory pool.
   */
  BOOL PoolAllocated;
  /**
   * Number of actual EVENT_CONTEXT stored in EventContext.
   * This is used as a shared buffer counter that is decremented when an event is processed.
   * When it reaches 0, the buffer is free or pushed to the memory pool.
   */
  LONG EventContextBatchCount;
  /**
   * Lazily allocated manual-reset event cached only for pooled batches
   * (PoolAllocated == TRUE); closed by FreeIoBatchBuffer and NULL on
   * non-pooled allocations.
   */
  HANDLE OverlappedEvent;
  /**
   * Explicit padding placing EventContext[0] at offset 64 on Win32 (40 bytes)
   * and x64/ARM64 (32 bytes) without adding __declspec(align(64)) (which would
   * trigger C4324 and over-align stack-allocated test instances).
   */
  UCHAR AlignPad[DOKAN_IO_BATCH_ALIGNMENT -
                 (sizeof(PDOKAN_INSTANCE) + sizeof(DWORD) + sizeof(BOOL) +
                  sizeof(BOOL) + sizeof(LONG) + sizeof(HANDLE))];
  /**
   * The actual buffer used to pull events from kernel.
   * It may contain multiple EVENT_CONTEXT depending on what the kernel has to offer right now.
   * A high activity will generate multiple EVENT_CONTEXT to be batched in a single pull.
   */
  EVENT_CONTEXT EventContext[1];
} DOKAN_IO_BATCH, *PDOKAN_IO_BATCH;

C_ASSERT(offsetof(DOKAN_IO_BATCH, EventContext) == DOKAN_IO_BATCH_ALIGNMENT);
C_ASSERT(((offsetof(DOKAN_IO_BATCH, EventContext) +
           DOKAN_EVENT_CONTEXT_V3_0_SIZE) %
          DOKAN_IO_BATCH_ALIGNMENT) == 0u);

/**
 * \struct DOKAN_IO_EVENT
 * \brief Dokan IO Event
 *
 * Use to track one of the even pulled by DOKAN_IO_BATCH while it is being processed by the FileSystem.
 * The EventContext is owned by the DOKAN_IO_BATCH and not this instance.
 */
typedef struct _DOKAN_IO_EVENT {
  /** Dokan instance linked to the event */
  PDOKAN_INSTANCE DokanInstance;
  /** Optional open information for the event context */
  PDOKAN_OPEN_INFO DokanOpenInfo;
  /**
   * Optional result of the event to send to the kernel.
   * Some events like Close() do not have a response.
   */
  PEVENT_INFORMATION EventResult;
  /** Size of the EventResult buffer to send to the kernel */
  ULONG EventResultSize;
  /**
   * Whether if EventResult was allocated from the memory pool.
   * Large events like FindFiles will allocate a specific buffer that will not come from the memory pool.
   */
  BOOL PoolAllocated;
  /** File information for the event context */
  DOKAN_FILE_INFO DokanFileInfo;
  /** The actual event pulled from the kernel. This buffer is not owned by the IoEvent. */
  PEVENT_CONTEXT EventContext;
  /**
   * The io batch that owns the lifetime of the EventContext.
   * When it is free, the EventContext of this IoEvent is no longer safe to access.
   */
  PDOKAN_IO_BATCH IoBatch;
  /**
   * Per-dispatch directory enumeration fill context (DOKAN_FILL_FIND_CONTEXT),
   * non-NULL only while FindFiles / FindFilesWithPattern is executing for this
   * event. Resolved by DokanFillFileData via DOKAN_FILE_INFO.DokanContext.
   */
  PVOID FillFindContext;
  /**
   * Per-dispatch stream enumeration fill context (DOKAN_FIND_STREAM_CONTEXT),
   * non-NULL only while FindStreams is executing for this event. Resolved by
   * DokanFillFindStreamData via DOKAN_FILE_INFO.DokanContext.
   */
  PVOID FillStreamContext;
  /**
   * TRUE when allocating EventResult failed and SendAndPullEventInformation
   * must send a stack-allocated fallback reply carrying FallbackStatus. Remains
   * FALSE for events that expect no kernel reply (such as IRP_MJ_CLOSE,
   * DOKAN_IRP_LOG_MESSAGE, and any SerialNumber == 0 notification).
   */
  BOOL HasFallbackStatus;
  /**
   * Dispatch error status sent when HasFallbackStatus is TRUE and EventResult
   * is NULL. Preserved as-is (including for IRP_MJ_CLEANUP, where kernel
   * DokanCompleteCleanup normalizes the outward IRP status to STATUS_SUCCESS
   * after checking whether user-mode Cleanup ran).
   */
  NTSTATUS FallbackStatus;
} DOKAN_IO_EVENT, *PDOKAN_IO_EVENT;

#define IOEVENT_RESULT_BUFFER_SIZE(ioEvent)                                    \
  ((ioEvent)->EventResultSize >= offsetof(EVENT_INFORMATION, Buffer)           \
       ? (ioEvent)->EventResultSize - offsetof(EVENT_INFORMATION, Buffer)      \
       : 0)


int DokanStart(_In_ PDOKAN_INSTANCE DokanInstance);

// Sets the calling thread's active per-instance log configuration (or NULL to
// route to the process-default DokanInit sink) and returns the previous pointer
// so callers restore it on scope exit.
const DOKAN_LOG_CONFIG *DokanSetThreadLogConfig(
    _In_opt_ const DOKAN_LOG_CONFIG *Config);

// Translates validated SDK DOKAN_OPTION_* bits into wire EVENT_START.Flags,
// forwarding DOKAN_OPTION_PRIVATE_MASK (bits 56..63) unchanged and keeping
// DOKAN_OPTION_DEBUG, DOKAN_OPTION_STDERR, and DOKAN_OPTION_NETWORK out of
// EVENT_START.Flags.
ULONG64 DokanBuildEventStartFlags(_In_ ULONG64 Options,
                                  _In_ BOOL AllowIpcBatching,
                                  _In_ BOOL DriveLetterInUse);

// Translates wire EVENT_MOUNT_POINT_INFO.MountOptions (DOKAN_EVENT_*) and Type
// into SDK DOKAN_OPTION_* bits: maps wire bits 0..9 explicitly, drops wire-only
// bits 10..12, maps bits 13..55 1:1 (masking out SDK-only bit 18, which is
// reserved-zero on the wire), preserves DOKAN_OPTION_PRIVATE_MASK (bits 56..63)
// unchanged, and sets DOKAN_OPTION_NETWORK when Type is
// DOKAN_NETWORK_FILE_SYSTEM.
ULONG64 DokanTranslateMountOptions(_In_ ULONG64 WireFlags, _In_ ULONG Type);

// Validates and decodes a raw FSCTL_EVENT_MOUNTPOINT_LIST buffer of packed
// EVENT_MOUNT_POINT_INFO entries into a single calloc-allocated arena of
// 8-byte-aligned DOKAN_MOUNT_POINT_INFO entries and their NUL-terminated
// strings (released via DokanReleaseMountPointList / free). Strips any leading
// "\DosDevices\" prefix (ASCII case-insensitive, turning "\DosDevices\X:" into
// "X:\"). Returns a non-NULL zeroed sentinel with *OutCount == 0 when no
// entries match. On error, sets *OutCount = 0 (when non-NULL), calls
// SetLastError (ERROR_INVALID_PARAMETER, ERROR_INVALID_DATA, or
// ERROR_OUTOFMEMORY), and returns NULL.
PCDOKAN_MOUNT_POINT_INFO DokanDecodeMountPointList(
    _In_reads_bytes_opt_(ReturnedLength) const UCHAR *Raw,
    _In_ ULONG ReturnedLength, _In_ BOOL UncOnly, _Out_ PULONG OutCount);

BOOL SendToDevice(LPCWSTR DeviceName, DWORD IoControlCode, PVOID InputBuffer,
                  ULONG InputLength, PVOID OutputBuffer, ULONG OutputLength,
                  PULONG ReturnedLength);

DWORD SendOverlappedDeviceIoControl(
    _In_ HANDLE Device, _In_ DWORD IoControlCode,
    _In_reads_bytes_opt_(InputLength) PVOID InputBuffer, _In_ DWORD InputLength,
    _Out_writes_bytes_opt_(OutputLength) PVOID OutputBuffer,
    _In_ DWORD OutputLength, _Inout_opt_ PDOKAN_IO_BATCH IoBatch,
    _Out_opt_ PDWORD BytesReturned);

// Validates a single outbound EVENT_CONTEXT frame inside RemainingBytes
// (8-byte-aligned Length in [DOKAN_EVENT_CONTEXT_V3_0_SIZE, RemainingBytes] and
// DOKAN_EVENT_CONTEXT_V3_0_SIZE <= HeaderSize <= Length).
BOOL DokanValidateEventContextFrame(_In_reads_bytes_opt_(RemainingBytes)
                                        const EVENT_CONTEXT *Context,
                                    _In_ size_t RemainingBytes,
                                    _Out_ size_t *OutAdvance);

// Validates an EVENT_CONTEXT-relative trailing slice [Offset, Offset + Length)
// against Context->HeaderSize (>= DOKAN_EVENT_CONTEXT_V3_0_SIZE) and
// Context->Length. Empty slices (Length == 0) require Offset == 0 and set
// *OutPtr to NULL. Non-empty slices require Offset >= HeaderSize, power-of-two
// Alignment satisfied by both Context and Offset, and fit inside
// Context->Length without overflow.
BOOL DokanResolveEventContextSlice(
    _In_opt_ const EVENT_CONTEXT *Context, _In_ ULONG Offset, _In_ ULONG Length,
    _In_ ULONG Alignment, _Outptr_result_maybenull_ const VOID **OutPtr);

// Validates and decodes all variable-length slices of an IRP_MJ_CREATE
// EVENT_CONTEXT (optional self-relative SecurityDescriptor, optional
// ObjectName/ObjectType DOKAN_UNICODE_STRING_INTERMEDIATE slots, and non-empty
// NUL-terminated UTF-16 FileName), enforcing EVENT_CONTEXT-relative offsets
// (>= HeaderSize, 0 iff absent) and pairwise non-overlap so callers may safely
// normalize *OutFileName in place. Zeroes outputs on failure.
BOOL DokanDecodeCreateEventPayload(
    _Inout_opt_ PEVENT_CONTEXT EventContext,
    _Out_ PDOKAN_IO_SECURITY_CONTEXT OutSecurityContext,
    _Outptr_result_maybenull_ PWCHAR *OutFileName);

// Validates and copies the counted UTF-16 search pattern from an
// IRP_MJ_DIRECTORY_CONTROL EVENT_CONTEXT into a NUL-terminated string, using
// StackBuffer when it fits (including trailing NUL) and malloc otherwise. When
// SearchPatternLength == 0 (and SearchPatternOffset == 0), sets *OutPattern and
// *OutHeapPattern to NULL and returns STATUS_SUCCESS. On success, the caller
// must call free(*OutHeapPattern) when non-NULL.
NTSTATUS DokanCopyDirectorySearchPattern(
    _In_opt_ const EVENT_CONTEXT *EventContext,
    _Out_writes_opt_(StackCapacityChars) PWCHAR StackBuffer,
    _In_ size_t StackCapacityChars,
    _Outptr_result_maybenull_ LPCWSTR *OutPattern,
    _Outptr_result_maybenull_ PWCHAR *OutHeapPattern);

_Success_(return != FALSE) BOOL
    GetRawDeviceName(_In_opt_z_ LPCWSTR DeviceName,
                     _Out_writes_z_(DestinationBufferSizeInElements)
                         LPWSTR DestinationBuffer,
                     _In_ rsize_t DestinationBufferSizeInElements);

LARGE_INTEGER DokanResolveChangeTime(LARGE_INTEGER ChangeTime,
                                     LARGE_INTEGER LastWriteTime);

LARGE_INTEGER DokanResolveAllocationSize(LARGE_INTEGER AllocationSize,
                                         LARGE_INTEGER EndOfFile,
                                         PDOKAN_OPTIONS DokanOptions);

// Returns TRUE when every byte in Bytes[Start, End) is zero (including when
// Start >= End). Callers must ensure Bytes is readable through End.
BOOL DokanIsZeroByteRange(const UCHAR *Bytes, size_t Start, size_t End);

// Validates a DOKAN_FILE_INFORMATION populated by a successful
// GetFileInformation call: rejects unknown Flags bits and rejects a non-zero
// EffectiveAccess when DOKAN_FILE_INFO_HAS_EFFECTIVE_ACCESS is clear.
BOOL DokanValidateFileInformation(
    _In_opt_ const DOKAN_FILE_INFORMATION *FileInfo);

ACCESS_MASK DokanResolveEffectiveAccess(ULONG Flags,
                                        ACCESS_MASK EffectiveAccess);

VOID DokanFillFileId128(ULONG64 FileIndex, FILE_ID_128 *FileId);

VOID DokanCacheVolumeSerialNumber(PDOKAN_INSTANCE DokanInstance,
                                  ULONG64 VolumeSerialNumber);

NTSTATUS DokanGetCachedVolumeSerialNumber(PDOKAN_IO_EVENT IoEvent,
                                          PULONG64 VolumeSerialNumber);

BOOL DokanMount(PDOKAN_INSTANCE DokanInstance,
                PDOKAN_OPTIONS DokanOptions);

BOOL IsMountPointDriveLetter(LPCWSTR mountPoint);

BOOL IsValidDriveLetter(WCHAR DriveLetter);

WCHAR ToUpperAsciiDriveLetter(WCHAR DriveLetter);

VOID EventCompletion(PDOKAN_IO_EVENT EventInfo);

VOID FreeIoEventResult(PEVENT_INFORMATION EventResult, ULONG EventResultSize,
                       BOOL PoolAllocated);

// Sends IoEvent's allocated EventResult or recorded stack fallback error reply,
// releases IoEvent and its IoBatch (when non-NULL) if ReleaseBatchBuffers is
// TRUE (otherwise clears reply state on IoEvent), and pulls the next batch when
// IoBatch is non-NULL. Returns ERROR_INVALID_PARAMETER when both IoEvent and
// IoBatch are NULL. When IoBatch is NULL, sends any pending reply with
// DOKAN_EVENT_INFO_NO_PULL (PullEventTimeoutMs == 0) without waiting or
// pulling, supplying a 128-byte stack output buffer on successful
// DOKAN_EVENT_INFO_CREATE_REPLY frames and dispatching any returned inline
// DOKAN_IRP_ORPHAN_CREATE frame via ReleaseDokanOpenInfo; or skips the IOCTL
// and returns ERROR_SUCCESS when there is no pending reply. Non-main threads
// with no pending reply also skip the IOCTL, set
// IoBatch->NumberOfBytesTransferred to 0, and return ERROR_SUCCESS.
DWORD SendAndPullEventInformation(_Inout_opt_ PDOKAN_IO_EVENT IoEvent,
                                  _Inout_opt_ PDOKAN_IO_BATCH IoBatch,
                                  _In_ BOOL ReleaseBatchBuffers);

// Releases an unqueued IoEvent (and its IoBatch reference) when non-NULL, plus
// one IoBatch reference for each of the RemainingFrames (>= 0) unpopped frames.
// When IoEvent is non-NULL, IoEvent->IoBatch must equal IoBatch. Callers must
// not access IoEvent or IoBatch afterward because either may be recycled or
// freed.
VOID DokanRetireRemainingBatch(_Inout_ PDOKAN_IO_BATCH IoBatch,
                               _Inout_opt_ PDOKAN_IO_EVENT IoEvent,
                               _In_ LONG RemainingFrames);

// Handles PopIoBatchBuffer() failure: sends any pending reply on IoEvent
// without pulling (releasing IoEvent, its IoBatch when non-NULL, and any
// allocated EventResult), initiates kernel release via SendReleaseIRP, and
// calls OnDeviceIoCtlFailed with ERROR_OUTOFMEMORY. When IoEvent is non-NULL,
// IoEvent->DokanInstance must equal DokanInstance, and callers must not access
// IoEvent afterward.
VOID DokanHandleMissingIoBatch(_Inout_ PDOKAN_INSTANCE DokanInstance,
                               _Inout_opt_ PDOKAN_IO_EVENT IoEvent);

// Handles PopIoEventBuffer() failure while dispatching IoBatch: dispatches any
// remaining DOKAN_IRP_ORPHAN_CREATE frames starting at NextContext (when
// non-NULL) using a stack DOKAN_IO_EVENT before retiring the RemainingFrames
// (> 0) unpopped batch references, then initiates kernel release via
// SendReleaseIRP and calls OnDeviceIoCtlFailed with ERROR_OUTOFMEMORY.
// IoBatch->DokanInstance must equal DokanInstance, and callers must not access
// IoBatch afterward.
VOID DokanHandleMissingIoEvent(_Inout_ PDOKAN_INSTANCE DokanInstance,
                               _Inout_ PDOKAN_IO_BATCH IoBatch,
                               _In_opt_ PEVENT_CONTEXT NextContext,
                               _In_ LONG RemainingFrames);

// Returns TRUE when IoEvent has an allocated EventResult or a recorded fallback
// error status waiting to be sent to the kernel.
BOOL DokanHasPendingEventReply(_In_opt_ const DOKAN_IO_EVENT *IoEvent);

BOOL DokanTryGetEventInformationLength(ULONG BufferSize,
                                       PULONG EventInfoLength);

// Resolves IoEvent->EventContext->Context against OpenTable and populates
// IoEvent->DokanOpenInfo and IoEvent->DokanFileInfo. Skips lookup and returns
// TRUE for DOKAN_IRP_LOG_MESSAGE; skips lookup and returns FALSE for any other
// SerialNumber == 0 event except IRP_MJ_CLOSE and DOKAN_IRP_ORPHAN_CREATE
// (unknown notifications and unexpected serial-0 reply-expecting IRPs);
// requires SerialNumber == 0 for DOKAN_IRP_ORPHAN_CREATE and Context == 0 for
// IRP_MJ_CREATE; allows Context == 0 otherwise only for
// IRP_MJ_QUERY_VOLUME_INFORMATION; removes and transfers the table reference
// for IRP_MJ_CLOSE and (when OriginalSerialNumber matches CreateSerialNumber)
// DOKAN_IRP_ORPHAN_CREATE; and acquires a reference for all other IRPs. Returns
// FALSE when the OpenId is invalid, mismatched, or already closed.
BOOL DokanSetupIoEventForProcessing(PDOKAN_IO_EVENT IoEvent);

// Handles an event for which DokanSetupIoEventForProcessing returned FALSE.
// Logs and ignores IRP_MJ_CLOSE, DOKAN_IRP_ORPHAN_CREATE, and any
// SerialNumber == 0 notification without replying; otherwise replies with
// STATUS_INVALID_PARAMETER for IRP_MJ_CREATE (with
// DOKAN_EVENT_INFO_CREATE_REPLY) or STATUS_INVALID_HANDLE for all other IRPs,
// with reply Context set to 0 (including stack-allocated fallback replies on
// default-pool allocation failure).
VOID DokanRejectInvalidOpenId(PDOKAN_IO_EVENT IoEvent);

// Handles an unsupported EVENT_CONTEXT.MajorFunction. Logs and releases any
// acquired DokanOpenInfo without replying when SerialNumber == 0; otherwise
// replies with STATUS_INVALID_PARAMETER (or releases DokanOpenInfo and records
// fallback STATUS_INSUFFICIENT_RESOURCES on default-pool allocation failure).
VOID HandleUnknownEvent(PDOKAN_IO_EVENT IoEvent);

// Replies with Status using a default result buffer and calls EventCompletion.
// When default-pool allocation fails, calls ReleaseDokanOpenInfo and records
// Status as a fallback error on IoEvent so SendAndPullEventInformation sends a
// stack-allocated error reply (kernel DokanCompleteCleanup normalizes the
// outward IRP_MJ_CLEANUP status to STATUS_SUCCESS after accounting).
VOID DokanCompleteDispatchError(PDOKAN_IO_EVENT IoEvent, NTSTATUS Status);

// Allocates and initializes IoEvent->EventResult. On failure, releases FileName
// (if non-NULL), replies with STATUS_INVALID_PARAMETER on uint32 overflow or
// STATUS_INSUFFICIENT_RESOURCES on non-default allocation failure when a
// default result buffer is available (otherwise calls ReleaseDokanOpenInfo and
// records the fallback error status on IoEvent for a stack-allocated reply),
// and returns FALSE.
BOOL DokanPrepareDispatchResult(PDOKAN_IO_EVENT IoEvent, ULONG SizeOfEventInfo,
                                BOOL UseExtraMemoryPool,
                                BOOL ClearNonPoolBuffer,
                                _In_opt_ PDOKAN_SHARED_FILENAME FileName);

NTSTATUS DefaultGetFileSecurity(LPCWSTR FileName,
                                PSECURITY_INFORMATION SecurityInformation,
                                PSECURITY_DESCRIPTOR SecurityDescriptor,
                                ULONG BufferLength, PULONG LengthNeeded,
                                PDOKAN_FILE_INFO DokanFileInfo);

VOID DispatchDirectoryInformation(PDOKAN_IO_EVENT IoEvent);

VOID DispatchQueryInformation(PDOKAN_IO_EVENT IoEvent);

VOID DispatchQueryVolumeInformation(PDOKAN_IO_EVENT IoEvent);

VOID DispatchSetInformation(PDOKAN_IO_EVENT IoEvent);

VOID DispatchRead(PDOKAN_IO_EVENT IoEvent);

VOID DispatchWrite(PDOKAN_IO_EVENT IoEvent);

VOID DispatchCreate(PDOKAN_IO_EVENT IoEvent);

VOID DispatchClose(PDOKAN_IO_EVENT IoEvent);

VOID DispatchCleanup(PDOKAN_IO_EVENT IoEvent);

VOID DispatchFlush(PDOKAN_IO_EVENT IoEvent);

VOID DispatchLock(PDOKAN_IO_EVENT IoEvent);

VOID DispatchQuerySecurity(PDOKAN_IO_EVENT IoEvent);

VOID DispatchSetSecurity(PDOKAN_IO_EVENT IoEvent);

BOOL SendReleaseIRP(LPCWSTR DeviceName);

BOOL SendGlobalReleaseIRP(LPCWSTR MountPoint);

// Forces the driver to clean up stale mount points left behind after a dirty
// unmount so they become available for a new mount (internal, unexported).
BOOL DokanMountPointsCleanUp(VOID);

VOID CheckFileName(LPWSTR FileName);

DOKAN_UPCASE_WCHAR_FN DokanGetUpcaseUnicodeCharFn(VOID);

PDOKAN_SHARED_FILENAME DokanOpenInfoAcquireFileName(
    _In_opt_ PDOKAN_OPEN_INFO OpenInfo);

PDOKAN_SHARED_FILENAME DokanAcquireEventFileNameOrFail(PDOKAN_IO_EVENT IoEvent);

BOOL DokanIsVolumeRootPath(_In_opt_ LPCWSTR FileName);

// Open-info release implementation (dokan_event_result.c), including deferred
// CloseFile and orphan Cleanup/CloseFile teardown when RefCount hits 0.
VOID DokanReleaseOpenInfo(PDOKAN_IO_EVENT IoEvent);

// Production entry point (dokan.c) forwarding to DokanReleaseOpenInfo; kept as
// a separate link seam so unit tests can intercept releases.
VOID ReleaseDokanOpenInfo(PDOKAN_IO_EVENT IoEvent);

VOID OnDeviceIoCtlFailed(PDOKAN_INSTANCE DokanInstance, DWORD Result);

VOID DokanNotifyUnmounted(PDOKAN_INSTANCE DokanInstance);

HANDLE DokanOpenRequestorTokenForEvent(_In_ PDOKAN_IO_EVENT IoEvent);

#ifdef __cplusplus
}
#endif

#endif // DOKANI_H_
