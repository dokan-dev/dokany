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

#ifndef DOKAN_H_
#define DOKAN_H_

/** \cond */
/*
 * Suppress winnt.h's subset of STATUS_* macros to avoid duplicate definitions
 * with <ntstatus.h>, while preserving any caller-defined WIN32_NO_STATUS.
 * <ntstatus.h> wraps its body in #ifndef WIN32_NO_STATUS inside its
 * #ifndef _NTSTATUS_ / #pragma once guard, so always include <ntstatus.h> with
 * WIN32_NO_STATUS temporarily undefined to avoid poisoning the include guard
 * with an empty read. If a prior <windows.h> already defined winnt.h's
 * STATUS_* subset (without STATUS_SUCCESS), suppress the resulting macro
 * redefinition diagnostic strictly around <ntstatus.h>.
 */
#ifdef WIN32_NO_STATUS
#include <windows.h>
#pragma push_macro("WIN32_NO_STATUS")
#undef WIN32_NO_STATUS
#define DOKAN_RESTORE_WIN32_NO_STATUS_
#else
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#endif
#if defined(STATUS_WAIT_0) && !defined(_NTSTATUS_)
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wmacro-redefined"
#elif defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4005)
#endif
#include <ntstatus.h>
#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif
#else
#include <ntstatus.h>
#endif
#ifdef DOKAN_RESTORE_WIN32_NO_STATUS_
#pragma pop_macro("WIN32_NO_STATUS")
#undef DOKAN_RESTORE_WIN32_NO_STATUS_
#endif
/** \endcond */

/** \cond */
#ifndef _In_
#define _In_
#endif
#ifndef _In_opt_
#define _In_opt_
#endif
#ifndef _In_z_
#define _In_z_
#endif
#ifndef _Out_
#define _Out_
#endif
#ifndef _Out_opt_
#define _Out_opt_
#endif
#ifndef _Inout_
#define _Inout_
#endif
#ifndef _Inout_opt_
#define _Inout_opt_
#endif
/** \endcond */

#ifdef DOKAN_EXPORTING
/** Export dokan API see also dokan.def for export */
#define DOKANAPI __stdcall
#else
/** Import dokan API */
#define DOKANAPI __declspec(dllimport) __stdcall
#endif

/** Change calling convention to standard call */
#define DOKAN_CALLBACK __stdcall

#ifdef __cplusplus
extern "C" {
#endif

/** @file */

/**
 * \defgroup Dokan Dokan
 * \brief Dokan Library const and methods
 */
/** @{ */

#ifndef DOKAN_MAJOR_API_VERSION
/** Major API version string used to construct driver and service names. */
#define DOKAN_MAJOR_API_VERSION L"3"
#endif
/**
 * \brief Pack a Dokan major, minor, and patch version into a 32-bit unsigned
 *        value.
 *
 * Encodes \a major in bits 16..31 (0..65535), \a minor in bits 8..15 (0..255),
 * and \a patch in bits 0..7 (0..255), masking each component to its field
 * width. Cast-free so it and \ref DOKAN_VERSION can be evaluated in \c \#if
 * preprocessor expressions.
 *
 * \param major Major version component (0..65535).
 * \param minor Minor version component (0..255).
 * \param patch Patch version component (0..255).
 * \return Packed unsigned version value (fits in \c ULONG).
 */
#define DOKAN_MAKE_VERSION(major, minor, patch) \
  ((((major) & 0xFFFFu) << 16) | (((minor) & 0xFFu) << 8) | ((patch) & 0xFFu))
/**
 * \brief Extract the major version component (bits 16..31) from a packed Dokan
 *        version (cast-free; usable in \c \#if expressions).
 * \param v Packed version created with \ref DOKAN_MAKE_VERSION.
 * \return Major version component (0..65535).
 */
#define DOKAN_VERSION_MAJOR(v) (((v) & 0xFFFF0000u) >> 16)
/**
 * \brief Extract the minor version component (bits 8..15) from a packed Dokan
 *        version (cast-free; usable in \c \#if expressions).
 * \param v Packed version created with \ref DOKAN_MAKE_VERSION.
 * \return Minor version component (0..255).
 */
#define DOKAN_VERSION_MINOR(v) (((v) & 0xFF00u) >> 8)
/**
 * \brief Extract the patch version component (bits 0..7) from a packed Dokan
 *        version (cast-free; usable in \c \#if expressions).
 * \param v Packed version created with \ref DOKAN_MAKE_VERSION.
 * \return Patch version component (0..255).
 */
#define DOKAN_VERSION_PATCH(v) ((v) & 0xFFu)
/**
 * The current packed Dokan version (\c 0x00030000u for version 3.0.0).
 * \see DOKAN_MAKE_VERSION
 * \see DOKAN_OPTIONS.Version
 */
#define DOKAN_VERSION DOKAN_MAKE_VERSION(3, 0, 0)
/**
 * Minimum packed Dokan 3.x version accepted (\c 0x00030000u for version 3.0.0).
 * \see DOKAN_MAKE_VERSION
 * \see DOKAN_OPTIONS.Version
 */
#define DOKAN_MINIMUM_COMPATIBLE_VERSION DOKAN_MAKE_VERSION(3, 0, 0)
/** Driver file name including the DOKAN_MAJOR_API_VERSION */
#define DOKAN_DRIVER_NAME L"dokan" DOKAN_MAJOR_API_VERSION L".sys"
/** Network provider name including the DOKAN_MAJOR_API_VERSION */
#define DOKAN_NP_NAME L"Dokan" DOKAN_MAJOR_API_VERSION
#ifndef VOLUME_SECURITY_DESCRIPTOR_MAX_SIZE
/** Maximum size in bytes of \ref DOKAN_OPTIONS.VolumeSecurityDescriptor. */
#define VOLUME_SECURITY_DESCRIPTOR_MAX_SIZE (1024 * 16)
#endif
/**
 * Default per-request IRP timeout, in milliseconds, selected when
 * \ref DOKAN_OPTIONS.Timeout is \c 0.
 */
#define DOKAN_IRP_TIMEOUT_DEFAULT_MS 15000u
/**
 * Minimum effective per-request IRP timeout, in milliseconds, for non-zero
 * \ref DOKAN_OPTIONS.Timeout values.
 */
#define DOKAN_IRP_TIMEOUT_MIN_MS 15000u
/**
 * Maximum effective per-request IRP timeout, in milliseconds, for
 * \ref DOKAN_OPTIONS.Timeout and each \ref DokanResetTimeout call.
 */
#define DOKAN_IRP_TIMEOUT_MAX_MS 300000u

/** @} */

/**
 * \defgroup DOKAN_NT_CONSTANTS NT File Operation Constants
 * \brief Public NT create, disposition, rename, and wildcard constants used
 *        with \ref DOKAN_OPERATIONS callbacks and \ref DokanIsNameInExpression.
 *
 * Each constant is guarded with \c \#ifndef and uses the exact literal value
 * from the Windows SDK and WDK headers so \c <dokan/dokan.h> can be included
 * before or after \c <winternl.h> without macro redefinition warnings.
 */
/** @{ */

#ifndef FILE_SUPERSEDE
/** Create disposition: replace existing file or create a new file. */
#define FILE_SUPERSEDE 0x00000000
#endif
#ifndef FILE_OPEN
/** Create disposition: open existing file; fail if it does not exist. */
#define FILE_OPEN 0x00000001
#endif
#ifndef FILE_CREATE
/** Create disposition: create a new file; fail if it already exists. */
#define FILE_CREATE 0x00000002
#endif
#ifndef FILE_OPEN_IF
/** Create disposition: open existing file or create a new file. */
#define FILE_OPEN_IF 0x00000003
#endif
#ifndef FILE_OVERWRITE
/** Create disposition: open and overwrite existing file; fail if absent. */
#define FILE_OVERWRITE 0x00000004
#endif
#ifndef FILE_OVERWRITE_IF
/** Create disposition: overwrite existing file or create a new file. */
#define FILE_OVERWRITE_IF 0x00000005
#endif
#ifndef FILE_MAXIMUM_DISPOSITION
/** Maximum valid NT create disposition value. */
#define FILE_MAXIMUM_DISPOSITION 0x00000005
#endif

#ifndef FILE_SUPERSEDED
/** Create result information: an existing file was superseded. */
#define FILE_SUPERSEDED 0x00000000
#endif
#ifndef FILE_OPENED
/** Create result information: an existing file or directory was opened. */
#define FILE_OPENED 0x00000001
#endif
#ifndef FILE_CREATED
/** Create result information: a new file or directory was created. */
#define FILE_CREATED 0x00000002
#endif
#ifndef FILE_OVERWRITTEN
/** Create result information: an existing file was overwritten. */
#define FILE_OVERWRITTEN 0x00000003
#endif
#ifndef FILE_EXISTS
/** Create result information: the target object already exists. */
#define FILE_EXISTS 0x00000004
#endif
#ifndef FILE_DOES_NOT_EXIST
/** Create result information: the target object does not exist. */
#define FILE_DOES_NOT_EXIST 0x00000005
#endif

#ifndef FILE_DIRECTORY_FILE
/** Create option: target must be a directory. */
#define FILE_DIRECTORY_FILE 0x00000001
#endif
#ifndef FILE_WRITE_THROUGH
/** Create option: write directly through any intermediate cache. */
#define FILE_WRITE_THROUGH 0x00000002
#endif
#ifndef FILE_SEQUENTIAL_ONLY
/** Create option: file access will be sequential. */
#define FILE_SEQUENTIAL_ONLY 0x00000004
#endif
#ifndef FILE_NO_INTERMEDIATE_BUFFERING
/** Create option: bypass system file cache for reads and writes. */
#define FILE_NO_INTERMEDIATE_BUFFERING 0x00000008
#endif
#ifndef FILE_SYNCHRONOUS_IO_ALERT
/** Create option: synchronous I/O with alertable waits. */
#define FILE_SYNCHRONOUS_IO_ALERT 0x00000010
#endif
#ifndef FILE_SYNCHRONOUS_IO_NONALERT
/** Create option: synchronous I/O with non-alertable waits. */
#define FILE_SYNCHRONOUS_IO_NONALERT 0x00000020
#endif
#ifndef FILE_NON_DIRECTORY_FILE
/** Create option: target must not be a directory. */
#define FILE_NON_DIRECTORY_FILE 0x00000040
#endif
#ifndef FILE_COMPLETE_IF_OPLOCKED
/**
 * Create option: complete the open immediately if it would block on an oplock
 * break.
 */
#define FILE_COMPLETE_IF_OPLOCKED 0x00000100
#endif
#ifndef FILE_NO_EA_KNOWLEDGE
/** Create option: caller does not understand extended attributes. */
#define FILE_NO_EA_KNOWLEDGE 0x00000200
#endif
#ifndef FILE_RANDOM_ACCESS
/** Create option: file access will be random. */
#define FILE_RANDOM_ACCESS 0x00000800
#endif
#ifndef FILE_DELETE_ON_CLOSE
/** Create option: delete the file when the last handle closes. */
#define FILE_DELETE_ON_CLOSE 0x00001000
#endif
#ifndef FILE_OPEN_BY_FILE_ID
/** Create option: FileName contains a file ID rather than a path. */
#define FILE_OPEN_BY_FILE_ID 0x00002000
#endif
#ifndef FILE_OPEN_FOR_BACKUP_INTENT
/** Create option: open for backup or restore semantics. */
#define FILE_OPEN_FOR_BACKUP_INTENT 0x00004000
#endif
#ifndef FILE_NO_COMPRESSION
/**
 * Create option: do not compress the file, even when created in a compressed
 * directory.
 */
#define FILE_NO_COMPRESSION 0x00008000
#endif
#ifndef FILE_OPEN_REQUIRING_OPLOCK
/**
 * Create option: open the file and require an oplock to be requested on the
 * returned handle before other operations proceed.
 */
#define FILE_OPEN_REQUIRING_OPLOCK 0x00010000
#endif
#ifndef FILE_DISALLOW_EXCLUSIVE
/**
 * Create option: NT flag requesting that the file system fail opening an
 * existing file with \c STATUS_ACCESS_DENIED when \c FILE_SHARE_READ is omitted
 * and the caller lacks write access.
 */
#define FILE_DISALLOW_EXCLUSIVE 0x00020000
#endif
#ifndef FILE_SESSION_AWARE
/**
 * Create option: mark the open as session-aware for per-session device and
 * file access checks.
 */
#define FILE_SESSION_AWARE 0x00040000
#endif
#ifndef FILE_RESERVE_OPFILTER
/** Create option: reserve a filter oplock when opening the file. */
#define FILE_RESERVE_OPFILTER 0x00100000
#endif
#ifndef FILE_OPEN_REPARSE_POINT
/** Create option: open a reparse point directly without normal reparse
 * processing. */
#define FILE_OPEN_REPARSE_POINT 0x00200000
#endif
#ifndef FILE_OPEN_NO_RECALL
/** Create option: do not recall file data from remote storage on open. */
#define FILE_OPEN_NO_RECALL 0x00400000
#endif
#ifndef FILE_OPEN_FOR_FREE_SPACE_QUERY
/**
 * Create option: NT flag indicating an open to query volume free space,
 * requesting that the file system capture the calling user context for
 * subsequent volume-information queries on the handle.
 */
#define FILE_OPEN_FOR_FREE_SPACE_QUERY 0x00800000
#endif

#ifndef FILE_DISPOSITION_DO_NOT_DELETE
/** Disposition flag: clear delete-on-close disposition. */
#define FILE_DISPOSITION_DO_NOT_DELETE 0x00000000
#endif
#ifndef FILE_DISPOSITION_DELETE
/** Disposition flag: mark file or directory for deletion. */
#define FILE_DISPOSITION_DELETE 0x00000001
#endif
#ifndef FILE_DISPOSITION_POSIX_SEMANTICS
/** Disposition flag: request POSIX unlink semantics on delete. */
#define FILE_DISPOSITION_POSIX_SEMANTICS 0x00000002
#endif
#ifndef FILE_DISPOSITION_FORCE_IMAGE_SECTION_CHECK
/** Disposition flag: force an image section check before deletion. */
#define FILE_DISPOSITION_FORCE_IMAGE_SECTION_CHECK 0x00000004
#endif
#ifndef FILE_DISPOSITION_ON_CLOSE
/** Disposition flag: modify the per-handle delete-on-close state. */
#define FILE_DISPOSITION_ON_CLOSE 0x00000008
#endif
#ifndef FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE
/** Disposition flag: allow deletion even when FILE_ATTRIBUTE_READONLY is set.
 */
#define FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE 0x00000010
#endif

#ifndef FILE_RENAME_REPLACE_IF_EXISTS
/** Rename flag: replace target if it already exists. */
#define FILE_RENAME_REPLACE_IF_EXISTS 0x00000001
#endif
#ifndef FILE_RENAME_POSIX_SEMANTICS
/** Rename flag: request POSIX replacement semantics on rename. */
#define FILE_RENAME_POSIX_SEMANTICS 0x00000002
#endif
#ifndef FILE_RENAME_SUPPRESS_PIN_STATE_INHERITANCE
/** Rename flag: suppress parent directory pin-state inheritance. */
#define FILE_RENAME_SUPPRESS_PIN_STATE_INHERITANCE 0x00000004
#endif
#ifndef FILE_RENAME_SUPPRESS_STORAGE_RESERVE_INHERITANCE
/** Rename flag: suppress parent directory storage-reserve ID inheritance. */
#define FILE_RENAME_SUPPRESS_STORAGE_RESERVE_INHERITANCE 0x00000008
#endif
#ifndef FILE_RENAME_NO_INCREASE_AVAILABLE_SPACE
/**
 * Rename flag: resize storage reserves so available space does not increase
 * (requires manage-volume access).
 */
#define FILE_RENAME_NO_INCREASE_AVAILABLE_SPACE 0x00000010
#endif
#ifndef FILE_RENAME_NO_DECREASE_AVAILABLE_SPACE
/**
 * Rename flag: resize storage reserves so available space does not decrease
 * (requires manage-volume access).
 */
#define FILE_RENAME_NO_DECREASE_AVAILABLE_SPACE 0x00000020
#endif
#ifndef FILE_RENAME_PRESERVE_AVAILABLE_SPACE
/**
 * Rename flag: combination of \c FILE_RENAME_NO_INCREASE_AVAILABLE_SPACE and
 * \c FILE_RENAME_NO_DECREASE_AVAILABLE_SPACE (requires manage-volume access).
 */
#define FILE_RENAME_PRESERVE_AVAILABLE_SPACE 0x00000030
#endif
#ifndef FILE_RENAME_IGNORE_READONLY_ATTRIBUTE
/** Rename flag: allow replacing a target with FILE_ATTRIBUTE_READONLY set. */
#define FILE_RENAME_IGNORE_READONLY_ATTRIBUTE 0x00000040
#endif
#ifndef FILE_RENAME_FORCE_RESIZE_TARGET_SR
/**
 * Rename flag: force the target storage reserve to grow by the renamed file
 * size (requires manage-volume access).
 */
#define FILE_RENAME_FORCE_RESIZE_TARGET_SR 0x00000080
#endif
#ifndef FILE_RENAME_FORCE_RESIZE_SOURCE_SR
/**
 * Rename flag: force the source storage reserve to shrink by the renamed file
 * size (requires manage-volume access).
 */
#define FILE_RENAME_FORCE_RESIZE_SOURCE_SR 0x00000100
#endif
#ifndef FILE_RENAME_FORCE_RESIZE_SR
/**
 * Rename flag: combination of \c FILE_RENAME_FORCE_RESIZE_TARGET_SR and
 * \c FILE_RENAME_FORCE_RESIZE_SOURCE_SR (requires manage-volume access).
 */
#define FILE_RENAME_FORCE_RESIZE_SR 0x00000180
#endif

#ifndef FILE_SUPPORTS_POSIX_UNLINK_RENAME
/**
 * Volume attribute flag indicating support for POSIX-style unlink and rename.
 * Do not advertise this flag from \ref DOKAN_OPERATIONS.GetVolumeInformation
 * until \c FILE_DISPOSITION_POSIX_SEMANTICS is also supported in a future
 * Dokan 3.x release.
 */
#define FILE_SUPPORTS_POSIX_UNLINK_RENAME 0x00000400
#endif

#ifndef DOS_STAR
/** DOS wildcard: matches zero or more characters without consuming the last
 * '.'. */
#define DOS_STAR (L'<')
#endif
#ifndef DOS_QM
/** DOS wildcard: matches one non-'.' character, or zero at '.' or end of name.
 */
#define DOS_QM (L'>')
#endif
#ifndef DOS_DOT
/** DOS wildcard: matches a literal '.', or zero characters at end of name. */
#define DOS_DOT (L'"')
#endif

/** @} */

/**
 * \defgroup DOKAN_OPTION DOKAN_OPTION
 * \brief All DOKAN_OPTION flags used in DOKAN_OPTIONS.Options
 * \see DOKAN_FILE_INFO
 */
/** @{ */

/**
 * Enable verbose debug log messages (\ref DOKAN_LOG_LEVEL_DEBUG) for this mount
 * instance when \ref DOKAN_OPTIONS.LogLevel is \ref DOKAN_LOG_LEVEL_DEFAULT.
 * Does not modify the process-default log flags configured by \ref DokanInit.
 */
#define DOKAN_OPTION_DEBUG 1ULL
/**
 * Direct this mount instance's built-in log output to \c stderr instead of
 * \c OutputDebugString when neither \ref DOKAN_OPTIONS.LogCallback nor
 * \ref DOKAN_INIT_OPTIONS.LogCallback is active.
 *
 * Setting this flag does not enable \ref DOKAN_OPTION_DEBUG on its own and does
 * not modify the process-default log flags configured by \ref DokanInit. When a
 * log callback is active, messages are delivered to that callback instead
 * (narrow messages fall back to the built-in sink only if UTF-16 conversion
 * fails).
 */
#define DOKAN_OPTION_STDERR (1ULL << 1)
/**
 * Enable the use of alternate stream paths in the form
 * <file-name>:<stream-name>. If this is not specified then the driver will
 * fail any attempt to access a path with a colon.
 */
#define DOKAN_OPTION_ALT_STREAM (1ULL << 2)
/** Enable mount drive as write-protected */
#define DOKAN_OPTION_WRITE_PROTECT (1ULL << 3)
/**
 * Use network drive - Dokan network provider needs to be installed and a
 * non-\c NULL \ref DOKAN_OPTIONS.UNCName provided (pass `L""` to omit MUP UNC
 * registration).
 *
 * Requires a drive-letter \ref DOKAN_OPTIONS.MountPoint; directory mount points
 * are rejected with \ref DOKAN_MOUNT_POINT_ERROR, and an empty or \c NULL
 * \ref DOKAN_OPTIONS.MountPoint is rejected for all mounts (including network
 * mounts) with \ref DOKAN_MOUNT_POINT_ERROR. Cannot be combined with
 * \ref DOKAN_OPTION_MOUNT_MANAGER. A non-empty \ref DOKAN_OPTIONS.UNCName on a
 * non-network mount is also rejected with \ref DOKAN_MOUNT_POINT_ERROR.
 *
 * When \ref DOKAN_OPTIONS.UNCName is non-empty on a network mount, the kernel
 * driver registers a machine-global Multiple UNC Provider (MUP) redirector via
 * \c FsRtlRegisterUncProvider, so the UNC path is visible across all sessions.
 * Mounting therefore requires an unsandboxed caller that is an elevated
 * administrator or has \c SeLoadDriverPrivilege enabled, even when
 * \ref DOKAN_OPTION_CURRENT_SESSION is set; otherwise the kernel driver rejects
 * the mount with \c STATUS_ACCESS_DENIED (reported as \ref DOKAN_START_ERROR by
 * \ref DokanMain and \ref DokanCreateFileSystem).
 */
#define DOKAN_OPTION_NETWORK (1ULL << 4)
/**
 * Use removable drive
 * Be aware that on some environments, the userland application will be denied
 * to communicate with the drive which will result in a unwanted unmount.
 * \see <a href="https://github.com/dokan-dev/dokany/issues/843">Issue #843</a>
 */
#define DOKAN_OPTION_REMOVABLE (1ULL << 5)
/**
 * Use Windows Mount Manager.
 * This option is highly recommended to use for better system integration.
 * Non-elevated callers must specify this option or
 * \ref DOKAN_OPTION_CURRENT_SESSION (for per-session drive letters), as global
 * non-MountManager mounts require a privileged caller.
 *
 * Global-namespace delegation: this option remains permitted for unsandboxed
 * non-elevated callers and creates machine-global `\GLOBAL??` symbolic links
 * and \c MountedDevices registry entries via the Windows Mount Manager.
 *
 * Cannot be combined with \ref DOKAN_OPTION_NETWORK or
 * \ref DOKAN_OPTION_CURRENT_SESSION. \ref DokanMain and
 * \ref DokanCreateFileSystem reject either combination with
 * \ref DOKAN_MOUNT_POINT_ERROR (and the kernel driver rejects it with
 * \c STATUS_INVALID_PARAMETER).
 *
 * If a drive letter is used but is busy, Mount manager will assign one for us
 * and \ref DOKAN_OPERATIONS.Mounted parameters will contain the new mount
 * point.
 */
#define DOKAN_OPTION_MOUNT_MANAGER (1ULL << 6)
/**
 * Mount the drive on current session only.
 * Requires a drive-letter \ref DOKAN_OPTIONS.MountPoint and is mutually
 * exclusive with \ref DOKAN_OPTION_MOUNT_MANAGER (\ref DokanMain and
 * \ref DokanCreateFileSystem reject the combination or any non-drive-letter
 * mount point with \ref DOKAN_MOUNT_POINT_ERROR; the kernel driver rejects the
 * \ref DOKAN_OPTION_MOUNT_MANAGER combination and empty mount points with
 * \c STATUS_INVALID_PARAMETER, while non-empty directory mount points are
 * rejected by the library). Required for non-elevated drive-letter
 * mounts that do not use \ref DOKAN_OPTION_MOUNT_MANAGER. When combined with
 * \ref DOKAN_OPTION_NETWORK and a non-empty \ref DOKAN_OPTIONS.UNCName, the
 * drive-letter symbolic link is still created in the caller's DOS device map
 * (which is global for \c LocalSystem), while the MUP UNC registration is
 * machine-global and still requires an unsandboxed caller that is an elevated
 * administrator or has \c SeLoadDriverPrivilege enabled (see
 * \ref DOKAN_OPTION_NETWORK).
 * Note: Because a Windows process has only one session ID (used here to define
 * the current session), impersonation does not mount into another user's
 * session (for example, from a system service). See issue #1196.
 */
#define DOKAN_OPTION_CURRENT_SESSION (1ULL << 7)
/**
 * Enable LockFile/UnlockFile operations in user mode. Otherwise Dokan manages
 * byte-range locks in the kernel driver.
 *
 * When enabled, the kernel driver still rejects directory lock/unlock requests
 * with \c STATUS_INVALID_PARAMETER, rejects post-cleanup locks with
 * \c STATUS_FILE_CLOSED, and breaks conflicting oplocks before dispatching
 * \ref DOKAN_OPERATIONS.LockFile to user mode. Because the kernel driver cannot
 * inspect user-mode byte-range lock ranges, shared file oplock requests
 * (Level 2, Read, and Read-Handle) are declined with
 * \c STATUS_OPLOCK_NOT_GRANTED while exclusive file oplocks and directory
 * oplocks remain supported.
 */
#define DOKAN_OPTION_FILELOCK_USER_MODE (1ULL << 8)
/**
 * Enable Case sensitive path.
 * By default all path are case insensitive.
 * For case sensitive: \c \\dir\\File and \c \\diR\\file are different files
 * but for case insensitive they are the same.
 */
#define DOKAN_OPTION_CASE_SENSITIVE (1ULL << 9)
/** Allows unmounting of network drive via explorer */
#define DOKAN_OPTION_ENABLE_UNMOUNT_NETWORK_DRIVE (1ULL << 10)
/**
 * Forward the kernel driver global and volume logs to the userland.
 * Requires an unsandboxed caller that is an elevated administrator or has
 * \c SeLoadDriverPrivilege enabled; otherwise the kernel driver rejects the
 * mount with \c STATUS_ACCESS_DENIED (reported as \ref DOKAN_START_ERROR by
 * \ref DokanMain and \ref DokanCreateFileSystem).
 * Can be very slow if single thread is enabled.
 */
#define DOKAN_OPTION_DISPATCH_DRIVER_LOGS (1ULL << 11)
/**
 * Pull batches of events from the driver instead of a single one and execute
 * them parallelly. This option should only be used on computers with low cpu
 * count and userland filesystem taking time to process requests (like remote
 * storage).
 */
#define DOKAN_OPTION_ALLOW_IPC_BATCHING (1ULL << 12)
/**
 * Opt in to POSIX-style rename semantics (\c FILE_RENAME_POSIX_SEMANTICS) on
 * \ref DOKAN_OPERATIONS.MoveFile.
 *
 * When unset, the kernel driver rejects \c FileRenameInformationEx requests
 * carrying \c FILE_RENAME_POSIX_SEMANTICS with \c STATUS_NOT_SUPPORTED without
 * forwarding them to user mode. When set, the filesystem must satisfy the
 * \c FILE_RENAME_POSIX_SEMANTICS contract documented on
 * \ref DOKAN_OPERATIONS.MoveFile (including resolving handle I/O and deletion
 * via \ref DOKAN_FILE_INFO.Context rather than by path).
 *
 * \c FILE_DISPOSITION_POSIX_SEMANTICS remains rejected with
 * \c STATUS_NOT_SUPPORTED in Dokan 3.0.0 even when this option is set; do not
 * advertise \c FILE_SUPPORTS_POSIX_UNLINK_RENAME from
 * \ref DOKAN_OPERATIONS.GetVolumeInformation until
 * \c FILE_DISPOSITION_POSIX_SEMANTICS ships in a future Dokan 3.x release.
 */
#define DOKAN_OPTION_POSIX_UNLINK_RENAME (1ULL << 13)
/**
 * Bitmask of all standard \ref DOKAN_OPTION flags defined in this header
 * (bits 0..13). Standard bits in 14..55 outside this mask are rejected by
 * \ref DokanMain and \ref DokanCreateFileSystem with
 * \ref DOKAN_INVALID_PARAMETER_ERROR.
 */
#define DOKAN_OPTION_VALID_STANDARD_MASK                                     \
  (DOKAN_OPTION_DEBUG | DOKAN_OPTION_STDERR | DOKAN_OPTION_ALT_STREAM |      \
   DOKAN_OPTION_WRITE_PROTECT | DOKAN_OPTION_NETWORK |                       \
   DOKAN_OPTION_REMOVABLE | DOKAN_OPTION_MOUNT_MANAGER |                     \
   DOKAN_OPTION_CURRENT_SESSION | DOKAN_OPTION_FILELOCK_USER_MODE |          \
   DOKAN_OPTION_CASE_SENSITIVE | DOKAN_OPTION_ENABLE_UNMOUNT_NETWORK_DRIVE | \
   DOKAN_OPTION_DISPATCH_DRIVER_LOGS | DOKAN_OPTION_ALLOW_IPC_BATCHING |     \
   DOKAN_OPTION_POSIX_UNLINK_RENAME)
/**
 * Upper-byte mask (bits 56..63) permanently reserved for
 * implementation-private \ref DOKAN_OPTIONS.Options flags. Never assigned or
 * rejected by standard upstream Dokan; forwarded unchanged to the kernel mount
 * request, where the standard upstream driver masks them off.
 */
#define DOKAN_OPTION_PRIVATE_MASK 0xFF00000000000000ULL

/*
 * Option bit-numbering contract (matching wire DOKAN_EVENT_* in sys/public.h):
 * - Bits 0..12 are translated explicitly between SDK DOKAN_OPTION_* and wire
 *   DOKAN_EVENT_* (never cast directly).
 * - Bits 13..55 use 1:1 bit numbering between DOKAN_OPTION_* and wire
 *   DOKAN_EVENT_*, except bit 18, which is reserved for SDK-only use and
 *   remains reserved-zero on the wire. Reserved bits below are comment-only and
 *   rejected until implemented:
 *     bit 14: DOKAN_OPTION_SAME_USER_SESSIONS (#1328)
 *     bit 15: DOKAN_OPTION_TARGET_SESSION (#1196)
 *     bit 16: DOKAN_OPTION_NO_INITIAL_MOUNT (#136)
 *     bit 17: DOKAN_OPTION_REMOTE_DISK (#1331; single vetted mode, never raw
 *             DeviceCharacteristics)
 *     bit 18: DOKAN_OPTION_ASYNC (#1386; SDK-only, reserved-zero on the wire)
 *     bits 19..55: unassigned upstream 3.x pool (multi-value policies belong in
 *             extensible struct tails rather than option bits)
 * - Bits 56..63 (DOKAN_OPTION_PRIVATE_MASK, 0xFF00000000000000ULL) are
 *   permanently reserved for implementation-private flags and are never
 *   assigned by standard upstream code.
 */

/** @} */

/**
 * \defgroup DOKAN_FEATURE DOKAN_FEATURE
 * \brief Negotiated 3.x feature bits used with
 *        \ref DOKAN_OPTIONS.RequestedFeatures,
 *        \ref DOKAN_OPTIONS.RequiredFeatures, and
 *        \ref DokanGetActiveFeatures.
 */
/** @{ */

#ifndef DOKAN_FEATURE_NETWORK_FS
/**
 * Network file system redirector support (\c DOKAN_ENABLE_NETWORK_FS) compiled
 * into the loaded driver.
 */
#define DOKAN_FEATURE_NETWORK_FS (1ULL << 0)
#endif
#ifndef DOKAN_FEATURE_OPTIONAL_FSCTLS
/**
 * Optional FSCTL support (\c DOKAN_ENABLE_OPTIONAL_FSCTLS, including
 * \ref DokanResetTimeout and \ref DokanOpenRequestorToken) compiled into the
 * loaded driver.
 */
#define DOKAN_FEATURE_OPTIONAL_FSCTLS (1ULL << 1)
#endif
#ifndef DOKAN_FEATURE_PRIVATE_MASK
/**
 * Upper-byte mask (bits 56..63) permanently reserved for
 * implementation-private feature bits. Never assigned or rejected by standard
 * upstream Dokan; excluded from standard subset and support checks and
 * forwarded unchanged to the kernel mount request.
 */
#define DOKAN_FEATURE_PRIVATE_MASK 0xFF00000000000000ULL
#endif

/** @} */

/**
 * \defgroup DOKAN_LOG_LEVEL DOKAN_LOG_LEVEL
 * \brief Severity levels passed to \ref DOKAN_LOG_CALLBACK.
 */
/** @{ */

/** Default log level (unspecified; use the library default). */
#define DOKAN_LOG_LEVEL_DEFAULT 0u
/** Error diagnostic (unconditional failure message). */
#define DOKAN_LOG_LEVEL_ERROR 1u
/** Warning diagnostic (recoverable or unexpected condition). */
#define DOKAN_LOG_LEVEL_WARNING 2u
/** Informational diagnostic (for example, service lifecycle status). */
#define DOKAN_LOG_LEVEL_INFO 3u
/** Verbose debug diagnostic (emitted when debug logging is enabled). */
#define DOKAN_LOG_LEVEL_DEBUG 4u

/** @} */

/**
 * \defgroup DOKAN_INIT_FLAG DOKAN_INIT_FLAG
 * \brief Initialization flags used in \ref DOKAN_INIT_OPTIONS.Flags.
 */
/** @{ */

/**
 * Enable verbose process-default debug logging (\ref DOKAN_LOG_LEVEL_DEBUG).
 *
 * Applied on the \c 0 to \c 1 \ref DokanInit transition.
 * \ref DokanCreateFileSystem and \ref DokanMain do not modify this
 * process-default flag; individual mounts configure logging through
 * \ref DOKAN_OPTION_DEBUG, \ref DOKAN_OPTION_STDERR,
 * \ref DOKAN_OPTIONS.LogLevel, and \ref DOKAN_OPTIONS.LogCallback.
 */
#define DOKAN_INIT_FLAG_DEBUG (1u << 0)
/**
 * Direct the built-in process-default log sink to \c stderr instead of
 * \c OutputDebugString when \ref DOKAN_INIT_OPTIONS.LogCallback is \c NULL.
 *
 * Like \ref DOKAN_OPTION_STDERR, setting this flag does not enable
 * \ref DOKAN_INIT_FLAG_DEBUG on its own. When
 * \ref DOKAN_INIT_OPTIONS.LogCallback is non-\c NULL, emitted messages are
 * delivered to the callback instead of \c stderr or \c OutputDebugString.
 */
#define DOKAN_INIT_FLAG_STDERR (1u << 1)

/** @} */

/**
 * \defgroup DOKAN_FILE_SYSTEM_TYPE DOKAN_FILE_SYSTEM_TYPE
 * \brief File system device types reported in
 *        \ref DOKAN_MOUNT_POINT_INFO.Type.
 */
/** @{ */

#ifndef DOKAN_DISK_FILE_SYSTEM
/** Local disk file system mount (default). */
#define DOKAN_DISK_FILE_SYSTEM 0u
#endif
#ifndef DOKAN_NETWORK_FILE_SYSTEM
/** Network redirector file system mount (\ref DOKAN_OPTION_NETWORK). */
#define DOKAN_NETWORK_FILE_SYSTEM 1u
#endif

/** @} */

/*
 * Pin all public structs and unions to 8-byte packing (/Zp8) so their layouts
 * do not depend on a caller's ambient /Zp or #pragma pack setting.
 *
 * StructSize growth rule (single-owner upstream 3.x only;
 * implementation-private extensions must not append to shared structs): every
 * 3.x growth step of an 8-byte-aligned extensible struct must append a multiple
 * of 8 bytes with zero implicit padding on Win32, x64, and ARM64, and assert
 * sizeof(V3_k) > sizeof(V3_{k-1}).
 */
#pragma pack(push, 8)

/**
 * \struct DOKAN_UNICODE_STRING
 * \brief Layout-compatible counted UTF-16 string descriptor matching NT
 *        \c UNICODE_STRING without requiring \c <winternl.h>.
 */
typedef struct _DOKAN_UNICODE_STRING {
  /** Length, in bytes, of the string stored in \ref Buffer (excluding any NUL). */
  USHORT Length;
  /** Allocated capacity, in bytes, of \ref Buffer. */
  USHORT MaximumLength;
  /** Read-only pointer to the UTF-16 character buffer. */
  PCWSTR Buffer;
} DOKAN_UNICODE_STRING, *PDOKAN_UNICODE_STRING;

/**
 * \struct DOKAN_ACCESS_STATE
 * \brief User-mode copy of the kernel \c ACCESS_STATE passed during
 *        \ref DOKAN_OPERATIONS.ZwCreateFile.
 */
typedef struct _DOKAN_ACCESS_STATE {
  /** Whether security evaluation has already been performed. */
  BOOLEAN SecurityEvaluated;
  /** Whether an audit event should be generated for this open. */
  BOOLEAN GenerateAudit;
  /** Whether an audit event should be generated when the handle closes. */
  BOOLEAN GenerateOnClose;
  /** Whether privilege use should be audited. */
  BOOLEAN AuditPrivileges;
  /** Access state flags from the kernel \c ACCESS_STATE. */
  ULONG Flags;
  /** Access rights not yet granted to the caller. */
  ACCESS_MASK RemainingDesiredAccess;
  /** Access rights already granted to the caller. */
  ACCESS_MASK PreviouslyGrantedAccess;
  /** Original access rights requested by the caller. */
  ACCESS_MASK OriginalDesiredAccess;
  /**
   * Optional read-only self-relative security descriptor for newly created
   * objects, or \c NULL.
   */
  const VOID *SecurityDescriptor;
  /** Counted UTF-16 object name from the kernel \c ACCESS_STATE. */
  DOKAN_UNICODE_STRING ObjectName;
  /** Counted UTF-16 object type name from the kernel \c ACCESS_STATE. */
  DOKAN_UNICODE_STRING ObjectType;
} DOKAN_ACCESS_STATE, *PDOKAN_ACCESS_STATE;

/**
 * \struct DOKAN_IO_SECURITY_CONTEXT
 * \brief User-mode copy of the kernel \c IO_SECURITY_CONTEXT passed to
 *        \ref DOKAN_OPERATIONS.ZwCreateFile.
 */
typedef struct _DOKAN_IO_SECURITY_CONTEXT {
  /** Access state and optional security descriptor for the create request. */
  DOKAN_ACCESS_STATE AccessState;
  /** Access rights requested for the create operation. */
  ACCESS_MASK DesiredAccess;
} DOKAN_IO_SECURITY_CONTEXT, *PDOKAN_IO_SECURITY_CONTEXT;

/**
 * \defgroup DOKAN_CREATE_PARAM_FLAG DOKAN_CREATE_PARAM_FLAG
 * \brief Flags set by the Dokan library in \ref DOKAN_CREATE_PARAMS.Flags.
 */
/** @{ */

/**
 * Set on conditional-create dispositions (\c FILE_OPEN_IF,
 * \c FILE_OVERWRITE_IF, and \c FILE_SUPERSEDE) when kernel \c SeAssignSecurity
 * failed on the caller's explicit creator security descriptor.
 * \ref DOKAN_CREATE_PARAMS.SdAssignStatus carries the failing \c NTSTATUS and
 * \ref DOKAN_ACCESS_STATE.SecurityDescriptor is \c NULL.
 *
 * When this flag is set, the file system must return
 * \ref DOKAN_CREATE_PARAMS.SdAssignStatus without creating a new object (after
 * normal path/parent and disposition checks), while allowing opens of existing
 * objects to succeed and retain their existing security descriptor (including
 * \c FILE_SUPERSEDE returning \c FILE_SUPERSEDED, matching NTFS). In Dokan
 * 3.0.0, both \c dokan3.dll and \c dokan3.sys reject any \c FILE_CREATED reply
 * (including a newly created alternate data stream on an existing file) with
 * \ref DOKAN_CREATE_PARAMS.SdAssignStatus; see
 * \ref DOKAN_OPERATIONS.ZwCreateFile for details.
 */
#define DOKAN_CREATE_PARAM_SD_ASSIGN_FAILED (1u << 0)

/*
 * Reserved 3.x DOKAN_CREATE_PARAMS.Flags bits (comment-only; always 0 in 3.0.0;
 * SDK-level bitmask, distinct from wire CREATE_CONTEXT.CreateFlags):
 *   bit 1: DOKAN_CREATE_PARAM_KERNEL_REQUESTOR (#149)
 *   bit 2: DOKAN_CREATE_PARAM_RAW_SD (#316)
 *   bit 3: DOKAN_CREATE_PARAM_FORCE_ACCESS_CHECK (#149)
 *   bits 4..31: unassigned upstream 3.x pool
 */

/** @} */

/**
 * \struct DOKAN_CREATE_PARAMS
 * \brief Extensible read-only input parameters passed to
 *        \ref DOKAN_OPERATIONS.ZwCreateFile.
 *
 * Populated by the Dokan library for the duration of a single
 * \ref DOKAN_OPERATIONS.ZwCreateFile call (48 bytes on Win32, 56 bytes on x64
 * and ARM64, zero implicit padding). Callbacks compiled against a newer 3.x
 * header must check \ref DOKAN_CREATE_PARAMS.StructSize before reading any
 * future 3.x tail field.
 */
typedef struct _DOKAN_CREATE_PARAMS {
  /**
   * Size of this structure, in bytes (at least
   * \ref DOKAN_CREATE_PARAMS_V3_0_SIZE; initialized to
   * \c sizeof(DOKAN_CREATE_PARAMS) by the loaded library).
   */
  ULONG StructSize;
  /** Bitmask of \ref DOKAN_CREATE_PARAM_FLAG values. */
  ULONG Flags;
  /**
   * Requested \c ACCESS_MASK for the object. Its \c MAXIMUM_ALLOWED bit is kept
   * aligned with the effective remaining mask
   * (\ref DOKAN_ACCESS_STATE.RemainingDesiredAccess, or
   * \ref DOKAN_IO_SECURITY_CONTEXT.DesiredAccess when both
   * \c RemainingDesiredAccess and
   * \ref DOKAN_ACCESS_STATE.PreviouslyGrantedAccess are \c 0) by \c dokan3.sys
   * and \c dokan3.dll.
   */
  ACCESS_MASK DesiredAccess;
  /**
   * Bitmask of \c FILE_ATTRIBUTE_* flags to apply when creating, overwriting,
   * or superseding a file (\c 0 on \c SL_OPEN_TARGET_DIRECTORY parent opens and
   * child existence probes).
   */
  ULONG FileAttributes;
  /** Bitmask of \c FILE_SHARE_* flags (or \c 0 for exclusive access). */
  ULONG ShareAccess;
  /**
   * NT create disposition (\c FILE_SUPERSEDE through \c FILE_OVERWRITE_IF;
   * always \c FILE_OPEN on \c SL_OPEN_TARGET_DIRECTORY parent opens and child
   * existence probes, and downgraded from \c FILE_OPEN_IF to \c FILE_OPEN on
   * write-protected mounts).
   */
  ULONG CreateDisposition;
  /** NT create options (\c FILE_VALID_OPTION_FLAGS subset). */
  ULONG CreateOptions;
  /**
   * Failing \c NTSTATUS from kernel \c SeAssignSecurity when
   * \ref DOKAN_CREATE_PARAM_SD_ASSIGN_FAILED is set in \ref Flags;
   * \c STATUS_SUCCESS otherwise.
   */
  NTSTATUS SdAssignStatus;
  /**
   * Initial allocation size, in bytes, from \c IRP->Overlay.AllocationSize for
   * newly created, overwritten, or superseded files (\c 0 on
   * \c SL_OPEN_TARGET_DIRECTORY parent opens and child existence probes).
   * Ignored by NTFS on directory creation and on existing \c FILE_OPEN /
   * \c FILE_OPEN_IF opens; negative values are rejected by \c dokan3.dll with
   * \c STATUS_INVALID_PARAMETER before calling
   * \ref DOKAN_OPERATIONS.ZwCreateFile.
   */
  LARGE_INTEGER AllocationSize;
  /**
   * Read-only security context for this create request (non-\c NULL when
   * invoked by \c dokan3.dll; valid only for the duration of the callback).
   */
  const DOKAN_IO_SECURITY_CONTEXT *SecurityContext;
  /** Reserved for future 3.x use. Always \c NULL in 3.0.0. */
  PVOID ReservedPtr;
} DOKAN_CREATE_PARAMS, *PDOKAN_CREATE_PARAMS;

#if defined(_WIN64) || defined(__LP64__)
/**
 * Size, in bytes, of the Dokan 3.0.0 \ref DOKAN_CREATE_PARAMS layout
 * (48 bytes on 32-bit targets, 56 bytes on 64-bit targets).
 */
#define DOKAN_CREATE_PARAMS_V3_0_SIZE 56u
#else
/**
 * Size, in bytes, of the Dokan 3.0.0 \ref DOKAN_CREATE_PARAMS layout
 * (48 bytes on 32-bit targets, 56 bytes on 64-bit targets).
 */
#define DOKAN_CREATE_PARAMS_V3_0_SIZE 48u
#endif

/**
 * \defgroup DOKAN_CREATE_RESULT_FLAG DOKAN_CREATE_RESULT_FLAG
 * \brief Validity flags set by the file system in
 *        \ref DOKAN_CREATE_RESULT.Flags.
 */
/** @{ */

/**
 * Indicates that \ref DOKAN_CREATE_RESULT.Information was populated by the file
 * system. Required on \c FILE_OPEN_IF, \c FILE_OVERWRITE_IF, and
 * \c FILE_SUPERSEDE; optional on \c FILE_OPEN, \c FILE_CREATE, and
 * \c FILE_OVERWRITE (when clear, \ref DOKAN_CREATE_RESULT.Information must
 * remain \c 0 and defaults to \c FILE_OPENED, \c FILE_CREATED, or
 * \c FILE_OVERWRITTEN).
 */
#define DOKAN_CREATE_RESULT_HAS_INFORMATION (1u << 0)

/**
 * Indicates that \ref DOKAN_CREATE_RESULT.GrantedAccess was populated by the
 * file system. Required on \c MAXIMUM_ALLOWED opens and forbidden when
 * \c MAXIMUM_ALLOWED is clear (in which case
 * \ref DOKAN_CREATE_RESULT.GrantedAccess must remain \c 0).
 */
#define DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS (1u << 1)

/**
 * Indicates that \ref DOKAN_CREATE_RESULT.EndOfFile and
 * \ref DOKAN_CREATE_RESULT.AllocationSize were populated by the file system.
 * When set, both values must be non-negative (do not pass
 * \ref DOKAN_ALLOCATION_SIZE_ZERO; literal \c 0 is unambiguous). When clear,
 * both fields must remain \c 0.
 */
#define DOKAN_CREATE_RESULT_HAS_SIZES (1u << 2)

/*
 * Reserved 3.x DOKAN_CREATE_RESULT.Flags bits (comment-only; must be 0 in
 * 3.0.0):
 *   bits 3..31: unassigned upstream 3.x pool
 */

/** @} */

/**
 * \struct DOKAN_CREATE_RESULT
 * \brief Extensible output structure populated by
 *        \ref DOKAN_OPERATIONS.ZwCreateFile on \c STATUS_SUCCESS.
 *
 * The Dokan library zero-initializes this structure (32 bytes on Win32, x64,
 * and ARM64, zero implicit padding) and sets
 * \ref DOKAN_CREATE_RESULT.StructSize to \c sizeof(DOKAN_CREATE_RESULT) before
 * calling \ref DOKAN_OPERATIONS.ZwCreateFile (using a separate scratch instance
 * for any \c SL_OPEN_TARGET_DIRECTORY child existence probe). Callbacks must
 * preserve \ref DOKAN_CREATE_RESULT.StructSize and must not unconditionally
 * call `ZeroMemory(Result, sizeof(*Result))`, which clears \c StructSize and
 * would write past the buffer supplied by an older 3.x library; callbacks
 * compiled against a newer 3.x header must check
 * \ref DOKAN_CREATE_RESULT.StructSize before reading or writing any future 3.x
 * tail field.
 */
typedef struct _DOKAN_CREATE_RESULT {
  /**
   * Size of this structure, in bytes (at least
   * \ref DOKAN_CREATE_RESULT_V3_0_SIZE; initialized to
   * \c sizeof(DOKAN_CREATE_RESULT) by the loaded library). Must be preserved by
   * the callback; modifying it is rejected with \c STATUS_INVALID_PARAMETER
   * when \ref DOKAN_OPERATIONS.ZwCreateFile returns \c STATUS_SUCCESS.
   */
  ULONG StructSize;
  /**
   * Bitmask of \ref DOKAN_CREATE_RESULT_FLAG values. Unknown bits are rejected
   * with \c STATUS_INVALID_PARAMETER when \ref DOKAN_OPERATIONS.ZwCreateFile
   * returns \c STATUS_SUCCESS.
   */
  ULONG Flags;
  /**
   * NT create outcome (\c FILE_SUPERSEDED, \c FILE_OPENED, \c FILE_CREATED, or
   * \c FILE_OVERWRITTEN) matching \ref DOKAN_CREATE_PARAMS.CreateDisposition
   * when \ref DOKAN_CREATE_RESULT_HAS_INFORMATION is set; must remain \c 0 when
   * that flag is clear.
   */
  ULONG Information;
  /**
   * Effective access mask granted on a \c MAXIMUM_ALLOWED open when
   * \ref DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS is set; must remain \c 0 when
   * that flag is clear. See \ref DOKAN_OPERATIONS.ZwCreateFile for validation
   * rules.
   */
  ACCESS_MASK GrantedAccess;
  /**
   * Logical file size (end-of-file offset), in bytes, when
   * \ref DOKAN_CREATE_RESULT_HAS_SIZES is set (must be `>= 0`); must remain
   * \c 0 when that flag is clear.
   */
  LARGE_INTEGER EndOfFile;
  /**
   * Raw allocation size, in bytes, when \ref DOKAN_CREATE_RESULT_HAS_SIZES is
   * set (must be `>= 0`; literal \c 0 reports zero, and
   * \ref DOKAN_ALLOCATION_SIZE_ZERO is rejected with
   * \c STATUS_INVALID_PARAMETER); must remain \c 0 when that flag is clear.
   * For non-directory, non-\c SL_OPEN_TARGET_DIRECTORY opens, \c dokan3.sys
   * clamps its cached FCB header \c AllocationSize to at least \ref EndOfFile
   * and skips stale non-destructive replies if the FCB size epoch advanced
   * while the create was in flight.
   */
  LARGE_INTEGER AllocationSize;
} DOKAN_CREATE_RESULT, *PDOKAN_CREATE_RESULT;

/**
 * Size, in bytes, of the Dokan 3.0.0 \ref DOKAN_CREATE_RESULT layout
 * (32 bytes on Win32, x64, and ARM64).
 */
#define DOKAN_CREATE_RESULT_V3_0_SIZE 32u

/**
 * \defgroup DOKAN_WRITE_RESULT_FLAG DOKAN_WRITE_RESULT_FLAG
 * \brief Validity and growth flags set by the file system in
 *        \ref DOKAN_WRITE_RESULT.Flags.
 */
/** @{ */

/**
 * Indicates that \ref DOKAN_WRITE_RESULT.EndOffset carries the resolved
 * post-write end offset (must be `>= BytesWritten`). Required when
 * \ref DOKAN_FILE_INFO.WriteToEndOfFile is non-zero (or \c Offset is \c -1),
 * \ref DOKAN_FILE_INFO.PagingIo is \c FALSE, and
 * \ref DOKAN_WRITE_RESULT.BytesWritten is greater than \c 0. Optional on
 * non-append writes (where \c dokan3.dll and \c dokan3.sys compute the
 * effective end offset as `Offset + BytesWritten` when `BytesWritten > 0`) and
 * on zero-byte writes. When clear, \ref DOKAN_WRITE_RESULT.EndOffset must
 * remain \c 0.
 */
#define DOKAN_WRITE_RESULT_HAS_END_OFFSET (1u << 0)

/**
 * Indicates that \ref DOKAN_WRITE_RESULT.EndOfFile and
 * \ref DOKAN_WRITE_RESULT.AllocationSize were populated by the file system.
 * When set, both values must be non-negative (do not pass
 * \ref DOKAN_ALLOCATION_SIZE_ZERO; literal \c 0 is unambiguous). When clear,
 * both fields must remain \c 0.
 */
#define DOKAN_WRITE_RESULT_HAS_SIZES (1u << 1)

/**
 * Indicates that the file system authoritatively reports whether the write
 * extended logical end-of-file via \ref DOKAN_WRITE_RESULT_EOF_EXTENDED
 * (controlling \c FILE_NOTIFY_CHANGE_SIZE on non-empty non-paging writes;
 * ignored on paging writes and zero-byte writes). When clear, \c dokan3.sys
 * falls back to whether the write advanced its cached FCB \c FileSize.
 */
#define DOKAN_WRITE_RESULT_GROWTH_KNOWN (1u << 2)

/**
 * Indicates that the write extended logical end-of-file. Requires
 * \ref DOKAN_WRITE_RESULT_GROWTH_KNOWN to also be set; setting this bit alone
 * is rejected with \c STATUS_INVALID_PARAMETER. Ignored on paging writes and
 * zero-byte writes.
 */
#define DOKAN_WRITE_RESULT_EOF_EXTENDED (1u << 3)

/*
 * Reserved 3.x DOKAN_WRITE_RESULT.Flags bits (comment-only; must be 0
 * in 3.0.0): bits 4..31: unassigned upstream 3.x pool
 */

/** @} */

/**
 * \struct DOKAN_WRITE_RESULT
 * \brief Extensible output structure populated by
 *        \ref DOKAN_OPERATIONS.WriteFile on \c STATUS_SUCCESS.
 *
 * The Dokan library zero-initializes this structure (40 bytes on Win32, x64,
 * and ARM64, 8-byte aligned, zero implicit padding) and sets
 * \ref DOKAN_WRITE_RESULT.StructSize to \c sizeof(DOKAN_WRITE_RESULT) before
 * calling \ref DOKAN_OPERATIONS.WriteFile. Callbacks must preserve
 * \ref DOKAN_WRITE_RESULT.StructSize and must not unconditionally call
 * `ZeroMemory(Result, sizeof(*Result))`, which clears \c StructSize and would
 * write past the buffer supplied by an older 3.x library; callbacks compiled
 * against a newer 3.x header must check \ref DOKAN_WRITE_RESULT.StructSize
 * before reading or writing any future 3.x tail field.
 *
 * Ignored when \ref DOKAN_OPERATIONS.WriteFile returns a failing
 * (`!NT_SUCCESS`) status.
 */
typedef struct _DOKAN_WRITE_RESULT {
  /**
   * Size of this structure, in bytes (at least
   * \ref DOKAN_WRITE_RESULT_V3_0_SIZE; initialized to
   * \c sizeof(DOKAN_WRITE_RESULT) by the loaded library). Must be preserved by
   * the callback; modifying it is rejected with \c STATUS_INVALID_PARAMETER
   * when \ref DOKAN_OPERATIONS.WriteFile returns \c STATUS_SUCCESS.
   */
  ULONG StructSize;
  /**
   * Bitmask of \ref DOKAN_WRITE_RESULT_FLAG values. Unknown bits and
   * \ref DOKAN_WRITE_RESULT_EOF_EXTENDED without
   * \ref DOKAN_WRITE_RESULT_GROWTH_KNOWN are rejected with
   * \c STATUS_INVALID_PARAMETER when \ref DOKAN_OPERATIONS.WriteFile returns
   * \c STATUS_SUCCESS.
   */
  ULONG Flags;
  /**
   * Total number of bytes written. Must be `<= NumberOfBytesToWrite` on
   * \c STATUS_SUCCESS (otherwise rejected with \c STATUS_INVALID_PARAMETER).
   */
  ULONG BytesWritten;
  /**
   * Reserved for future 3.x use. Must remain \c 0 on \c STATUS_SUCCESS
   * (otherwise rejected with \c STATUS_INVALID_PARAMETER).
   */
  ULONG Reserved0;
  /**
   * Resolved post-write end offset (byte offset immediately following the last
   * byte written), in bytes, when \ref DOKAN_WRITE_RESULT_HAS_END_OFFSET is set
   * (must be `>= BytesWritten`); must remain \c 0 when that flag is clear. On
   * non-empty non-paging append writes, \c dokan3.sys uses this value to
   * advance cached FCB \c FileSize and, on synchronous I/O,
   * \c CurrentByteOffset.
   */
  LARGE_INTEGER EndOffset;
  /**
   * Post-write logical file size (end-of-file offset), in bytes, when
   * \ref DOKAN_WRITE_RESULT_HAS_SIZES is set (must be `>= 0`); must remain
   * \c 0 when that flag is clear. On non-empty non-paging writes, \c dokan3.sys
   * monotonically advances its cached FCB \c FileSize to at least the larger of
   * \ref EndOffset and \ref EndOfFile.
   */
  LARGE_INTEGER EndOfFile;
  /**
   * Raw post-write allocation size, in bytes, when
   * \ref DOKAN_WRITE_RESULT_HAS_SIZES is set (must be `>= 0`; literal \c 0
   * reports zero, and \ref DOKAN_ALLOCATION_SIZE_ZERO is rejected with
   * \c STATUS_INVALID_PARAMETER); must remain \c 0 when that flag is clear. On
   * non-empty non-paging writes, \c dokan3.sys monotonically advances its
   * cached FCB header \c AllocationSize (clamped to at least the target cached
   * \c FileSize).
   */
  LARGE_INTEGER AllocationSize;
} DOKAN_WRITE_RESULT, *PDOKAN_WRITE_RESULT;

/**
 * Size, in bytes, of the Dokan 3.0.0 \ref DOKAN_WRITE_RESULT layout
 * (40 bytes on Win32, x64, and ARM64).
 */
#define DOKAN_WRITE_RESULT_V3_0_SIZE 40u

/**
 * \defgroup DOKAN_MUTATION_RESULT_FLAG DOKAN_MUTATION_RESULT_FLAG
 * \brief Validity flags set by the file system in
 *        \ref DOKAN_MUTATION_RESULT.Flags.
 */
/** @{ */

/**
 * Indicates that \ref DOKAN_MUTATION_RESULT.EndOfFile and
 * \ref DOKAN_MUTATION_RESULT.AllocationSize were populated by the file system.
 * Valid on \ref DOKAN_OPERATIONS.SetAllocationSize (must remain clear on
 * \ref DOKAN_OPERATIONS.Cleanup in 3.0.0). When set, both values must be
 * non-negative (do not pass \ref DOKAN_ALLOCATION_SIZE_ZERO; literal \c 0 is
 * unambiguous). When clear, both fields must remain \c 0.
 */
#define DOKAN_MUTATION_RESULT_HAS_SIZES (1u << 0)

/*
 * Reserved 3.x DOKAN_MUTATION_RESULT.Flags bits (comment-only; must be 0 in
 * 3.0.0):
 *   bit 1 (1u << 1): DOKAN_MUTATION_RESULT_HAS_OUTCOME (feature bit 29, #1661)
 *   bit 2 (1u << 2): DOKAN_MUTATION_RESULT_HAS_NOTIFY_FILTER (feature bit 13,
 *                    #1175)
 *   bits 3..31: unassigned upstream 3.x pool
 */

/** @} */

/**
 * \defgroup DOKAN_CLEANUP_OUTCOME DOKAN_CLEANUP_OUTCOME
 * \brief Deletion disposition values reported in
 *        \ref DOKAN_MUTATION_RESULT.Outcome by \ref DOKAN_OPERATIONS.Cleanup.
 *
 * Outward \c IRP_MJ_CLEANUP always completes with \c STATUS_SUCCESS regardless
 * of the reported outcome.
 */
/** @{ */

#ifndef DOKAN_CLEANUP_OUTCOME_UNKNOWN
/**
 * Default/unspecified outcome. On a final delete cleanup
 * (\ref DOKAN_FILE_INFO.DeletePending is \c TRUE), \c dokan3.sys treats
 * deletion as completed once all in-flight cleanups on the FCB finish; on a
 * non-final provisional \c FILE_DELETE_ON_CLOSE cleanup, it conservatively
 * commits \c DELETE_PENDING on the FCB.
 */
#define DOKAN_CLEANUP_OUTCOME_UNKNOWN 0u
#endif

#ifndef DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING
/**
 * The file system accepted pending deletion without unlinking the object yet
 * (for example, on a non-final \c FILE_DELETE_ON_CLOSE cleanup carrying
 * \ref DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE). On a final delete cleanup,
 * keeps \c DELETE_PENDING committed on the FCB without latching final-delete
 * completion or emitting \c FILE_ACTION_REMOVED.
 */
#define DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING 1u
#endif

#ifndef DOKAN_CLEANUP_OUTCOME_DECLINED
/**
 * The file system declined deletion (for example, \c FILE_DELETE_ON_CLOSE on a
 * non-empty directory). On a non-final provisional \c FILE_DELETE_ON_CLOSE
 * cleanup, \c dokan3.sys rolls back provisional \c DELETE_PENDING when no other
 * provisional contributor or in-flight final delete cleanup remains and a live
 * sibling handle exists (never clearing an already-committed
 * \c SetFileDisposition delete). On a final delete cleanup, clears
 * \c DELETE_PENDING (unless a concurrent live sibling committed an explicit
 * delete) and suppresses \c FILE_ACTION_REMOVED.
 */
#define DOKAN_CLEANUP_OUTCOME_DECLINED 2u
#endif

#ifndef DOKAN_CLEANUP_OUTCOME_REMOVED
/**
 * The file system removed (unlinked) the object on a final delete cleanup
 * (\ref DOKAN_FILE_INFO.DeletePending is \c TRUE), latching final-delete
 * completion so \c dokan3.sys emits \c FILE_ACTION_REMOVED once all in-flight
 * cleanups on the FCB finish. On a non-final cleanup in 3.0.0, this value does
 * not latch final-delete completion and is treated like
 * \ref DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING for provisional
 * \c FILE_DELETE_ON_CLOSE promotion.
 */
#define DOKAN_CLEANUP_OUTCOME_REMOVED 3u
#endif

/** @} */

/**
 * \struct DOKAN_MUTATION_RESULT
 * \brief Extensible output structure populated by
 *        \ref DOKAN_OPERATIONS.Cleanup and
 *        \ref DOKAN_OPERATIONS.SetAllocationSize.
 *
 * The Dokan library zero-initializes this structure (32 bytes on Win32, x64,
 * and ARM64, 8-byte aligned, zero implicit padding) and sets
 * \ref DOKAN_MUTATION_RESULT.StructSize to \c sizeof(DOKAN_MUTATION_RESULT)
 * before calling the callback. Callbacks must preserve
 * \ref DOKAN_MUTATION_RESULT.StructSize and must not unconditionally call
 * `ZeroMemory(Result, sizeof(*Result))`, which clears \c StructSize and would
 * write past the buffer supplied by an older 3.x library; callbacks compiled
 * against a newer 3.x header must check \ref DOKAN_MUTATION_RESULT.StructSize
 * before reading or writing any future 3.x tail field.
 */
typedef struct _DOKAN_MUTATION_RESULT {
  /**
   * Size of this structure, in bytes (at least
   * \ref DOKAN_MUTATION_RESULT_V3_0_SIZE; initialized to
   * \c sizeof(DOKAN_MUTATION_RESULT) by the loaded library). Must be preserved
   * by the callback.
   */
  ULONG StructSize;
  /**
   * Bitmask of \ref DOKAN_MUTATION_RESULT_FLAG values. On
   * \ref DOKAN_OPERATIONS.SetAllocationSize, only
   * \ref DOKAN_MUTATION_RESULT_HAS_SIZES is valid in 3.0.0. On
   * \ref DOKAN_OPERATIONS.Cleanup, must remain \c 0 in 3.0.0 (\ref Outcome is
   * read directly without a flag bit).
   */
  ULONG Flags;
  /**
   * On \ref DOKAN_OPERATIONS.Cleanup, one of the \ref DOKAN_CLEANUP_OUTCOME
   * values (`0..3`). On \ref DOKAN_OPERATIONS.SetAllocationSize, reserved and
   * must remain \c 0 in 3.0.0.
   */
  ULONG Outcome;
  /**
   * Reserved for future 3.x change-notification filtering (#1175). Must remain
   * \c 0 in 3.0.0.
   */
  ULONG NotifyFilter;
  /**
   * Effective post-operation logical file size (end-of-file offset), in bytes,
   * when \ref DOKAN_MUTATION_RESULT_HAS_SIZES is set on
   * \ref DOKAN_OPERATIONS.SetAllocationSize (must be `>= 0`); must remain \c 0
   * when that flag is clear and on \ref DOKAN_OPERATIONS.Cleanup.
   */
  LARGE_INTEGER EndOfFile;
  /**
   * Raw effective post-operation allocation size, in bytes, when
   * \ref DOKAN_MUTATION_RESULT_HAS_SIZES is set on
   * \ref DOKAN_OPERATIONS.SetAllocationSize (must be `>= 0`; literal \c 0
   * reports zero, and \ref DOKAN_ALLOCATION_SIZE_ZERO is rejected with
   * \c STATUS_INVALID_PARAMETER); must remain \c 0 when that flag is clear and
   * on \ref DOKAN_OPERATIONS.Cleanup. \c dokan3.sys clamps its cached FCB
   * header \c AllocationSize to at least the reconciled \c EndOfFile.
   */
  LARGE_INTEGER AllocationSize;
} DOKAN_MUTATION_RESULT, *PDOKAN_MUTATION_RESULT;

/**
 * Size, in bytes, of the Dokan 3.0.0 \ref DOKAN_MUTATION_RESULT layout
 * (32 bytes on Win32, x64, and ARM64).
 */
#define DOKAN_MUTATION_RESULT_V3_0_SIZE 32u

/**
 * \defgroup DOKAN_VOLUME_INFO_FLAG DOKAN_VOLUME_INFO_FLAG
 * \brief Flags set by \ref DOKAN_OPERATIONS.GetVolumeInformation in
 *        \ref DOKAN_VOLUME_INFORMATION.Flags.
 */
/** @{ */

/**
 * Indicates that \ref DOKAN_VOLUME_INFORMATION.VolumeCreationTime is populated
 * and should be reported in \c FILE_FS_VOLUME_INFORMATION.VolumeCreationTime.
 * When clear, \c VolumeCreationTime must remain \c 0 and \c 0 is reported.
 */
#define DOKAN_VOLUME_INFO_HAS_CREATION_TIME (1u << 0)

/** @} */

/**
 * \struct DOKAN_VOLUME_INFORMATION
 * \brief Extensible volume and file system metadata buffer passed to
 *        \ref DOKAN_OPERATIONS.GetVolumeInformation.
 *
 * Before invoking \ref DOKAN_OPERATIONS.GetVolumeInformation, the Dokan library
 * zero-initializes this structure, sets
 * \ref DOKAN_VOLUME_INFORMATION.StructSize to
 * \c sizeof(DOKAN_VOLUME_INFORMATION), and populates
 * \ref DOKAN_VOLUME_INFORMATION.VolumeNameBuffer /
 * \ref DOKAN_VOLUME_INFORMATION.VolumeNameSize and
 * \ref DOKAN_VOLUME_INFORMATION.FileSystemNameBuffer /
 * \ref DOKAN_VOLUME_INFORMATION.FileSystemNameSize with zero-initialized,
 * library-owned \c WCHAR buffers.
 *
 * Callbacks must preserve \c StructSize and the four library-owned buffer
 * pointer and capacity fields, and must not unconditionally call
 * `ZeroMemory(VolumeInfo, sizeof(*VolumeInfo))`, which clears \c StructSize and
 * the buffer descriptors and would write past the buffer supplied by an older
 * 3.x library. Callbacks compiled against a newer 3.x header must check
 * \ref DOKAN_VOLUME_INFORMATION.StructSize before reading or writing any future
 * 3.x tail field.
 *
 * On \c STATUS_SUCCESS, the library rejects a modified \c StructSize, unknown
 * \c Flags bits, a non-zero \c VolumeCreationTime when
 * \ref DOKAN_VOLUME_INFO_HAS_CREATION_TIME is clear, any non-zero byte in
 * \c Reserved0, modified buffer pointer/capacity fields, or a non-\c NULL name
 * buffer lacking a terminating NUL within its \c WCHAR capacity with
 * \c STATUS_INVALID_PARAMETER (without caching \c VolumeSerialNumber).
 */
typedef struct _DOKAN_VOLUME_INFORMATION {
  /**
   * Size of this structure, in bytes (at least
   * \ref DOKAN_VOLUME_INFORMATION_V3_0_SIZE; initialized to
   * \c sizeof(DOKAN_VOLUME_INFORMATION) by the loaded library). Must be
   * preserved by the callback.
   */
  ULONG StructSize;
  /**
   * Bitmask of \ref DOKAN_VOLUME_INFO_FLAG values. Only
   * \ref DOKAN_VOLUME_INFO_HAS_CREATION_TIME is valid in 3.0.0; unknown bits
   * are rejected with \c STATUS_INVALID_PARAMETER.
   */
  ULONG Flags;
  /**
   * 64-bit volume serial number. Cached per mounted instance after a validated
   * \c STATUS_SUCCESS reply: the full 64 bits are returned in
   * \c FILE_ID_INFORMATION.VolumeSerialNumber, while the low 32 bits
   * (`(ULONG)VolumeSerialNumber`) are returned in
   * \c FILE_FS_VOLUME_INFORMATION.VolumeSerialNumber.
   */
  ULONG64 VolumeSerialNumber;
  /**
   * Volume creation timestamp (100-nanosecond intervals since
   * 1601-01-01 UTC, per \c FILE_FS_VOLUME_INFORMATION) when
   * \ref DOKAN_VOLUME_INFO_HAS_CREATION_TIME is set; must remain \c 0 when that
   * flag is clear.
   */
  LARGE_INTEGER VolumeCreationTime;
  /**
   * Maximum length, in \c WCHAR code units, of a single file name component
   * supported by the file system (returned in
   * \c FILE_FS_ATTRIBUTE_INFORMATION.MaximumComponentNameLength).
   */
  ULONG MaximumComponentLength;
  /**
   * File system capability flags (such as \c FILE_CASE_PRESERVED_NAMES and
   * \c FILE_UNICODE_ON_DISK) returned in
   * \c FILE_FS_ATTRIBUTE_INFORMATION.FileSystemAttributes.
   * \c FILE_READ_ONLY_VOLUME is automatically added when
   * \ref DOKAN_OPTION_WRITE_PROTECT is set.
   */
  ULONG FileSystemFlags;
  /**
   * Library-supplied capacity of \ref VolumeNameBuffer in \c WCHAR code units,
   * including the terminating NUL (\c 0 if and only if \ref VolumeNameBuffer is
   * \c NULL). Must be preserved by the callback.
   */
  ULONG VolumeNameSize;
  /**
   * Library-supplied capacity of \ref FileSystemNameBuffer in \c WCHAR code
   * units, including the terminating NUL (\c 0 if and only if
   * \ref FileSystemNameBuffer is \c NULL). Must be preserved by the callback.
   */
  ULONG FileSystemNameSize;
  /**
   * Non-zero if the file system supports object-oriented file system objects
   * (normalized to \c TRUE or \c FALSE in
   * \c FILE_FS_VOLUME_INFORMATION.SupportsObjects).
   */
  BOOLEAN SupportsObjects;
  /** Reserved for future 3.x use. All 7 bytes must remain \c 0. */
  UCHAR Reserved0[7];
  /**
   * Optional library-owned, zero-initialized buffer receiving the
   * NUL-terminated volume label (up to `VolumeNameSize - 1` \c WCHAR code units
   * plus NUL), or \c NULL when \ref VolumeNameSize is \c 0. The pointer itself
   * must be preserved by the callback.
   */
  LPWSTR VolumeNameBuffer;
  /**
   * Optional library-owned, zero-initialized buffer receiving the
   * NUL-terminated file system name (up to `FileSystemNameSize - 1` \c WCHAR
   * code units plus NUL), or \c NULL when \ref FileSystemNameSize is \c 0. The
   * pointer itself must be preserved by the callback.
   */
  LPWSTR FileSystemNameBuffer;
} DOKAN_VOLUME_INFORMATION, *PDOKAN_VOLUME_INFORMATION;

#if defined(_WIN64) || defined(__LP64__)
/**
 * Size, in bytes, of the Dokan 3.0.0 \ref DOKAN_VOLUME_INFORMATION layout
 * (56 bytes on 32-bit targets, 64 bytes on 64-bit targets).
 */
#define DOKAN_VOLUME_INFORMATION_V3_0_SIZE 64u
#else
/**
 * Size, in bytes, of the Dokan 3.0.0 \ref DOKAN_VOLUME_INFORMATION layout
 * (56 bytes on 32-bit targets, 64 bytes on 64-bit targets).
 */
#define DOKAN_VOLUME_INFORMATION_V3_0_SIZE 56u
#endif

/**
 * \defgroup DOKAN_LOCK_FLAG DOKAN_LOCK_FLAG
 * \brief Flags passed to \ref DOKAN_OPERATIONS.LockFile in \c LockFlags.
 *
 * Note that these bit positions are intentionally distinct from Win32
 * \c LOCKFILE_* and WDK \c SL_* lock flags (whose exclusive and
 * fail-immediately bits are in the opposite order); always test the
 * \c DOKAN_LOCK_* constants rather than forwarding \c LockFlags directly.
 */
/** @{ */

/**
 * Request an exclusive byte-range lock. When clear, a shared lock is requested.
 */
#define DOKAN_LOCK_EXCLUSIVE (1u << 0)

/**
 * Fail immediately (typically with \c STATUS_LOCK_NOT_GRANTED) if the requested
 * byte-range lock cannot be acquired without waiting. When clear, the caller
 * requested a blocking lock wait; in 3.0.0, however,
 * \ref DOKAN_OPERATIONS.LockFile is synchronous with no cancellation
 * notification (#1386) and remains subject to caller cancellation and
 * \ref DOKAN_OPTIONS.Timeout (see \ref DOKAN_OPERATIONS.LockFile for blocking
 * caveats).
 */
#define DOKAN_LOCK_FAIL_IMMEDIATELY (1u << 1)

/** @} */

/**
 * \struct DOKAN_MOUNT_POINT_INFO
 * \brief Extensible active Dokan mount point entry returned by
 *        \ref DokanGetMountPointList.
 *
 * Entries are stored inside a single library-owned arena allocation, each
 * 8-byte aligned, with variable-length NUL-terminated UTF-16 strings stored in
 * the same arena. Array indexing (\c list[i]) is forbidden because entries are
 * separated by variable strides (and future 3.x releases may grow
 * \ref DOKAN_MOUNT_POINT_INFO.StructSize); always walk entries using
 * \ref DOKAN_NEXT_MOUNT_POINT_INFO bounded by \c *nbRead, and do not
 * dereference the returned sentinel when \c *nbRead is \c 0. All entries and
 * their \c LPCWSTR fields remain valid only until
 * \ref DokanReleaseMountPointList is called.
 */
typedef struct _DOKAN_MOUNT_POINT_INFO {
  /**
   * Byte size of this entry's fixed header (at least
   * \ref DOKAN_MOUNT_POINT_INFO_V3_0_SIZE; set to
   * \c sizeof(DOKAN_MOUNT_POINT_INFO) by the loaded library). Callers compiled
   * against a newer 3.x header must check
   * \ref DOKAN_MOUNT_POINT_INFO.StructSize before reading any 3.x tail field.
   */
  ULONG StructSize;
  /**
   * 8-byte-aligned byte offset from the start of this entry to the next entry
   * in the arena, or \c 0 on the final entry.
   */
  ULONG NextEntryOffset;
  /**
   * File system device type: \ref DOKAN_DISK_FILE_SYSTEM (\c 0u) or
   * \ref DOKAN_NETWORK_FILE_SYSTEM (\c 1u).
   */
  ULONG Type;
  /** Session ID of the mounting process, or \c (ULONG)-1 for all sessions. */
  ULONG SessionId;
  /**
   * Bitmask of \ref DOKAN_OPTION flags active on this mount point, translated
   * from the driver's wire flags (never raw \c DOKAN_EVENT_* bits).
   *
   * \ref DOKAN_OPTION_NETWORK is set when \ref DOKAN_MOUNT_POINT_INFO.Type is
   * \ref DOKAN_NETWORK_FILE_SYSTEM. \ref DOKAN_OPTION_ALLOW_IPC_BATCHING
   * reflects the effective IPC batching mode sent to the driver. Bits 13..55
   * (excluding SDK-only bit 18, which is reserved-zero on the wire) are mapped
   * 1:1, and \ref DOKAN_OPTION_PRIVATE_MASK (bits 56..63) is preserved
   * unchanged from the wire entry (the standard upstream driver masks private
   * bits off at mount time). Userland-only logging flags
   * (\ref DOKAN_OPTION_DEBUG and \ref DOKAN_OPTION_STDERR) are never set, and
   * wire-only flags (\c DOKAN_EVENT_DRIVE_LETTER_IN_USE,
   * \c DOKAN_EVENT_DEBUG_LOCK, and \c DOKAN_EVENT_DEBUG_OPLOCKS) are not mapped
   * into \ref DOKAN_OPTION.
   */
  ULONG64 MountOptions;
  /**
   * Non-\c NULL, NUL-terminated mount point stored in the same arena
   * (\c L"" when empty). Any leading \c \\DosDevices\\ wire prefix (matched
   * ASCII case-insensitively) is stripped, and a stripped bare drive letter
   * such as \c \\DosDevices\\M: is normalized to \c "M:\\"; directory mount
   * points such as \c \\DosDevices\\C:\\mount\\dokan become
   * \c "C:\\mount\\dokan".
   */
  LPCWSTR MountPoint;
  /**
   * Non-\c NULL, NUL-terminated UNC name used for a network volume stored in
   * the same arena, or \c L"" when empty.
   */
  LPCWSTR UNCName;
  /**
   * Non-\c NULL, NUL-terminated kernel device name stored in the same arena, or
   * \c L"" when empty.
   */
  LPCWSTR DeviceName;
  /**
   * Reserved pointer for future 3.x use (keeps an even pointer count). Always
   * \c NULL in Dokan 3.0.0.
   */
  PVOID ReservedPtr;
  /* Future 3.x tail fields (for example VolumeId, #136, and VisibilityFlags,
   * #1328) append here in multiples of 8 bytes. */
} DOKAN_MOUNT_POINT_INFO, *PDOKAN_MOUNT_POINT_INFO;

/** Pointer to a constant \ref DOKAN_MOUNT_POINT_INFO. */
typedef const DOKAN_MOUNT_POINT_INFO *PCDOKAN_MOUNT_POINT_INFO;

#if defined(_WIN64) || defined(__LP64__)
/**
 * Size, in bytes, of the Dokan 3.0.0 \ref DOKAN_MOUNT_POINT_INFO layout
 * (40 bytes on 32-bit targets, 56 bytes on 64-bit targets).
 */
#define DOKAN_MOUNT_POINT_INFO_V3_0_SIZE 56u
#else
/**
 * Size, in bytes, of the Dokan 3.0.0 \ref DOKAN_MOUNT_POINT_INFO layout
 * (40 bytes on 32-bit targets, 56 bytes on 64-bit targets).
 */
#define DOKAN_MOUNT_POINT_INFO_V3_0_SIZE 40u
#endif

/**
 * \brief Advance to the next \ref DOKAN_MOUNT_POINT_INFO entry in an arena
 *        returned by \ref DokanGetMountPointList.
 *
 * \param entry Non-\c NULL pointer to a valid entry in a non-empty list
 *        (\c *nbRead > 0). Evaluated more than once; do not pass an expression
 *        with side effects.
 * \return Pointer to the next 8-byte-aligned entry, or \c NULL when \a entry is
 *         the final entry (\c NextEntryOffset == 0).
 */
#define DOKAN_NEXT_MOUNT_POINT_INFO(entry)                         \
  ((entry)->NextEntryOffset == 0u                                  \
       ? NULL                                                      \
       : (const DOKAN_MOUNT_POINT_INFO *)((const UCHAR *)(entry) + \
                                          (entry)->NextEntryOffset))

/**
 * \struct DOKAN_BASIC_INFORMATION
 * \brief Extensible NT-native timestamps and file attributes passed to
 *        \ref DOKAN_OPERATIONS.SetFileBasicInformation.
 *
 * Populated by the Dokan library (40 bytes on Win32, x64, and ARM64, zero
 * implicit padding) with \ref DOKAN_BASIC_INFORMATION.StructSize set to
 * \c sizeof(DOKAN_BASIC_INFORMATION). Unlike WDK \c FILE_BASIC_INFORMATION,
 * \ref DOKAN_BASIC_INFORMATION.FileAttributes sits at offset 4 immediately
 * after \ref DOKAN_BASIC_INFORMATION.StructSize; always copy field by field
 * rather than via \c memcpy.
 *
 * Per [MS-FSCC], a timestamp value of 0 leaves that timestamp unchanged, -1
 * freezes automatic updates on the handle, and -2 restores automatic updates.
 * A \ref FileAttributes value of 0 leaves file attributes unchanged.
 */
typedef struct _DOKAN_BASIC_INFORMATION {
  /**
   * Size of this structure, in bytes (at least
   * \ref DOKAN_BASIC_INFORMATION_V3_0_SIZE; set to
   * \c sizeof(DOKAN_BASIC_INFORMATION) by the loaded library). Callbacks
   * compiled against a newer 3.x header must check
   * \ref DOKAN_BASIC_INFORMATION.StructSize before reading any future 3.x tail
   * field.
   */
  ULONG StructSize;
  /** Bitmask of \c FILE_ATTRIBUTE_* flags, or 0 to leave attributes unchanged.
   */
  ULONG FileAttributes;
  /** File creation time (100-nanosecond intervals since January 1, 1601 UTC), or 0 / -1 / -2. */
  LARGE_INTEGER CreationTime;
  /** File last access time (100-nanosecond intervals since January 1, 1601 UTC), or 0 / -1 / -2. */
  LARGE_INTEGER LastAccessTime;
  /** File last write time (100-nanosecond intervals since January 1, 1601 UTC), or 0 / -1 / -2. */
  LARGE_INTEGER LastWriteTime;
  /** File metadata change time (100-nanosecond intervals since January 1, 1601 UTC), or 0 / -1 / -2. */
  LARGE_INTEGER ChangeTime;
} DOKAN_BASIC_INFORMATION, *PDOKAN_BASIC_INFORMATION;

/**
 * Size, in bytes, of the Dokan 3.0.0 \ref DOKAN_BASIC_INFORMATION layout
 * (40 bytes on Win32, x64, and ARM64).
 */
#define DOKAN_BASIC_INFORMATION_V3_0_SIZE 40u

/** Opaque handle to a running Dokan file system instance. */
typedef struct DOKAN_HANDLE__ *DOKAN_HANDLE;
/** Pointer to a \ref DOKAN_HANDLE. */
typedef DOKAN_HANDLE *PDOKAN_HANDLE;

/**
 * \brief Callback invoked for formatted Dokan library log messages.
 *
 * May be invoked concurrently from multiple threads, including internal worker
 * threads and detached broadcast callbacks, and while internal library locks
 * are held (for example, on a mount worker thread before filesystem
 * termination is signaled). \a Message is a NUL-terminated UTF-16 string valid
 * only for the duration of the call.
 *
 * The callback must not unwind exceptions across the C ABI boundary, must not
 * call back into \ref DokanInit, \ref DokanShutdown, \ref DokanMain,
 * \ref DokanCreateFileSystem, \ref DokanCloseHandle, or
 * \ref DokanWaitForFileSystemClosed (or otherwise wait synchronously on
 * filesystem termination or the emitting worker's progress; queue teardown to
 * another thread and return promptly), must not perform blocking I/O on a
 * mounted Dokan volume, and must not block on a lock held by any thread inside
 * a Dokan API call (such as \ref DokanInit, \ref DokanShutdown,
 * \ref DokanMain, \ref DokanCreateFileSystem, \ref DokanCloseHandle, or
 * \ref DokanWaitForFileSystemClosed). Re-entrant library log emissions on the
 * same thread while a callback is executing are suppressed.
 *
 * For a process-default callback (\ref DOKAN_INIT_OPTIONS.LogCallback), the
 * callback and \a Context must remain valid until the final \ref DokanShutdown
 * call (dropping the initialization reference count from \c 1 to \c 0) returns;
 * that call waits for any in-flight callback invocations to finish before
 * returning.
 *
 * For a per-instance callback (\ref DOKAN_OPTIONS.LogCallback), both the
 * callback and \a Context must remain valid until \ref DokanCloseHandle,
 * \ref DokanMain, or a failing \ref DokanCreateFileSystem returns (or until the
 * final \ref DokanShutdown returns if the instance handle was left open). All
 * external API calls taking the \ref DOKAN_HANDLE (such as
 * \ref DokanNotifyCreate) must also finish before \ref DokanCloseHandle is
 * called, because \ref DokanCloseHandle frees the instance and its stored log
 * configuration. Detached shell/volume-broadcast callbacks are not joined by
 * \ref DokanCloseHandle and always route to the process-default \ref DokanInit
 * sink instead of \ref DOKAN_OPTIONS.LogCallback.
 *
 * \param Level One of the \ref DOKAN_LOG_LEVEL severity constants.
 * \param Message NUL-terminated UTF-16 formatted diagnostic message.
 * \param Context Opaque pointer supplied in \ref DOKAN_INIT_OPTIONS.LogContext
 *        or \ref DOKAN_OPTIONS.LogContext.
 */
typedef VOID(DOKAN_CALLBACK *DOKAN_LOG_CALLBACK)(_In_ ULONG Level,
                                                 _In_z_ LPCWSTR Message,
                                                 _In_opt_ PVOID Context);

/**
 * \struct DOKAN_INIT_OPTIONS
 * \brief Extensible process-wide initialization options for \ref DokanInit.
 *
 * Zero-initialize this structure and set \ref DOKAN_INIT_OPTIONS.StructSize to
 * \c sizeof(DOKAN_INIT_OPTIONS). Callers compiled against a newer 3.x header
 * may pass a larger \ref DOKAN_INIT_OPTIONS.StructSize that is a multiple of
 * \c sizeof(PVOID) provided every trailing byte in
 * `[sizeof(DOKAN_INIT_OPTIONS), StructSize)` is zero.
 */
typedef struct _DOKAN_INIT_OPTIONS {
  /**
   * Size of this structure, in bytes. Must be at least
   * \ref DOKAN_INIT_OPTIONS_V3_0_SIZE and a multiple of \c sizeof(PVOID).
   */
  ULONG StructSize;
  /** Bitmask of \ref DOKAN_INIT_FLAG values. Unknown bits are rejected. */
  ULONG Flags;
  /**
   * Optional process-default log callback, or \c NULL to use
   * \c OutputDebugString (or \c stderr when \ref DOKAN_INIT_FLAG_STDERR is
   * set). When non-\c NULL, emitted messages are routed to this callback
   * instead of the built-in sink (narrow messages fall back to the built-in
   * sink only if UTF-16 conversion fails).
   */
  DOKAN_LOG_CALLBACK LogCallback;
  /**
   * Opaque caller context forwarded to \ref DOKAN_INIT_OPTIONS.LogCallback, or
   * \c NULL. Ignored when \ref DOKAN_INIT_OPTIONS.LogCallback is \c NULL.
   */
  PVOID LogContext;
} DOKAN_INIT_OPTIONS, *PDOKAN_INIT_OPTIONS;

#if defined(_WIN64) || defined(__LP64__)
/**
 * Size, in bytes, of the Dokan 3.0.0 \ref DOKAN_INIT_OPTIONS layout
 * (16 bytes on 32-bit targets, 24 bytes on 64-bit targets).
 */
#define DOKAN_INIT_OPTIONS_V3_0_SIZE 24u
#else
/**
 * Size, in bytes, of the Dokan 3.0.0 \ref DOKAN_INIT_OPTIONS layout
 * (16 bytes on 32-bit targets, 24 bytes on 64-bit targets).
 */
#define DOKAN_INIT_OPTIONS_V3_0_SIZE 16u
#endif

/**
 * \struct DOKAN_OPTIONS
 * \brief Extensible Dokan mount options describing Dokan device behavior.
 *
 * Zero-initialize this structure and set \ref DOKAN_OPTIONS.StructSize to
 * \c sizeof(DOKAN_OPTIONS). Callers compiled against a newer 3.x header may
 * pass a larger \ref DOKAN_OPTIONS.StructSize that is a multiple of 8 bytes
 * provided every trailing byte in `[sizeof(DOKAN_OPTIONS), StructSize)` is
 * zero.
 *
 * \ref DokanMain and \ref DokanCreateFileSystem never mutate the caller's
 * structure and deep-copy it (including \ref DOKAN_OPTIONS.MountPoint,
 * \ref DOKAN_OPTIONS.UNCName, and \ref DOKAN_OPTIONS.VolumeSecurityDescriptor)
 * into a library-owned snapshot. Callbacks borrow that shared, read-only
 * snapshot via \ref DOKAN_FILE_INFO.DokanOptions (never the caller's original
 * pointer) and must not mutate or free it or its referenced buffers; its
 * \ref DOKAN_OPTIONS.StructSize is normalized to the loaded library's
 * \c sizeof(DOKAN_OPTIONS) and \ref DOKAN_OPTIONS.SectorSize /
 * \ref DOKAN_OPTIONS.AllocationUnitSize are resolved to their effective
 * non-zero defaults.
 *
 * \see DokanMain
 * \see DokanCreateFileSystem
 */
typedef struct _DOKAN_OPTIONS {
  /**
   * Size of this structure, in bytes. Must be at least
   * \ref DOKAN_OPTIONS_V3_0_SIZE and a multiple of 8.
   */
  ULONG StructSize;
  /**
   * Packed Dokan API version requested by the caller (set to
   * \ref DOKAN_VERSION or build with \ref DOKAN_MAKE_VERSION). Must have major
   * version \c 3 and be at least \ref DOKAN_MINIMUM_COMPATIBLE_VERSION; newer
   * \c 3.x minor and patch versions are accepted and governed by
   * \ref DOKAN_OPTIONS.StructSize and \ref DOKAN_OPTIONS.RequiredFeatures.
   */
  ULONG Version;
  /**
   * Option flags enabled for the mount. See \ref DOKAN_OPTION. Unknown standard
   * bits (outside \ref DOKAN_OPTION_VALID_STANDARD_MASK and
   * \ref DOKAN_OPTION_PRIVATE_MASK) are rejected with
   * \ref DOKAN_INVALID_PARAMETER_ERROR.
   */
  ULONG64 Options;
  /** Opaque caller-defined value stored on the mount snapshot. */
  ULONG64 GlobalContext;
  /**
   * Bitmask of \ref DOKAN_FEATURE bits requested for the mount. Standard bits
   * (0..55) are intersected with the features supported by both the loaded
   * library and the loaded kernel driver; unsupported optional standard bits
   * remain inactive without failing the mount. Query the negotiated mask via
   * \ref DokanGetActiveFeatures. Bits in \ref DOKAN_FEATURE_PRIVATE_MASK are
   * forwarded unchanged to the kernel mount request.
   */
  ULONG64 RequestedFeatures;
  /**
   * Bitmask of \ref DOKAN_FEATURE bits required for the mount. Standard bits
   * (0..55) must be a subset of the standard bits in \ref RequestedFeatures
   * (otherwise rejected with \ref DOKAN_INVALID_PARAMETER_ERROR and
   * \c ERROR_INVALID_PARAMETER). If any required standard bit is not supported
   * by both the loaded library and the loaded kernel driver, the mount fails
   * with \ref DOKAN_START_ERROR and \c ERROR_NOT_SUPPORTED. Bits in
   * \ref DOKAN_FEATURE_PRIVATE_MASK are excluded from standard checks and
   * forwarded unchanged to the kernel mount request.
   */
  ULONG64 RequiredFeatures;
  /**
   * Maximum time, in milliseconds, that the driver waits for each pending
   * request to complete before timing it out.
   *
   * Setting \c 0 selects \ref DOKAN_IRP_TIMEOUT_DEFAULT_MS (15000 ms). Non-zero
   * values are clamped by the driver to
   * [\ref DOKAN_IRP_TIMEOUT_MIN_MS, \ref DOKAN_IRP_TIMEOUT_MAX_MS] (15000 to
   * 300000 ms). For an individual in-flight request, \ref DokanResetTimeout
   * replaces the pending deadline with a new interval measured from the time of
   * the call, capped at \ref DOKAN_IRP_TIMEOUT_MAX_MS with no
   * \ref DOKAN_IRP_TIMEOUT_MIN_MS floor (so a smaller value can shorten the
   * remaining timeout); it requires a driver built with
   * \c DOKAN_ENABLE_OPTIONAL_FSCTLS enabled (the default).
   *
   * When a request times out, the driver cancels that pending request
   * (completing it with \c STATUS_INSUFFICIENT_RESOURCES, except
   * \c IRP_MJ_CLEANUP, which still completes with \c STATUS_SUCCESS after
   * tearing down local handle state). Once the mount's keepalive handle is
   * active (activated automatically by \ref DokanCreateFileSystem and
   * \ref DokanMain), a timed-out request does not unmount the volume; automatic
   * unmount occurs when the keepalive handle closes (for example, on process
   * exit) or if a request times out before the keepalive handle is activated
   * (including when keepalive activation failed).
   */
  ULONG Timeout;
  /**
   * Allocation unit (cluster) size of the volume, in bytes. Setting \c 0
   * selects the default (\c 512, or the resolved \ref SectorSize when
   * \ref SectorSize is non-zero). Non-zero values must be a power of two in
   * `[512, 33554432]` (512 B to 32 MiB) and at least the resolved
   * \ref SectorSize; invalid values fail with
   * \ref DOKAN_INVALID_PARAMETER_ERROR (\c ERROR_INVALID_PARAMETER) without
   * mutating the caller's structure.
   */
  ULONG AllocationUnitSize;
  /**
   * Sector size of the volume, in bytes. Setting \c 0 selects the default
   * (\c 512). Non-zero values must be a power of two in `[512, 32768]`; invalid
   * values fail with \ref DOKAN_INVALID_PARAMETER_ERROR
   * (\c ERROR_INVALID_PARAMETER) without mutating the caller's structure.
   */
  ULONG SectorSize;
  /**
   * Length, in bytes, of the optional self-relative security descriptor pointed
   * to by \ref VolumeSecurityDescriptor. Must be \c 0 if and only if
   * \ref VolumeSecurityDescriptor is \c NULL; when non-zero, must be between
   * \c sizeof(SECURITY_DESCRIPTOR_RELATIVE) and
   * \ref VOLUME_SECURITY_DESCRIPTOR_MAX_SIZE inclusive (20 to 16384 bytes).
   */
  ULONG VolumeSecurityDescriptorLength;
  /**
   * Maximum \ref DOKAN_LOG_LEVEL severity emitted for this mount instance.
   * \ref DOKAN_LOG_LEVEL_DEFAULT (\c 0) selects \ref DOKAN_LOG_LEVEL_DEBUG when
   * \ref DOKAN_OPTION_DEBUG is set (or when \ref DOKAN_OPTIONS.LogCallback is
   * \c NULL and \ref DOKAN_INIT_FLAG_DEBUG is set on the process-default sink),
   * and \ref DOKAN_LOG_LEVEL_INFO otherwise. Explicit values from
   * \ref DOKAN_LOG_LEVEL_ERROR through \ref DOKAN_LOG_LEVEL_DEBUG override both
   * \ref DOKAN_OPTION_DEBUG and \ref DOKAN_INIT_FLAG_DEBUG. Values above
   * \ref DOKAN_LOG_LEVEL_DEBUG are rejected with
   * \ref DOKAN_INVALID_PARAMETER_ERROR.
   */
  ULONG LogLevel;
  /**
   * Only use a single thread to process events. This is strongly discouraged
   * because it can easily create a bottleneck.
   */
  BOOLEAN SingleThread;
  /** Reserved for future 3.x use. All three bytes must be \c 0. */
  UCHAR Reserved0[3];
  /**
   * Non-empty NUL-terminated mount point (up to 32754 wide characters excluding
   * the trailing NUL, leaving room for the kernel's 12-character
   * \c \\DosDevices\\ prefix and NUL terminator in a 16-bit \c UNICODE_STRING;
   * deep-copied during mount). May be a drive letter such as \c "M:\\" (or
   * \c "M:" / \c "M") or an existing empty folder path matching
   * \c "X:\\subpath" (such as \c "C:\\mount\\dokan") on an NTFS partition
   * without \c ".." segments. Trailing backslashes on directory mount points
   * are stripped from the active mount-point name registered with the driver
   * (and passed to \ref DOKAN_OPERATIONS.Mounted) while keeping the
   * \ref DOKAN_OPTIONS.MountPoint snapshot unchanged; values that shrink below
   * 4 characters (such as \c "C:\\\\") are rejected with
   * \ref DOKAN_MOUNT_POINT_ERROR and \c ERROR_INVALID_PARAMETER. Empty or
   * \c NULL values are rejected with \ref DOKAN_MOUNT_POINT_ERROR; values
   * exceeding 32754 wide characters are rejected with \ref
   * DOKAN_MOUNT_POINT_ERROR and
   * \c ERROR_FILENAME_EXCED_RANGE.
   */
  LPCWSTR MountPoint;
  /**
   * Optional NUL-terminated UNC name for the Network Redirector (up to 32766
   * wide characters excluding the trailing NUL so it fits with its NUL
   * terminator in a 16-bit \c UNICODE_STRING; deep-copied during mount). Must
   * be non-\c NULL for \ref DOKAN_OPTION_NETWORK drive-letter mounts (pass
   * `L""` to omit MUP UNC registration), and must be \c NULL or `L""` when
   * \ref DOKAN_OPTION_NETWORK is not set. Values exceeding 32766 wide
   * characters on a network mount are rejected with
   * \ref DOKAN_MOUNT_POINT_ERROR and \c ERROR_FILENAME_EXCED_RANGE. A non-empty
   * value on a network mount registers a machine-global MUP provider and
   * requires a privileged caller even when \ref DOKAN_OPTION_CURRENT_SESSION is
   * set; see \ref DOKAN_OPTION_NETWORK.
   * \see <a
   * href="https://msdn.microsoft.com/en-us/library/windows/hardware/ff556761(v=vs.85).aspx">Support
   * for UNC Naming</a>
   */
  LPCWSTR UNCName;
  /**
   * Optional pointer to a self-relative \c SECURITY_DESCRIPTOR
   * (\c SE_SELF_RELATIVE) of \ref VolumeSecurityDescriptorLength bytes (at most
   * \ref VOLUME_SECURITY_DESCRIPTOR_MAX_SIZE = 16384 bytes), deep-copied during
   * \ref DokanCreateFileSystem and \ref DokanMain. Must be \c NULL if and only
   * if \ref VolumeSecurityDescriptorLength is \c 0 (a mismatch fails with
   * \ref DOKAN_INVALID_PARAMETER_ERROR and \c ERROR_INVALID_PARAMETER).
   *
   * When non-\c NULL, the descriptor must be a valid self-relative security
   * descriptor containing a present, non-\c NULL DACL. Descriptors without
   * \c SE_DACL_PRESENT or with a \c NULL DACL are rejected with
   * \ref DOKAN_INVALID_PARAMETER_ERROR and \c ERROR_INVALID_SECURITY_DESCR;
   * callers wanting permissive access must pass an explicit DACL such as
   * `D:(A;;GA;;;WD)`. Only the DACL is applied to the volume device; \c Owner,
   * \c Group, and \c SACL components are accepted (when structurally valid) and
   * ignored.
   */
  const VOID *VolumeSecurityDescriptor;
  /**
   * Optional per-instance log callback, or \c NULL to fall back to the
   * process-default sink registered with \ref DokanInit (with
   * \ref DOKAN_OPTION_STDERR selecting \c stderr on the built-in sink when
   * \ref DOKAN_INIT_OPTIONS.LogCallback is also \c NULL). See
   * \ref DOKAN_LOG_CALLBACK for threading, re-entrancy, and lifetime rules.
   */
  DOKAN_LOG_CALLBACK LogCallback;
  /**
   * Opaque caller context forwarded to \ref DOKAN_OPTIONS.LogCallback, or
   * \c NULL. Ignored when \ref DOKAN_OPTIONS.LogCallback is \c NULL.
   */
  PVOID LogContext;
  /** Reserved pointer for future 3.x use (keeps an even pointer count). Must be
   * \c NULL. */
  PVOID ReservedPtr;
} DOKAN_OPTIONS, *PDOKAN_OPTIONS;

#if defined(_WIN64) || defined(__LP64__)
/**
 * Size, in bytes, of the Dokan 3.0.0 \ref DOKAN_OPTIONS layout
 * (88 bytes on 32-bit targets, 112 bytes on 64-bit targets).
 */
#define DOKAN_OPTIONS_V3_0_SIZE 112u
#else
/**
 * Size, in bytes, of the Dokan 3.0.0 \ref DOKAN_OPTIONS layout
 * (88 bytes on 32-bit targets, 112 bytes on 64-bit targets).
 */
#define DOKAN_OPTIONS_V3_0_SIZE 88u
#endif

/**
 * \defgroup DOKAN_FILE_INFO_FLAG DOKAN_FILE_INFO_FLAG
 * \brief Per-callback flags reported in \ref DOKAN_FILE_INFO.Flags.
 */
/** @{ */

/**
 * Set on \ref DOKAN_OPERATIONS.Cleanup and \ref DOKAN_OPERATIONS.CloseFile when
 * retiring an orphaned or locally rejected \c IRP_MJ_CREATE (no synthetic
 * \ref DOKAN_OPERATIONS.SetFileDisposition is issued), and on a real
 * \c IRP_MJ_CLEANUP when \c FO_FILE_OPEN_CANCELLED was already set on the
 * closing \c FILE_OBJECT at kernel cleanup dispatch (report-only; see
 * \ref DOKAN_OPERATIONS.Cleanup for \c FILE_DELETE_ON_CLOSE handling and
 * \c FltCancelFileOpen / \c IoCancelFileOpen timing).
 */
#define DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED (1u << 0)

/**
 * Set on the isolated scratch \ref DOKAN_FILE_INFO used for the non-destructive
 * \c SL_OPEN_TARGET_DIRECTORY child existence probe
 * (\ref DOKAN_OPERATIONS.ZwCreateFile and, when the probe returns
 * \c STATUS_SUCCESS or returns a rejected non-zero \c NT_SUCCESS status with a
 * non-zero \c Context, its immediate \ref DOKAN_OPERATIONS.Cleanup and
 * \ref DOKAN_OPERATIONS.CloseFile; \ref DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED is
 * also set on that teardown when the probe result or status is rejected).
 * \ref DOKAN_FILE_INFO.FcbId is always \c 0 on these calls, and the probe is
 * never published as an open handle. \ref DOKAN_FILE_INFO.DokanContext is valid
 * only during the probe's \ref DOKAN_OPERATIONS.ZwCreateFile (for
 * \ref DokanOpenRequestorToken and \ref DokanResetTimeout) and is \c 0 during
 * its \ref DOKAN_OPERATIONS.Cleanup and \ref DOKAN_OPERATIONS.CloseFile.
 * Callbacks carrying this flag must complete synchronously (they cannot be
 * claimed for asynchronous completion in future 3.x releases).
 */
#define DOKAN_FILE_INFO_FLAG_CHILD_PROBE (1u << 1)

/**
 * Set when the Dokan library invokes a callback internally while dispatching
 * another request (such as the lazy \ref DOKAN_OPERATIONS.GetVolumeInformation
 * call for \c FileIdInformation, or the \c FILE_ATTRIBUTE_READONLY
 * \ref DOKAN_OPERATIONS.GetFileInformation check before
 * \ref DOKAN_OPERATIONS.SetFileDisposition). Callbacks carrying this flag
 * must complete synchronously (they cannot be claimed for asynchronous
 * completion in future 3.x releases).
 */
#define DOKAN_FILE_INFO_FLAG_NESTED (1u << 2)

/**
 * Set on a non-final \ref DOKAN_OPERATIONS.Cleanup when the closing handle had
 * \c FILE_DELETE_ON_CLOSE armed on an FCB that is not already POSIX-unlinked
 * (so \ref DOKAN_FILE_INFO.DeletePending is \c FALSE on this call while the
 * driver provisionally promotes pending deletion onto the FCB for the final
 * handle's cleanup unless \ref DOKAN_OPERATIONS.Cleanup reports
 * \ref DOKAN_CLEANUP_OUTCOME_DECLINED; suppressed when the FCB is already
 * POSIX-unlinked).
 */
#define DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE (1u << 3)

/*
 * Reserved 3.x DOKAN_FILE_INFO.Flags bits (comment-only; always 0 in 3.0.0):
 *   bit 4: DOKAN_FILE_INFO_FLAG_UNLINKED
 *   bit 5: DOKAN_FILE_INFO_FLAG_HAS_ACTIVE_SECTION
 *   bit 6: DOKAN_FILE_INFO_FLAG_STREAM_RENAME
 *   bit 7: DOKAN_FILE_INFO_FLAG_FLUSH_AND_PURGE
 *   bits 8..31: unassigned upstream 3.x pool
 */

/** @} */

/**
 * \struct DOKAN_FILE_INFO
 * \brief Per-request Dokan file information for the current operation.
 *
 * Each request provides a per-request \c DOKAN_FILE_INFO descriptor (56 bytes
 * on 32-bit targets, 64 bytes on 64-bit targets, 8-byte aligned, zero implicit
 * padding) borrowed only for the duration of the callback. Only
 * \ref DOKAN_OPERATIONS.ZwCreateFile receives a mutable pointer, and it must
 * modify only \ref Context and \ref IsDirectory; all other fields are
 * library-owned and must not be modified. All other callbacks receive a pointer
 * to \c const \c DOKAN_FILE_INFO.
 */
typedef struct _DOKAN_FILE_INFO {
  /**
   * Size of this structure, in bytes (at least \ref DOKAN_FILE_INFO_V3_0_SIZE;
   * set to \c sizeof(DOKAN_FILE_INFO) by the loaded library on every callback).
   * Callers compiled against a newer 3.x header must check
   * \ref DOKAN_FILE_INFO.StructSize before reading any future 3.x tail field.
   */
  ULONG StructSize;
  /**
   * Bitmask of \ref DOKAN_FILE_INFO_FLAG values for the current callback
   * invocation. Unassigned bits are \c 0 in 3.0.0; callers should ignore
   * unknown bits added in future 3.x releases.
   */
  ULONG Flags;
  /**
   * Write-once per-open context value shared across operations on the same
   * handle. Set this field only in \ref DOKAN_OPERATIONS.ZwCreateFile; the
   * stored per-open value remains fixed until \ref DOKAN_OPERATIONS.CloseFile.
   * Mutating this field in any other callback (for example via a cast or FFI
   * binding) is unsupported and is never persisted to the open across requests
   * or to \c IRP_MJ_CLOSE.
   *
   * Because callbacks on the same handle can run concurrently with each other
   * and both concurrently with and after \ref DOKAN_OPERATIONS.Cleanup, store
   * an immutable identifier or a pointer to a per-open synchronized or
   * reference-counted struct freed in \ref DOKAN_OPERATIONS.CloseFile. Do not
   * store a raw \c HANDLE, pointer, or managed handle (such as a \c GCHandle)
   * directly here if \ref DOKAN_OPERATIONS.Cleanup closes or frees it.
   */
  ULONG64 Context;
  /**
   * Reserved. Used internally by the Dokan library. Never modify. Set to \c 0
   * when no live kernel request is bound to the callback (such as
   * \ref DOKAN_OPERATIONS.Mounted, \ref DOKAN_OPERATIONS.Unmounted, every
   * \ref DOKAN_OPERATIONS.CloseFile, and synthetic
   * \ref DOKAN_OPERATIONS.Cleanup invocations).
   */
  ULONG64 DokanContext;
  /**
   * Stable, non-zero per-mount identifier for the kernel FCB associated with
   * the open, shared by all concurrent opens of the same kernel FCB for the
   * lifetime of that FCB (and preserved through
   * \ref DOKAN_OPERATIONS.CloseFile). Set to \c 0 on
   * \ref DOKAN_OPERATIONS.Mounted, \ref DOKAN_OPERATIONS.Unmounted,
   * handle-less volume-level calls (no associated open; \ref Context is also
   * \c 0), nested lazy
   * \ref DOKAN_OPERATIONS.GetVolumeInformation calls, and
   * \ref DOKAN_FILE_INFO_FLAG_CHILD_PROBE calls.
   */
  ULONG64 FcbId;
  /**
   * Process ID for the thread that originally requested a given I/O operation.
   */
  ULONG ProcessId;
  /**
   * Byte-range lock key. Mirrors the \c Key parameter during
   * \ref DOKAN_OPERATIONS.LockFile and \ref DOKAN_OPERATIONS.UnlockFile; always
   * \c 0 on all other callbacks in 3.0.0 (reserved for future 3.x
   * \ref DOKAN_OPERATIONS.ReadFile and \ref DOKAN_OPERATIONS.WriteFile
   * user-mode lock extensions, #1571).
   */
  ULONG LockKey;
  /**
   * Requesting a directory file.
   * Must be set in \ref DOKAN_OPERATIONS.ZwCreateFile if the file appears to be a folder.
   */
  UCHAR IsDirectory;
  /**
   * Flag indicating whether the file or directory must be deleted during
   * \ref DOKAN_OPERATIONS.Cleanup. During
   * \ref DOKAN_OPERATIONS.SetFileDisposition, it mirrors the requested
   * \c FILE_DISPOSITION_DELETE flag.
   *
   * If a prior \ref DOKAN_OPERATIONS.ZwCreateFile call with
   * \c FILE_DELETE_ON_CLOSE or \ref DOKAN_OPERATIONS.SetFileDisposition with
   * \c FILE_DISPOSITION_DELETE succeeds and the object remains marked for
   * deletion, the driver sets this field to \c TRUE on the
   * \ref DOKAN_OPERATIONS.Cleanup request of the last open handle to enter
   * kernel cleanup dispatch on that object, without waiting for earlier
   * in-flight cleanups on the same object to return from user mode.
   *
   * Under concurrent closes on the same object, this Cleanup can arrive
   * while another handle's Cleanup (\c DeletePending set to \c FALSE) is
   * still queued or running; see \ref DOKAN_OPERATIONS.Cleanup.
   */
  UCHAR DeletePending;
  /** Read or write is paging IO. */
  UCHAR PagingIo;
  /** Read or write is synchronous IO. */
  UCHAR SynchronousIo;
  /** Read or write directly from data source without cache */
  UCHAR Nocache;
  /**  If \c TRUE, write to the current end of file instead of using the Offset parameter. */
  UCHAR WriteToEndOfFile;
  /**
   * TRUE if the current request carries SL_CASE_SENSITIVE (i.e. opened without
   * OBJ_CASE_INSENSITIVE, such as FILE_FLAG_POSIX_SEMANTICS).
   * Populated only during \ref DOKAN_OPERATIONS.ZwCreateFile (\c FALSE on
   * subsequent callbacks); filesystems that need it later must persist it
   * in \ref Context.
   * Note: the current \c dokan3.sys driver still keys FCBs by mount-wide case
   * sensitivity (\c DOKAN_OPTION_CASE_SENSITIVE), so filesystems must not
   * resolve distinct case-colliding files on a case-insensitive mount until
   * a future \c dokan3.sys update adds per-request FCB case keying.
   */
  UCHAR CaseSensitive;
  /** Reserved for future 3.x use. Always \c 0 in 3.0.0. */
  UCHAR Reserved0;
  /**
   * Pointer to the shared, library-owned snapshot of the \ref DOKAN_OPTIONS
   * passed to \ref DokanMain or \ref DokanCreateFileSystem (never the caller's
   * original pointer; \c StructSize is normalized and \c SectorSize /
   * \c AllocationUnitSize are resolved to their effective defaults). Borrowed
   * for the duration of the callback; read-only, do not mutate or free it or
   * its referenced buffers.
   */
  const DOKAN_OPTIONS *DokanOptions;
  /**
   * Reserved pointer for future 3.x use (keeps an even pointer count). Always
   * \c NULL in 3.0.0.
   */
  PVOID ReservedPtr;
} DOKAN_FILE_INFO, *PDOKAN_FILE_INFO;

#if defined(_WIN64) || defined(__LP64__)
/**
 * Size, in bytes, of the Dokan 3.0.0 \ref DOKAN_FILE_INFO layout
 * (56 bytes on 32-bit targets, 64 bytes on 64-bit targets).
 */
#define DOKAN_FILE_INFO_V3_0_SIZE 64u
#else
/**
 * Size, in bytes, of the Dokan 3.0.0 \ref DOKAN_FILE_INFO layout
 * (56 bytes on 32-bit targets, 64 bytes on 64-bit targets).
 */
#define DOKAN_FILE_INFO_V3_0_SIZE 56u
#endif

/**
 * Explicit zero-on-disk AllocationSize sentinel.
 * When AllocationSize is 0 (or any negative value other than
 * DOKAN_ALLOCATION_SIZE_ZERO) and EndOfFile > 0, Dokan auto-computes a
 * cluster-aligned AllocationSize from EndOfFile (making ZeroMemory-initialized
 * structs safe by default). Set AllocationSize.QuadPart to
 * DOKAN_ALLOCATION_SIZE_ZERO to report a literal 0-byte AllocationSize on a
 * non-empty file (for example, cloud placeholders or sparse files).
 * This sentinel applies only to \ref DOKAN_FILE_INFORMATION,
 * \ref DOKAN_FIND_DATA, and \ref DOKAN_STREAM_DATA; do not pass it in
 * \ref DOKAN_CREATE_RESULT.AllocationSize,
 * \ref DOKAN_WRITE_RESULT.AllocationSize, or
 * \ref DOKAN_MUTATION_RESULT.AllocationSize (set the corresponding
 * \c *_HAS_SIZES flag with literal \c 0 instead).
 *
 * Note: the current \c dokan3.sys driver copies reported \c AllocationSize
 * directly into \c AdvancedFCBHeader.AllocationSize (\c sys/fileinfo.c), which
 * can affect kernel oplock, byte-range lock, and truncation header checks when
 * \c AllocationSize < \c EndOfFile until a future \c dokan3.sys update clamps
 * the FCB header to \c max(reported, RoundUp(FileSize)).
 */
#define DOKAN_ALLOCATION_SIZE_ZERO (-(LONGLONG)1)

/**
 * \defgroup DOKAN_FIND DOKAN_FIND
 * \brief Flags passed in FindFlags to \ref DOKAN_OPERATIONS.FindFiles and
 *        \ref DOKAN_OPERATIONS.FindFilesWithPattern.
 */
/** @{ */

/**
 * Start a new enumeration from the beginning of the directory. Set on every
 * new enumeration (including the initial scan and restarts after errors), and
 * omitted on continuation chunks following \c STATUS_MORE_ENTRIES.
 */
#define DOKAN_FIND_RESTART_SCAN 0x00000001
/**
 * Advisory hint that the caller requested at most a single matching entry.
 * If a filesystem honors this hint and more entries remain in the directory,
 * it must return \c STATUS_MORE_ENTRIES; returning \c STATUS_SUCCESS caches
 * the emitted entries as the complete directory and serves later queries from
 * that cache.
 */
#define DOKAN_FIND_SINGLE_ENTRY 0x00000002

/** @} */

/**
 * \defgroup DOKAN_FILE_INFORMATION_FLAG DOKAN_FILE_INFORMATION_FLAG
 * \brief Validity flags set in \ref DOKAN_FILE_INFORMATION.Flags (distinct from
 *        \ref DOKAN_FILE_INFO_FLAG, which applies to
 *        \ref DOKAN_FILE_INFO.Flags).
 */
/** @{ */

/**
 * Indicates that \ref DOKAN_FILE_INFORMATION.EffectiveAccess was populated by
 * the file system, including when its value is literal \c 0 (deny-all). When
 * clear, \ref DOKAN_FILE_INFORMATION.EffectiveAccess must remain \c 0 and
 * \c dokan3.dll reports \c FILE_ALL_ACCESS for \c FileStatInformation and
 * \c FileStatLxInformation. ACL-aware file systems must set this flag whenever
 * they compute effective access, including when the resulting mask is \c 0.
 */
#define DOKAN_FILE_INFO_HAS_EFFECTIVE_ACCESS (1u << 0)

/** @} */

/**
 * \struct DOKAN_FILE_INFORMATION
 * \brief Extensible NT-native file metadata returned by
 *        \ref DOKAN_OPERATIONS.GetFileInformation.
 *
 * The Dokan library zero-initializes this structure (80 bytes on Win32, x64,
 * and ARM64, zero implicit padding) and sets
 * \ref DOKAN_FILE_INFORMATION.StructSize to \c sizeof(DOKAN_FILE_INFORMATION)
 * before calling \ref DOKAN_OPERATIONS.GetFileInformation (including the nested
 * \c FILE_ATTRIBUTE_READONLY check before
 * \ref DOKAN_OPERATIONS.SetFileDisposition). Callbacks must preserve
 * \ref DOKAN_FILE_INFORMATION.StructSize and must not unconditionally call
 * `ZeroMemory(Buffer, sizeof(*Buffer))`, which clears \c StructSize and would
 * write past the buffer supplied by an older 3.x library; callbacks compiled
 * against a newer 3.x header must check \ref DOKAN_FILE_INFORMATION.StructSize
 * before reading or writing any future 3.x tail field.
 */
typedef struct _DOKAN_FILE_INFORMATION {
  /**
   * Size of this structure, in bytes (at least
   * \ref DOKAN_FILE_INFORMATION_V3_0_SIZE; initialized to
   * \c sizeof(DOKAN_FILE_INFORMATION) by the loaded library).
   */
  ULONG StructSize;
  /**
   * Bitmask of \ref DOKAN_FILE_INFORMATION_FLAG values. Unknown bits are
   * rejected with \c STATUS_INVALID_PARAMETER when
   * \ref DOKAN_OPERATIONS.GetFileInformation returns \c STATUS_SUCCESS.
   */
  ULONG Flags;
  /** Bitmask of FILE_ATTRIBUTE_* flags. */
  ULONG FileAttributes;
  /** Number of hard links to the file. */
  ULONG NumberOfLinks;
  /** File creation time (100-nanosecond intervals since January 1, 1601 UTC). */
  LARGE_INTEGER CreationTime;
  /** File last access time (100-nanosecond intervals since January 1, 1601 UTC). */
  LARGE_INTEGER LastAccessTime;
  /** File last write time (100-nanosecond intervals since January 1, 1601 UTC). */
  LARGE_INTEGER LastWriteTime;
  /** File metadata change time. If 0, Dokan defaults to LastWriteTime. */
  LARGE_INTEGER ChangeTime;
  /**
   * File allocation size in bytes. Positive values are reported verbatim;
   * \ref DOKAN_ALLOCATION_SIZE_ZERO reports 0; 0 (or any other negative value)
   * auto-aligns EndOfFile to \ref DOKAN_OPTIONS.AllocationUnitSize.
   */
  LARGE_INTEGER AllocationSize;
  /** Logical file size (end-of-file offset) in bytes. */
  LARGE_INTEGER EndOfFile;
  /** 64-bit FileId; zero-extended little-endian into the low 64 bits of FILE_ID_128. */
  ULONG64 FileIndex;
  /** Reparse point tag for FileAttributeTagInformation, FileStatInformation, and FileStatLxInformation. */
  ULONG ReparseTag;
  /**
   * Effective access mask for \c FileStatInformation and
   * \c FileStatLxInformation. When \ref DOKAN_FILE_INFO_HAS_EFFECTIVE_ACCESS is
   * set in \ref DOKAN_FILE_INFORMATION.Flags, this value is reported verbatim
   * (preserving literal \c 0 for deny-all). When
   * \ref DOKAN_FILE_INFO_HAS_EFFECTIVE_ACCESS is clear, this field must be \c 0
   * (a non-zero value is rejected with \c STATUS_INVALID_PARAMETER on
   * \c STATUS_SUCCESS) and \c dokan3.dll reports \c FILE_ALL_ACCESS. ACL-aware
   * file systems must set \ref DOKAN_FILE_INFO_HAS_EFFECTIVE_ACCESS, including
   * when \c EffectiveAccess is \c 0.
   */
  ACCESS_MASK EffectiveAccess;
} DOKAN_FILE_INFORMATION, *PDOKAN_FILE_INFORMATION;

/**
 * Size, in bytes, of the Dokan 3.0.0 \ref DOKAN_FILE_INFORMATION layout
 * (80 bytes on Win32, x64, and ARM64).
 */
#define DOKAN_FILE_INFORMATION_V3_0_SIZE 80u

/**
 * \struct DOKAN_FIND_DATA
 * \brief Extensible NT-native directory entry passed to \ref PFillFindData
 *        during directory enumeration.
 *
 * Zero-initialize this structure (80 bytes on Win32, 88 bytes on x64 and ARM64,
 * zero implicit padding) and set \ref DOKAN_FIND_DATA.StructSize to
 * \c sizeof(DOKAN_FIND_DATA). Callers compiled against a newer 3.x header may
 * pass a larger \ref DOKAN_FIND_DATA.StructSize that is a multiple of 8 bytes
 * provided every trailing byte in `[sizeof(DOKAN_FIND_DATA), StructSize)` is
 * zero.
 */
typedef struct _DOKAN_FIND_DATA {
  /**
   * Size of this structure, in bytes. Must be at least
   * \ref DOKAN_FIND_DATA_V3_0_SIZE and a multiple of 8.
   */
  ULONG StructSize;
  /** Reserved for future 3.x use. Must be \c 0. */
  ULONG Flags;
  /** Bitmask of FILE_ATTRIBUTE_* flags. */
  ULONG FileAttributes;
  /** Reparse point tag for FileIdExtd* directory queries. */
  ULONG ReparseTag;
  /** Entry creation time (100-nanosecond intervals since January 1, 1601 UTC). */
  LARGE_INTEGER CreationTime;
  /** Entry last access time (100-nanosecond intervals since January 1, 1601 UTC). */
  LARGE_INTEGER LastAccessTime;
  /** Entry last write time (100-nanosecond intervals since January 1, 1601 UTC). */
  LARGE_INTEGER LastWriteTime;
  /** Entry metadata change time. If 0, Dokan defaults to LastWriteTime. */
  LARGE_INTEGER ChangeTime;
  /**
   * Entry allocation size in bytes. Positive values are reported verbatim;
   * \ref DOKAN_ALLOCATION_SIZE_ZERO reports 0; 0 (or any other negative value)
   * auto-aligns EndOfFile to \ref DOKAN_OPTIONS.AllocationUnitSize.
   */
  LARGE_INTEGER AllocationSize;
  /** Logical entry size (end-of-file offset) in bytes. */
  LARGE_INTEGER EndOfFile;
  /** 64-bit FileId; zero-extended little-endian into FILE_ID_128 for FileIdExtd* queries. */
  ULONG64 FileIndex;
  /**
   * Non-empty NUL-terminated directory entry component name (at most 32767
   * WCHARs). Copied by \ref PFillFindData before returning; must remain valid
   * only for the duration of the \ref PFillFindData call. Passing \c NULL or
   * an empty string fails the enumeration with \c STATUS_INVALID_PARAMETER;
   * exceeding 32767 WCHARs fails with \c STATUS_NAME_TOO_LONG.
   *
   * Per the 3.0.0 caller contract, directory-entry \c FileName values (and
   * \c ShortName values on the wire) must not contain \c U+0000, backslash
   * (\c U+005C), \c '/', or \c ':' (\c "." and \c ".." remain valid whole
   * \c FileName entries).
   */
  LPCWSTR FileName;
  /**
   * Reserved pointer for future 3.x use (keeps an even pointer count). Must be
   * \c NULL.
   */
  PVOID ReservedPtr;
} DOKAN_FIND_DATA, *PDOKAN_FIND_DATA;

#if defined(_WIN64) || defined(__LP64__)
/**
 * Size, in bytes, of the Dokan 3.0.0 \ref DOKAN_FIND_DATA layout
 * (80 bytes on 32-bit targets, 88 bytes on 64-bit targets).
 */
#define DOKAN_FIND_DATA_V3_0_SIZE 88u
#else
/**
 * Size, in bytes, of the Dokan 3.0.0 \ref DOKAN_FIND_DATA layout
 * (80 bytes on 32-bit targets, 88 bytes on 64-bit targets).
 */
#define DOKAN_FIND_DATA_V3_0_SIZE 80u
#endif

/**
 * \brief Callback used to add an entry in \ref DOKAN_OPERATIONS.FindFiles and
 *        \ref DOKAN_OPERATIONS.FindFilesWithPattern operations.
 *
 * Valid only while the enclosing \c FindFiles or \c FindFilesWithPattern
 * callback is executing for \a DokanFileInfo; passing a \a DokanFileInfo after
 * its callback returns (or with a fabricated non-zero
 * \ref DOKAN_FILE_INFO.DokanContext) is undefined behavior. Once an entry error
 * occurs on an active dispatch, it is latched and returned on subsequent calls
 * during that dispatch, and overrides a \c STATUS_SUCCESS,
 * \c STATUS_MORE_ENTRIES, \c STATUS_NO_MEMORY, or
 * \c STATUS_INSUFFICIENT_RESOURCES return from the callback.
 *
 * Per the 3.0.0 caller contract, each submitted entry's
 * \ref DOKAN_FIND_DATA.FileName (and any \c ShortName on the wire) must not
 * contain \c U+0000, backslash (\c U+005C), \c '/', or \c ':' (\c "." and
 * \c ".." remain valid whole \c FileName entries).
 *
 * \param FindData Directory entry metadata to append (with
 *        \ref DOKAN_FIND_DATA.StructSize initialized).
 * \param DokanFileInfo Information about the directory handle being enumerated,
 *        as passed to \c FindFiles or \c FindFilesWithPattern.
 * \return \c STATUS_SUCCESS if the entry was accepted (continue enumerating);
 *         \c STATUS_BUFFER_OVERFLOW if the output buffer is full (stop
 *         enumerating; in Dokan 3.0.0 directory entries are collected into a
 *         growable list so this code is not currently emitted); or an
 *         \c NT_ERROR status: \c STATUS_INVALID_PARAMETER (on \c NULL
 *         arguments, \ref DOKAN_FILE_INFO.DokanContext equal to \c 0, a live
 *         \a DokanFileInfo from a currently executing callback other than
 *         \c FindFiles or \c FindFilesWithPattern, undersized or
 *         non-8-byte-aligned \c StructSize, non-zero unknown trailing bytes,
 *         non-zero \c Flags, non-\c NULL \c ReservedPtr, or \c NULL / empty
 *         \c FileName), \c STATUS_NAME_TOO_LONG (if \c FileName exceeds 32767
 *         WCHARs), or \c STATUS_INSUFFICIENT_RESOURCES (on allocation failure).
 */
typedef NTSTATUS(DOKAN_CALLBACK *PFillFindData)(
    _In_ const DOKAN_FIND_DATA *FindData,
    _In_ const DOKAN_FILE_INFO *DokanFileInfo);

/**
 * \struct DOKAN_STREAM_DATA
 * \brief Extensible NT-native stream entry passed to \ref PFillFindStreamData
 *        during \ref DOKAN_OPERATIONS.FindStreams enumeration.
 *
 * Zero-initialize this structure (32 bytes on Win32, 40 bytes on x64 and ARM64,
 * zero implicit padding) and set \ref DOKAN_STREAM_DATA.StructSize to
 * \c sizeof(DOKAN_STREAM_DATA). Callers compiled against a newer 3.x header may
 * pass a larger \ref DOKAN_STREAM_DATA.StructSize that is a multiple of 8 bytes
 * provided every trailing byte in `[sizeof(DOKAN_STREAM_DATA), StructSize)` is
 * zero.
 */
typedef struct _DOKAN_STREAM_DATA {
  /**
   * Size of this structure, in bytes. Must be at least
   * \ref DOKAN_STREAM_DATA_V3_0_SIZE and a multiple of 8.
   */
  ULONG StructSize;
  /** Reserved for future 3.x use. Must be \c 0. */
  ULONG Flags;
  /** Logical stream size in bytes. */
  LARGE_INTEGER StreamSize;
  /**
   * Stream allocation size in bytes. Positive values are reported verbatim;
   * \ref DOKAN_ALLOCATION_SIZE_ZERO reports 0; 0 (or any other negative value)
   * auto-aligns StreamSize to \ref DOKAN_OPTIONS.AllocationUnitSize.
   */
  LARGE_INTEGER StreamAllocationSize;
  /**
   * Non-empty NUL-terminated NT stream name (for example, \c "::$DATA" or
   * \c ":alt:$DATA", at most 32767 WCHARs). Copied by \ref PFillFindStreamData
   * before returning. Passing \c NULL or an empty string fails the query with
   * \c STATUS_INVALID_PARAMETER; exceeding 32767 WCHARs fails with
   * \c STATUS_NAME_TOO_LONG.
   */
  LPCWSTR StreamName;
  /**
   * Reserved pointer for future 3.x use (keeps an even pointer count). Must be
   * \c NULL.
   */
  PVOID ReservedPtr;
} DOKAN_STREAM_DATA, *PDOKAN_STREAM_DATA;

#if defined(_WIN64) || defined(__LP64__)
/**
 * Size, in bytes, of the Dokan 3.0.0 \ref DOKAN_STREAM_DATA layout
 * (32 bytes on 32-bit targets, 40 bytes on 64-bit targets).
 */
#define DOKAN_STREAM_DATA_V3_0_SIZE 40u
#else
/**
 * Size, in bytes, of the Dokan 3.0.0 \ref DOKAN_STREAM_DATA layout
 * (32 bytes on 32-bit targets, 40 bytes on 64-bit targets).
 */
#define DOKAN_STREAM_DATA_V3_0_SIZE 32u
#endif

/**
 * \brief Callback used to add an entry in \ref DOKAN_OPERATIONS.FindStreams.
 *
 * Valid only while the enclosing \ref DOKAN_OPERATIONS.FindStreams callback is
 * executing for \a DokanFileInfo; passing a \a DokanFileInfo after its callback
 * returns (or with a fabricated non-zero \ref DOKAN_FILE_INFO.DokanContext) is
 * undefined behavior. Once an entry error or buffer overflow occurs on an
 * active dispatch, it is latched and returned on subsequent calls during that
 * dispatch; a latched error overrides \c STATUS_SUCCESS or
 * \c STATUS_BUFFER_OVERFLOW returned by \c FindStreams (discarding partial
 * entries), while a latched overflow promotes \c STATUS_SUCCESS to
 * \c STATUS_BUFFER_OVERFLOW (preserving complete entries already written).
 *
 * \param FindStreamData Stream metadata entry to append (with
 *        \ref DOKAN_STREAM_DATA.StructSize initialized).
 * \param DokanFileInfo Information about the file or directory being queried,
 *        as passed to \ref DOKAN_OPERATIONS.FindStreams.
 * \return \c STATUS_SUCCESS if the entry was accepted (continue enumerating);
 *         \c STATUS_BUFFER_OVERFLOW if the output buffer is full (stop
 *         enumerating); or an \c NT_ERROR status: \c STATUS_INVALID_PARAMETER
 *         (on \c NULL arguments, \ref DOKAN_FILE_INFO.DokanContext equal to
 *         \c 0, a live \a DokanFileInfo from a currently executing callback
 *         other than \c FindStreams, undersized or non-8-byte-aligned
 *         \c StructSize, non-zero unknown trailing bytes, non-zero \c Flags,
 *         non-\c NULL \c ReservedPtr, or \c NULL / empty \c StreamName),
 *         \c STATUS_NAME_TOO_LONG (if \c StreamName exceeds 32767 WCHARs), or
 *         \c STATUS_INSUFFICIENT_RESOURCES (on allocation failure; in Dokan
 *         3.0.0 entries are written into a pre-allocated buffer so this code is
 *         not currently emitted).
 */
typedef NTSTATUS(DOKAN_CALLBACK *PFillFindStreamData)(
    _In_ const DOKAN_STREAM_DATA *FindStreamData,
    _In_ const DOKAN_FILE_INFO *DokanFileInfo);

// clang-format off

/**
 * \struct DOKAN_OPERATIONS
 * \brief Dokan API callbacks interface
 *
 * DOKAN_OPERATIONS is a struct of callbacks that describe all Dokan API operations
 * that will be called when Windows access to the filesystem.
 *
 * If an error occurs, return NTSTATUS (https://support.microsoft.com/en-us/kb/113996).
 * Win32 Error can be converted to \c NTSTATUS with \ref DokanNtStatusFromWin32
 *
 * All callbacks can be set to \c NULL or return \c STATUS_NOT_IMPLEMENTED
 * if supporting one of them is not desired. Be aware that returning such values to important callbacks
 * such as DOKAN_OPERATIONS.ZwCreateFile / DOKAN_OPERATIONS.ReadFile / ... would make the filesystem not work or become unstable.
 *
 * Zero-initialize this structure and set \ref DOKAN_OPERATIONS.StructSize to
 * \c sizeof(DOKAN_OPERATIONS). Callers compiled against a newer 3.x header may
 * pass a larger \ref DOKAN_OPERATIONS.StructSize whose trailing callback area
 * is an exact multiple of `sizeof(void *)` (`(StructSize - 8) % sizeof(void *) == 0`);
 * complete unknown trailing function pointers are ignored, while partial
 * trailing pointers are rejected with \ref DOKAN_INVALID_PARAMETER_ERROR.
 */
typedef struct _DOKAN_OPERATIONS {
  /**
   * Size of this structure, in bytes. Must be at least
   * \ref DOKAN_OPERATIONS_V3_0_SIZE and satisfy
   * `(StructSize - 8) % sizeof(void *) == 0`.
   */
  ULONG StructSize;
  /** Reserved for future 3.x use. Must be \c 0. */
  ULONG Reserved0;

  /**
  * \brief CreateFile Dokan API callback
  *
  * CreateFile is called each time a request is made on a file system object.
  *
  * Always return \c STATUS_SUCCESS when an open or create succeeds. Unlike
  * Dokan 2.x, \c STATUS_OBJECT_NAME_COLLISION is always treated as a failure
  * status (including for \c FILE_OPEN_IF, \c FILE_OVERWRITE_IF, and
  * \c FILE_SUPERSEDE). \c STATUS_PENDING is reserved for future asynchronous
  * completion (#1386) and, along with any other non-zero \c NT_SUCCESS status
  * (such as \c STATUS_REPARSE), is rejected with \c STATUS_INVALID_PARAMETER in
  * 3.0.0; if \ref DOKAN_FILE_INFO.Context is non-zero on such a return, the
  * library retires it locally via \ref Cleanup and a fresh \ref CloseFile with
  * \ref DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED and \c DeletePending = \c FALSE.
  *
  * On \c STATUS_SUCCESS, \c dokan3.dll validates \a Result before publishing
  * the open:
  * - **Outcome (\ref DOKAN_CREATE_RESULT_HAS_INFORMATION):** Required when
  *   \ref DOKAN_CREATE_PARAMS.CreateDisposition is \c FILE_OPEN_IF
  *   (\c FILE_OPENED or \c FILE_CREATED), \c FILE_OVERWRITE_IF
  *   (\c FILE_OVERWRITTEN or \c FILE_CREATED), or \c FILE_SUPERSEDE
  *   (\c FILE_SUPERSEDED or \c FILE_CREATED). On \c FILE_OPEN, \c FILE_CREATE,
  *   and \c FILE_OVERWRITE, setting the flag requires \c FILE_OPENED,
  *   \c FILE_CREATED, or \c FILE_OVERWRITTEN respectively; omitting it requires
  *   \ref DOKAN_CREATE_RESULT.Information to remain \c 0 and defaults to that
  *   matching value.
  * - **Granted access (\ref DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS):** Required
  *   whenever \c MAXIMUM_ALLOWED is set in \ref DOKAN_CREATE_PARAMS.DesiredAccess
  *   (validated against \ref DOKAN_ACCESS_STATE.RemainingDesiredAccess, or
  *   \c DesiredAccess when both \c RemainingDesiredAccess and
  *   \ref DOKAN_ACCESS_STATE.PreviouslyGrantedAccess are \c 0) and forbidden
  *   when \c MAXIMUM_ALLOWED is clear (\ref DOKAN_CREATE_RESULT.GrantedAccess
  *   must remain \c 0 when the flag is clear). When set, \c GrantedAccess must
  *   contain no \c MAXIMUM_ALLOWED or \c GENERIC_* bits, must stay within
  *   `FILE_ALL_ACCESS | ((RemainingDesiredAccess | PreviouslyGrantedAccess) & ACCESS_SYSTEM_SECURITY)`
  *   (otherwise rejected with \c STATUS_INVALID_PARAMETER), and
  *   `GrantedAccess | PreviouslyGrantedAccess` must be non-zero and cover every
  *   explicitly requested bit in `RemainingDesiredAccess & ~MAXIMUM_ALLOWED`
  *   after mapping any \c GENERIC_* bits (otherwise rejected with
  *   \c STATUS_ACCESS_DENIED). In addition, \c dokan3.sys checks
  *   \c SeSecurityPrivilege for newly granted \c ACCESS_SYSTEM_SECURITY
  *   (failing with \c STATUS_PRIVILEGE_NOT_HELD). ACL-less file systems
  *   explicitly report \c FILE_ALL_ACCESS (or read-only mapped rights such as
  *   `FILE_GENERIC_READ | FILE_GENERIC_EXECUTE` when write-protected, failing
  *   mixed opens whose explicit write bits cannot be granted) only when
  *   \c MAXIMUM_ALLOWED is set.
  * - **Initial sizes (\ref DOKAN_CREATE_RESULT_HAS_SIZES):** Optional. When
  *   set, both \ref DOKAN_CREATE_RESULT.EndOfFile and
  *   \ref DOKAN_CREATE_RESULT.AllocationSize must be `>= 0` (do not pass
  *   \ref DOKAN_ALLOCATION_SIZE_ZERO); when clear, both must remain \c 0.
  *   Validated on every \c STATUS_SUCCESS return and ignored by \c dokan3.sys
  *   for directories and \c SL_OPEN_TARGET_DIRECTORY parent opens.
  * - **Security-descriptor assignment failure
  *   (\ref DOKAN_CREATE_PARAM_SD_ASSIGN_FAILED):** When set in
  *   \ref DOKAN_CREATE_PARAMS.Flags, return
  *   \ref DOKAN_CREATE_PARAMS.SdAssignStatus only when the request would create
  *   a new object (after normal path/parent and disposition checks). Opening an
  *   existing object under \c FILE_OPEN_IF, \c FILE_OVERWRITE_IF, or
  *   \c FILE_SUPERSEDE succeeds and preserves the existing object's security
  *   descriptor (verified against NTFS on Windows 11 build 26300, where
  *   \c FILE_SUPERSEDE with an unassignable owner or elevated mandatory label
  *   succeeds with \c FILE_SUPERSEDED, truncates to 0 bytes, and leaves the
  *   existing security descriptor unchanged, while a \c NULL present creator
  *   SACL or a creator SACL containing an audit ACE causes the kernel to add
  *   \c ACCESS_SYSTEM_SECURITY to the requested access mask and require
  *   \c SeSecurityPrivilege even on existing opens). In 3.0.0, \c FILE_CREATE
  *   fails at kernel dispatch before user-mode existence checks (after kernel
  *   delete-pending and open-FCB \c UncleanCount != 0 collision checks),
  *   and both \c dokan3.dll and \c dokan3.sys reject any \c FILE_CREATED reply
  *   with \c SdAssignStatus (including creating a new alternate data stream on
  *   an existing file, where NTFS skips \c SeAssignSecurity; raw creator
  *   security-descriptor forwarding is reserved for a future 3.x release,
  *   #316).
  * - **Validation failure retirement:** On any post-callback validation failure
  *   after \c STATUS_SUCCESS (including when \c Context is \c 0), \c dokan3.dll
  *   retires the unpublished open locally via \ref Cleanup and a fresh
  *   \ref CloseFile with \ref DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED,
  *   \c DeletePending = \c FALSE, and \c DokanContext = \c 0, does not publish
  *   the open, and completes the create with the failing status
  *   (\c SdAssignStatus, \c STATUS_ACCESS_DENIED, or
  *   \c STATUS_INVALID_PARAMETER).
  *
  * For \c SL_OPEN_TARGET_DIRECTORY, when both \ref Cleanup and \ref CloseFile
  * are provided, \c dokan3.dll first probes the child on isolated scratch
  * \ref DOKAN_CREATE_PARAMS, \ref DOKAN_CREATE_RESULT,
  * \ref DOKAN_IO_SECURITY_CONTEXT (\c DesiredAccess and
  * \c RemainingDesiredAccess set to \c FILE_READ_ATTRIBUTES,
  * \c PreviouslyGrantedAccess = \c 0, \c SecurityDescriptor = \c NULL,
  * \c OriginalDesiredAccess preserved), and \ref DOKAN_FILE_INFO
  * (\c FcbId = \c 0, \ref DOKAN_FILE_INFO_FLAG_CHILD_PROBE), then opens the
  * parent directory with \c CreateDisposition = \c FILE_OPEN. If either
  * \ref Cleanup or \ref CloseFile is \c NULL, the child probe is skipped and a
  * successful parent open reports \c FILE_EXISTS.
  *
  * If the file is a directory, CreateFile is also called.
  * In this case, CreateFile should return \c STATUS_SUCCESS when that directory
  * can be opened and DOKAN_FILE_INFO.IsDirectory has to be set to \c TRUE.
  * On the other hand, if DOKAN_FILE_INFO.IsDirectory is set to \c TRUE
  * but the path targets a file, \c STATUS_NOT_A_DIRECTORY must be returned.
  *
  * \ref DOKAN_FILE_INFO.Context is write-once and may be set here to store an
  * immutable identifier or a pointer to a per-open context struct retrieved in
  * all later requests on the handle (see \ref DOKAN_FILE_INFO.Context). Close
  * any underlying OS file handle in \ref DOKAN_OPERATIONS.Cleanup under
  * synchronization inside that struct so share modes release on \c CloseHandle
  * without racing concurrent callbacks. Keep the context struct itself valid
  * for concurrent and post-cleanup callbacks (such as paging I/O) and free it
  * in \ref DOKAN_OPERATIONS.CloseFile.
  *
  * \param FileName File path requested by the Kernel on the FileSystem.
  * \param Params Read-only create parameters populated by the Dokan library.
  * \param Result Library-initialized create result to populate on
  *        \c STATUS_SUCCESS (preserve \ref DOKAN_CREATE_RESULT.StructSize).
  * \param DokanFileInfo Information about the file or directory.
  * \return \c STATUS_SUCCESS on success or a failing \c NTSTATUS appropriate to
  *         the request result.
  * \see <a href="https://msdn.microsoft.com/en-us/library/windows/hardware/ff566424(v=vs.85).aspx">See ZwCreateFile for more information about the parameters of this callback (MSDN).</a>
  * \see DokanMapKernelToUserCreateFileFlags
  */
  NTSTATUS(DOKAN_CALLBACK *ZwCreateFile)(
      _In_ LPCWSTR FileName,
      _In_ const DOKAN_CREATE_PARAMS *Params,
      _Inout_ DOKAN_CREATE_RESULT *Result,
      _Inout_ DOKAN_FILE_INFO *DokanFileInfo);

  /**
  * \brief Cleanup Dokan API callback
  *
  * Cleanup request before \ref CloseFile is called.
  *
  * When \ref DOKAN_FILE_INFO.DeletePending is \c TRUE, the file or directory
  * must be deleted during Cleanup. Because Cleanup cannot fail, the filesystem
  * must ensure ahead of time (for example, in \ref SetFileDisposition or
  * \ref ZwCreateFile) that deletion can safely happen during Cleanup.
  * See \ref SetFileDisposition for details.
  *
  * When multiple handles on the same file or directory are closed concurrently,
  * the driver sets \ref DOKAN_FILE_INFO.DeletePending to \c TRUE on the last
  * open handle to enter kernel cleanup dispatch on that object without waiting
  * for earlier in-flight cleanups on that object to return from user mode.
  * Consequently, the Cleanup with \c DeletePending set to \c TRUE can arrive in
  * user mode while another handle's Cleanup (\c DeletePending set to \c FALSE)
  * on the same object is still queued or running.
  *
  * Because of this concurrent delivery, a Cleanup with \c DeletePending set to
  * \c TRUE must not assume other handles on the same object have already
  * finished Cleanup: filesystems that defer unlinking until every per-handle
  * Cleanup completes must latch the confirmed delete decision so the last
  * completing Cleanup unlinks the object even if it arrives with
  * \c DeletePending set to \c FALSE. Conversely, a Cleanup with
  * \c DeletePending set to \c FALSE must tolerate the object already being
  * unlinked (completing per-handle teardown without crashing or assuming a path
  * lookup succeeds) and must not clear or undo a deletion already confirmed or
  * performed by the concurrent \c DeletePending Cleanup.
  *
  * On a non-final \c IRP_MJ_CLEANUP where the closing handle had
  * \c FILE_DELETE_ON_CLOSE armed on an FCB that is not already POSIX-unlinked,
  * \ref DOKAN_FILE_INFO.Flags includes
  * \ref DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE while
  * \ref DOKAN_FILE_INFO.DeletePending is \c FALSE, because the driver
  * provisionally promotes pending deletion onto the FCB for the final handle's
  * Cleanup (suppressed when the FCB is already POSIX-unlinked).
  *
  * Outward \c IRP_MJ_CLEANUP always completes with \c STATUS_SUCCESS. Use
  * \c Result->Outcome (one of \ref DOKAN_CLEANUP_OUTCOME) to report deletion
  * disposition to \c dokan3.sys: for example, \ref DOKAN_CLEANUP_OUTCOME_REMOVED
  * after unlinking on a final delete cleanup,
  * \ref DOKAN_CLEANUP_OUTCOME_DECLINED when deletion is declined (such as
  * \c FILE_DELETE_ON_CLOSE on a non-empty directory), or
  * \ref DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING on a non-final
  * \ref DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE cleanup that accepted
  * pending deletion. Preserve \c Result->StructSize and leave \c Result->Flags,
  * \c Result->NotifyFilter, \c Result->EndOfFile, and
  * \c Result->AllocationSize set to \c 0; on a real \c IRP_MJ_CLEANUP, any
  * invalid field or \c Outcome greater than \ref DOKAN_CLEANUP_OUTCOME_REMOVED
  * is logged as a warning and defaults \c Outcome to
  * \ref DOKAN_CLEANUP_OUTCOME_UNKNOWN. \a Result is ignored on synthetic
  * \ref DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED (\c DokanContext == \c 0) and
  * \ref DOKAN_FILE_INFO_FLAG_CHILD_PROBE cleanups; on a real \c IRP_MJ_CLEANUP
  * carrying \ref DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED from
  * \c FO_FILE_OPEN_CANCELLED, \c Result->Outcome is still validated and
  * marshaled (for example, when \c DeletePending is \c TRUE from a prior
  * handle).
  *
  * \ref DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED is set in
  * \ref DOKAN_FILE_INFO.Flags in two situations:
  * - **Synthetic retirement of an orphaned or rejected \c IRP_MJ_CREATE**
  *   (including a \ref ZwCreateFile return rejected locally before open-table
  *   publication, such as an invalid \ref DOKAN_CREATE_RESULT, a
  *   \c FILE_CREATED reply under \ref DOKAN_CREATE_PARAM_SD_ASSIGN_FAILED, or a
  *   non-zero \c NT_SUCCESS return with non-zero \c Context): Cleanup is
  *   called (unless already started for that open) followed by \ref CloseFile,
  *   both with \ref DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED,
  *   \c DeletePending = \c FALSE, \c DokanContext = \c 0,
  *   \c CaseSensitive = \c FALSE, the open's \c FcbId, and the originating
  *   create's \c ProcessId. No synthetic \ref SetFileDisposition call is made.
  *   For published orphaned creates, retirement is deferred until any
  *   already-admitted requests on that open finish. It is skipped if
  *   \ref Unmounted has already begun when retirement checks the unmount state,
  *   and is never invoked during the final teardown drain after worker threads
  *   are joined; however, a retirement already admitted past that check before
  *   \ref Unmounted began may still invoke Cleanup and/or \ref CloseFile
  *   concurrently with or after \ref Unmounted (and once admitted, its Cleanup
  *   and \ref CloseFile pair is not split).
  * - **Real \c IRP_MJ_CLEANUP with \c FO_FILE_OPEN_CANCELLED already set** on
  *   the closing \c FILE_OBJECT at kernel cleanup dispatch: this bit is
  *   report-only. The driver does not suppress \c FILE_DELETE_ON_CLOSE
  *   promotion or close-time notifications (matching observed NTFS and FastFAT
  *   behavior on Windows 11 build 26300), so \c DeletePending and
  *   \ref DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE reflect normal kernel
  *   delete state (including any prior handle's pending delete). On tested
  *   Windows builds, \c FltCancelFileOpen and \c IoCancelFileOpen set
  *   \c FO_FILE_OPEN_CANCELLED after \c IRP_MJ_CLEANUP completes (prior to
  *   \c IRP_MJ_CLOSE), so cancels issued through those routines do not set this
  *   flag during Cleanup, and the subsequent \c IRP_MJ_CLOSE \ref CloseFile
  *   does not carry it in 3.0.0.
  *
  * Filesystems that latch \c FILE_DELETE_ON_CLOSE per handle during
  * \ref ZwCreateFile must clear that handle's latched delete-on-close when
  * \ref DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED is set, \c DeletePending is
  * \c FALSE, and \ref DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE is clear,
  * while preserving any delete-pending state already set by another handle.
  * Clearing the latch does not roll back creation of a newly created object
  * (such as an orphaned \c FILE_CREATE or \c FILE_OPEN_IF create).
  * Keep delete-on-close armed when
  * \ref DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE is set so user-mode state
  * stays aligned with the driver's FCB-level promotion.
  *
  * When an \c SL_OPEN_TARGET_DIRECTORY child existence probe returns
  * \c STATUS_SUCCESS (or a rejected non-zero \c NT_SUCCESS status with a
  * non-zero \c Context), Cleanup runs immediately on a fresh descriptor with
  * \ref DOKAN_FILE_INFO_FLAG_CHILD_PROBE (combined with
  * \ref DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED if the probe status or
  * \ref DOKAN_CREATE_RESULT was rejected), \c FcbId = \c 0,
  * \c DokanContext = \c 0, \c DeletePending = \c FALSE, and
  * \c CaseSensitive = \c FALSE. Do not call \ref DokanResetTimeout or
  * \ref DokanOpenRequestorToken from synthetic Cleanup calls (where
  * \c DokanContext is \c 0).
  *
  * Other callbacks on the same handle (including overlapped I/O and paging
  * \ref ReadFile or \ref WriteFile) may run concurrently with and after
  * Cleanup. Synchronize any mutable state inside the object referenced by
  * \ref DOKAN_FILE_INFO.Context, and keep that object allocated until
  * \ref CloseFile.
  *
  * \param FileName File path requested by the Kernel on the FileSystem.
  * \param Result Library-initialized \ref DOKAN_MUTATION_RESULT receiving the
  *        deletion disposition in \ref DOKAN_MUTATION_RESULT.Outcome (ignored
  *        on synthetic cleanups where \c DokanContext is \c 0).
  * \param DokanFileInfo Information about the file or directory.
  * \see SetFileDisposition
  */
  VOID(DOKAN_CALLBACK *Cleanup)(
      _In_ LPCWSTR FileName,
      _Inout_ DOKAN_MUTATION_RESULT *Result,
      _In_ const DOKAN_FILE_INFO *DokanFileInfo);

  /**
  * \brief CloseFile Dokan API callback
  *
  * Release the per-open state referenced by \ref DOKAN_FILE_INFO.Context.
  *
  * For a published open, CloseFile runs after \c IRP_MJ_CLOSE (or an
  * orphaned-create retirement notification) is accepted and all requests
  * already admitted for that open have finished. Once accepted, no new
  * requests are admitted for that open (late canceled or timed-out requests
  * are rejected with \c STATUS_INVALID_HANDLE), though a request admitted just
  * beforehand may still invoke its callback before CloseFile runs.
  *
  * Every CloseFile invocation receives a fresh \ref DOKAN_FILE_INFO descriptor
  * with \c StructSize set to \c sizeof(DOKAN_FILE_INFO), the open's
  * \ref DOKAN_FILE_INFO.Context, \c FcbId, \c IsDirectory, and
  * \c DokanOptions, and with \c DokanContext = \c 0, \c LockKey = \c 0,
  * \c DeletePending = \c FALSE, \c CaseSensitive = \c FALSE, all other
  * per-request I/O flags cleared, \c Reserved0 = \c 0, and
  * \c ReservedPtr = \c NULL:
  * - On \c IRP_MJ_CLOSE, \c ProcessId is the close event's process ID and
  *   \c Flags is \c 0 (even if \ref Cleanup saw
  *   \ref DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED from \c FO_FILE_OPEN_CANCELLED).
  * - On orphaned or locally rejected \c IRP_MJ_CREATE retirement, \c ProcessId
  *   is the originating create's process ID and \c Flags is
  *   \ref DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED (no synthetic
  *   \ref SetFileDisposition call is made; published orphan retirement is
  *   deferred until already-admitted requests finish, is skipped if
  *   \ref Unmounted has already begun when retirement checks the unmount state,
  *   and is never invoked during the final teardown drain after worker threads
  *   are joined, though a retirement already admitted past that check before
  *   \ref Unmounted began may still run concurrently with or after
  *   \ref Unmounted without splitting its \ref Cleanup and CloseFile pair).
  * - On \c SL_OPEN_TARGET_DIRECTORY child-probe teardown, \c FcbId is \c 0,
  *   \c ProcessId is the originating create's process ID, and \c Flags is
  *   \ref DOKAN_FILE_INFO_FLAG_CHILD_PROBE (or
  *   `DOKAN_FILE_INFO_FLAG_CHILD_PROBE | DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED`
  *   when the probe status or \ref DOKAN_CREATE_RESULT was rejected).
  *
  * Do not call \ref DokanResetTimeout or \ref DokanOpenRequestorToken from
  * CloseFile.
  *
  * CloseFile may run without a prior \ref Cleanup if \c IRP_MJ_CLEANUP was
  * skipped (for example on allocation failure or unmount), canceled, or timed
  * out, so release any remaining backing resources here before freeing the
  * context object (and clear any latched per-handle \c FILE_DELETE_ON_CLOSE if
  * \ref DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED is set and
  * \ref DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE is clear).
  *
  * \param FileName File path requested by the Kernel on the FileSystem.
  * \param DokanFileInfo Information about the file or directory.
  */
  VOID(DOKAN_CALLBACK *CloseFile)(
      _In_ LPCWSTR FileName,
      _In_ const DOKAN_FILE_INFO *DokanFileInfo);

  /**
  * \brief ReadFile Dokan API callback
  *
  * ReadFile callback on the file previously opened in DOKAN_OPERATIONS.ZwCreateFile.
  * It can be called by different threads at the same time, so the read/context has to be thread safe.
  * 
  * When apps make use of memory mapped files, DOKAN_OPERATIONS.WriteFile or DOKAN_OPERATIONS.ReadFile
  * functions may be invoked concurrently with or after DOKAN_OPERATIONS.Cleanup in order to complete the I/O operations.
  * The file system application should also properly work in this case.
  *
  * \param FileName File path requested by the Kernel on the FileSystem.
  * \param Buffer Read buffer that has to be filled with the read result.
  * \param BufferLength Buffer length and read size to continue with.
  * \param ReadLength Total data size that has been read.
  * \param Offset Offset from where the read has to be continued.
  * \param DokanFileInfo Information about the file or directory.
  * \return \c STATUS_SUCCESS on success or NTSTATUS appropriate to the request result.
  * \see WriteFile
  */
  NTSTATUS(DOKAN_CALLBACK *ReadFile)(
      _In_ LPCWSTR FileName,
      _Out_ LPVOID Buffer,
      _In_ DWORD BufferLength,
      _Out_ LPDWORD ReadLength,
      _In_ LONGLONG Offset,
      _In_ const DOKAN_FILE_INFO *DokanFileInfo);

  /**
  * \brief WriteFile Dokan API callback
  *
  * WriteFile callback on the file previously opened in DOKAN_OPERATIONS.ZwCreateFile
  * It can be called by different threads at the same time, so the write/context has to be thread safe.
  *
  * When apps make use of memory mapped files ( DOKAN_FILE_INFO.PagingIo ),
  * DOKAN_OPERATIONS.WriteFile or DOKAN_OPERATIONS.ReadFile
  * functions may be invoked concurrently with or after DOKAN_OPERATIONS.Cleanup in order to complete the I/O operations.
  * The file system application should also properly work in this case.
  * This type of request should follow Windows rules like not extending the current file size.
  *
  * On \c STATUS_SUCCESS, populate \c Result->BytesWritten
  * (`<= NumberOfBytesToWrite`) and any applicable
  * \ref DOKAN_WRITE_RESULT_FLAG fields while preserving \c Result->StructSize
  * and leaving \c Result->Reserved0 set to \c 0. When
  * \ref DOKAN_FILE_INFO.WriteToEndOfFile is non-zero (or \a Offset is \c -1),
  * \ref DOKAN_FILE_INFO.PagingIo is \c FALSE, and \c Result->BytesWritten is
  * greater than \c 0, \ref DOKAN_WRITE_RESULT_HAS_END_OFFSET (with
  * `Result->EndOffset.QuadPart >= Result->BytesWritten`) is required. Any
  * invalid \a Result field, \c STATUS_PENDING (reserved for future asynchronous
  * completion), or other non-zero \c NT_SUCCESS return value is rejected with
  * \c STATUS_INVALID_PARAMETER. On a failing (`!NT_SUCCESS`) return, \a Result
  * is ignored and the failure status is forwarded with zero bytes written.
  *
  * \param FileName File path requested by the Kernel on the FileSystem.
  * \param Buffer Data that has to be written.
  * \param NumberOfBytesToWrite Buffer length and write size to continue with.
  * \param Offset Offset from where the write has to be continued (\c -1 for
  *        \c FILE_WRITE_TO_END_OF_FILE).
  * \param Result Library-initialized \ref DOKAN_WRITE_RESULT receiving
  *        \c BytesWritten and optional/required post-write metadata.
  * \param DokanFileInfo Information about the file or directory.
  * \return \c STATUS_SUCCESS on success or a failing NTSTATUS appropriate to
  *         the request result.
  * \see ReadFile
  */
  NTSTATUS(DOKAN_CALLBACK *WriteFile)(
      _In_ LPCWSTR FileName,
      _In_ LPCVOID Buffer,
      _In_ DWORD NumberOfBytesToWrite,
      _In_ LONGLONG Offset,
      _Inout_ DOKAN_WRITE_RESULT *Result,
      _In_ const DOKAN_FILE_INFO *DokanFileInfo);

  /**
  * \brief FlushFileBuffers Dokan API callback
  *
  * Clears buffers for this context and causes any buffered data to be written to the file.
  *
  * \param FileName File path requested by the Kernel on the FileSystem.
  * \param DokanFileInfo Information about the file or directory.
  * \return \c STATUS_SUCCESS on success or NTSTATUS appropriate to the request result.
  */
  NTSTATUS(DOKAN_CALLBACK *FlushFileBuffers)(
      _In_ LPCWSTR FileName,
      _In_ const DOKAN_FILE_INFO *DokanFileInfo);

  /**
  * \brief GetFileInformation Dokan API callback
  *
  * Get NT-native metadata for a file or directory.
  *
  * When Dokan queries \c FILE_ATTRIBUTE_READONLY internally before invoking
  * \ref SetFileDisposition, it passes a copy of the request's
  * \ref DOKAN_FILE_INFO with \ref DOKAN_FILE_INFO_FLAG_NESTED set (preserving
  * \c Context and \c FcbId); that nested call must complete synchronously.
  *
  * \param FileName File path requested by the Kernel on the FileSystem.
  * \param Buffer \ref DOKAN_FILE_INFORMATION struct to fill. Zero-initialized
  *        by Dokan with \ref DOKAN_FILE_INFORMATION.StructSize set to
  *        \c sizeof(DOKAN_FILE_INFORMATION) before the call; preserve
  *        \c StructSize and check it before accessing any future 3.x tail
  *        field. On \c STATUS_SUCCESS, unknown \c Flags bits or a non-zero
  *        \c EffectiveAccess without \ref DOKAN_FILE_INFO_HAS_EFFECTIVE_ACCESS
  *        are rejected with \c STATUS_INVALID_PARAMETER (including on the
  *        nested \ref SetFileDisposition check).
  * \param DokanFileInfo Information about the file or directory.
  * \return \c STATUS_SUCCESS on success or NTSTATUS appropriate to the request result.
  */
  NTSTATUS(DOKAN_CALLBACK *GetFileInformation)(
      _In_ LPCWSTR FileName,
      _Inout_ PDOKAN_FILE_INFORMATION Buffer,
      _In_ const DOKAN_FILE_INFO *DokanFileInfo);

  /**
  * \brief FindFiles Dokan API callback
  *
  * List files in the requested directory.
  * \ref DOKAN_OPERATIONS.FindFilesWithPattern is checked first. If it is not implemented or
  * returns \c STATUS_NOT_IMPLEMENTED, then FindFiles is called, if assigned.
  *
  * To stream large directories incrementally, implementations may keep a per-handle cursor
  * inside the per-open object referenced by \ref DOKAN_FILE_INFO.Context, emit a chunk of entries via \a FillFindData, and return
  * \c STATUS_MORE_ENTRIES. Every new enumeration (including the initial scan and restarts
  * after errors) carries \ref DOKAN_FIND_RESTART_SCAN (the cursor must be reset to the start);
  * continuation chunks omit it until \c STATUS_SUCCESS or an error is returned. Each
  * \c STATUS_MORE_ENTRIES return from \c FindFiles must emit at least one entry via
  * \a FillFindData (streaming backends that receive empty pages with a continuation token,
  * such as cloud listing APIs, should loop internally over empty pages); returning
  * \c STATUS_MORE_ENTRIES with zero entries fails with \c STATUS_INTERNAL_ERROR.
  * For non-root directories, any \c "." and \c ".." entries must appear in the initial chunk
  * (continuation-chunk \c "." and \c ".." entries are ignored, and missing ones are synthesized
  * only on the initial chunk). \ref DOKAN_FIND_SINGLE_ENTRY is an advisory hint (suppressed when
  * Dokan falls back to \c FindFiles for a non-\c "*" search pattern); if an implementation honors
  * it and more entries remain, it must return \c STATUS_MORE_ENTRIES (returning \c STATUS_SUCCESS
  * caches the emitted entries as the complete directory and serves later queries from cache).
  * Dokan serializes concurrent directory-enumeration callbacks on the same open handle, so a
  * concurrent query waiting behind a scan longer than \ref DOKAN_OPTIONS.Timeout may be canceled
  * by the driver. Simple implementations may ignore \a FindFlags, emit all entries, and return
  * \c STATUS_SUCCESS.
  *
  * \param FileName File path requested by the Kernel on the FileSystem.
  * \param FillFindData Callback invoked with each \ref DOKAN_FIND_DATA entry
  *        (returns \c STATUS_SUCCESS to continue, \c STATUS_BUFFER_OVERFLOW to
  *        stop, or an \c NT_ERROR status on failure; stop and return that
  *        status when it is not \c STATUS_SUCCESS).
  * \param FindFlags Bitmask of \ref DOKAN_FIND flags (\c DOKAN_FIND_RESTART_SCAN,
  *        \c DOKAN_FIND_SINGLE_ENTRY).
  * \param DokanFileInfo Information about the directory handle.
  * \return \c STATUS_SUCCESS when enumeration completes, \c STATUS_MORE_ENTRIES when more chunks
  *         remain, or an appropriate \c NTSTATUS error.
  * \see FindFilesWithPattern
  */
  NTSTATUS(DOKAN_CALLBACK *FindFiles)(
      _In_ LPCWSTR FileName,
      _In_ PFillFindData FillFindData,
      _In_ ULONG FindFlags,
      _In_ const DOKAN_FILE_INFO *DokanFileInfo);

  /**
  * \brief FindFilesWithPattern Dokan API callback
  *
  * Same as \ref DOKAN_OPERATIONS.FindFiles but with a search pattern.\n
  * The search pattern is a Windows MS-DOS-style expression.
  * It can contain wild cards and extended characters or none of them. See \ref DokanIsNameInExpression.
  *
  * If the function is not implemented, \ref DOKAN_OPERATIONS.FindFiles
  * will be called instead and the result will be filtered internally by the library.
  *
  * Like \ref FindFiles, every new enumeration (including the initial scan and restarts
  * after errors) carries \ref DOKAN_FIND_RESTART_SCAN, while continuation chunks after
  * \c STATUS_MORE_ENTRIES omit it. Streaming implementations should store their per-handle
  * cursor inside the per-open object referenced by \ref DOKAN_FILE_INFO.Context, ensure forward progress on \c STATUS_MORE_ENTRIES
  * (unlike \c FindFiles, \c FindFilesWithPattern may return \c STATUS_MORE_ENTRIES with zero
  * matching entries while advancing past a non-matching page),
  * and emit \c "." / \c ".." only in the initial chunk (continuation-chunk \c "." / \c ".."
  * entries are ignored). \ref DOKAN_FIND_SINGLE_ENTRY is an advisory hint: if honored while
  * more entries remain, the callback must return \c STATUS_MORE_ENTRIES (returning
  * \c STATUS_SUCCESS caches the emitted entries as the complete directory and serves later
  * queries from cache). Dokan serializes concurrent directory-enumeration callbacks on the
  * same open handle (so a concurrent query waiting behind a scan longer than
  * \ref DOKAN_OPTIONS.Timeout may be canceled by the driver).
  *
  * \param PathName Path requested by the Kernel on the FileSystem.
  * \param SearchPattern Search pattern.
  * \param FillFindData Callback invoked with each matching \ref DOKAN_FIND_DATA
  *        entry (returns \c STATUS_SUCCESS to continue,
  *        \c STATUS_BUFFER_OVERFLOW to stop, or an \c NT_ERROR status on
  *        failure; stop and return that status when it is not
  *        \c STATUS_SUCCESS).
  * \param FindFlags Bitmask of \ref DOKAN_FIND flags (\c DOKAN_FIND_RESTART_SCAN,
  *        \c DOKAN_FIND_SINGLE_ENTRY).
  * \param DokanFileInfo Information about the directory handle.
  * \return \c STATUS_SUCCESS when enumeration completes, \c STATUS_MORE_ENTRIES when more chunks
  *         remain, or an appropriate \c NTSTATUS error.
  * \see FindFiles
  * \see DokanIsNameInExpression
  */
  NTSTATUS(DOKAN_CALLBACK *FindFilesWithPattern)(
      _In_ LPCWSTR PathName,
      _In_ LPCWSTR SearchPattern,
      _In_ PFillFindData FillFindData,
      _In_ ULONG FindFlags,
      _In_ const DOKAN_FILE_INFO *DokanFileInfo);

  /**
  * \brief SetFileBasicInformation Dokan API callback
  *
  * Atomically updates file timestamps and/or attributes from \c FileBasicInformation.
  * Per [MS-FSCC], a timestamp of 0 means do not change, -1 freezes automatic timestamp
  * updates on the handle, and -2 restores automatic updates. A \c FileAttributes value of 0
  * means do not modify attributes.
  *
  * \param FileName File path requested by the Kernel on the FileSystem.
  * \param BasicInfo Pointer to \ref DOKAN_BASIC_INFORMATION containing
  *        \c StructSize (set to \c sizeof(DOKAN_BASIC_INFORMATION) by Dokan),
  *        attributes, and timestamps.
  * \param DokanFileInfo Information about the file or directory.
  * \return \c STATUS_SUCCESS on success or NTSTATUS appropriate to the request result.
  */
  NTSTATUS(DOKAN_CALLBACK *SetFileBasicInformation)(
      _In_ LPCWSTR FileName,
      _In_ const DOKAN_BASIC_INFORMATION *BasicInfo,
      _In_ const DOKAN_FILE_INFO *DokanFileInfo);

  /**
  * \brief SetFileDisposition Dokan API callback
  *
  * Sets or clears delete disposition on a file or directory (distinguished via
  * \ref DOKAN_FILE_INFO.IsDirectory).
  *
  * Legacy \c FileDispositionInformation is normalized to \c FILE_DISPOSITION_DELETE or
  * \c FILE_DISPOSITION_DO_NOT_DELETE; \c FileDispositionInformationEx forwards its
  * \c FILE_DISPOSITION_* flags verbatim. \c (DispositionFlags & FILE_DISPOSITION_DELETE)
  * is canonical; \ref DOKAN_FILE_INFO.DeletePending mirrors it for convenience.
  *
  * Note: \c FILE_DISPOSITION_POSIX_SEMANTICS is not yet kernel-backed in the
  * current \c dokan3.sys driver; filesystems must not unlink or detach namespace
  * entries immediately inside SetFileDisposition until a future \c dokan3.sys
  * update supports it. For \c FILE_DISPOSITION_ON_CLOSE, \c dokan3.sys rejects
  * \c FILE_DISPOSITION_DELETE when the handle does not have
  * \c FILE_DELETE_ON_CLOSE active (\c STATUS_NOT_SUPPORTED), completes
  * \c FILE_DISPOSITION_DELETE locally when it is already active without marking
  * the FCB delete-pending, and forwards \c FILE_DISPOSITION_ON_CLOSE requests
  * with \c FILE_DISPOSITION_DELETE clear (preserving any other valid
  * \c FILE_DISPOSITION_* bits verbatim) only when clearing an active
  * \c FILE_DELETE_ON_CLOSE handle so filesystems that latched
  * \c FILE_DELETE_ON_CLOSE at create time can clear their per-handle state
  * without altering FCB delete-pending; \c dokan3.sys clears the kernel
  * per-handle flag upon a successful return unless the handle has already
  * entered cleanup (in which case it fails with \c STATUS_FILE_CLOSED).
  *
  * The object should not be unlinked here; instead validate that deletion can succeed
  * (for example, checking that a directory is empty and returning \c STATUS_DIRECTORY_NOT_EMPTY
  * otherwise). When \c STATUS_SUCCESS is returned with \c FILE_DISPOSITION_DELETE set
  * (and the disposition is not later cleared or rejected by the kernel), the last open
  * handle to enter kernel cleanup dispatch receives a \ref Cleanup call with
  * \ref DOKAN_FILE_INFO.DeletePending set to \c TRUE. Under concurrent closes, that
  * \ref Cleanup call can arrive while another handle's \ref Cleanup on the same object
  * is still queued or running (see \ref Cleanup).
  *
  * \param FileName File or directory path requested by the Kernel on the FileSystem.
  * \param DispositionFlags Bitmask of \c FILE_DISPOSITION_* flags.
  * \param DokanFileInfo Information about the file or directory.
  * \return \c STATUS_SUCCESS on success or NTSTATUS appropriate to the request result.
  * \see Cleanup
  */
  NTSTATUS(DOKAN_CALLBACK *SetFileDisposition)(
      _In_ LPCWSTR FileName,
      _In_ ULONG DispositionFlags,
      _In_ const DOKAN_FILE_INFO *DokanFileInfo);

  /**
  * \brief MoveFile Dokan API callback
  *
  * Move or rename a file, directory, or alternate data stream to a new destination.
  * Legacy \c FileRenameInformation is normalized to \c FILE_RENAME_REPLACE_IF_EXISTS or 0;
  * \c FileRenameInformationEx passes its \c FILE_RENAME_* flags in \a RenameFlags.
  * Both \c dokan3.sys and \c dokan3.dll validate \c FileRenameInformationEx flags
  * against the 9-bit WDK and [MS-FSCC] 2.4.43 mask \c 0x000001FF, rejecting any
  * undefined bit with \c STATUS_NOT_SUPPORTED before invoking this callback.
  *
  * Per-flag contract:
  *
  * - \c FILE_RENAME_IGNORE_READONLY_ATTRIBUTE (with \c FILE_RENAME_REPLACE_IF_EXISTS)
  *   allows replacing a target that has \c FILE_ATTRIBUTE_READONLY set. Per the
  *   WDK, replacing a read-only target requires \c FILE_WRITE_ATTRIBUTES access
  *   on that target.
  * - \c FILE_RENAME_SUPPRESS_PIN_STATE_INHERITANCE and
  *   \c FILE_RENAME_SUPPRESS_STORAGE_RESERVE_INHERITANCE suppress parent
  *   pin-state and storage-reserve ID inheritance. Filesystems without those
  *   features may treat them as no-ops.
  * - The storage-reserve resize flags (\c 0x000001B0, covering
  *   \c FILE_RENAME_PRESERVE_AVAILABLE_SPACE and \c FILE_RENAME_FORCE_RESIZE_SR)
  *   require manage-volume access (\c SeManageVolumePrivilege) per the WDK and
  *   [MS-FSCC] 2.4.43. Dokan does not reject them centrally when the caller lacks
  *   \c SeManageVolumePrivilege because NTFS accepts them outside storage-reserve
  *   areas; filesystems without storage reserves may treat them as no-ops, while
  *   passthrough filesystems that enable \c SeManageVolumePrivilege on their own
  *   process must not forward them without impersonating the caller (including
  *   when opening the backing handle) or verifying caller privilege.
  * - \c FILE_RENAME_POSIX_SEMANTICS enables POSIX-style rename semantics when
  *   the mount sets \ref DOKAN_OPTION_POSIX_UNLINK_RENAME (when unset,
  *   \c dokan3.sys rejects the request with \c STATUS_NOT_SUPPORTED without
  *   invoking this callback). Without
  *   \c FILE_RENAME_REPLACE_IF_EXISTS, an existing distinct target still fails
  *   with \c STATUS_OBJECT_NAME_COLLISION. With \c FILE_RENAME_REPLACE_IF_EXISTS
  *   on a non-stream rename, an open file (or empty directory when renaming a
  *   directory) may be unlinked and replaced while existing handles remain valid
  *   until closed; before invoking this callback, \c dokan3.sys rejects legacy
  *   delete-pending sources (\c STATUS_ACCESS_DENIED), fences new
  *   \c IRP_MJ_CREATE requests on the destination path (and its alternate
  *   streams; bounded retry waits return \c STATUS_SHARING_VIOLATION under
  *   sustained contention), drains already-admitted creates on them, and checks
  *   live target FCBs (and live target alternate-stream FCBs) for
  *   file/directory type
  *   mismatch (\c STATUS_FILE_IS_A_DIRECTORY / \c STATUS_NOT_A_DIRECTORY),
  *   breaks handle-level oplocks, requires \c FILE_SHARE_DELETE on non-metadata
  *   opens (\c STATUS_SHARING_VIOLATION), rejects legacy delete-pending base
  *   targets (\c STATUS_DELETE_PENDING; delete-pending named streams do not
  *   block replacing the base file), and rejects active image sections
  *   (\c STATUS_ACCESS_DENIED). Once \c dokan3.sys processes a \c STATUS_SUCCESS
  *   reply from this callback, it detaches the displaced target FCB (and its
  *   live alternate streams), clears armed directory-change waiters on displaced
  *   directories (including directory-index stream aliases), reports
  *   \c DeletePending as \c TRUE on \c FileStandardInformation and
  *   \c FileAllInformation, rejects later renames (\c STATUS_ACCESS_DENIED) and
  *   disposition changes (\c STATUS_FILE_DELETED) on the displaced handles,
  *   suppresses directory-change notifications for them, and delivers
  *   subsequently dispatched \ref Cleanup calls with
  *   \ref DOKAN_FILE_INFO.DeletePending set to \c FALSE (even for
  *   \c FILE_DELETE_ON_CLOSE handles). Because a \ref Cleanup dispatched before
  *   that reply is processed (or after a canceled or timed-out rename) can
  *   still carry \c DeletePending as \c TRUE, filesystems implementing POSIX
  *   rename must resolve both handle I/O and deletion against the object bound
  *   to \ref DOKAN_FILE_INFO.Context rather than by path. If a POSIX
  *   node-replacing rename is canceled or times out, \c dokan3.sys keeps the
  *   destination fence until the late reply arrives (or \c IrpTimeout expires)
  *   and invalidates the destination FCB only on a late \c STATUS_SUCCESS reply
  *   or orphan expiry, so a canceled rename that fails in user mode does not
  *   split the target FCB (overlapping POSIX node-replacing renames onto a
  *   timed-out orphan fail immediately with \c STATUS_INSUFFICIENT_RESOURCES).
  *   Filesystems implementing POSIX rename must also
  *   report \c NumberOfLinks as \c 0 for unlinked single-link objects and
  *   enforce non-empty directory, \c FILE_ATTRIBUTE_READONLY, and ACL checks
  *   (including \c FILE_WRITE_ATTRIBUTES for
  *   \c FILE_RENAME_IGNORE_READONLY_ATTRIBUTE) on all targets (open and
  *   closed), as well as file/directory type mismatch on closed targets and
  *   target-stream checks on stream renames. Filesystems that do not implement
  *   POSIX rename should return \c STATUS_NOT_SUPPORTED (leaving kernel FCBs
  *   unchanged). Do not advertise \c FILE_SUPPORTS_POSIX_UNLINK_RENAME from
  *   \ref GetVolumeInformation until \c FILE_DISPOSITION_POSIX_SEMANTICS is
  *   also supported.
  *
  * \param FileName Path for the file or directory to be moved.
  * \param NewFileName Path for the new location of the file or directory.
  * \param RenameFlags Bitmask of \c FILE_RENAME_* flags within \c 0x000001FF.
  * \param DokanFileInfo Information about the file or directory.
  * \return \c STATUS_SUCCESS on success or NTSTATUS appropriate to the request result.
  */
  NTSTATUS(DOKAN_CALLBACK *MoveFile)(
      _In_ LPCWSTR FileName,
      _In_ LPCWSTR NewFileName,
      _In_ ULONG RenameFlags,
      _In_ const DOKAN_FILE_INFO *DokanFileInfo);

  /**
  * \brief SetEndOfFile Dokan API callback
  *
  * SetEndOfFile is used to truncate or extend a file (physical file size).
  *
  * \param FileName File path requested by the Kernel on the FileSystem.
  * \param ByteOffset File length to set.
  * \param DokanFileInfo Information about the file or directory.
  * \see <a href="https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-fscc/75241cca-3167-472f-8058-a52d77c6bb17"> FileEndOfFileInformation (MSDN)</a>
  * \return \c STATUS_SUCCESS on success or NTSTATUS appropriate to the request result.
  */
  NTSTATUS(DOKAN_CALLBACK *SetEndOfFile)(
      _In_ LPCWSTR FileName,
      _In_ LONGLONG ByteOffset,
      _In_ const DOKAN_FILE_INFO *DokanFileInfo);

  /**
  * \brief SetAllocationSize Dokan API callback
  *
  * SetAllocationSize is used to truncate or extend a file's allocation size.
  *
  * On \c STATUS_SUCCESS, filesystems should set
  * \ref DOKAN_MUTATION_RESULT_HAS_SIZES and populate raw non-negative
  * \c Result->EndOfFile and \c Result->AllocationSize (never
  * \ref DOKAN_ALLOCATION_SIZE_ZERO) so \c dokan3.sys reconciles its cached FCB
  * sizes with the backend's effective rounded allocation and preserved
  * end-of-file (for example, when \a AllocSize rounds up to a cluster boundary
  * that does not truncate \c EndOfFile). Preserve \c Result->StructSize and
  * leave \c Result->Outcome, \c Result->NotifyFilter, and all other
  * \c Result->Flags bits set to \c 0 (and both size fields \c 0 when
  * \ref DOKAN_MUTATION_RESULT_HAS_SIZES is clear). Any invalid \a Result field,
  * \c STATUS_PENDING (reserved for future asynchronous completion), or other
  * non-zero \c NT_SUCCESS return value is rejected with
  * \c STATUS_INVALID_PARAMETER. On a failing (`!NT_SUCCESS`) return, \a Result
  * is ignored.
  *
  * \param FileName File path requested by the Kernel on the FileSystem.
  * \param AllocSize Requested allocation size in bytes.
  * \param Result Library-initialized \ref DOKAN_MUTATION_RESULT receiving
  *        optional effective post-operation sizes.
  * \param DokanFileInfo Information about the file or directory.
  * \see <a href="https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-fscc/0201c69b-50db-412d-bab3-dd97aeede13b"> FileAllocationInformation (MSDN)</a>
  * \return \c STATUS_SUCCESS on success or a failing NTSTATUS appropriate to
  *         the request result.
  */
  NTSTATUS(DOKAN_CALLBACK *SetAllocationSize)(
      _In_ LPCWSTR FileName,
      _In_ LONGLONG AllocSize,
      _Inout_ DOKAN_MUTATION_RESULT *Result,
      _In_ const DOKAN_FILE_INFO *DokanFileInfo);

  /**
  * \brief SetValidDataLength Dokan API callback
  *
  * Sets the valid data length (VDL) of a file via \c FileValidDataLengthInformation.
  * Optional callback: leave \c NULL to return \c STATUS_NOT_IMPLEMENTED.
  * Dokan centrally validates that the target is not a directory, \a ValidDataLength is
  * non-negative, and the handle was opened with \c SeManageVolumePrivilege enabled.
  *
  * \param FileName File path requested by the Kernel on the FileSystem.
  * \param ValidDataLength New valid data length in bytes.
  * \param DokanFileInfo Information about the file.
  * \return \c STATUS_SUCCESS on success or NTSTATUS appropriate to the request result.
  */
  NTSTATUS(DOKAN_CALLBACK *SetValidDataLength)(
      _In_ LPCWSTR FileName,
      _In_ LONGLONG ValidDataLength,
      _In_ const DOKAN_FILE_INFO *DokanFileInfo);

  /**
  * \brief LockFile Dokan API callback
  *
  * Lock a byte range of a file at an unsigned 64-bit offset and length.
  * This is only used if \ref DOKAN_OPTION_FILELOCK_USER_MODE is enabled.
  *
  * Offsets and lengths are unsigned 64-bit values (values `>= 2^63` are valid
  * in NT byte-range locking and are forwarded without truncation). \a Key is
  * also mirrored into \ref DOKAN_FILE_INFO.LockKey for the duration of the
  * callback. \c STATUS_PENDING (reserved for future async completion, #1386)
  * and any other non-zero \c NT_SUCCESS return value are rejected by the
  * library with \c STATUS_INVALID_PARAMETER.
  *
  * In 3.0.0, this callback is synchronous and receives no cancellation
  * notification (#1386). Waiting when \ref DOKAN_LOCK_FAIL_IMMEDIATELY is clear
  * pins a dispatch worker thread (blocking every pull thread prevents
  * subsequent \ref UnlockFile or \ref Cleanup requests from being dispatched,
  * stalling the mount and unmount). The pending IRP also remains subject to
  * caller cancellation (completing with \c STATUS_CANCELLED) and
  * \ref DOKAN_OPTIONS.Timeout (completing with
  * \c STATUS_INSUFFICIENT_RESOURCES); if the callback later returns
  * \c STATUS_SUCCESS, that reply is discarded with no automatic unlock or
  * rollback. Implementations should therefore fail immediately on contention
  * (for example with \c STATUS_LOCK_NOT_GRANTED) or bound any wait below
  * \ref DOKAN_OPTIONS.Timeout (noting that caller cancellation can still
  * complete the IRP early without notifying the callback) until cancellable
  * async dispatch is available (#1386).
  *
  * \param FileName File path requested by the Kernel on the FileSystem.
  * \param ByteOffset Unsigned 64-bit starting byte offset of the range to lock.
  * \param Length Unsigned 64-bit length, in bytes, of the range to lock.
  * \param Key Caller-supplied NT byte-range lock key (also mirrored in
  *        \ref DOKAN_FILE_INFO.LockKey).
  * \param LockFlags Bitmask of \ref DOKAN_LOCK_FLAG values
  *        (\ref DOKAN_LOCK_EXCLUSIVE, \ref DOKAN_LOCK_FAIL_IMMEDIATELY).
  * \param DokanFileInfo Information about the file.
  * \return \c STATUS_SUCCESS on success or a failing \c NTSTATUS appropriate to
  *         the request result (for example \c STATUS_LOCK_NOT_GRANTED).
  * \see UnlockFile
  */
  NTSTATUS(DOKAN_CALLBACK *LockFile)(
      _In_ LPCWSTR FileName,
      _In_ ULONGLONG ByteOffset,
      _In_ ULONGLONG Length,
      _In_ ULONG Key,
      _In_ ULONG LockFlags,
      _In_ const DOKAN_FILE_INFO *DokanFileInfo);

  /**
  * \brief UnlockFile Dokan API callback
  *
  * Unlock a single previously locked byte range of a file at an unsigned
  * 64-bit offset and length (\c IRP_MN_UNLOCK_SINGLE).
  * This is only used if \ref DOKAN_OPTION_FILELOCK_USER_MODE is enabled.
  * (\c IRP_MN_UNLOCK_ALL and \c IRP_MN_UNLOCK_ALL_BY_KEY currently complete
  * with \c STATUS_NOT_IMPLEMENTED without invoking this callback.)
  *
  * Offsets and lengths are unsigned 64-bit values (values `>= 2^63` are valid
  * in NT byte-range locking and are forwarded without truncation). \a Key is
  * also mirrored into \ref DOKAN_FILE_INFO.LockKey for the duration of the
  * callback. \c STATUS_PENDING (reserved for future async completion, #1386)
  * and any other non-zero \c NT_SUCCESS return value are rejected by the
  * library with \c STATUS_INVALID_PARAMETER.
  *
  * \param FileName File path requested by the Kernel on the FileSystem.
  * \param ByteOffset Unsigned 64-bit starting byte offset of the range to
  *        unlock.
  * \param Length Unsigned 64-bit length, in bytes, of the range to unlock.
  * \param Key Caller-supplied NT byte-range lock key (also mirrored in
  *        \ref DOKAN_FILE_INFO.LockKey).
  * \param DokanFileInfo Information about the file.
  * \return \c STATUS_SUCCESS on success or a failing \c NTSTATUS appropriate to
  *         the request result (for example \c STATUS_RANGE_NOT_LOCKED).
  * \see LockFile
  */
  NTSTATUS(DOKAN_CALLBACK *UnlockFile)(
      _In_ LPCWSTR FileName,
      _In_ ULONGLONG ByteOffset,
      _In_ ULONGLONG Length,
      _In_ ULONG Key,
      _In_ const DOKAN_FILE_INFO *DokanFileInfo);

  /**
  * \brief GetDiskFreeSpace Dokan API callback
  *
  * Retrieves information about the amount of space that is available on a disk volume.
  * It consists of the total amount of space, the total amount of free space, and
  * the total amount of free space available to the user that is associated with the calling thread.
  *
  * Like all callbacks after \ref ZwCreateFile, GetDiskFreeSpace cannot modify
  * \ref DOKAN_FILE_INFO.Context. Before this method is called,
  * \ref ZwCreateFile may not be called (likewise \ref Cleanup and
  * \ref CloseFile), in which case \ref DOKAN_FILE_INFO.Context is 0.
  *
  * \param FreeBytesAvailable Amount of available space.
  * \param TotalNumberOfBytes Total size of storage space
  * \param TotalNumberOfFreeBytes Amount of free space
  * \param DokanFileInfo Information about the file or directory.
  * \return \c STATUS_SUCCESS on success or \c NTSTATUS appropriate to the request result.
  * \see <a href="https://msdn.microsoft.com/en-us/library/windows/desktop/aa364937(v=vs.85).aspx"> GetDiskFreeSpaceEx function (MSDN)</a>
  * \see GetVolumeInformation
  */
  NTSTATUS(DOKAN_CALLBACK *GetDiskFreeSpace)(
      _Out_ PULONGLONG FreeBytesAvailable,
      _Out_ PULONGLONG TotalNumberOfBytes,
      _Out_ PULONGLONG TotalNumberOfFreeBytes,
      _In_ const DOKAN_FILE_INFO *DokanFileInfo);

  /**
  * \brief GetVolumeInformation Dokan API callback
  *
  * Retrieves information about the file system and volume associated with the
  * mounted root directory by populating the library-initialized
  * \ref DOKAN_VOLUME_INFORMATION structure \a VolumeInfo.
  *
  * Like all callbacks after \ref ZwCreateFile, GetVolumeInformation cannot
  * modify \ref DOKAN_FILE_INFO.Context. Before this method is called,
  * \ref ZwCreateFile may not be called (likewise \ref Cleanup and
  * \ref CloseFile), in which case \ref DOKAN_FILE_INFO.Context is 0.
  *
  * Both \ref DOKAN_VOLUME_INFORMATION.VolumeNameSize and
  * \ref DOKAN_VOLUME_INFORMATION.FileSystemNameSize specify the corresponding
  * buffer capacity in \c WCHAR code units, including the terminating NUL
  * (\c 0 if and only if the matching buffer pointer is \c NULL; currently
  * \c MAX_PATH = 260 \c WCHARs each). Always check for non-\c NULL pointers and
  * honor the supplied capacities.
  *
  * The volume label written to \c VolumeNameBuffer may be any NUL-terminated
  * string that fits within \c VolumeNameSize, though some Windows components
  * expect it to be no longer than 32 characters (recommended).
  *
  * The file system name written to \c FileSystemNameBuffer may be any
  * NUL-terminated string that fits within \c FileSystemNameSize. Because
  * Windows checks some feature availability based on the file system name,
  * setting \c NTFS or \c FAT is recommended.
  *
  * \c FILE_READ_ONLY_VOLUME is automatically added to
  * \ref DOKAN_VOLUME_INFORMATION.FileSystemFlags if
  * \ref DOKAN_OPTION_WRITE_PROTECT was specified in \ref DOKAN_OPTIONS when the
  * volume was mounted.
  *
  * On a validated \c STATUS_SUCCESS return, the full 64-bit
  * \ref DOKAN_VOLUME_INFORMATION.VolumeSerialNumber is cached per mounted
  * instance and returned in \c FILE_ID_INFORMATION.VolumeSerialNumber, while
  * its low 32 bits are returned in
  * \c FILE_FS_VOLUME_INFORMATION.VolumeSerialNumber.
  * \ref DOKAN_VOLUME_INFORMATION.VolumeCreationTime (when
  * \ref DOKAN_VOLUME_INFO_HAS_CREATION_TIME is set) and
  * \ref DOKAN_VOLUME_INFORMATION.SupportsObjects (normalized to \c TRUE or
  * \c FALSE) are propagated to \c FILE_FS_VOLUME_INFORMATION. If a
  * \c FileIdInformation query arrives before any volume query has succeeded,
  * Dokan may invoke \ref GetVolumeInformation lazily to populate the cache
  * using a fresh \ref DOKAN_FILE_INFO with \c Context = \c 0, \c FcbId = \c 0,
  * and \ref DOKAN_FILE_INFO_FLAG_NESTED set (which must complete
  * synchronously).
  *
  * If this callback is \c NULL or returns \c STATUS_NOT_IMPLEMENTED, Dokan
  * resets \a VolumeInfo and both name buffers and returns built-in defaults
  * (label \c "DOKAN", serial \c 0x19831116, maximum component length \c 256,
  * file system name \c "NTFS", \c VolumeCreationTime = \c 0,
  * \c SupportsObjects = \c FALSE). Returning \c STATUS_PENDING (reserved for
  * future async completion, #1386), any other non-zero \c NT_SUCCESS status,
  * \c STATUS_BUFFER_OVERFLOW (synthesized by Dokan when the caller's query
  * buffer cannot hold the full name), or an invalid \a VolumeInfo (see
  * \ref DOKAN_VOLUME_INFORMATION) fails the query with
  * \c STATUS_INVALID_PARAMETER without updating the cached serial number.
  * Any other failing \c NTSTATUS is returned to the caller without updating the
  * cached serial number.
  *
  * \param VolumeInfo Library-initialized \ref DOKAN_VOLUME_INFORMATION
  *        receiving volume and file system metadata.
  * \param DokanFileInfo Information about the file or directory.
  * \return \c STATUS_SUCCESS on success, \c STATUS_NOT_IMPLEMENTED to use
  *         built-in defaults, or a failing \c NTSTATUS appropriate to the
  *         request result.
  * \see <a href="https://msdn.microsoft.com/en-us/library/windows/desktop/aa364993(v=vs.85).aspx"> GetVolumeInformation function (MSDN)</a>
  * \see GetDiskFreeSpace
  */
  NTSTATUS(DOKAN_CALLBACK *GetVolumeInformation)(
      _Inout_ DOKAN_VOLUME_INFORMATION *VolumeInfo,
      _In_ const DOKAN_FILE_INFO *DokanFileInfo);

  /**
  * \brief Mounted Dokan API callback
  *
  * Called when Dokan successfully mounts the volume.
  *
  * If \ref DOKAN_OPTION_MOUNT_MANAGER is enabled and the drive letter requested is busy,
  * the MountPoint can contain a different drive letter that the mount manager assigned us.
  *
  * When invoked from \ref DokanCreateFileSystem, \c *DokanInstance is already
  * populated before this callback runs (so it may be passed to query APIs such
  * as \ref DokanGetActiveFeatures). Because this callback executes on the
  * creator thread rather than in the instance's worker pool,
  * \ref DokanCloseHandle must not be called on that handle from this callback
  * or from any other thread until \ref DokanCreateFileSystem has returned and
  * all other outstanding external calls using the handle have completed. This
  * callback may queue a teardown request, provided \ref DokanCloseHandle does
  * not execute until \ref DokanCreateFileSystem returns.
  *
  * \param MountPoint The mount point assign to the instance.
  * \param DokanFileInfo Information about the file or directory.
  * \return \c STATUS_SUCCESS on success or NTSTATUS appropriate to the request result. The value is currently not used by the library.
  * \see Unmounted
  */
  NTSTATUS(DOKAN_CALLBACK *Mounted)(
      _In_ LPCWSTR MountPoint,
      _In_ const DOKAN_FILE_INFO *DokanFileInfo);

  /**
  * \brief Unmounted Dokan API callback
  *
  * Called when Dokan is unmounting the volume.
  *
  * \param DokanFileInfo Information about the file or directory.
  * \return \c STATUS_SUCCESS on success or \c NTSTATUS appropriate to the request result. The value is currently not used by the library.
  * \see Mounted
  */
  NTSTATUS(DOKAN_CALLBACK *Unmounted)(
      _In_ const DOKAN_FILE_INFO *DokanFileInfo);

  /**
  * \brief GetFileSecurity Dokan API callback
  *
  * Get specified information about the security of a file or directory.
  *
  * Return \c STATUS_NOT_IMPLEMENTED to let dokan library build a sddl of the current process user with authenticate user rights for context menu.
  * Return \c STATUS_BUFFER_OVERFLOW if buffer size is too small.
  *
  * \since Supported since version 0.6.0. The version must be specified in \ref DOKAN_OPTIONS.Version.
  * \param FileName File path requested by the Kernel on the FileSystem.
  * \param SecurityInformation A SECURITY_INFORMATION value that identifies the security information being requested.
  * \param SecurityDescriptor A pointer to a buffer that receives a copy of the security descriptor of the requested file.
  * \param BufferLength Specifies the size, in bytes, of the buffer.
  * \param LengthNeeded A pointer to the variable that receives the number of bytes necessary to store the complete security descriptor.
  * \param DokanFileInfo Information about the file or directory.
  * \return \c STATUS_SUCCESS on success or NTSTATUS appropriate to the request result.
  * \see SetFileSecurity
  * \see <a href="https://msdn.microsoft.com/en-us/library/windows/desktop/aa446639(v=vs.85).aspx">GetFileSecurity function (MSDN)</a>
  */
  NTSTATUS(DOKAN_CALLBACK *GetFileSecurity)(
      _In_ LPCWSTR FileName,
      _In_ SECURITY_INFORMATION SecurityInformation,
      _Out_opt_ PSECURITY_DESCRIPTOR SecurityDescriptor,
      _In_ ULONG BufferLength,
      _Out_ PULONG LengthNeeded,
      _In_ const DOKAN_FILE_INFO *DokanFileInfo);

  /**
  * \brief SetFileSecurity Dokan API callback
  *
  * Sets the security of a file or directory object.
  *
  * \since Supported since version 0.6.0. The version must be specified in \ref DOKAN_OPTIONS.Version.
  * \param FileName File path requested by the Kernel on the FileSystem.
  * \param SecurityInformation A \c SECURITY_INFORMATION bitmask that identifies the contents of the security descriptor pointed to by \a SecurityDescriptor.
  * \param SecurityDescriptor Read-only pointer to a self-relative \c SECURITY_DESCRIPTOR structure.
  * \param BufferLength Specifies the size, in bytes, of the buffer.
  * \param DokanFileInfo Information about the file or directory.
  * \return \c STATUS_SUCCESS on success or NTSTATUS appropriate to the request result.
  * \see GetFileSecurity
  * \see <a href="https://msdn.microsoft.com/en-us/library/windows/desktop/aa379577(v=vs.85).aspx">SetFileSecurity function (MSDN)</a>
  */
  NTSTATUS(DOKAN_CALLBACK *SetFileSecurity)(
      _In_ LPCWSTR FileName,
      _In_ SECURITY_INFORMATION SecurityInformation,
      _In_ const VOID *SecurityDescriptor,
      _In_ ULONG BufferLength,
      _In_ const DOKAN_FILE_INFO *DokanFileInfo);

  /**
  * \brief FindStreams Dokan API callback
  *
  * Retrieve all NTFS Streams informations on the file.
  * This is only called if \ref DOKAN_OPTION_ALT_STREAM is enabled.
  *
  * \since Supported since version 0.8.0. The version must be specified in \ref DOKAN_OPTIONS.Version.
  * \param FileName File path requested by the Kernel on the FileSystem.
  * \param FillFindStreamData Callback invoked with each \ref DOKAN_STREAM_DATA
  *        entry and \a DokanFileInfo (returns \c STATUS_SUCCESS to continue,
  *        \c STATUS_BUFFER_OVERFLOW to stop, or an \c NT_ERROR status on
  *        failure; stop and return that status when it is not
  *        \c STATUS_SUCCESS).
  * \param DokanFileInfo Information about the file or directory; also passed to
  *        \a FillFindStreamData.
  * \return \c STATUS_SUCCESS on success, \c STATUS_BUFFER_OVERFLOW if the
  *         output buffer filled, or an NTSTATUS appropriate to the request
  *         result.
  */
  NTSTATUS(DOKAN_CALLBACK *FindStreams)(
      _In_ LPCWSTR FileName,
      _In_ PFillFindStreamData FillFindStreamData,
      _In_ const DOKAN_FILE_INFO *DokanFileInfo);

} DOKAN_OPERATIONS, *PDOKAN_OPERATIONS;

// clang-format on

#if defined(_WIN64) || defined(__LP64__)
/**
 * Size, in bytes, of the Dokan 3.0.0 \ref DOKAN_OPERATIONS layout
 * (104 bytes on 32-bit targets, 200 bytes on 64-bit targets).
 */
#define DOKAN_OPERATIONS_V3_0_SIZE 200u
#else
/**
 * Size, in bytes, of the Dokan 3.0.0 \ref DOKAN_OPERATIONS layout
 * (104 bytes on 32-bit targets, 200 bytes on 64-bit targets).
 */
#define DOKAN_OPERATIONS_V3_0_SIZE 104u
#endif

#pragma pack(pop)

/**
 * \defgroup DokanMainResult DokanMainResult
 * \brief Status codes returned by \ref DokanInit, \ref DokanShutdown,
 *        \ref DokanMain, and \ref DokanCreateFileSystem.
 */
/** @{ */

/** Operation succeeded. */
#define DOKAN_SUCCESS 0
/** Dokan mount error. */
#define DOKAN_ERROR (-1)
/**
 * Reserved error code (unused in 3.0.0; historically bad drive letter).
 * Invalid mount points return \ref DOKAN_MOUNT_POINT_ERROR.
 */
#define DOKAN_DRIVE_LETTER_ERROR (-2)
/** Dokan mount failed - Can't install driver. */
#define DOKAN_DRIVER_INSTALL_ERROR (-3)
/** Dokan mount failed - Driver answer that something is wrong. */
#define DOKAN_START_ERROR (-4)
/**
 * Dokan mount failed.
 * Can't assign a drive letter or mount point.
 * Probably already used by another volume.
 */
#define DOKAN_MOUNT_ERROR (-5)
/**
 * Dokan mount failed.
 * Mount point is invalid.
 */
#define DOKAN_MOUNT_POINT_ERROR (-6)
/**
 * Dokan mount failed.
 * Requested an incompatible version. Leaves \c GetLastError() unchanged when
 * \ref DOKAN_OPTIONS.Version is rejected by the library; on a kernel driver
 * version mismatch, sets \c GetLastError() to \c ERROR_REVISION_MISMATCH (or
 * the Win32 error mapped from a non-zero driver failure status).
 */
#define DOKAN_VERSION_ERROR (-7)
/**
 * Dokan library is not initialized (call \ref DokanInit first, or avoid
 * unbalanced \ref DokanShutdown calls). Sets \c GetLastError() to
 * \c ERROR_NOT_READY.
 */
#define DOKAN_NOT_INITIALIZED_ERROR (-8)
/**
 * A caller-supplied parameter, \c StructSize, flag bit, volume geometry,
 * security descriptor, or reserved/trailing field is invalid. Sets
 * \c GetLastError() to \c ERROR_INVALID_PARAMETER (or
 * \c ERROR_INVALID_SECURITY_DESCR for an invalid non-empty
 * \ref DOKAN_OPTIONS.VolumeSecurityDescriptor).
 */
#define DOKAN_INVALID_PARAMETER_ERROR (-9)
/**
 * Failed to allocate or initialize an internal resource (such as memory, a
 * synchronization primitive, or the thread pool), or the initialization
 * reference count would overflow. Call \c GetLastError() for the Win32 error
 * code (for example \c ERROR_OUTOFMEMORY or \c ERROR_ARITHMETIC_OVERFLOW).
 */
#define DOKAN_RESOURCE_ERROR (-10)

/** @} */

/**
 * \defgroup Dokan Dokan
 */
/** @{ */

/**
 * \brief Initialize process-wide Dokan library resources (reference-counted).
 *
 * Must succeed at least once before calling \ref DokanMain or
 * \ref DokanCreateFileSystem; otherwise both fail with
 * \ref DOKAN_NOT_INITIALIZED_ERROR and \c GetLastError() set to
 * \c ERROR_NOT_READY (no SEH exception is raised).
 *
 * Calls to \ref DokanInit and \ref DokanShutdown are serialized internally and
 * maintain a process-wide reference count. Each successful \ref DokanInit must
 * be paired with one \ref DokanShutdown call. Passing \c NULL for \a Options
 * selects default options (debug logging disabled, built-in
 * \c OutputDebugString sink, no \ref DOKAN_LOG_CALLBACK). When the library is
 * already initialized, \c NULL increments the reference count, and a
 * non-\c NULL \a Options is still validated on every call (returning
 * \ref DOKAN_INVALID_PARAMETER_ERROR without changing the reference count on
 * failure) but is applied only on the \c 0 to \c 1 transition.
 *
 * On failure, all partially initialized resources are rolled back, the
 * reference count and process-default log sink are left unchanged, and
 * \c GetLastError() is set to the originating Win32 error code. Because
 * \ref DokanInit is serialized with \ref DokanShutdown, callers must not hold
 * any lock required by an active \ref DOKAN_INIT_OPTIONS.LogCallback.
 *
 * \param Options Optional pointer to a \ref DOKAN_INIT_OPTIONS structure, or
 *        \c NULL for defaults.
 * \return \ref DOKAN_SUCCESS on success, \ref DOKAN_INVALID_PARAMETER_ERROR
 *         (\c ERROR_INVALID_PARAMETER) if \a Options is invalid, or
 *         \ref DOKAN_RESOURCE_ERROR on resource-allocation failure or
 *         reference-count overflow.
 * \see DokanShutdown
 * \see DOKAN_INIT_OPTIONS
 * \see DOKAN_LOG_CALLBACK
 */
int DOKANAPI DokanInit(_In_opt_ const DOKAN_INIT_OPTIONS *Options);

/**
 * \brief Release one reference to the resources initialized by \ref DokanInit.
 *
 * Serialized with \ref DokanInit. Decrements the process-wide initialization
 * reference count; when it drops from \c 1 to \c 0, closes any still-registered
 * file system instances, destroys the shared thread pool and buffer pools, and
 * resets the process-default log sink to defaults after waiting for any
 * in-flight \ref DOKAN_LOG_CALLBACK calls to complete.
 *
 * Callers must ensure every \ref DokanMain and \ref DokanCreateFileSystem call
 * has returned and all \ref DOKAN_HANDLE instances have been closed via
 * \ref DokanCloseHandle before invoking the final \ref DokanShutdown. Because
 * all \ref DokanShutdown calls are serialized with \ref DokanInit and with the
 * final callback drain, callers must not hold any lock required by
 * \ref DOKAN_INIT_OPTIONS.LogCallback on any \ref DokanShutdown call.
 *
 * Calling \ref DokanShutdown when the reference count is \c 0 leaves the
 * reference count at \c 0, sets \c GetLastError() to \c ERROR_NOT_READY, and
 * returns \ref DOKAN_NOT_INITIALIZED_ERROR (no SEH exception is raised).
 *
 * \return \ref DOKAN_SUCCESS on success, or \ref DOKAN_NOT_INITIALIZED_ERROR
 *         (\c ERROR_NOT_READY) if the library is not currently initialized.
 * \see DokanInit
 */
int DOKANAPI DokanShutdown(VOID);

/**
 * \brief Mount a new Dokan Volume.
 *
 * This function blocks until the device is unmounted.
 * If the mount fails, it will directly return a \ref DokanMainResult error.
 * Both \a DokanOptions (including referenced strings and
 * \ref DOKAN_OPTIONS.VolumeSecurityDescriptor) and \a DokanOperations are
 * validated and deep-copied into a library-owned snapshot without mutating
 * caller memory.
 *
 * See \ref DokanCreateFileSystem to mount a Dokan Volume asynchronously.
 *
 * \param DokanOptions A \ref DOKAN_OPTIONS structure describing the mount.
 * \param DokanOperations A \ref DOKAN_OPERATIONS table of callbacks invoked for
 *        each request made by the kernel.
 * \return \ref DokanMainResult status.
 */
int DOKANAPI DokanMain(_In_ const DOKAN_OPTIONS *DokanOptions,
                       _In_ const DOKAN_OPERATIONS *DokanOperations);

/**
 * \brief Mount a new Dokan Volume.
 *
 * It is mandatory to have called \ref DokanInit previously to use this API;
 * otherwise it returns \ref DOKAN_NOT_INITIALIZED_ERROR with \c GetLastError()
 * set to \c ERROR_NOT_READY.
 *
 * This function returns directly on device mount or on failure.
 * See \ref DokanMainResult for possible errors. Both \a DokanOptions (including
 * \ref DOKAN_OPTIONS.MountPoint, \ref DOKAN_OPTIONS.UNCName, and
 * \ref DOKAN_OPTIONS.VolumeSecurityDescriptor) and \a DokanOperations are
 * validated and deep-copied into a library-owned snapshot without mutating
 * caller memory, so the caller may modify or free them once this function
 * returns (while keeping any \ref DOKAN_OPTIONS.GlobalContext target and
 * \ref DOKAN_OPTIONS.LogCallback / \ref DOKAN_OPTIONS.LogContext valid until
 * \ref DokanCloseHandle returns).
 *
 * On success, \c *DokanInstance is populated before
 * \ref DOKAN_OPERATIONS.Mounted is invoked so \ref DOKAN_OPERATIONS.Mounted may
 * query it (for example via \ref DokanGetActiveFeatures). Callers must not
 * execute \ref DokanCloseHandle on \c *DokanInstance from any thread (neither
 * synchronously inside \ref DOKAN_OPERATIONS.Mounted nor asynchronously on
 * another thread) until \ref DokanCreateFileSystem has returned and all other
 * outstanding external API calls using the handle have completed; queuing a
 * teardown request is permitted only if \ref DokanCloseHandle is deferred until
 * after this function returns.
 *
 * \ref DokanWaitForFileSystemClosed can be used to wait until the device is
 * unmounted.
 *
 * \param DokanOptions A \ref DOKAN_OPTIONS structure describing the mount.
 * \param DokanOperations A \ref DOKAN_OPERATIONS table of callbacks invoked for
 *        each request made by the kernel.
 * \param DokanInstance Receives the Dokan mount instance handle for related
 *        instance calls such as \ref DokanIsFileSystemRunning and
 *        \ref DokanGetActiveFeatures (populated before
 *        \ref DOKAN_OPERATIONS.Mounted runs; cleared to \c NULL on failure).
 * \return \ref DokanMainResult status.
 */
int DOKANAPI DokanCreateFileSystem(_In_ const DOKAN_OPTIONS *DokanOptions,
                                   _In_ const DOKAN_OPERATIONS *DokanOperations,
                                   _Out_ DOKAN_HANDLE *DokanInstance);

/**
 * \brief Retrieve the feature bitmask negotiated for a mounted file system.
 *
 * Safe to call once \c *DokanInstance has been populated by
 * \ref DokanCreateFileSystem (including from inside
 * \ref DOKAN_OPERATIONS.Mounted); every call must return before
 * \ref DokanCloseHandle is called.
 *
 * \param DokanInstance The Dokan mount handle created by
 *        \ref DokanCreateFileSystem.
 * \param ActiveFeatures Receives the negotiated \ref DOKAN_FEATURE bitmask
 *        (cleared to \c 0 on failure when non-\c NULL).
 * \return \c TRUE on success, or \c FALSE on failure with \c GetLastError() set
 *         to \c ERROR_INVALID_HANDLE if \a DokanInstance is \c NULL, or
 *         \c ERROR_INVALID_PARAMETER if \a ActiveFeatures is \c NULL.
 */
BOOL DOKANAPI DokanGetActiveFeatures(_In_ DOKAN_HANDLE DokanInstance,
                                     _Out_ PULONG64 ActiveFeatures);

/**
 * \brief Check if the FileSystem is still running or not.
 *
 * \param DokanInstance The dokan mount context created by \ref DokanCreateFileSystem .
 * \return Whether the FileSystem is still running or not.
 */
BOOL DOKANAPI DokanIsFileSystemRunning(_In_ DOKAN_HANDLE DokanInstance);

/**
 * \brief Wait until the FileSystem is unmount.
 *
 * \param DokanInstance The dokan mount context created by \ref
 * DokanCreateFileSystem .
 * \param dwMilliseconds The time-out interval, in milliseconds. See <a
 * href="https://docs.microsoft.com/en-us/windows/win32/api/synchapi/nf-synchapi-waitforsingleobject">WaitForSingleObject</a>.
 * \return See <a
 * href="https://docs.microsoft.com/en-us/windows/win32/api/synchapi/nf-synchapi-waitforsingleobject">WaitForSingleObject</a>
 * for a description of return values. Passing \c NULL for \a DokanInstance is
 * invalid and returns \c WAIT_FAILED with \c GetLastError() set to
 * \c ERROR_INVALID_HANDLE.
 */
DWORD DOKANAPI DokanWaitForFileSystemClosed(_In_ DOKAN_HANDLE DokanInstance,
                                            _In_ DWORD dwMilliseconds);

/**
 * \brief Register a one-shot callback for FileSystem unmount or wait timeout.
 *
 * \param DokanInstance The dokan mount context created by \ref
 * DokanCreateFileSystem .
 * \param WaitHandle Receives the wait registration handle. Even after
 *        \a Callback has fired, this handle must be closed exclusively by
 *        calling \ref DokanUnregisterWaitForFileSystemClosed to unregister the
 *        wait; do not pass it directly to \c UnregisterWait or
 *        \c UnregisterWaitEx.
 * \param Callback Callback function invoked at most once
 *        (\c WT_EXECUTEONLYONCE) from a worker thread when the file system is
 *        unmounted (second \c BOOLEAN parameter \c FALSE) or when
 *        \a dwMilliseconds elapses first (second \c BOOLEAN parameter
 *        \c TRUE). A finite timeout consumes the registration, so \a Callback
 *        will not fire again on a later unmount.
 * \param Context Optional context parameter to send to the callback function
 *        (may be \c NULL).
 * \param dwMilliseconds The time-out interval, in milliseconds. Pass
 *        \c INFINITE for unmount-only notification. See <a
 * href="https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-registerwaitforsingleobject">RegisterWaitForSingleObject</a>.
 * \return TRUE if successful, FALSE otherwise.
 */
BOOL DOKANAPI DokanRegisterWaitForFileSystemClosed(
    _In_ DOKAN_HANDLE DokanInstance, _Out_ PHANDLE WaitHandle,
    _In_ WAITORTIMERCALLBACKFUNC Callback, _In_opt_ PVOID Context,
    ULONG dwMilliseconds);

/**
 * \brief Unregister callback for FileSystem unmount.
 *
 * \param WaitHandle Handle returned as WaitHandle parameter in previous call to \ref DokanRegisterWaitForFileSystemClosed .
 * \param WaitForCallbacks Indicates whether to wait for callbacks to complete before returning. Normally set to TRUE unless called from same thread as callback function.
 * \return TRUE if successful, FALSE otherwise.
 */
BOOL DOKANAPI DokanUnregisterWaitForFileSystemClosed(_In_ HANDLE WaitHandle,
                                                     BOOL WaitForCallbacks);

/**
 * \brief Unmount the Dokan instance.
 *
 * Unmount and wait until all resources of the \c DokanInstance are released.
 * Must not be called on any thread until \ref DokanCreateFileSystem has
 * returned (including \ref DOKAN_OPERATIONS.Mounted, which may only queue a
 * deferred teardown request) and all other outstanding external API calls
 * taking \a DokanInstance (such as \ref DokanGetActiveFeatures,
 * \ref DokanIsFileSystemRunning, \ref DokanWaitForFileSystemClosed, or
 * \ref DokanNotifyCreate) have returned.
 *
 * \param DokanInstance The dokan mount context created by \ref
 * DokanCreateFileSystem .
 */
VOID DOKANAPI DokanCloseHandle(_In_ DOKAN_HANDLE DokanInstance);

/**
 * \brief Unmount a Dokan device from a driver letter.
 *
 * \param DriveLetter Dokan driver letter to unmount.
 * \return \c TRUE if device was unmounted or \c FALSE in case of failure or device not found.
 */
BOOL DOKANAPI DokanUnmount(WCHAR DriveLetter);

/**
 * \brief Unmount a Dokan device from a mount point
 *
 * \param MountPoint Mount point to unmount (\c "Z", \c "Z:", \c "Z:\\", or a
 *        directory path such as \c "Z:\\MyMountPoint" up to 32754 wide
 *        characters excluding the trailing NUL). Trailing backslashes on
 *        directory paths are stripped before lookup (allowing one extra
 *        trailing backslash, up to 32755 wide characters total).
 * \return \c TRUE if device was unmounted or \c FALSE in case of failure or
 *         device not found (with \c GetLastError() set, including
 *         \c ERROR_INVALID_PARAMETER for \c NULL, empty, or malformed short
 *         non-drive-letter paths, and \c ERROR_FILENAME_EXCED_RANGE when the
 *         length limit is exceeded).
 */
BOOL DOKANAPI DokanRemoveMountPoint(LPCWSTR MountPoint);

/**
 * \brief Checks whether Name matches Expression per [MS-FSA 2.1.4.4]
 *
 * Matches \a Name against \a Expression using Windows MS-DOS/NTFS wildcard
 * semantics (similar to \c FsRtlIsNameInExpression):\n
 * \c * (asterisk) Matches zero or more characters (including \c .).\n
 * <tt>?</tt> (question mark) Matches any single character (including \c .).\n
 * \c DOS_STAR (\c < less than) Matches zero or more characters without consuming
 *        the final \c . in \a Name.\n
 * \c DOS_QM (\c > greater than) Matches any single non-\c . character, or zero
 *        characters when positioned at \c . or end of \a Name.\n
 * \c DOS_DOT (\c " quotation mark) Matches a literal \c ., or zero characters at
 *        end of \a Name.\n
 * When \a IgnoreCase is \c TRUE, characters are case-folded using the OS Unicode
 * case-folding table (\c RtlUpcaseUnicodeChar).
 *
 * \param Expression Expression that can contain any of the above wildcards.
 * \param Name Name to check.
 * \param IgnoreCase \c TRUE for case-insensitive matching, \c FALSE for exact
 *        case matching.
 * \return \c TRUE if \a Name matches \a Expression, \c FALSE otherwise.
 */
BOOL DOKANAPI DokanIsNameInExpression(_In_opt_ LPCWSTR Expression,
                                      _In_opt_ LPCWSTR Name,
                                      _In_ BOOL IgnoreCase);

/**
 * \brief Get the packed version of the loaded Dokan library.
 *
 * Returns a \c ULONG encoded with \ref DOKAN_MAKE_VERSION (for example,
 * \c 0x00030000u for version 3.0.0). Extract components with
 * \ref DOKAN_VERSION_MAJOR, \ref DOKAN_VERSION_MINOR, and
 * \ref DOKAN_VERSION_PATCH.
 *
 * \return The packed Dokan library version.
 */
ULONG DOKANAPI DokanVersion(void);

/**
 * \brief Get the wire-ABI epoch of the loaded Dokan driver.
 *
 * Returns an opaque unsigned \c ULONG wire-ABI epoch (for example,
 * \c 0x00000300 for the \c 3.x series), not a decimal version number without
 * dots. Compare it strictly for unsigned equality (\c == or \c !=), never as a
 * signed value or with ordering comparisons (\c < or \c >).
 *
 * \return The Dokan driver wire-ABI epoch, or \c 0 on failure.
 */
ULONG DOKANAPI DokanDriverVersion(void);

/**
 * \brief Reset the timeout of the current pending I/O operation in the driver.
 *
 * Replaces the pending request's deadline with a new interval of \a Timeout
 * milliseconds measured from the time of the call (rather than adding to the
 * remaining time). \a Timeout is capped at \ref DOKAN_IRP_TIMEOUT_MAX_MS with
 * no \ref DOKAN_IRP_TIMEOUT_MIN_MS floor, so passing a value smaller than the
 * remaining time can shorten the deadline.
 *
 * Requires a driver built with \c DOKAN_ENABLE_OPTIONAL_FSCTLS enabled (the
 * default); custom driver builds with \c DOKAN_ENABLE_OPTIONAL_FSCTLS=0 reject
 * the request and this function returns \c FALSE.
 *
 * \param Timeout New timeout interval, in milliseconds, measured from the time
 *        of the call (capped at \ref DOKAN_IRP_TIMEOUT_MAX_MS).
 * \param DokanFileInfo \ref DOKAN_FILE_INFO of the pending operation to reset.
 * \return \c TRUE if the operation succeeded, \c FALSE otherwise.
 */
BOOL DOKANAPI DokanResetTimeout(ULONG Timeout,
                                const DOKAN_FILE_INFO *DokanFileInfo);

/**
 * \brief Open a duplicated impersonation token for the \c ZwCreateFile caller.
 *
 * This function must be called inside the \ref DOKAN_OPERATIONS.ZwCreateFile
 * callback while the create request is still pending. It returns a
 * non-inheritable handle to a fresh, effective-only (\c EffectiveOnly =
 * \c TRUE) \c TokenImpersonation duplicate captured at the time of the call.
 * Disabled privileges are stripped, and later in-place changes to the opener's
 * live token are not reflected. The driver never returns the opener's live
 * token or a \c TokenPrimary handle.
 *
 * Both the filesystem host process's primary token and, when impersonating, the
 * calling host thread's effective token must satisfy the policy for the
 * impersonation tier:
 * - **Impersonation tier** (\c SecurityImpersonation): Returned when each host
 *   token is either the same token object as the opener's, holds enabled
 *   \c SeImpersonatePrivilege, or passes a strict same-user check against the
 *   effective-only snapshot (matching user SID, logon session authentication
 *   ID, and session ID; host integrity level at least the opener's; no relaxed
 *   mandatory policy; no newly gained administrator, elevated, UIAccess, or
 *   sandbox-inert status; opener is not an AppContainer and has no
 *   \c TokenProcessTrustLevel SID; every privilege present in the
 *   effective-only opener snapshot and every non-integrity, non-deny-only
 *   opener group enabled in the host token, with matching \c SE_GROUP_OWNER;
 *   and host deny-only and mandatory groups preserved, with mandatory groups
 *   remaining mandatory-and-enabled or deny-only). Grants \c TOKEN_QUERY,
 *   \c TOKEN_QUERY_SOURCE, \c TOKEN_IMPERSONATE, \c TOKEN_DUPLICATE, and
 *   \c READ_CONTROL.
 * - **Identification tier** (\c SecurityIdentification): Returned for all other
 *   authorized hosts (such as an unprivileged host handling an open from
 *   another user, another logon or terminal session, or a higher-integrity or
 *   more-privileged opener). Grants \c TOKEN_QUERY and \c TOKEN_QUERY_SOURCE
 *   only. Pass this handle directly to \c GetTokenInformation, \c AccessCheck,
 *   \c PrivilegeCheck, \c CheckTokenMembership,
 *   \c CreatePrivateObjectSecurityEx, or \c SetPrivateObjectSecurityEx without
 *   calling \c DuplicateTokenEx.
 *
 * Token mutation, primary-assignment, and descriptor-write rights
 * (\c TOKEN_ADJUST_*, \c TOKEN_ASSIGN_PRIMARY, \c WRITE_DAC, \c WRITE_OWNER,
 * \c DELETE, \c ACCESS_SYSTEM_SECURITY, and \c SYNCHRONIZE) are withheld. Each
 * duplicate carries a security descriptor owned by \c SYSTEM with an explicit
 * DACL (empty on the identification tier; capped to the granted rights on the
 * impersonation tier) to block widening via \c DuplicateHandle or
 * \c OpenThreadToken.
 *
 * Openers impersonating at \c SecurityDelegation are capped to
 * \c SecurityImpersonation, and openers impersonating below
 * \c SecurityImpersonation fail with \c ERROR_BAD_IMPERSONATION_LEVEL. Like
 * NTFS, the driver does not restrict on the create request's
 * \c SECURITY_QUALITY_OF_SERVICE (\c SECURITY_SQOS_PRESENT), because
 * \c FILE_FLAG_OPEN_NO_RECALL and \c FILE_ATTRIBUTE_UNPINNED share bit
 * \c 0x00100000 with \c SECURITY_SQOS_PRESENT (with \c SECURITY_ANONYMOUS equal
 * to \c 0) in \c CreateFileW. Sandboxed hosts (restricted, write-restricted,
 * AppContainer, or below-Medium integrity on either the primary or effective
 * token), hosts impersonating below \c SecurityImpersonation, and requests
 * dispatched outside the originating user-mode process fail with
 * \c ERROR_ACCESS_DENIED.
 *
 * **Trust model and kernel-mode handle creation:** The driver duplicates the
 * opener token using kernel handles and inserts the returned handle into the
 * verified requesting host process using \c KernelMode access because user-mode
 * hosts lack \c TOKEN_QUERY on other users' live tokens and the identification
 * tier's empty DACL blocks new opens. Hosts holding enabled
 * \c SeImpersonatePrivilege (including elevated Administrators and privileged
 * services) can receive \c SecurityImpersonation tokens for any principal that
 * opens the volume, including `NT AUTHORITY\SYSTEM`. On Windows, elevation from
 * Administrator (or a holder of \c SeImpersonatePrivilege) to \c SYSTEM is
 * not a security boundary. Custom builds that do not need token export can
 * compile out \c FSCTL_GET_ACCESS_TOKEN with
 * \c DOKAN_ENABLE_OPTIONAL_FSCTLS=0; note that the Dokan library also invokes
 * this FSCTL internally on qualifying write opens when
 * \ref DOKAN_OPERATIONS.SetValidDataLength is registered, so disabling it
 * causes \c FileValidDataLengthInformation to fail with
 * \c STATUS_PRIVILEGE_NOT_HELD before calling that callback.
 *
 * **Handle lifetime and errors:** The returned handle remains valid after
 * \ref DOKAN_OPERATIONS.ZwCreateFile returns until the caller closes it with
 * <a
 * href="https://learn.microsoft.com/en-us/windows/win32/api/handleapi/nf-handleapi-closehandle">CloseHandle</a>.
 * On failure, this function returns \c INVALID_HANDLE_VALUE and sets
 * \c GetLastError(). Filesystems that enforce access control or impersonation
 * must fail closed when \c INVALID_HANDLE_VALUE is returned.
 *
 * \param DokanFileInfo \ref DOKAN_FILE_INFO of the active
 *        \ref DOKAN_OPERATIONS.ZwCreateFile operation.
 * \return A handle to the duplicated \c TokenImpersonation snapshot for the
 *         requesting caller, or \c INVALID_HANDLE_VALUE on failure.
 */
HANDLE DOKANAPI DokanOpenRequestorToken(const DOKAN_FILE_INFO *DokanFileInfo);

/**
 * \brief Get active Dokan mount points.
 *
 * Returns a single dynamically allocated arena containing \c *nbRead
 * 8-byte-aligned \ref DOKAN_MOUNT_POINT_INFO entries and their NUL-terminated
 * strings, which must be released by calling \ref DokanReleaseMountPointList.
 * Array indexing (\c list[i]) is forbidden; walk the entries with
 * \ref DOKAN_NEXT_MOUNT_POINT_INFO bounded by \c *nbRead.
 *
 * When no matching mount points exist, this function returns a valid
 * non-\c NULL sentinel allocation with \c *nbRead set to \c 0. Do not
 * dereference entry fields when \c *nbRead is \c 0; still release the sentinel
 * with \ref DokanReleaseMountPointList.
 *
 * On failure, this function returns \c NULL with \c GetLastError() set (for
 * example, \c ERROR_INVALID_PARAMETER when \a nbRead is \c NULL,
 * \c ERROR_OUTOFMEMORY on allocation failure or size overflow,
 * \c ERROR_INVALID_DATA on a malformed driver response, or
 * \c ERROR_ACCESS_DENIED when unauthorized) and sets \c *nbRead to \c 0 when
 * \a nbRead is non-\c NULL.
 *
 * Sandboxed (restricted, AppContainer, or below-Medium integrity) and
 * sub-SecurityImpersonation callers are rejected with \c ERROR_ACCESS_DENIED
 * (\c NULL return). Non-privileged unsandboxed callers see global mounts and
 * mounts in their own session; elevated administrators or callers holding
 * \c SeLoadDriverPrivilege see mounts across all sessions.
 *
 * \note The return type uses \ref PCDOKAN_MOUNT_POINT_INFO (an exact alias for
 *       `const DOKAN_MOUNT_POINT_INFO *`) so \c DOKANAPI's
 *       `__declspec(dllimport)` remains in the declaration specifiers rather
 *       than after a `*` declarator.
 *
 * \param uncOnly Get only instances that have a non-empty UNC name.
 * \param nbRead Receives the number of mount point entries returned (must be
 *        non-\c NULL).
 * \return Pointer to the first \ref DOKAN_MOUNT_POINT_INFO entry in the
 *         allocated arena (or a non-\c NULL sentinel with \c *nbRead == 0 when
 *         empty), or \c NULL on error with \c GetLastError() set.
 */
PCDOKAN_MOUNT_POINT_INFO DOKANAPI DokanGetMountPointList(_In_ BOOL uncOnly,
                                                         _Out_ PULONG nbRead);

/**
 * \brief Release mount point list resources from \ref DokanGetMountPointList.
 *
 * Releases the single-allocation \ref DOKAN_MOUNT_POINT_INFO arena returned by
 * \ref DokanGetMountPointList (including the empty-list sentinel when
 * \c *nbRead == 0). All entry pointers and their \c MountPoint, \c UNCName, and
 * \c DeviceName strings become invalid once this function is called. Passing
 * \c NULL is a safe no-op.
 *
 * \param list Allocated \ref DOKAN_MOUNT_POINT_INFO arena returned by
 *        \ref DokanGetMountPointList, or \c NULL.
 */
VOID DOKANAPI
DokanReleaseMountPointList(_In_opt_ const DOKAN_MOUNT_POINT_INFO *list);

/**
 * \brief Convert \ref DOKAN_OPERATIONS.ZwCreateFile parameters to <a
 * href="https://msdn.microsoft.com/en-us/library/windows/desktop/aa363858(v=vs.85).aspx">CreateFile</a>
 * parameters.
 *
 * Dokan Kernel forward the DesiredAccess directly from the IRP_MJ_CREATE.
 * This DesiredAccess has been converted from generic rights (user CreateFile
 * request) to standard rights and will be converted back here.
 * https://msdn.microsoft.com/windows/hardware/drivers/ifs/access-mask
 *
 * \c FILE_OPEN_NO_RECALL in \a CreateOptions maps to
 * \c FILE_FLAG_OPEN_NO_RECALL in \a outFileAttributesAndFlags (note that
 * \c FILE_FLAG_OPEN_NO_RECALL shares bit \c 0x00100000 with
 * \c SECURITY_SQOS_PRESENT and \c FILE_ATTRIBUTE_UNPINNED in \c CreateFileW).
 *
 * \note Mapping \c FILE_SUPERSEDE is lossy: because Win32 \c CreateFile has no
 * supersede disposition, both \c FILE_SUPERSEDE and \c FILE_OVERWRITE_IF map to
 * \c CREATE_ALWAYS. Unlike \c FILE_OVERWRITE_IF, NT \c FILE_SUPERSEDE requires
 * \c DELETE access (rather than \c FILE_WRITE_DATA) to replace an existing
 * file, replaces rather than merges existing file attributes, and reports
 * \c FILE_SUPERSEDED (rather than \c FILE_OVERWRITTEN). Callers that need exact
 * \c FILE_SUPERSEDE semantics must inspect \a CreateDisposition directly (for
 * example, forwarding to \c NtCreateFile).
 *
 * \param DesiredAccess \ref DOKAN_CREATE_PARAMS.DesiredAccess from \ref
 * DOKAN_OPERATIONS.ZwCreateFile.
 * \param FileAttributes \ref DOKAN_CREATE_PARAMS.FileAttributes from \ref
 * DOKAN_OPERATIONS.ZwCreateFile.
 * \param CreateOptions \ref DOKAN_CREATE_PARAMS.CreateOptions from \ref
 * DOKAN_OPERATIONS.ZwCreateFile.
 * \param CreateDisposition \ref DOKAN_CREATE_PARAMS.CreateDisposition from \ref
 * DOKAN_OPERATIONS.ZwCreateFile.
 * \param outDesiredAccess New <a
 * href="https://msdn.microsoft.com/en-us/library/windows/desktop/aa363858(v=vs.85).aspx">CreateFile</a>
 * dwDesiredAccess.
 * \param outFileAttributesAndFlags New <a
 * href="https://msdn.microsoft.com/en-us/library/windows/desktop/aa363858(v=vs.85).aspx">CreateFile</a>
 * dwFlagsAndAttributes.
 * \param outCreationDisposition New <a
 * href="https://msdn.microsoft.com/en-us/library/windows/desktop/aa363858(v=vs.85).aspx">CreateFile</a>
 * dwCreationDisposition.
 * \see <a
 * href="https://msdn.microsoft.com/en-us/library/windows/desktop/aa363858(v=vs.85).aspx">CreateFile
 * function (MSDN)</a>
 */
VOID DOKANAPI DokanMapKernelToUserCreateFileFlags(
    ACCESS_MASK DesiredAccess, ULONG FileAttributes, ULONG CreateOptions,
    ULONG CreateDisposition, ACCESS_MASK *outDesiredAccess,
    DWORD *outFileAttributesAndFlags, DWORD *outCreationDisposition);

/**
 * \defgroup DokanNotify Dokan Notify
 * \brief Dokan User FS file-change notification
 *
 * The application implementing the user file system can notify
 * the Dokan kernel driver of external file- and directory-changes.
 *
 * For example, the mirror application can notify the driver about
 * changes made in the mirrored directory so that those changes will
 * be automatically reflected in the implemented mirror file system.
 *
 * The FilePath passed to the respective DokanNotify* functions must be an
 * absolute path targeting the mounted volume. Supported path forms are
 * drive-letter paths (e.g. `M:\ChangedFile.txt`), NTFS directory mount point
 * paths (e.g. `C:\Dokan\ChangedFile.txt`), UNC paths (e.g.
 * `\\server\share\ChangedFile.txt`), and Win32 extended-length paths
 * (`\\?\...` and `\\?\UNC\...`). Mount prefix matching is case-insensitive
 * using Windows ordinal comparison, and redundant trailing backslashes are
 * normalized.
 *
 * These functions SHOULD NOT be called from within the implemented
 * file system and thus be independent of any Dokan file system operation.
 * @{
 */

/**
 * \brief Notify dokan that a file or a directory has been created.
 *
 * \param DokanInstance The dokan mount context created by \ref DokanCreateFileSystem .
 * \param FilePath Absolute path to the file or directory, including the mount-point of the file system.
 * \param IsDirectory Indicates if the path is a directory.
 * \return \c TRUE if notification succeeded.
 */
BOOL DOKANAPI DokanNotifyCreate(_In_ DOKAN_HANDLE DokanInstance,
                                _In_ LPCWSTR FilePath, _In_ BOOL IsDirectory);

/**
 * \brief Notify dokan that a file or a directory has been deleted.
 *
 * \param DokanInstance The dokan mount context created by \ref DokanCreateFileSystem .
 * \param FilePath Absolute path to the file or directory, including the mount-point of the file system.
 * \param IsDirectory Indicates if the path was a directory.
 * \return \c TRUE if notification succeeded.
 */
BOOL DOKANAPI DokanNotifyDelete(_In_ DOKAN_HANDLE DokanInstance,
                                _In_ LPCWSTR FilePath, _In_ BOOL IsDirectory);

/**
 * \brief Notify dokan that file or directory attributes have changed.
 *
 * \param DokanInstance The dokan mount context created by \ref DokanCreateFileSystem .
 * \param FilePath Absolute path to the file or directory, including the mount-point of the file system.
 * \return \c TRUE if notification succeeded.
 */
BOOL DOKANAPI DokanNotifyUpdate(_In_ DOKAN_HANDLE DokanInstance,
                                _In_ LPCWSTR FilePath);

/**
 * \brief Notify dokan that file or directory extended attributes have changed.
 *
 * Emits \c FILE_ACTION_MODIFIED with completion filter
 * \c FILE_NOTIFY_CHANGE_EA (\c 0x00000080).
 *
 * \param DokanInstance The dokan mount context created by \ref
 * DokanCreateFileSystem .
 * \param FilePath Absolute path to the file or directory, including the
 * mount-point of the file system.
 * \return \c TRUE if notification succeeded.
 */
BOOL DOKANAPI DokanNotifyXAttrUpdate(_In_ DOKAN_HANDLE DokanInstance,
                                     _In_ LPCWSTR FilePath);

/**
 * \brief Notify dokan that a file or a directory has been renamed. This method
 *  supports in-place rename for file/directory within the same parent.
 *
 * \param DokanInstance The dokan mount context created by \ref DokanCreateFileSystem .
 * \param OldPath Old, absolute path to the file or directory, including the mount-point of the file system.
 * \param NewPath New, absolute path to the file or directory, including the mount-point of the file system.
 * \param IsDirectory Indicates if the path is a directory.
 * \param IsInSameDirectory Indicates if the file or directory have the same parent directory.
 * \return \c TRUE if notification succeeded.
 */
BOOL DOKANAPI DokanNotifyRename(_In_ DOKAN_HANDLE DokanInstance,
                                _In_ LPCWSTR OldPath, _In_ LPCWSTR NewPath,
                                _In_ BOOL IsDirectory,
                                _In_ BOOL IsInSameDirectory);

/**@}*/

/**
 * \brief Convert a Win32 error code to an \c NTSTATUS value.
 *
 * Known error codes (including \c ERROR_SUCCESS / \c NO_ERROR, mapped to
 * \c STATUS_SUCCESS) use a fixed lookup table (see
 * https://support.microsoft.com/en-us/kb/113996). Unmapped values in
 * \c 1..0xFFFF are encoded with \c NTSTATUS_FROM_WIN32 (facility
 * \c FACILITY_NTWIN32, error severity, so \c RtlNtStatusToDosError recovers the
 * original code); unmapped values greater than \c 0xFFFF return
 * \c STATUS_UNSUCCESSFUL.
 *
 * \param Error Win32 error code to convert.
 * \return \c NTSTATUS associated with \a Error.
 */
NTSTATUS DOKANAPI DokanNtStatusFromWin32(DWORD Error);

/** @} */

#ifdef __cplusplus
}
#endif

#endif // DOKAN_H_
