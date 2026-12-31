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

// Immutable 3.x wire-ABI epoch (opaque unsigned ULONG). Always compare with
// unsigned != (never signed or ordered < / >).
#ifndef DOKAN_DRIVER_VERSION
#define DOKAN_DRIVER_VERSION 0x0000300u
#endif
// Informational minor wire revision within the 3.x epoch; never used to reject
// a mount or replace feature-bit and StructSize negotiation.
#define DOKAN_DRIVER_MINOR_VERSION 0u

// Standard feature bits reported by the loaded driver in
// EVENT_DRIVER_INFO.SupportedFeatures (derived from the driver's compile-time
// build gates; user mode must inspect the driver-reported mask rather than
// assuming a compile-time default).
#define DOKAN_FEATURE_NETWORK_FS (1ULL << 0)
#define DOKAN_FEATURE_OPTIONAL_FSCTLS (1ULL << 1)
// Reserved 3.x DOKAN_FEATURE_* bits (comment-only; never advertised in
// SupportedFeatures or accepted as active until implemented):
//   bit  2: DIRECT_IO (#1403)
//   bit  3: METADATA_CACHE (#1390)
//   bit  4: DATA_CACHE (#1391)
//   bit  5: STAGED_EVENTS (staged outbound events via 0x817)
//   bit  6: FLUSH_VOLUME (#1665)
//   bit  7: ASYNC_CANCEL (#1386)
//   bit  8: USER_FSCTL (#544)
//   bit  9: USER_LOCK_EX (#1571)
//   bit 10: RAW_CREATE_SD (#316)
//   bit 11: SET_SECURITY_TOKEN (#1707)
//   bit 12: QUERY_ON_CREATE (#899, optional)
//   bit 13: SETFILE_NOTIFY_MASK (#1175)
//   bit 14: DRIVELESS_UNC (#879)
//   bit 15: MULTI_MOUNT (#136)
//   bit 16: TARGET_SESSION (#1196)
//   bit 17: REPARSE_POINTS
//   bit 18: HARD_LINKS
//   bit 19: EXTENDED_ATTRIBUTES
//   bit 20: OPEN_BY_FILE_ID
//   bit 21: DIR_CASE_SENSITIVE
//   bit 22: NOTIFY_EX
//   bit 23: TWO_PHASE_MOUNT (#136, #1488)
//   bit 24: SAME_USER_SESSIONS (#1328)
//   bit 25: POSIX_DISPOSITION (#1659)
//   bit 26: TRANSIENT_DIR_SCAN (#1158)
//   bit 27: NORMALIZED_NAME
//   bit 28: INITIAL_VOLUME_IDENTITY
//   bit 29: NAMESPACE_OUTCOME (#1661)
//   bit 30: VOLUME_CONTROL
//   bits 31..55: unassigned upstream 3.x pool
//   bits 56..63: DOKAN_FEATURE_PRIVATE_MASK (implementation-private)

// Maximum byte size of an inline outbound EVENT_CONTEXT frame (must remain a
// multiple of 8 so 8-byte-rounded frame lengths never cross this threshold).
#define EVENT_CONTEXT_MAX_SIZE (1024 * 32)
// Arbitrary upper bound on the variable-length trailing security descriptor
// slice carried in EVENT_START.
#ifndef VOLUME_SECURITY_DESCRIPTOR_MAX_SIZE
#define VOLUME_SECURITY_DESCRIPTOR_MAX_SIZE (1024 * 16)
#endif
// Maximum byte size of a valid self-relative SECURITY_DESCRIPTOR:
// sizeof(SECURITY_DESCRIPTOR_RELATIVE) (20) + 2 max SIDs (68 each, 15
// sub-authorities) + 2 max 4-byte-aligned ACLs (65532 each) = 131220 bytes.
// Bounds EVENT_INFORMATION.Operation.Security.LengthNeeded on
// IRP_MJ_QUERY_SECURITY STATUS_BUFFER_OVERFLOW replies (distinct from the
// 16 KiB EVENT_START VOLUME_SECURITY_DESCRIPTOR_MAX_SIZE cap).
#define DOKAN_MAX_SELF_RELATIVE_SD_BYTES (20u + 2u * 68u + 2u * 65532u)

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

// DeviceIoControl code sent on a direct disk control handle (or network
// redirector volume control handle) to submit optional EVENT_INFORMATION reply
// frame(s) and pull queued outbound EVENT_CONTEXT frame(s) in strict FIFO
// order. Unless DOKAN_EVENT_INFO_NO_PULL is set on frame 0, OutputBufferLength
// must be 0 or at least EVENT_CONTEXT_MAX_SIZE (the 3.0.0 maximum inline frame
// size, or a future negotiated maximum inline frame size; #1403). In addition,
// every reply batch (with or without DOKAN_EVENT_INFO_NO_PULL) must satisfy
// OutputBufferLength >= C * DOKAN_EVENT_CONTEXT_V3_0_SIZE, where C counts
// frames with DOKAN_EVENT_INFO_CREATE_REPLY and NT_SUCCESS(Status) (evaluated
// on raw Status, including Context == 0 and STATUS_PENDING). Either shortfall
// fails with STATUS_BUFFER_TOO_SMALL (IoStatus.Information == 0, mount left
// active) before applying any reply or arming event dispatch. When the reply
// batch succeeds and K > 0 inline DOKAN_IRP_ORPHAN_CREATE (0x21) frames are
// produced (each pinned to DOKAN_EVENT_CONTEXT_V3_0_SIZE == 128 bytes), the
// call returns STATUS_SUCCESS with IoStatus.Information ==
// K * DOKAN_EVENT_CONTEXT_V3_0_SIZE and skips pulling queued events, arming
// event dispatch, and waiting (including when DOKAN_EVENT_INFO_NONBLOCKING is
// set). If teardown causes the call to fail with STATUS_NO_SUCH_DEVICE before
// or during batch processing, IoStatus.Information is 0 and no 0x21 frames are
// returned (even if earlier frames in the batch already ran or were orphaned,
// because METHOD_BUFFERED does not copy output back on NT_ERROR); callers must
// not treat an IOCTL error as create rejection and must reconcile remaining
// opens at unmount.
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

// Custom FSCTL slot reservations (FILE_DEVICE_FILE_SYSTEM, FILE_ANY_ACCESS).
// All 3.x reservations below are comment-only and inactive until implemented:
//   0x802..0x803: retired unused; never reuse
//   0x807..0x80A: historical unused; do not reuse
//   0x815: FSCTL_EVENT_COMPLETE_DIRECT (METHOD_IN_DIRECT, 0x00092055u, #1403)
//   0x816: FSCTL_INVALIDATE_CACHE (METHOD_BUFFERED, 0x00092058u, #1390, #1391)
//   0x817: FSCTL_EVENT_FETCH (METHOD_OUT_DIRECT, 0x0009205Eu, staged events)
//   0x818: FSCTL_GET_DRIVER_INFO (METHOD_BUFFERED, 0x00092060u, optional FSCTL)
//   0x819: FSCTL_ADD_MOUNT_POINT (METHOD_BUFFERED, 0x00092064u, #136)
//   0x81A: FSCTL_REMOVE_MOUNT_POINT (METHOD_BUFFERED, 0x00092068u, #136)
//   0x81B: FSCTL_NOTIFY_EX (METHOD_BUFFERED, 0x0009206Cu, extended notify)
//   0x81C: FSCTL_PUBLISH_MOUNT (METHOD_BUFFERED, 0x00092070u, #136, #1488)
//   0x81D..0x8FF: unassigned upstream 3.x pool
//   0x900..0x9FF: permanently reserved for implementation-private extensions

// EVENT_DRIVER_INFO.Status values (2 is retired unused).
#define DOKAN_MOUNTED 1
#define DOKAN_START_FAILED 3

#define DOKAN_DEFAULT_SECTOR_SIZE 512
#define DOKAN_DEFAULT_ALLOCATION_UNIT_SIZE 512
// Valid per-mount geometry bounds for EVENT_START.SectorSize and
// EVENT_START.AllocationUnitSize (0 selects the default). SectorSize is capped
// at 32768 so every valid power of two fits in USHORT
// DEVICE_OBJECT::SectorSize without overflowing to 0. AllocationUnitSize allows
// powers of two up to 32 MiB (matching exFAT; NTFS supports up to 2 MiB) and
// must be >= the resolved SectorSize.
#define DOKAN_MIN_SECTOR_SIZE 512u
#define DOKAN_MAX_SECTOR_SIZE 32768u
#define DOKAN_MIN_ALLOCATION_UNIT_SIZE 512u
#define DOKAN_MAX_ALLOCATION_UNIT_SIZE (32u * 1024u * 1024u)
#define DOKAN_DEFAULT_DISK_SIZE (1024ULL * 1024ULL * 1024ULL)

// Driver debug log bitmask accepted by FSCTL_SET_DEBUG_MODE. Bits outside
// DOKAN_DEBUG_VALID_MASK are rejected with STATUS_INVALID_PARAMETER.
#define DOKAN_DEBUG_NONE 0u
#define DOKAN_DEBUG_DEFAULT 1u
#define DOKAN_DEBUG_LOCK 2u
#define DOKAN_DEBUG_OPLOCKS 4u
#define DOKAN_DEBUG_VALID_MASK \
  (DOKAN_DEBUG_DEFAULT | DOKAN_DEBUG_LOCK | DOKAN_DEBUG_OPLOCKS)

// Closed 5-bit EVENT_CONTEXT.FileFlags wire mask. Kernel-internal CCB/FCB state
// bits live in sys/dokan.h and are never emitted on the wire.
// DOKAN_DELETE_ON_CLOSE is meaningful only on IRP_MJ_CLEANUP (set on the last
// handle's cleanup when the object is delete-pending and not already
// POSIX-unlinked); consumers must ignore it on other frames, where it may
// reflect the handle's armed FILE_DELETE_ON_CLOSE bit.
#define DOKAN_DELETE_ON_CLOSE 16u
#define DOKAN_PAGING_IO 32u
#define DOKAN_SYNCHRONOUS_IO 64u
#define DOKAN_WRITE_TO_END_OF_FILE 128u
#define DOKAN_NOCACHE 256u
#define DOKAN_EVENT_FILE_FLAGS_MASK                                 \
  (DOKAN_DELETE_ON_CLOSE | DOKAN_PAGING_IO | DOKAN_SYNCHRONOUS_IO | \
   DOKAN_WRITE_TO_END_OF_FILE | DOKAN_NOCACHE)

// Flags for EVENT_INFORMATION.Operation.Create.Flags.
#define DOKAN_CREATE_REPLY_DIRECTORY 1u
// Valid only on MAXIMUM_ALLOWED opens; GrantedAccess must be 0 when clear.
#define DOKAN_CREATE_REPLY_HAS_GRANTED_ACCESS (1u << 1)
// EndOfFile and AllocationSize carry non-negative file sizes.
#define DOKAN_CREATE_REPLY_HAS_SIZES (1u << 2)
#define DOKAN_CREATE_REPLY_VALID_FLAGS                                    \
  (DOKAN_CREATE_REPLY_DIRECTORY | DOKAN_CREATE_REPLY_HAS_GRANTED_ACCESS | \
   DOKAN_CREATE_REPLY_HAS_SIZES)

// Flags for EVENT_INFORMATION.Operation.Write.Flags.
// EndOffset carries the resolved post-write end offset (>= BytesWritten on
// NT_SUCCESS); when clear, EndOffset must be 0 on NT_SUCCESS. When
// BytesWritten == 0, end-offset and CurrentByteOffset updates are suppressed.
// On non-append writes with BytesWritten > 0, this flag is optional and the
// driver computes the end offset from the resolved start offset plus
// BytesWritten. On non-empty non-paging FILE_WRITE_TO_END_OF_FILE writes, this
// flag supplies the resolved append end offset for advancing cached FileSize
// and (on synchronous I/O) CurrentByteOffset; without this flag (prior to
// mandatory append-offset enforcement in #1555), an accepted append leaves
// CurrentByteOffset unchanged, though DOKAN_WRITE_REPLY_HAS_SIZES can still
// advance cached FileSize.
#define DOKAN_WRITE_REPLY_HAS_END_OFFSET (1u << 0)
// EndOfFile and AllocationSize carry non-negative post-write sizes on
// NT_SUCCESS; when clear, both must be 0 on NT_SUCCESS.
#define DOKAN_WRITE_REPLY_HAS_SIZES (1u << 1)
// Backend authoritatively reports whether the write extended logical EOF via
// DOKAN_WRITE_REPLY_EOF_EXTENDED (ignored on paging writes).
#define DOKAN_WRITE_REPLY_GROWTH_KNOWN (1u << 2)
// Write extended logical EOF; requires DOKAN_WRITE_REPLY_GROWTH_KNOWN.
#define DOKAN_WRITE_REPLY_EOF_EXTENDED (1u << 3)
#define DOKAN_WRITE_REPLY_VALID_FLAGS                               \
  (DOKAN_WRITE_REPLY_HAS_END_OFFSET | DOKAN_WRITE_REPLY_HAS_SIZES | \
   DOKAN_WRITE_REPLY_GROWTH_KNOWN | DOKAN_WRITE_REPLY_EOF_EXTENDED)

// Flags for EVENT_INFORMATION.Operation.SetFile.Flags.
// Valid only on FileAllocationInformation and FileEndOfFileInformation;
// EndOfFile and AllocationSize must be >= 0 when set and 0 when clear on
// NT_SUCCESS. Disposition replies carry no DeletePending echo; the driver
// applies the validated request's delete intent on STATUS_SUCCESS.
#define DOKAN_SETFILE_REPLY_HAS_SIZES (1u << 0)
// Reserved 3.x Operation.SetFile.Flags bits (comment-only; must be 0 in 3.0.0):
//   bit 1 (2u): HAS_OUTCOME (feature bit 29, #1661)
//   bit 2 (4u): HAS_NOTIFY_FILTER (feature bit 13, #1175)

// Values for EVENT_INFORMATION.Operation.Cleanup.Outcome (guarded for headers
// that also include dokan.h).
#ifndef DOKAN_CLEANUP_OUTCOME_UNKNOWN
#define DOKAN_CLEANUP_OUTCOME_UNKNOWN 0u
#endif
#ifndef DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING
#define DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING 1u
#endif
#ifndef DOKAN_CLEANUP_OUTCOME_DECLINED
#define DOKAN_CLEANUP_OUTCOME_DECLINED 2u
#endif
#ifndef DOKAN_CLEANUP_OUTCOME_REMOVED
#define DOKAN_CLEANUP_OUTCOME_REMOVED 3u
#endif

// Flags for CLEANUP_CONTEXT.Flags.
// Closing handle had FILE_DELETE_ON_CLOSE armed on a non-final cleanup.
#define DOKAN_CLEANUP_FLAG_HANDLE_DELETE_ON_CLOSE (1u << 0)
// FO_FILE_OPEN_CANCELLED was already set on the closing FILE_OBJECT when
// IRP_MJ_CLEANUP was dispatched. Report-only: the driver does not suppress
// FILE_DELETE_ON_CLOSE or close-time notifications, matching observed NTFS and
// FastFAT behavior (verified on Windows 11 build 26300). Note that on tested
// Windows builds, FltCancelFileOpen and IoCancelFileOpen set
// FO_FILE_OPEN_CANCELLED after IRP_MJ_CLEANUP completes (prior to
// IRP_MJ_CLOSE), so cancels issued through those routines do not set this bit
// during IRP_MJ_CLEANUP; CLOSE_CONTEXT.Flags remains reserved (0) in 3.0.0.
#define DOKAN_CLEANUP_FLAG_OPEN_CANCELLED (1u << 1)

// Flags for CREATE_CONTEXT.CreateFlags.
// Set on FILE_OPEN_IF, FILE_OVERWRITE_IF, and FILE_SUPERSEDE when
// SeAssignSecurity failed at dispatch; CREATE_CONTEXT.SdAssignStatus carries
// the failing NTSTATUS and the driver rejects a FILE_CREATED reply with that
// status.
#define DOKAN_CREATE_FLAG_SD_ASSIGN_FAILED 1u
// Reserved 3.x CREATE_CONTEXT.CreateFlags bits (comment-only; zero in 3.0.0):
//   bit 1: KERNEL_REQUESTOR (#149)
//   bit 2: RAW_SD (feature bit 10, #316)
//   bit 3: QUERY_ON_CREATE (feature bit 12, #899, optional)
//   bit 4: OPEN_BY_ID (feature bit 20)

// Used in EVENT_START.DeviceType and EVENT_MOUNT_POINT_INFO.Type.
#define DOKAN_DISK_FILE_SYSTEM 0u
#define DOKAN_NETWORK_FILE_SYSTEM 1u

// The minimum FCB garbage collection interval, below which the parameter is
// ignored (instantaneous deletion with an interval of 0 is more efficient than
// using the machinery with a tight interval).
#define MIN_FCB_GARBAGE_COLLECTION_INTERVAL 500

// Pin all wire structs and unions to 8-byte packing (/Zp8) so sizeof, _Alignof,
// and offsetof remain identical across Win32, x64, and ARM64 regardless of a
// caller's ambient /Zp setting.
//
// StructSize growth rule (single-owner upstream 3.x only;
// implementation-private extensions must use 0x900..0x9FF FSCTLs instead of
// appending to shared structs): every 3.x growth step of an 8-byte-aligned
// extensible struct must append a multiple of 8 bytes with zero implicit
// padding on Win32, x64, and ARM64, and assert sizeof(V3_k) > sizeof(V3_{k-1}).
#pragma pack(push, 8)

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

  // Offset from the beginning of the enclosing EVENT_CONTEXT to a self-relative
  // SECURITY_DESCRIPTOR of CREATE_CONTEXT.SecurityDescriptorLength bytes
  // (>= EVENT_CONTEXT.HeaderSize when present, or 0 iff absent).
  ULONG SecurityDescriptorOffset;

  // Offset from the beginning of the enclosing EVENT_CONTEXT to a non-empty
  // DOKAN_UNICODE_STRING_INTERMEDIATE (>= EVENT_CONTEXT.HeaderSize when
  // present, or 0 iff absent).
  ULONG UnicodeStringObjectNameOffset;

  // Offset from the beginning of the enclosing EVENT_CONTEXT to a non-empty
  // DOKAN_UNICODE_STRING_INTERMEDIATE (>= EVENT_CONTEXT.HeaderSize when
  // present, or 0 iff absent).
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
  // UTF-16 byte length of FileName excluding its trailing NUL terminator.
  ULONG FileNameLength;

  // Offset from the beginning of the enclosing EVENT_CONTEXT to the
  // NUL-terminated UTF-16 FileName (>= EVENT_CONTEXT.HeaderSize when present,
  // or 0 iff FileNameLength == 0).
  ULONG FileNameOffset;

  // Monotonic per-mount FCB identifier (starts at 1).
  ULONG64 FcbId;

  // Initial allocation size from IRP->Overlay.AllocationSize (#898).
  LARGE_INTEGER AllocationSize;

  // Byte length of the self-relative SECURITY_DESCRIPTOR at
  // SecurityContext.AccessState.SecurityDescriptorOffset, or 0 iff absent.
  ULONG SecurityDescriptorLength;

  // Bitmask of DOKAN_CREATE_FLAG_* values.
  ULONG CreateFlags;

  // Failing NTSTATUS from SeAssignSecurity when
  // DOKAN_CREATE_FLAG_SD_ASSIGN_FAILED is set; STATUS_SUCCESS (0) otherwise.
  NTSTATUS SdAssignStatus;

  // Reserved; 0 in 3.0.0.
  ULONG Reserved0;
} CREATE_CONTEXT, *PCREATE_CONTEXT;

typedef struct _CLEANUP_CONTEXT {
  // Bitmask of DOKAN_CLEANUP_FLAG_* values.
  ULONG Flags;
  // Reserved; 0 in 3.0.0.
  ULONG Reserved0;
} CLEANUP_CONTEXT, *PCLEANUP_CONTEXT;

typedef struct _CLOSE_CONTEXT {
  // Reserved; 0 in 3.0.0.
  ULONG Flags;
  // Reserved; 0 in 3.0.0.
  ULONG Reserved0;
} CLOSE_CONTEXT, *PCLOSE_CONTEXT;

// 3.0.0 caller contract for IRP_MJ_DIRECTORY_CONTROL replies: directory-entry
// FileName and ShortName values must not contain U+0000, '\', '/', or ':'
// ('.' and '..' remain valid whole FileName entries).
typedef struct _DIRECTORY_CONTEXT {
  ULONG FileInformationClass;
  ULONG FileIndex;
  ULONG BufferLength;
  // UTF-16 byte length of the counted search pattern (not guaranteed to be
  // NUL-terminated on the wire), or 0 when absent.
  ULONG SearchPatternLength;
  // Offset from the beginning of the enclosing EVENT_CONTEXT to the counted
  // UTF-16 search pattern (>= EVENT_CONTEXT.HeaderSize when present, or 0 iff
  // SearchPatternLength == 0).
  ULONG SearchPatternOffset;
  // Reserved; 0 in 3.0.0.
  ULONG Flags;
} DIRECTORY_CONTEXT, *PDIRECTORY_CONTEXT;

typedef struct _READ_CONTEXT {
  LARGE_INTEGER ByteOffset;
  ULONG BufferLength;
  // Reserved for 3.x USER_LOCK_EX (feature bit 9, #1571); 0 in 3.0.0.
  ULONG Key;
} READ_CONTEXT, *PREAD_CONTEXT;

typedef struct _WRITE_CONTEXT {
  LARGE_INTEGER ByteOffset;
  // Exact byte length of the write request (including on staged-write stubs
  // where RequestLength > 0).
  ULONG BufferLength;
  // Offset from the beginning of the enclosing EVENT_CONTEXT to the inline
  // write payload (>= EVENT_CONTEXT.HeaderSize) when RequestLength == 0 and
  // BufferLength > 0; 0 when no inline payload is present (staged-write stub
  // with RequestLength > 0, or BufferLength == 0).
  ULONG BufferOffset;
  // Total 8-byte-rounded byte size of the staged EVENT_CONTEXT frame to fetch
  // via FSCTL_EVENT_WRITE, or 0 for inline writes and fetched staged frames.
  ULONG RequestLength;
  // Reserved for 3.x USER_LOCK_EX (feature bit 9, #1571); 0 in 3.0.0.
  ULONG Key;
} WRITE_CONTEXT, *PWRITE_CONTEXT;

typedef struct _FILEINFO_CONTEXT {
  ULONG FileInformationClass;
  ULONG BufferLength;
} FILEINFO_CONTEXT, *PFILEINFO_CONTEXT;

typedef struct _SETFILE_CONTEXT {
  ULONG FileInformationClass;
  ULONG BufferLength;
  // Offset from the beginning of the enclosing EVENT_CONTEXT to the
  // FileInformation payload (>= EVENT_CONTEXT.HeaderSize when present, or 0 iff
  // BufferLength == 0).
  ULONG BufferOffset;
  // Reserved; 0 in 3.0.0.
  ULONG Flags;
} SETFILE_CONTEXT, *PSETFILE_CONTEXT;

typedef struct _VOLUME_CONTEXT {
  ULONG FsInformationClass;
  ULONG BufferLength;
} VOLUME_CONTEXT, *PVOLUME_CONTEXT;

typedef struct _LOCK_CONTEXT {
  ULONGLONG ByteOffset;
  ULONGLONG Length;
  ULONG Key;
  ULONG Reserved0;
} LOCK_CONTEXT, *PLOCK_CONTEXT;

typedef struct _FLUSH_CONTEXT {
  // Reserved for 3.x FLUSH_VOLUME (feature bit 6, #1665: VOLUME, PURGE); 0 in
  // 3.0.0.
  ULONG Flags;
  ULONG Reserved0;
} FLUSH_CONTEXT, *PFLUSH_CONTEXT;

typedef struct _SECURITY_CONTEXT {
  SECURITY_INFORMATION SecurityInformation;
  ULONG BufferLength;
} SECURITY_CONTEXT, *PSECURITY_CONTEXT;

typedef struct _SET_SECURITY_CONTEXT {
  SECURITY_INFORMATION SecurityInformation;
  ULONG BufferLength;
  // Offset from the beginning of the enclosing EVENT_CONTEXT to the
  // self-relative SECURITY_DESCRIPTOR (>= EVENT_CONTEXT.HeaderSize when
  // present, or 0 iff BufferLength == 0).
  ULONG BufferOffset;
  // Reserved for 3.x SET_SECURITY_TOKEN (feature bit 11, #1707); 0 in 3.0.0.
  ULONG Flags;
} SET_SECURITY_CONTEXT, *PSET_SECURITY_CONTEXT;

// Payload descriptor for DOKAN_IRP_LOG_MESSAGE (0x20, SerialNumber == 0).
typedef struct _LOG_CONTEXT {
  // Offset from the beginning of the enclosing EVENT_CONTEXT to raw CHAR log
  // bytes (>= EVENT_CONTEXT.HeaderSize when present, or 0 iff
  // MessageLength == 0). Not guaranteed to be NUL-terminated.
  ULONG MessageOffset;
  ULONG MessageLength;
} LOG_CONTEXT, *PLOG_CONTEXT;

// Payload descriptor for DOKAN_IRP_ORPHAN_CREATE (0x21, SerialNumber == 0).
// Returned inline by FSCTL_EVENT_PROCESS_N_PULL when a
// DOKAN_EVENT_INFO_CREATE_REPLY frame with NT_SUCCESS(Status) (including
// Context == 0 and STATUS_PENDING) is unmatched, matched to a cancelled
// IRP_MJ_CREATE, or rejected during completion (omitted if the call itself
// fails, such as STATUS_NO_SUCH_DEVICE once teardown reaches delete-pending;
// callers must reconcile remaining opens at unmount). The enclosing
// EVENT_CONTEXT is pinned to DOKAN_EVENT_CONTEXT_V3_0_SIZE (128 bytes, not
// sizeof(EVENT_CONTEXT)) with Length == HeaderSize ==
// DOKAN_EVENT_CONTEXT_V3_0_SIZE so 3.0 clients passing C * 128 bytes with
// DOKAN_EVENT_INFO_NO_PULL remain compatible if a later 3.x driver grows
// EVENT_CONTEXT.
typedef struct _ORPHAN_CREATE_CONTEXT {
  // SerialNumber from the orphaned IRP_MJ_CREATE reply frame.
  ULONG64 OriginalSerialNumber;
  // Failing NTSTATUS explaining why the open was not accepted (STATUS_CANCELLED
  // for unmatched or cancelled creates, STATUS_INVALID_PARAMETER for
  // STATUS_PENDING, or the failing completion status).
  NTSTATUS Reason;
  // Reserved; 0 in 3.0.0.
  ULONG Reserved0;
} ORPHAN_CREATE_CONTEXT, *PORPHAN_CREATE_CONTEXT;

// Reserved for 3.x STAGED_EVENTS (feature bit 5, FSCTL 0x817) with
// EVENT_CONTEXT.EventFlags bit 0; unused in 3.0.0.
typedef struct _STAGED_CONTEXT {
  ULONG RequestLength;
  ULONG Reserved0;
} STAGED_CONTEXT, *PSTAGED_CONTEXT;

#define DOKAN_EVENT_CONTEXT_V3_0_SIZE 128u

// Outbound event frame delivered to userland via FSCTL_EVENT_PROCESS_N_PULL
// (and FSCTL_EVENT_WRITE for large writes). HeaderSize holds the fixed header
// byte count (DOKAN_EVENT_CONTEXT_V3_0_SIZE == 128 in 3.0.0; decoders must
// validate DOKAN_EVENT_CONTEXT_V3_0_SIZE <= HeaderSize <= Length rather than
// comparing against sizeof(EVENT_CONTEXT)). Length is always >= HeaderSize and
// rounded up to an 8-byte boundary (with trailing padding bytes zeroed) so
// consecutive batched frames in a pull buffer are naturally 8-byte aligned.
// Every variable-length payload offset inside Operation is relative to the
// beginning of EVENT_CONTEXT: >= HeaderSize when an inline slice is present,
// and 0 iff absent. Flags carries IO_STACK_LOCATION::Flags; Reserved0 and
// EventFlags are zero in 3.0.0 (EventFlags bit 0 is reserved for 3.x
// STAGED_EVENTS via 0x817). FileFlags is restricted to
// DOKAN_EVENT_FILE_FLAGS_MASK. Per-operation payload length fields (such as
// Operation.Write.BufferLength and Operation.Create.FileNameLength) carry the
// exact unpadded byte counts.
typedef struct _EVENT_CONTEXT {
  ULONG Length;
  ULONG MountId;
  ULONG64 SerialNumber;
  ULONG ProcessId;
  UCHAR MajorFunction;
  UCHAR MinorFunction;
  USHORT HeaderSize;
  UCHAR Flags;
  UCHAR Reserved0;
  USHORT EventFlags;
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
    SECURITY_CONTEXT Security;
    SET_SECURITY_CONTEXT SetSecurity;
    LOG_CONTEXT Log;
    ORPHAN_CREATE_CONTEXT OrphanCreate;
    STAGED_CONTEXT Staged;
    ULONG64 Reserved[11];
  } Operation;
} EVENT_CONTEXT, *PEVENT_CONTEXT;

#define DOKAN_VOLUME_METRICS_V3_0_SIZE 72u

// The output from FSCTL_GET_VOLUME_METRICS. Callers must provide at least
// DOKAN_VOLUME_METRICS_V3_0_SIZE bytes; the driver copies the largest complete
// known version prefix that fits in OutputBufferLength, sets StructSize and
// IoStatus.Information to that copied byte count, and zeroes Reserved.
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

#define DOKAN_EVENT_INFO_HEADER_SIZE 128u
#define DOKAN_EVENT_INFO_MIN_BUFFER_SIZE 8
#define DOKAN_EVENT_INFO_DEFAULT_BUFFER_SIZE (1024 * 4)

// Flags for EVENT_INFORMATION.Flags (must be 0 on FSCTL_EVENT_WRITE,
// FSCTL_RESET_TIMEOUT, and FSCTL_GET_ACCESS_TOKEN).
//
// DOKAN_EVENT_INFO_NONBLOCKING (FSCTL_EVENT_PROCESS_N_PULL frame 0 only;
// mutually exclusive with DOKAN_EVENT_INFO_NO_PULL): performs a non-blocking
// pull (or arm-only probe when OutputBufferLength == 0) without waiting on the
// kernel event queue. In both blocking and non-blocking pull modes (when
// DOKAN_EVENT_INFO_NO_PULL is clear), OutputBufferLength must be 0 or at least
// EVENT_CONTEXT_MAX_SIZE (or a future negotiated maximum inline frame size;
// #1403), and must also satisfy OutputBufferLength >=
// C * DOKAN_EVENT_CONTEXT_V3_0_SIZE. When OutputBufferLength == 0 (valid only
// when C == 0), after any attached reply succeeds, a non-blocking call arms
// event dispatch and returns STATUS_SUCCESS with 0 bytes (or
// STATUS_NO_SUCH_DEVICE once teardown reaches delete-pending), while a
// blocking call returns STATUS_SUCCESS with 0 bytes without arming or waiting.
// Queued events are delivered in strict FIFO order: a batched pull stops at
// the first queued frame that does not fit in the remaining output buffer and
// leaves it at the head of the queue.
#define DOKAN_EVENT_INFO_NONBLOCKING 1u
// DOKAN_EVENT_INFO_CREATE_REPLY (any FSCTL_EVENT_PROCESS_N_PULL reply frame
// with SerialNumber != 0): MUST be set on every IRP_MJ_CREATE reply (including
// error replies, where Context must be 0), and MUST NOT be set on non-create
// replies or when SerialNumber == 0. Callers must never retransmit an
// already-accepted CREATE_REPLY (retry only if FSCTL_EVENT_PROCESS_N_PULL
// failed before applying the batch, such as STATUS_BUFFER_TOO_SMALL);
// retransmitting an accepted successful CREATE_REPLY emits a spurious 0x21
// frame.
#define DOKAN_EVENT_INFO_CREATE_REPLY (1u << 1)
// DOKAN_EVENT_INFO_NO_PULL (FSCTL_EVENT_PROCESS_N_PULL frame 0 only; mutually
// exclusive with DOKAN_EVENT_INFO_NONBLOCKING; rejected on frames >= 1 and on
// 0x806/0x80B/0x80C with STATUS_INVALID_PARAMETER): skips the
// EVENT_CONTEXT_MAX_SIZE pull floor so send-only callers need only
// C * DOKAN_EVENT_CONTEXT_V3_0_SIZE output bytes for inline
// DOKAN_IRP_ORPHAN_CREATE (0x21) frames. Ignores PullEventTimeoutMs and never
// pulls queued events, arms event dispatch, or parks in the pull queue; after
// any attached reply succeeds, when K == 0 orphan frames are emitted, returns
// STATUS_SUCCESS with IoStatus.Information == 0.
#define DOKAN_EVENT_INFO_NO_PULL (1u << 2)
#define DOKAN_EVENT_INFO_VALID_FLAGS                              \
  (DOKAN_EVENT_INFO_NONBLOCKING | DOKAN_EVENT_INFO_CREATE_REPLY | \
   DOKAN_EVENT_INFO_NO_PULL)

// Reply frame sent to the driver (and returned by FSCTL_GET_ACCESS_TOKEN).
// Length is the total frame size in bytes, covering the fixed header
// (DOKAN_EVENT_INFO_HEADER_SIZE == 128, FIELD_OFFSET(EVENT_INFORMATION,
// Buffer)) plus any inline payload. In batched FSCTL_EVENT_PROCESS_N_PULL
// (0x812) replies, non-final frames advance to the next 8-byte boundary,
// entries must have strictly increasing non-zero SerialNumber (duplicate or
// unsorted serials fail the entire batch with STATUS_INVALID_PARAMETER before
// applying any frame), and SerialNumber == 0 denotes a standalone header-only
// control message (Length == InputBufferLength) with no reply.
//
// Reserved0, MetadataOffset, MetadataBytes (reserved for a future 3.x trailing
// metadata slice; #1390, #1391), and Reserved[0..5] must all be 0 in 3.0.0.
// On FSCTL_EVENT_WRITE (0x806), FSCTL_RESET_TIMEOUT (0x80B), and
// FSCTL_GET_ACCESS_TOKEN (0x80C), Flags, PullEventTimeoutMs, and BufferLength
// must all be 0. On FSCTL_EVENT_PROCESS_N_PULL (0x812),
// DOKAN_EVENT_INFO_NONBLOCKING, DOKAN_EVENT_INFO_NO_PULL (mutually exclusive),
// and non-zero PullEventTimeoutMs are allowed on frame 0 only; trailing frames
// (index >= 1) may set only DOKAN_EVENT_INFO_CREATE_REPLY in Flags and must set
// PullEventTimeoutMs == 0; and standalone SerialNumber == 0 control frames must
// set BufferLength == 0 and Context == 0 and must not set
// DOKAN_EVENT_INFO_CREATE_REPLY. Unknown Flags bits, disallowed flag
// combinations, or non-zero reserved/disallowed fields fail with
// STATUS_INVALID_PARAMETER (before applying any frame in a batch). On 0x812,
// frame-0 Length, Flags, reserved-field, and SerialNumber == 0 control-frame
// rejections (as well as STATUS_BUFFER_TOO_SMALL output-sizing rejections)
// leave the mount active, whereas reply-batch validation failures on a non-zero
// frame-0 SerialNumber (including BufferLength > Length -
// DOKAN_EVENT_INFO_HEADER_SIZE on any frame, batching disabled, truncated
// trailing entries, zero/duplicate/unsorted serials, invalid trailing Flags,
// PullEventTimeoutMs, or reserved fields, non-zero Context on a non-create or
// failed-create reply, and DOKAN_EVENT_INFO_CREATE_REPLY mismatches against
// matched pending IRPs) fail the entire batch before detaching any IRP, log the
// error, and queue a deferred unmount to avoid hanging pending requests.
//
// FSCTL_GET_ACCESS_TOKEN requires OutputBufferLength >=
// DOKAN_EVENT_INFO_HEADER_SIZE (smaller fails with STATUS_BUFFER_TOO_SMALL);
// on success the driver zeroes and returns the 128-byte header with
// Length == IoStatus.Information == DOKAN_EVENT_INFO_HEADER_SIZE.
//
// Context is create-only: it is consumed only on successful IRP_MJ_CREATE
// replies (DOKAN_EVENT_INFO_CREATE_REPLY with NT_SUCCESS(Status)), where the
// driver stores it once on the open's CCB and echoes it in subsequent
// EVENT_CONTEXT.Context frames until IRP_MJ_CLOSE (or echoes it in an inline
// DOKAN_IRP_ORPHAN_CREATE frame if the create is orphaned, including when
// Context == 0). On 0x812, callers must set Context to 0 on all non-create
// replies, failed IRP_MJ_CREATE replies (!NT_SUCCESS(Status)), and
// SerialNumber == 0 control frames; non-zero values are rejected with
// STATUS_INVALID_PARAMETER.
//
// BufferLength unconditionally specifies the number of inline payload bytes in
// Buffer[0..BufferLength) and must satisfy BufferLength <= Length -
// DOKAN_EVENT_INFO_HEADER_SIZE on every frame, with no per-IRP exemptions. It
// must also be 0 on 0x806, 0x80B, 0x80C, 0x812 SerialNumber == 0 control
// frames, the reserved 0x815 direct-completion FSCTL (#1403), IRP_MJ_WRITE
// replies (which report bytes written in Operation.Write.BytesWritten), and
// IRP_MJ_QUERY_SECURITY replies with STATUS_BUFFER_OVERFLOW (which report the
// required descriptor size in Operation.Security.LengthNeeded). On 0x812, an
// in-bounds non-zero BufferLength on IRP_MJ_WRITE or on IRP_MJ_QUERY_SECURITY
// with STATUS_BUFFER_OVERFLOW fails only that IRP with STATUS_INVALID_PARAMETER
// (IoStatus.Information == 0) without unmounting.
//
// On IRP_MJ_QUERY_SECURITY, Operation.Security.Reserved0 must be 0. With
// STATUS_BUFFER_OVERFLOW, Operation.Security.LengthNeeded must be strictly
// greater than the caller's QuerySecurity.Length and within
// [sizeof(SECURITY_DESCRIPTOR_RELATIVE), DOKAN_MAX_SELF_RELATIVE_SD_BYTES]
// ([20, 131220] bytes); otherwise the IRP fails with STATUS_INVALID_PARAMETER
// (IoStatus.Information == 0). With STATUS_SUCCESS,
// Operation.Security.LengthNeeded must be 0 and BufferLength must not exceed
// the caller's QuerySecurity.Length (else STATUS_INVALID_PARAMETER).
typedef struct _EVENT_INFORMATION {
  ULONG Length;
  ULONG Flags;
  ULONG64 SerialNumber;
  NTSTATUS Status;
  ULONG BufferLength;
  ULONG PullEventTimeoutMs;
  ULONG Reserved0;
  union {
    struct {
      // Bitmask of DOKAN_CREATE_REPLY_* values.
      ULONG Flags;
      ULONG Information;
      ACCESS_MASK GrantedAccess;
      // Reserved; must be 0 in 3.0.0.
      ULONG Reserved0;
      LARGE_INTEGER EndOfFile;
      LARGE_INTEGER AllocationSize;
    } Create;
    struct {
      // Both fields must be 0 on 0x812; DirectLength is reserved for 0x815
      // (#1403).
      ULONG Flags;
      ULONG DirectLength;
    } Read;
    struct {
      ULONG BytesWritten;
      // Bitmask of DOKAN_WRITE_REPLY_* values.
      ULONG Flags;
      LARGE_INTEGER EndOffset;
      LARGE_INTEGER EndOfFile;
      LARGE_INTEGER AllocationSize;
    } Write;
    struct {
      // Bitmask of DOKAN_SETFILE_REPLY_* values.
      ULONG Flags;
      // Reserved for feature bit 29 (#1661); must be 0 in 3.0.0.
      ULONG Outcome;
      // Reserved for feature bit 13 (#1175); must be 0 in 3.0.0.
      ULONG NotifyFilter;
      // Reserved; must be 0 in 3.0.0.
      ULONG Reserved0;
      LARGE_INTEGER EndOfFile;
      LARGE_INTEGER AllocationSize;
    } SetFile;
    struct {
      // Reserved; must be 0 in 3.0.0.
      ULONG Flags;
      // One of DOKAN_CLEANUP_OUTCOME_*.
      ULONG Outcome;
    } Cleanup;
    struct {
      ULONG LengthNeeded;
      // Reserved; must be 0 in 3.0.0.
      ULONG Reserved0;
    } Security;
    struct {
      ULONG Index;
      // Reserved; must be 0 in 3.0.0.
      ULONG Reserved0;
    } Directory;
    struct {
      ULONG Timeout;
      // Reserved; must be 0 in 3.0.0.
      ULONG Reserved0;
    } ResetTimeout;
    struct {
      ULONG64 Handle;
    } AccessToken;
    // Callers should zero unused bytes of Operation (bytes 8..31 behind 8-byte
    // arms and all 32 bytes on replies without a defined arm) for future 3.x
    // extensibility; in 3.0.0 the driver checks only the named reserved fields.
    ULONG64 Reserved[4];
  } Operation;
  ULONG64 Context;
  // Reserved for a future 3.x trailing metadata slice (#1390, #1391); must be
  // 0 in 3.0.0.
  ULONG MetadataOffset;
  ULONG MetadataBytes;
  // Reserved for future 3.x reply fields; must be 0 in 3.0.0.
  ULONG64 Reserved[6];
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
// Use Windows Mount Manager; rejected with DOKAN_START_FAILED and
// DetailStatus == STATUS_INVALID_PARAMETER when combined with
// DOKAN_NETWORK_FILE_SYSTEM or DOKAN_EVENT_CURRENT_SESSION. Remains allowed
// for unsandboxed non-elevated callers and delegates global-namespace creation
// (\GLOBAL?? symbolic links and MountedDevices entries) to Mount Manager.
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
// Opts the mount into FILE_RENAME_POSIX_SEMANTICS on FileRenameInformationEx
// (bit reserved 1:1 for future SDK DOKAN_OPTION_POSIX_UNLINK_RENAME, #1659).
// When unset, the driver rejects FILE_RENAME_POSIX_SEMANTICS with
// STATUS_NOT_SUPPORTED without forwarding to user mode.
// FILE_DISPOSITION_POSIX_SEMANTICS remains rejected with STATUS_NOT_SUPPORTED
// (and FILE_SUPPORTS_POSIX_UNLINK_RENAME must not be advertised) until POSIX
// disposition support is implemented.
#define DOKAN_EVENT_POSIX_UNLINK_RENAME (1ULL << 13)
// Mask of all standard DOKAN_EVENT_* bits currently defined (bits 0..13).
// Standard bits outside this mask (after masking off DOKAN_EVENT_PRIVATE_MASK)
// are rejected in FSCTL_EVENT_START with DOKAN_START_FAILED and
// DetailStatus == STATUS_NOT_SUPPORTED.
#define DOKAN_EVENT_VALID_STANDARD_MASK                                \
  (DOKAN_EVENT_ALTERNATIVE_STREAM_ON | DOKAN_EVENT_WRITE_PROTECT |     \
   DOKAN_EVENT_REMOVABLE | DOKAN_EVENT_MOUNT_MANAGER |                 \
   DOKAN_EVENT_CURRENT_SESSION | DOKAN_EVENT_FILELOCK_USER_MODE |      \
   DOKAN_EVENT_CASE_SENSITIVE | DOKAN_EVENT_ENABLE_NETWORK_UNMOUNT |   \
   DOKAN_EVENT_DISPATCH_DRIVER_LOGS | DOKAN_EVENT_ALLOW_IPC_BATCHING | \
   DOKAN_EVENT_DRIVE_LETTER_IN_USE | DOKAN_EVENT_DEBUG_LOCK |          \
   DOKAN_EVENT_DEBUG_OPLOCKS | DOKAN_EVENT_POSIX_UNLINK_RENAME)
// Bits 0..12 are translated explicitly between wire DOKAN_EVENT_* and SDK
// DOKAN_OPTION_* (never cast directly); DOKAN_EVENT_* bits 10..12 are
// wire-only.
// Bits 13..55 use 1:1 bit numbering between DOKAN_EVENT_* and DOKAN_OPTION_*.
// Reserved bits below are comment-only and inactive until implemented:
//   bit 14: DOKAN_EVENT_SAME_USER_SESSIONS (#1328)
//   bit 15: DOKAN_EVENT_TARGET_SESSION (#1196)
//   bit 16: DOKAN_EVENT_NO_INITIAL_MOUNT (#136)
//   bit 17: DOKAN_EVENT_REMOTE_DISK (#1331; single vetted mode, never raw
//           DeviceCharacteristics)
//   bit 18: reserved-zero on the wire (SDK-only DOKAN_OPTION_ASYNC, #1386)
//   bits 19..55: unassigned upstream 3.x pool (1:1 with DOKAN_OPTION_*;
//           multi-value policies such as DataCachePolicy belong in the
//           EVENT_START tail)
// Upper byte (bits 56..63) permanently reserved for implementation-private
// flags and feature bits; never assigned or rejected by standard upstream code.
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

// Dokan found a conflicting Dokan mount entry at the requested mount point that
// was not cleared (different or missing owner SID, entry still present after
// unmount, or a concurrent mount). For drive-letter mounts,
// DOKAN_DRIVER_INFO_AUTO_ASSIGN_REQUESTED is also set.
#define DOKAN_DRIVER_INFO_OLD_DRIVE_LEFT_MOUNTED 8

// The dokan driver is returning a mount response to the DLL before the mount
// manager has actually assigned a drive letter. We are not sure if this ever
// happens; if so, it should be very rare.
#define DOKAN_DRIVER_INFO_NO_MOUNT_POINT_ASSIGNED 16

// Dokan failed to set the reparse point for the mount point folder provided.
#define DOKAN_DRIVER_INFO_SET_REPARSE_POINT_FAILED 32

// Dokan failed to register the network volume's UNC provider with MUP.
// EVENT_DRIVER_INFO.DetailStatus carries the failing NTSTATUS.
#define DOKAN_DRIVER_INFO_UNC_REGISTER_FAILED 64u

#define DOKAN_EVENT_DRIVER_INFO_V3_0_SIZE 184u

// Output from FSCTL_EVENT_START. Callers must provide at least
// DOKAN_EVENT_DRIVER_INFO_V3_0_SIZE bytes; the driver writes the largest
// complete known version prefix that fits in OutputBufferLength, sets
// StructSize and IoStatus.Information to that copied byte count, and zeroes
// Reserved0 and Reserved1.
//
// On DOKAN_MOUNTED, ActiveFeatures reports the negotiated standard feature bits
// ((RequestedFeatures & ~DOKAN_FEATURE_PRIVATE_MASK) & SupportedFeatures, with
// bits 56..63 reserved for implementation-private extensions) and DetailStatus
// is STATUS_SUCCESS. On DOKAN_START_FAILED, SupportedFeatures is still
// populated, DetailStatus carries the failing NTSTATUS, and DeviceNumber,
// MountId, ActualDriveLetter, ActiveFeatures, and DeviceName are all zeroed.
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
  ULONG64 ActiveFeatures;
  NTSTATUS DetailStatus;
  ULONG Reserved1;
} EVENT_DRIVER_INFO, *PEVENT_DRIVER_INFO;

#define DOKAN_EVENT_START_V3_0_SIZE 96u

// Fixed header for FSCTL_EVENT_START (METHOD_BUFFERED).
//
// Framing:
// - StructSize is the byte size of the fixed header and must satisfy
//   DOKAN_EVENT_START_V3_0_SIZE <= StructSize <= InputBufferLength and
//   (StructSize & 7u) == 0. Unknown fixed-header tail bytes in
//   [sizeof(EVENT_START), StructSize) must be zero.
// - Trailing variable-length slices must start at or after StructSize, fit
//   within InputBufferLength, and not overlap one another. Unreferenced gap
//   bytes in [StructSize, InputBufferLength) are ignored.
// - MountPoint and UNCName lengths are UTF-16 byte counts excluding any
//   trailing NUL (even byte length, no embedded NULs). When a slice length is
//   0, its offset must also be 0.
// - MinorVersion is informational and never used to reject a mount.
// - Empty MountPoint is rejected for both disk and network mounts until
//   DRIVELESS_UNC (feature bit 14, #879) is implemented.
// - SectorSize and AllocationUnitSize configure per-mount volume geometry.
//   SectorSize == 0 selects DOKAN_DEFAULT_SECTOR_SIZE (512); non-zero values
//   must be a power of two in [DOKAN_MIN_SECTOR_SIZE, DOKAN_MAX_SECTOR_SIZE]
//   ([512, 32768]). AllocationUnitSize == 0 selects the resolved SectorSize;
//   non-zero values must be a power of two in [DOKAN_MIN_ALLOCATION_UNIT_SIZE,
//   DOKAN_MAX_ALLOCATION_UNIT_SIZE] ([512, 32 MiB]) and >= the resolved
//   SectorSize.
// - Private-mask rule: bits 56..63 (0xFF00000000000000ULL,
//   DOKAN_EVENT_PRIVATE_MASK / DOKAN_FEATURE_PRIVATE_MASK) are masked off
//   before standard Flags, RequestedFeatures, and RequiredFeatures checks and
//   are never assigned or rejected by standard upstream code.
// - VolumeSecurityDescriptor, when non-empty, must be a valid self-relative
//   SECURITY_DESCRIPTOR (at most VOLUME_SECURITY_DESCRIPTOR_MAX_SIZE bytes)
//   with a present, non-NULL DACL (SE_DACL_PRESENT set and non-NULL DACL;
//   callers wanting permissive access must pass an explicit DACL such as
//   D:(A;;GA;;;WD)). Only the DACL (DACL_SECURITY_INFORMATION) is applied to
//   the volume device object; Owner, Group, and SACL are accepted and ignored.
//
// Two-tier failure channel:
// - Tier 1 (direct IRP failure, IoStatus.Information == 0): undersized input or
//   output buffer (STATUS_BUFFER_TOO_SMALL); NULL SystemBuffer or malformed
//   framing such as invalid/misaligned/out-of-bounds StructSize,
//   malformed/out-of-bounds/overlapping slices, odd UTF-16 length, or embedded
//   NUL (STATUS_INVALID_PARAMETER); invalid VolumeSecurityDescriptor including
//   !SE_DACL_PRESENT or NULL DACL (STATUS_INVALID_SECURITY_DESCR);
//   authorization failures (STATUS_ACCESS_DENIED); and runtime resource,
//   unload, or pre-publication device-creation/volume-mount failures (for
//   example STATUS_INSUFFICIENT_RESOURCES, STATUS_DELETE_PENDING,
//   STATUS_DEVICE_REMOVED, or STATUS_NAME_TOO_LONG).
// - Tier 2 (STATUS_SUCCESS IRP carrying EVENT_DRIVER_INFO with
//   Status == DOKAN_START_FAILED, DetailStatus, and SupportedFeatures):
//   well-formed negotiation and semantic failures, including UserVersion !=
//   DOKAN_DRIVER_VERSION (unsigned !=, STATUS_REVISION_MISMATCH), non-zero
//   unknown header tail (STATUS_NOT_SUPPORTED), MountPoint/UNCName exceeding
//   internal storage capacity (STATUS_NAME_TOO_LONG), disabled
//   DOKAN_NETWORK_FILE_SYSTEM (STATUS_NOT_SUPPORTED), unknown DeviceType
//   (STATUS_INVALID_PARAMETER), unknown standard Flags (STATUS_NOT_SUPPORTED),
//   RequiredFeatures not a subset of RequestedFeatures
//   (STATUS_INVALID_PARAMETER), unmet RequiredFeatures (STATUS_NOT_SUPPORTED),
//   invalid SectorSize/AllocationUnitSize (STATUS_INVALID_PARAMETER), invalid
//   or empty MountPoint (STATUS_INVALID_PARAMETER), DOKAN_NETWORK_FILE_SYSTEM
//   or DOKAN_EVENT_CURRENT_SESSION combined with DOKAN_EVENT_MOUNT_MANAGER
//   (STATUS_INVALID_PARAMETER), non-empty UNCName on a non-network mount
//   (STATUS_INVALID_PARAMETER), mount-point conflict, assignment, or UNC
//   provider registration failures, and an unclaimed or raced mount trigger
//   that publishes no volume without recording a Tier 1 error.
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
  ULONG SectorSize;
  ULONG AllocationUnitSize;
  ULONG64 RequiredFeatures;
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

#define DOKAN_EVENT_MOUNT_POINT_INFO_V3_0_SIZE 48u

/**
 * \struct EVENT_MOUNT_POINT_INFO
 * \brief Variable-length 8-byte-aligned kernel-userland wire entry for
 *        FSCTL_EVENT_MOUNTPOINT_LIST.
 *
 * String offsets are relative to the start of the enclosing entry, and lengths
 * are UTF-16 byte counts excluding the trailing NUL terminator written into the
 * zeroed output buffer. MountPoint uses the normalized \\DosDevices\\... wire
 * form (for example, \\DosDevices\\M: or \\DosDevices\\C:\\path) when
 * non-empty. NextEntryOffset is 0 on the final entry.
 */
typedef struct _EVENT_MOUNT_POINT_INFO {
  /**
   * Byte size of the fixed header (>= DOKAN_EVENT_MOUNT_POINT_INFO_V3_0_SIZE).
   */
  ULONG StructSize;
  /** 8-byte-aligned byte offset to the next entry, or 0 on the last entry. */
  ULONG NextEntryOffset;
  /**
   * File system type: DOKAN_DISK_FILE_SYSTEM (0u) or
   * DOKAN_NETWORK_FILE_SYSTEM (1u).
   */
  ULONG Type;
  /** Session ID of calling process */
  ULONG SessionId;
  /** Contains information about the flags on the mount */
  ULONG64 MountOptions;
  /**
   * Relative offset to normalized \\DosDevices\\... MountPoint UTF-16 string,
   * or 0 when empty.
   */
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

// EVENT_CONTEXT.MajorFunction ranges:
//   0x00..0x1B: WDK IRP_MJ_* values
//   0x1C..0x1F: reserved (WDK headroom)
//   0x20..0x7F: upstream custom DOKAN_IRP_* values (feature-gated in 3.x)
//     0x20: DOKAN_IRP_LOG_MESSAGE (active; SerialNumber == 0, no reply)
//     0x21: DOKAN_IRP_ORPHAN_CREATE (active; inline-only on 0x812, pinned to
//           DOKAN_EVENT_CONTEXT_V3_0_SIZE == 128 bytes, SerialNumber == 0,
//           no reply, #1461)
//     0x22: reserved for DOKAN_IRP_CANCEL_REQUEST (#1386; SerialNumber == 0,
//           no reply)
//     0x23..0x7F: unassigned upstream 3.x pool (feature-gated)
//   0x80..0xFF: unassigned/reserved
//
// Any outbound EVENT_CONTEXT with SerialNumber == 0 denotes a no-reply
// notification; user mode must never send a reply frame for it.
#define DOKAN_IRP_LOG_MESSAGE 0x20
#define DOKAN_IRP_ORPHAN_CREATE 0x21

#pragma pack(pop)

#endif // PUBLIC_H_
