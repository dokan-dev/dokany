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

#ifndef PUBLIC_H_
#define PUBLIC_H_

#ifndef DOKAN_MAJOR_API_VERSION
#define DOKAN_MAJOR_API_VERSION L"3"
#endif

#ifndef MAX_PATH
#define MAX_PATH 260
#endif

#define DOKAN_DRIVER_VERSION 0x0000300
#define DOKAN_DRIVER_MINOR_VERSION 0u
#define DOKAN_SUPPORTED_FEATURES 0ULL

// Maximum byte size of an inline outbound EVENT_CONTEXT frame (must remain a
// multiple of 8 so 8-byte-rounded frame lengths never cross this threshold).
#define EVENT_CONTEXT_MAX_SIZE (1024 * 32)
// Arbitrary upper bound on the variable-length trailing security descriptor
// slice carried in EVENT_START.
#ifndef VOLUME_SECURITY_DESCRIPTOR_MAX_SIZE
#define VOLUME_SECURITY_DESCRIPTOR_MAX_SIZE (1024 * 16)
#endif

// Custom FSCTL function-code ranges for CTL_CODE(FILE_DEVICE_FILE_SYSTEM, ...).
// Codes 0x900..0x9FF are reserved for implementation-private extensions and are
// never assigned by the standard driver contract.
#define DOKAN_FSCTL_UPSTREAM_MIN 0x800u
#define DOKAN_FSCTL_UPSTREAM_MAX 0x8FFu
#define DOKAN_FSCTL_PRIVATE_MIN 0x900u
#define DOKAN_FSCTL_PRIVATE_MAX 0x9FFu

#define FSCTL_GET_VERSION \
  CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define FSCTL_SET_DEBUG_MODE \
  CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define FSCTL_EVENT_RELEASE \
  CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 0x804, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define FSCTL_EVENT_START \
  CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 0x805, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define FSCTL_EVENT_WRITE \
  CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 0x806, METHOD_OUT_DIRECT, FILE_ANY_ACCESS)

#define FSCTL_RESET_TIMEOUT \
  CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 0x80B, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define FSCTL_GET_ACCESS_TOKEN \
  CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 0x80C, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define FSCTL_EVENT_MOUNTPOINT_LIST \
  CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 0x80D, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define FSCTL_MOUNTPOINT_CLEANUP                                               \
  CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 0x80E, METHOD_BUFFERED, FILE_ANY_ACCESS)

// DeviceIoControl code sent on a direct disk control handle (or network
// redirector volume control handle) to activate keepalive unmount-on-close.
#define FSCTL_ACTIVATE_KEEPALIVE                                               \
  CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 0x80F, METHOD_BUFFERED, FILE_ANY_ACCESS)

// DeviceIoControl code to retrieve VOLUME_LABEL as a NUL-terminated UTF-16
// string.
#define FSCTL_VOLUME_LABEL \
  CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 0x810, METHOD_BUFFERED, FILE_ANY_ACCESS)

// DeviceIoControl code to retrieve the VOLUME_METRICS struct for the targeted
// volume.
#define FSCTL_GET_VOLUME_METRICS \
  CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 0x811, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define FSCTL_EVENT_PROCESS_N_PULL                                                     \
  CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 0x812, METHOD_BUFFERED, FILE_ANY_ACCESS)

// DeviceIoControl code sent on a direct disk control handle (or network
// redirector volume control handle) to emit a path change notification.
#define FSCTL_NOTIFY_PATH \
  CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 0x813, METHOD_BUFFERED, FILE_ANY_ACCESS)

// DeviceIoControl code sent on the global control device by a privileged caller
// to unload the driver once all mounts, open handles, and work items have
// drained.
#define FSCTL_UNLOAD \
  CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 0x814, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define DRIVER_FUNC_INSTALL 0x01
#define DRIVER_FUNC_REMOVE 0x02

#define DOKAN_MOUNTED 1
#define DOKAN_USED 2
#define DOKAN_START_FAILED 3

#define DOKAN_DEVICE_MAX 10

#define DOKAN_DEFAULT_SECTOR_SIZE 512
#define DOKAN_DEFAULT_ALLOCATION_UNIT_SIZE 512
#define DOKAN_DEFAULT_DISK_SIZE 1024 * 1024 * 1024

// used in CCB->Flags and FCB->Flags
#define DOKAN_FILE_DIRECTORY 1
#define DOKAN_FILE_DELETED 2
#define DOKAN_FILE_OPENED 4
#define DOKAN_DIR_MATCH_ALL 8
#define DOKAN_DELETE_ON_CLOSE 16
#define DOKAN_PAGING_IO 32
#define DOKAN_SYNCHRONOUS_IO 64
#define DOKAN_WRITE_TO_END_OF_FILE 128
#define DOKAN_NOCACHE 256
#define DOKAN_RETRY_CREATE 512
#define DOKAN_EVER_USED_IN_NOTIFY_LIST 1024
#define DOKAN_FILE_CHANGE_LAST_WRITE 2048
#define DOKAN_FCB_STATE_DELETE_PENDING 4096

// used in DOKAN_START->DeviceType
#define DOKAN_DISK_FILE_SYSTEM 0
#define DOKAN_NETWORK_FILE_SYSTEM 1

// The minimum FCB garbage collection interval, below which the parameter is
// ignored (instantaneous deletion with an interval of 0 is more efficient than
// using the machinery with a tight interval).
#define MIN_FCB_GARBAGE_COLLECTION_INTERVAL 500

/*
 * This structure is used for copying UNICODE_STRING from the kernel mode driver
 * into the user mode driver.
 * https://msdn.microsoft.com/en-us/library/windows/hardware/ff564879(v=vs.85).aspx
 */
typedef struct _DOKAN_UNICODE_STRING_INTERMEDIATE {
  USHORT Length;
  USHORT MaximumLength;
  WCHAR Buffer[1];
} DOKAN_UNICODE_STRING_INTERMEDIATE, *PDOKAN_UNICODE_STRING_INTERMEDIATE;

/*
 * This structure is used for sending notify path information from the user mode
 * driver to the kernel mode driver. See below links for parameter details for
 * CompletionFilter and Action, and FsRtlNotifyFullReportChange call.
 * https://msdn.microsoft.com/en-us/library/windows/hardware/ff547026(v=vs.85).aspx
 * https://msdn.microsoft.com/en-us/library/windows/hardware/ff547041(v=vs.85).aspx
 */
typedef struct _DOKAN_NOTIFY_PATH_INTERMEDIATE {
  ULONG CompletionFilter;
  ULONG Action;
  USHORT Length;
  WCHAR Buffer[1];
} DOKAN_NOTIFY_PATH_INTERMEDIATE, *PDOKAN_NOTIFY_PATH_INTERMEDIATE;

/*
 * This structure is used for copying ACCESS_STATE from the kernel mode driver
 * into the user mode driver.
 * https://msdn.microsoft.com/en-us/library/windows/hardware/ff538840(v=vs.85).aspx
*/
typedef struct _DOKAN_ACCESS_STATE_INTERMEDIATE {
  BOOLEAN SecurityEvaluated;
  BOOLEAN GenerateAudit;
  BOOLEAN GenerateOnClose;
  BOOLEAN AuditPrivileges;
  ULONG Flags;
  ACCESS_MASK RemainingDesiredAccess;
  ACCESS_MASK PreviouslyGrantedAccess;
  ACCESS_MASK OriginalDesiredAccess;

  // Offset from the beginning of this structure to a SECURITY_DESCRIPTOR
  // if 0 that means there is no security descriptor
  ULONG SecurityDescriptorOffset;

  // Offset from the beginning of this structure to a
  // DOKAN_UNICODE_STRING_INTERMEDIATE
  ULONG UnicodeStringObjectNameOffset;

  // Offset from the beginning of this structure to a
  // DOKAN_UNICODE_STRING_INTERMEDIATE
  ULONG UnicodeStringObjectTypeOffset;
} DOKAN_ACCESS_STATE_INTERMEDIATE, *PDOKAN_ACCESS_STATE_INTERMEDIATE;

/*
 * This structure is used for copying IO_SECURITY_CONTEXT from the kernel mode
 * driver into the user mode driver.
 * https://msdn.microsoft.com/en-us/library/windows/hardware/ff550613(v=vs.85).aspx
 */
typedef struct _DOKAN_IO_SECURITY_CONTEXT_INTERMEDIATE {
  DOKAN_ACCESS_STATE_INTERMEDIATE AccessState;
  ACCESS_MASK DesiredAccess;
} DOKAN_IO_SECURITY_CONTEXT_INTERMEDIATE,
    *PDOKAN_IO_SECURITY_CONTEXT_INTERMEDIATE;

typedef struct _CREATE_CONTEXT {
  DOKAN_IO_SECURITY_CONTEXT_INTERMEDIATE SecurityContext;
  ULONG FileAttributes;
  ULONG CreateOptions;
  ULONG ShareAccess;
  ULONG FileNameLength;

  // Offset from the beginning of this structure to the string
  ULONG FileNameOffset;

  // Monotonic per-mount FCB identifier (starts at 1).
  ULONG64 FcbId;
} CREATE_CONTEXT, *PCREATE_CONTEXT;

typedef struct _CLEANUP_CONTEXT {
  ULONG Reserved;
} CLEANUP_CONTEXT, *PCLEANUP_CONTEXT;

typedef struct _CLOSE_CONTEXT {
  ULONG Reserved;
} CLOSE_CONTEXT, *PCLOSE_CONTEXT;

typedef struct _DIRECTORY_CONTEXT {
  ULONG FileInformationClass;
  ULONG FileIndex;
  ULONG BufferLength;
  ULONG SearchPatternLength;
  ULONG SearchPatternOffset;
  WCHAR SearchPatternBase[1];
} DIRECTORY_CONTEXT, *PDIRECTORY_CONTEXT;

typedef struct _READ_CONTEXT {
  LARGE_INTEGER ByteOffset;
  ULONG BufferLength;
} READ_CONTEXT, *PREAD_CONTEXT;

typedef struct _WRITE_CONTEXT {
  LARGE_INTEGER ByteOffset;
  ULONG BufferLength;
  ULONG BufferOffset;
  // Total 8-byte-rounded byte size of the staged EVENT_CONTEXT frame to fetch
  // via FSCTL_EVENT_WRITE, or 0 for inline writes.
  ULONG RequestLength;
} WRITE_CONTEXT, *PWRITE_CONTEXT;

typedef struct _FILEINFO_CONTEXT {
  ULONG FileInformationClass;
  ULONG BufferLength;
} FILEINFO_CONTEXT, *PFILEINFO_CONTEXT;

typedef struct _SETFILE_CONTEXT {
  ULONG FileInformationClass;
  ULONG BufferLength;
  ULONG BufferOffset;
} SETFILE_CONTEXT, *PSETFILE_CONTEXT;

typedef struct _VOLUME_CONTEXT {
  ULONG FsInformationClass;
  ULONG BufferLength;
} VOLUME_CONTEXT, *PVOLUME_CONTEXT;

typedef struct _LOCK_CONTEXT {
  LARGE_INTEGER ByteOffset;
  LARGE_INTEGER Length;
  ULONG Key;
} LOCK_CONTEXT, *PLOCK_CONTEXT;

typedef struct _FLUSH_CONTEXT {
  ULONG Reserved;
} FLUSH_CONTEXT, *PFLUSH_CONTEXT;

typedef struct _UNMOUNT_CONTEXT {
  WCHAR DeviceName[64];
  ULONG Option;
} UNMOUNT_CONTEXT, *PUNMOUNT_CONTEXT;

typedef struct _SECURITY_CONTEXT {
  SECURITY_INFORMATION SecurityInformation;
  ULONG BufferLength;
} SECURITY_CONTEXT, *PSECURITY_CONTEXT;

typedef struct _SET_SECURITY_CONTEXT {
  SECURITY_INFORMATION SecurityInformation;
  ULONG BufferLength;
  ULONG BufferOffset;
} SET_SECURITY_CONTEXT, *PSET_SECURITY_CONTEXT;

// Outbound event frame delivered to userland via FSCTL_EVENT_PROCESS_N_PULL
// (and FSCTL_EVENT_WRITE for large writes). Length is always >=
// sizeof(EVENT_CONTEXT) and rounded up to an 8-byte boundary (with trailing
// padding bytes zeroed) so consecutive batched frames in a pull buffer are
// naturally 8-byte aligned. Per-operation payload length fields (such as
// Operation.Write.BufferLength and Operation.Create.FileNameLength) carry the
// exact unpadded byte counts.
typedef struct _EVENT_CONTEXT {
  ULONG Length;
  ULONG MountId;
  ULONG SerialNumber;
  ULONG ProcessId;
  UCHAR MajorFunction;
  UCHAR MinorFunction;
  ULONG Flags;
  ULONG FileFlags;
  ULONG64 Context;
  union {
    DIRECTORY_CONTEXT Directory;
    READ_CONTEXT Read;
    WRITE_CONTEXT Write;
    FILEINFO_CONTEXT File;
    CREATE_CONTEXT Create;
    CLOSE_CONTEXT Close;
    SETFILE_CONTEXT SetFile;
    CLEANUP_CONTEXT Cleanup;
    LOCK_CONTEXT Lock;
    VOLUME_CONTEXT Volume;
    FLUSH_CONTEXT Flush;
    UNMOUNT_CONTEXT Unmount;
    SECURITY_CONTEXT Security;
    SET_SECURITY_CONTEXT SetSecurity;
  } Operation;
} EVENT_CONTEXT, *PEVENT_CONTEXT;

// The output from FSCTL_GET_VOLUME_METRICS.
typedef struct _VOLUME_METRICS {
  ULONG StructSize;
  ULONG Reserved;
  ULONG64 NormalFcbGarbageCollectionCycles;
  // A "cycle" can consist of multiple "passes".
  ULONG64 NormalFcbGarbageCollectionPasses;
  ULONG64 ForcedFcbGarbageCollectionPasses;
  ULONG64 FcbAllocations;
  ULONG64 FcbDeletions;
  // A "cancellation" is when a single FCB's garbage collection gets canceled.
  ULONG64 FcbGarbageCollectionCancellations;
  // Number of IRPs with a too large buffer that could not be registered for
  // being forward to userland.
  ULONG64 LargeIRPRegistrationCanceled;
  // Number of successful FSCTL_VOLUME_LABEL requests.
  ULONG64 FsctlVolumeLabelCount;
} VOLUME_METRICS, *PVOLUME_METRICS;

#define WRITE_MAX_SIZE                                                         \
  (EVENT_CONTEXT_MAX_SIZE - sizeof(EVENT_CONTEXT) - 256 * sizeof(WCHAR))

#define DOKAN_EVENT_INFO_MIN_BUFFER_SIZE 8
#define DOKAN_EVENT_INFO_DEFAULT_BUFFER_SIZE (1024 * 4)

// Flags for EVENT_INFORMATION.Flags.
// Performs a non-blocking pull (or arm-only probe when OutputBufferLength == 0)
// in FSCTL_EVENT_PROCESS_N_PULL without waiting on the kernel event queue.
// Non-zero OutputBufferLength below sizeof(EVENT_CONTEXT) fails with
// STATUS_BUFFER_TOO_SMALL before completing any reply; without this flag,
// OutputBufferLength below sizeof(EVENT_CONTEXT) skips waiting and returns
// STATUS_SUCCESS with 0 bytes after completing any reply. When
// OutputBufferLength >= sizeof(EVENT_CONTEXT) is smaller than every queued
// event (on either non-blocking or blocking pulls, including parked IRPs), the
// IRP completes with STATUS_BUFFER_TOO_SMALL and 0 bytes after any reply frame
// has already been applied, leaving the events queued for a larger pull.
#define DOKAN_EVENT_INFO_NONBLOCKING 1u

// Reply frame sent to the driver (and returned by FSCTL_GET_ACCESS_TOKEN).
// StructSize covers the fixed header plus any inline payload (minimum
// FIELD_OFFSET(EVENT_INFORMATION, Buffer)). In batched replies, non-final
// frames advance to the next 8-byte boundary, entries must have non-decreasing
// non-zero SerialNumber, and SerialNumber == 0 denotes a header-only control
// message with no reply. Context is consumed only on IRP_MJ_CREATE replies:
// the driver stores it once on the open's CCB and echoes it in subsequent
// EVENT_CONTEXT.Context frames until IRP_MJ_CLOSE. All other replies ignore
// Context (callers may echo EVENT_CONTEXT.Context or set 0). BufferLength must
// fit in StructSize - Buffer offset except for IRP_MJ_WRITE (bytes written) and
// IRP_MJ_QUERY_SECURITY with STATUS_BUFFER_OVERFLOW (required descriptor size).
typedef struct _EVENT_INFORMATION {
  ULONG StructSize;
  ULONG SerialNumber;
  NTSTATUS Status;
  ULONG Flags;
  ULONG64 Context;
  ULONG BufferLength;
  ULONG PullEventTimeoutMs;
  union {
    struct {
      ULONG Index;
    } Directory;
    struct {
      ULONG Flags;
      ULONG Information;
    } Create;
    struct {
      LARGE_INTEGER CurrentByteOffset;
    } Read;
    struct {
      LARGE_INTEGER CurrentByteOffset;
    } Write;
    struct {
      UCHAR DeletePending;
    } Delete;
    struct {
      ULONG Timeout;
    } ResetTimeout;
    struct {
      ULONG64 Handle;
    } AccessToken;
    ULONG64 Reserved[4];
  } Operation;
  // Reserved for future 3.x reply fields; ignored by 3.0.0, callers should
  // zero-initialize.
  ULONG64 Reserved[8];
  UCHAR Buffer[DOKAN_EVENT_INFO_MIN_BUFFER_SIZE];
} EVENT_INFORMATION, *PEVENT_INFORMATION;

// By default we pool EVENT_INFORMATION objects with a 4k buffer (1 page) as most read/writes are this size
// or smaller
#define DOKAN_EVENT_INFO_DEFAULT_SIZE                                          \
  (FIELD_OFFSET(EVENT_INFORMATION, Buffer) +                                   \
   DOKAN_EVENT_INFO_DEFAULT_BUFFER_SIZE)

// Dokan mount options (64-bit wire bitmask in EVENT_START.Flags and
// EVENT_MOUNT_POINT_INFO.MountOptions).
#define DOKAN_EVENT_ALTERNATIVE_STREAM_ON 1ULL
#define DOKAN_EVENT_WRITE_PROTECT (1ULL << 1)
#define DOKAN_EVENT_REMOVABLE (1ULL << 2)
// Use Windows Mount Manager; rejected with STATUS_INVALID_PARAMETER when
// combined with DOKAN_NETWORK_FILE_SYSTEM.
#define DOKAN_EVENT_MOUNT_MANAGER (1ULL << 3)
#define DOKAN_EVENT_CURRENT_SESSION (1ULL << 4)
#define DOKAN_EVENT_FILELOCK_USER_MODE (1ULL << 5)
// CaseSenitive FileName: NTFS can look to be case-insensitive
// but in some situation it can also be case-sensitive :
// * NTFS keep the filename casing used during Create internally.
// * Open "MyFile" on NTFS can open "MYFILE" if it exists.
// * FILE_FLAG_POSIX_SEMANTICS (IRP_MJ_CREATE: SL_CASE_SENSITIVE)
//   can be used during Create to make the lookup case-sensitive.
// * Since Win10, NTFS can have specific directories
//   case-sensitive / insensitive, even if the device tags says otherwise.
// Dokan choose to support case-sensitive or case-insensitive filesystem
// but not those NTFS specific scenarios.
#define DOKAN_EVENT_CASE_SENSITIVE (1ULL << 6)
// Enables unmounting of network drives via file explorer
#define DOKAN_EVENT_ENABLE_NETWORK_UNMOUNT (1ULL << 7)
// Forwards global and per-volume driver logs to user mode; requires a
// privileged caller (DokanIsCallerPrivileged), returning STATUS_ACCESS_DENIED
// otherwise.
#define DOKAN_EVENT_DISPATCH_DRIVER_LOGS (1ULL << 8)
#define DOKAN_EVENT_ALLOW_IPC_BATCHING (1ULL << 9)
#define DOKAN_EVENT_DRIVE_LETTER_IN_USE (1ULL << 10)
// Per-mount debug flags; require an elevated caller (DokanIsCallerPrivileged).
#define DOKAN_EVENT_DEBUG_LOCK (1ULL << 11)
#define DOKAN_EVENT_DEBUG_OPLOCKS (1ULL << 12)
// Upper byte reserved for implementation-private flags and feature bits.
#define DOKAN_EVENT_PRIVATE_MASK 0xFF00000000000000ULL
#define DOKAN_FEATURE_PRIVATE_MASK 0xFF00000000000000ULL

// Non-exclusive bits that can be set in EVENT_DRIVER_INFO.Flags for the driver
// to send back extra info about what happened during a mount attempt, whether
// or not it succeeded.

// The volume arrival notification did not trigger mounting as expected, so an
// explicit request was made to the mount manager.
#define DOKAN_DRIVER_INFO_MOUNT_FORCED 1

// Dokan did not specify a preferred drive letter in response to the suggested
// link name query from the mount manager. This happens if we know the preferred
// drive letter is in use, and want the mount manager to select one.
#define DOKAN_DRIVER_INFO_AUTO_ASSIGN_REQUESTED 2

// Dokan unmounted and then reused the preferred drive letter, because it was
// determined to be another dokan drive owned by the same Windows user.
#define DOKAN_DRIVER_INFO_OLD_DRIVE_UNMOUNTED 4

// Dokan determined that the preferred drive letter was in use by a dokan drive
// owned by a different Windows user. If this is set, then
// DOKAN_DRIVER_INFO_AUTO_ASSIGNED is also set.
#define DOKAN_DRIVER_INFO_OLD_DRIVE_LEFT_MOUNTED 8

// The dokan driver is returning a mount response to the DLL before the mount
// manager has actually assigned a drive letter. We are not sure if this ever
// happens; if so, it should be very rare.
#define DOKAN_DRIVER_INFO_NO_MOUNT_POINT_ASSIGNED 16

// Dokan failed to set the reparse point for the mount point folder provided.
#define DOKAN_DRIVER_INFO_SET_REPARSE_POINT_FAILED 32

typedef struct _EVENT_DRIVER_INFO {
  ULONG StructSize;
  ULONG DriverVersion;
  ULONG MinorVersion;
  ULONG Status;
  ULONG Flags;
  ULONG DeviceNumber;
  ULONG MountId;
  WCHAR ActualDriveLetter;
  USHORT Reserved0;
  ULONG64 SupportedFeatures;
  WCHAR DeviceName[64];
} EVENT_DRIVER_INFO, *PEVENT_DRIVER_INFO;

// Fixed header for FSCTL_EVENT_START. StructSize is the byte size of the fixed
// header (>= sizeof(EVENT_START)); trailing variable-length slices must start
// at or after StructSize. MountPoint and UNCName lengths are UTF-16 byte counts
// excluding any trailing NUL (even byte length, no embedded NULs). When a slice
// length is 0, its offset must also be 0.
typedef struct _EVENT_START {
  ULONG StructSize;
  ULONG UserVersion;
  ULONG MinorVersion;
  ULONG DeviceType;
  ULONG64 Flags;
  ULONG64 RequestedFeatures;
  ULONG IrpTimeout;
  ULONG FcbGarbageCollectionIntervalMs;
  GUID BaseVolumeGuid;
  ULONG MountPointOffset;
  ULONG MountPointLength;
  ULONG UNCNameOffset;
  ULONG UNCNameLength;
  ULONG VolumeSecurityDescriptorOffset;
  ULONG VolumeSecurityDescriptorLength;
} EVENT_START, *PEVENT_START;

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4201)
#endif
typedef struct _DOKAN_RENAME_INFORMATION {
  union {
    BOOLEAN ReplaceIfExists;  // FileRenameInformation
    ULONG Flags;              // FileRenameInformationEx
  } DUMMYUNIONNAME;
  ULONG FileNameLength;
  WCHAR FileName[1];
} DOKAN_RENAME_INFORMATION, *PDOKAN_RENAME_INFORMATION;
#ifdef _MSC_VER
#pragma warning(pop)
#endif

/**
 * \struct EVENT_MOUNT_POINT_INFO
 * \brief Variable-length 8-byte-aligned kernel-userland wire entry for
 *        FSCTL_EVENT_MOUNTPOINT_LIST.
 *
 * String offsets are relative to the start of the enclosing entry, and lengths
 * are UTF-16 byte counts excluding the trailing NUL terminator written into the
 * zeroed output buffer. NextEntryOffset is 0 on the final entry.
 */
typedef struct _EVENT_MOUNT_POINT_INFO {
  /** Byte size of the fixed header (>= sizeof(EVENT_MOUNT_POINT_INFO)). */
  ULONG StructSize;
  /** 8-byte-aligned byte offset to the next entry, or 0 on the last entry. */
  ULONG NextEntryOffset;
  /** File System Type */
  ULONG Type;
  /** Session ID of calling process */
  ULONG SessionId;
  /** Contains information about the flags on the mount */
  ULONG64 MountOptions;
  /** Relative offset to MountPoint UTF-16 string, or 0 when empty. */
  ULONG MountPointOffset;
  /** UTF-16 byte length of MountPoint excluding trailing NUL. */
  ULONG MountPointLength;
  /** Relative offset to UNCName UTF-16 string, or 0 when empty. */
  ULONG UNCNameOffset;
  /** UTF-16 byte length of UNCName excluding trailing NUL. */
  ULONG UNCNameLength;
  /** Relative offset to DeviceName UTF-16 string, or 0 when empty. */
  ULONG DeviceNameOffset;
  /** UTF-16 byte length of DeviceName excluding trailing NUL. */
  ULONG DeviceNameLength;
} EVENT_MOUNT_POINT_INFO, *PEVENT_MOUNT_POINT_INFO;

// Dokan Major IRP values dispatched to userland for custom request with
// EVENT_CONTEXT.
#define DOKAN_IRP_LOG_MESSAGE 0x20

// Driver log message disptached during DOKAN_IRP_LOG_MESSAGE event.
typedef struct _DOKAN_LOG_MESSAGE {
  ULONG MessageLength;
  CHAR Message[1];
} DOKAN_LOG_MESSAGE, *PDOKAN_LOG_MESSAGE;

#endif // PUBLIC_H_
