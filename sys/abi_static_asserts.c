/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2026 Dokan Project Contributors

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

// Layer 2 compile-time ABI invariants for sys/public.h.
// Compiled in both kernel-mode (sys/sys.vcxproj: x64, ARM64) and user-mode
// (dokan/dokan.vcxproj: Win32, x64, ARM64) targets under C11 (stdc11).

#ifdef _KERNEL_MODE
#include <ntifs.h>
#else
#include <windows.h>
#include <winioctl.h>
#ifndef _WINTERNL_
typedef LONG NTSTATUS;
#endif
#endif

#include <stddef.h>

#include "public.h"

#define DOKAN_STATIC_ASSERT(expr, msg) _Static_assert((expr), msg)
#define DOKAN_CTL_FUNCTION(code) (((ULONG)(code) >> 2) & 0xFFFu)

// Wire struct sizes and key field offsets across Win32, x64, and ARM64.
// EVENT_INFORMATION.Operation.AccessToken.Handle is pointer-sized HANDLE, but
// the surrounding union stays 8 bytes on Win32 because LARGE_INTEGER forces
// 8-byte size and alignment.
DOKAN_STATIC_ASSERT(sizeof(EVENT_INFORMATION) == 48,
                    "EVENT_INFORMATION size changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Operation) == 16,
                    "EVENT_INFORMATION.Operation offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Context) == 24,
                    "EVENT_INFORMATION.Context offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, BufferLength) == 32,
                    "EVENT_INFORMATION.BufferLength offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, PullEventTimeoutMs) == 36,
                    "EVENT_INFORMATION.PullEventTimeoutMs offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Buffer) == 40,
                    "EVENT_INFORMATION.Buffer offset changed");

DOKAN_STATIC_ASSERT(sizeof(EVENT_CONTEXT) == 176, "EVENT_CONTEXT size changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_CONTEXT, Context) == 32,
                    "EVENT_CONTEXT.Context offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_CONTEXT, Operation) == 40,
                    "EVENT_CONTEXT.Operation offset changed");

// Per-operation EVENT_CONTEXT payload structs and intermediate wire types.
DOKAN_STATIC_ASSERT(sizeof(DOKAN_UNICODE_STRING_INTERMEDIATE) == 6,
                    "DOKAN_UNICODE_STRING_INTERMEDIATE size changed");
DOKAN_STATIC_ASSERT(sizeof(DOKAN_NOTIFY_PATH_INTERMEDIATE) == 12,
                    "DOKAN_NOTIFY_PATH_INTERMEDIATE size changed");
DOKAN_STATIC_ASSERT(sizeof(DOKAN_IO_SECURITY_CONTEXT_INTERMEDIATE) == 36,
                    "DOKAN_IO_SECURITY_CONTEXT_INTERMEDIATE size changed");
DOKAN_STATIC_ASSERT(sizeof(DOKAN_LOG_MESSAGE) == 8,
                    "DOKAN_LOG_MESSAGE size changed");

DOKAN_STATIC_ASSERT(sizeof(CREATE_CONTEXT) == 56,
                    "CREATE_CONTEXT size changed");
DOKAN_STATIC_ASSERT(offsetof(CREATE_CONTEXT, FileNameOffset) == 52,
                    "CREATE_CONTEXT.FileNameOffset offset changed");
DOKAN_STATIC_ASSERT(sizeof(CLEANUP_CONTEXT) == 4,
                    "CLEANUP_CONTEXT size changed");
DOKAN_STATIC_ASSERT(sizeof(CLOSE_CONTEXT) == 4, "CLOSE_CONTEXT size changed");
DOKAN_STATIC_ASSERT(sizeof(DIRECTORY_CONTEXT) == 24,
                    "DIRECTORY_CONTEXT size changed");
DOKAN_STATIC_ASSERT(offsetof(DIRECTORY_CONTEXT, SearchPatternBase) == 20,
                    "DIRECTORY_CONTEXT.SearchPatternBase offset changed");
DOKAN_STATIC_ASSERT(sizeof(READ_CONTEXT) == 16, "READ_CONTEXT size changed");
DOKAN_STATIC_ASSERT(sizeof(WRITE_CONTEXT) == 24, "WRITE_CONTEXT size changed");
DOKAN_STATIC_ASSERT(sizeof(FILEINFO_CONTEXT) == 8,
                    "FILEINFO_CONTEXT size changed");
DOKAN_STATIC_ASSERT(sizeof(SETFILE_CONTEXT) == 12,
                    "SETFILE_CONTEXT size changed");
DOKAN_STATIC_ASSERT(sizeof(VOLUME_CONTEXT) == 8, "VOLUME_CONTEXT size changed");
DOKAN_STATIC_ASSERT(sizeof(LOCK_CONTEXT) == 24, "LOCK_CONTEXT size changed");
DOKAN_STATIC_ASSERT(sizeof(FLUSH_CONTEXT) == 4, "FLUSH_CONTEXT size changed");
DOKAN_STATIC_ASSERT(sizeof(UNMOUNT_CONTEXT) == 132,
                    "UNMOUNT_CONTEXT size changed");
DOKAN_STATIC_ASSERT(sizeof(SECURITY_CONTEXT) == 8,
                    "SECURITY_CONTEXT size changed");
DOKAN_STATIC_ASSERT(sizeof(SET_SECURITY_CONTEXT) == 12,
                    "SET_SECURITY_CONTEXT size changed");

DOKAN_STATIC_ASSERT(sizeof(EVENT_START) == 17056, "EVENT_START size changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_START, MountPoint) == 12,
                    "EVENT_START.MountPoint offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_START, UNCName) == 532,
                    "EVENT_START.UNCName offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_START, VolumeSecurityDescriptor) == 672,
                    "EVENT_START.VolumeSecurityDescriptor offset changed");

DOKAN_STATIC_ASSERT(sizeof(EVENT_DRIVER_INFO) == 152,
                    "EVENT_DRIVER_INFO size changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_DRIVER_INFO, DeviceName) == 20,
                    "EVENT_DRIVER_INFO.DeviceName offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_DRIVER_INFO, ActualDriveLetter) == 148,
                    "EVENT_DRIVER_INFO.ActualDriveLetter offset changed");

DOKAN_STATIC_ASSERT(sizeof(VOLUME_METRICS) == 64,
                    "VOLUME_METRICS size changed");
DOKAN_STATIC_ASSERT(offsetof(VOLUME_METRICS, LargeIRPRegistrationCanceled) ==
                        48,
                    "VOLUME_METRICS.LargeIRPRegistrationCanceled offset drift");
DOKAN_STATIC_ASSERT(offsetof(VOLUME_METRICS, FsctlVolumeLabelCount) == 56,
                    "VOLUME_METRICS.FsctlVolumeLabelCount offset drift");

DOKAN_STATIC_ASSERT(sizeof(EVENT_MOUNT_POINT_INFO) == 788,
                    "EVENT_MOUNT_POINT_INFO size changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_MOUNT_POINT_INFO, SessionId) == 780,
                    "EVENT_MOUNT_POINT_INFO.SessionId offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_MOUNT_POINT_INFO, MountOptions) == 784,
                    "EVENT_MOUNT_POINT_INFO.MountOptions offset changed");

// FSCTL function-code pinning.
DOKAN_STATIC_ASSERT(DOKAN_CTL_FUNCTION(FSCTL_GET_VERSION) == 0x800u,
                    "FSCTL_GET_VERSION code drift");
DOKAN_STATIC_ASSERT(DOKAN_CTL_FUNCTION(FSCTL_SET_DEBUG_MODE) == 0x801u,
                    "FSCTL_SET_DEBUG_MODE code drift");
DOKAN_STATIC_ASSERT(DOKAN_CTL_FUNCTION(FSCTL_EVENT_RELEASE) == 0x804u,
                    "FSCTL_EVENT_RELEASE code drift");
DOKAN_STATIC_ASSERT(DOKAN_CTL_FUNCTION(FSCTL_EVENT_START) == 0x805u,
                    "FSCTL_EVENT_START code drift");
DOKAN_STATIC_ASSERT(DOKAN_CTL_FUNCTION(FSCTL_EVENT_WRITE) == 0x806u,
                    "FSCTL_EVENT_WRITE code drift");
DOKAN_STATIC_ASSERT(DOKAN_CTL_FUNCTION(FSCTL_RESET_TIMEOUT) == 0x80Bu,
                    "FSCTL_RESET_TIMEOUT code drift");
DOKAN_STATIC_ASSERT(DOKAN_CTL_FUNCTION(FSCTL_GET_ACCESS_TOKEN) == 0x80Cu,
                    "FSCTL_GET_ACCESS_TOKEN code drift");
DOKAN_STATIC_ASSERT(DOKAN_CTL_FUNCTION(FSCTL_EVENT_MOUNTPOINT_LIST) == 0x80Du,
                    "FSCTL_EVENT_MOUNTPOINT_LIST code drift");
DOKAN_STATIC_ASSERT(DOKAN_CTL_FUNCTION(FSCTL_MOUNTPOINT_CLEANUP) == 0x80Eu,
                    "FSCTL_MOUNTPOINT_CLEANUP code drift");
DOKAN_STATIC_ASSERT(DOKAN_CTL_FUNCTION(FSCTL_ACTIVATE_KEEPALIVE) == 0x80Fu,
                    "FSCTL_ACTIVATE_KEEPALIVE code drift");
DOKAN_STATIC_ASSERT(DOKAN_CTL_FUNCTION(FSCTL_VOLUME_LABEL) == 0x810u,
                    "FSCTL_VOLUME_LABEL code drift");
DOKAN_STATIC_ASSERT(FSCTL_VOLUME_LABEL == 0x00092040u,
                    "FSCTL_VOLUME_LABEL wire value drift");
DOKAN_STATIC_ASSERT(DOKAN_CTL_FUNCTION(FSCTL_GET_VOLUME_METRICS) == 0x811u,
                    "FSCTL_GET_VOLUME_METRICS code drift");
DOKAN_STATIC_ASSERT(DOKAN_CTL_FUNCTION(FSCTL_EVENT_PROCESS_N_PULL) == 0x812u,
                    "FSCTL_EVENT_PROCESS_N_PULL code drift");
DOKAN_STATIC_ASSERT(DOKAN_CTL_FUNCTION(FSCTL_NOTIFY_PATH) == 0x813u,
                    "FSCTL_NOTIFY_PATH code drift");
DOKAN_STATIC_ASSERT(FSCTL_NOTIFY_PATH == 0x0009204Cu,
                    "FSCTL_NOTIFY_PATH wire value drift");

// Strictly ascending custom FSCTL function codes ensure uniqueness and stay
// below 0x900.
DOKAN_STATIC_ASSERT(
    DOKAN_CTL_FUNCTION(FSCTL_GET_VERSION) <
            DOKAN_CTL_FUNCTION(FSCTL_SET_DEBUG_MODE) &&
        DOKAN_CTL_FUNCTION(FSCTL_SET_DEBUG_MODE) <
            DOKAN_CTL_FUNCTION(FSCTL_EVENT_RELEASE) &&
        DOKAN_CTL_FUNCTION(FSCTL_EVENT_RELEASE) <
            DOKAN_CTL_FUNCTION(FSCTL_EVENT_START) &&
        DOKAN_CTL_FUNCTION(FSCTL_EVENT_START) <
            DOKAN_CTL_FUNCTION(FSCTL_EVENT_WRITE) &&
        DOKAN_CTL_FUNCTION(FSCTL_EVENT_WRITE) <
            DOKAN_CTL_FUNCTION(FSCTL_RESET_TIMEOUT) &&
        DOKAN_CTL_FUNCTION(FSCTL_RESET_TIMEOUT) <
            DOKAN_CTL_FUNCTION(FSCTL_GET_ACCESS_TOKEN) &&
        DOKAN_CTL_FUNCTION(FSCTL_GET_ACCESS_TOKEN) <
            DOKAN_CTL_FUNCTION(FSCTL_EVENT_MOUNTPOINT_LIST) &&
        DOKAN_CTL_FUNCTION(FSCTL_EVENT_MOUNTPOINT_LIST) <
            DOKAN_CTL_FUNCTION(FSCTL_MOUNTPOINT_CLEANUP) &&
        DOKAN_CTL_FUNCTION(FSCTL_MOUNTPOINT_CLEANUP) <
            DOKAN_CTL_FUNCTION(FSCTL_ACTIVATE_KEEPALIVE) &&
        DOKAN_CTL_FUNCTION(FSCTL_ACTIVATE_KEEPALIVE) <
            DOKAN_CTL_FUNCTION(FSCTL_VOLUME_LABEL) &&
        DOKAN_CTL_FUNCTION(FSCTL_VOLUME_LABEL) <
            DOKAN_CTL_FUNCTION(FSCTL_GET_VOLUME_METRICS) &&
        DOKAN_CTL_FUNCTION(FSCTL_GET_VOLUME_METRICS) <
            DOKAN_CTL_FUNCTION(FSCTL_EVENT_PROCESS_N_PULL) &&
        DOKAN_CTL_FUNCTION(FSCTL_EVENT_PROCESS_N_PULL) <
            DOKAN_CTL_FUNCTION(FSCTL_NOTIFY_PATH) &&
        DOKAN_CTL_FUNCTION(FSCTL_NOTIFY_PATH) < 0x900u,
    "Dokan custom FSCTL function codes must be unique and below 0x900");

// All DOKAN_EVENT_* mount option bits must be mutually disjoint (sum == OR).
DOKAN_STATIC_ASSERT(
    ((ULONG)DOKAN_EVENT_ALTERNATIVE_STREAM_ON + DOKAN_EVENT_WRITE_PROTECT +
     DOKAN_EVENT_REMOVABLE + DOKAN_EVENT_MOUNT_MANAGER +
     DOKAN_EVENT_CURRENT_SESSION + DOKAN_EVENT_FILELOCK_USER_MODE +
     DOKAN_EVENT_CASE_SENSITIVE + DOKAN_EVENT_ENABLE_NETWORK_UNMOUNT +
     DOKAN_EVENT_DISPATCH_DRIVER_LOGS + DOKAN_EVENT_ALLOW_IPC_BATCHING +
     DOKAN_EVENT_DRIVE_LETTER_IN_USE) ==
        ((ULONG)DOKAN_EVENT_ALTERNATIVE_STREAM_ON | DOKAN_EVENT_WRITE_PROTECT |
         DOKAN_EVENT_REMOVABLE | DOKAN_EVENT_MOUNT_MANAGER |
         DOKAN_EVENT_CURRENT_SESSION | DOKAN_EVENT_FILELOCK_USER_MODE |
         DOKAN_EVENT_CASE_SENSITIVE | DOKAN_EVENT_ENABLE_NETWORK_UNMOUNT |
         DOKAN_EVENT_DISPATCH_DRIVER_LOGS | DOKAN_EVENT_ALLOW_IPC_BATCHING |
         DOKAN_EVENT_DRIVE_LETTER_IN_USE),
    "DOKAN_EVENT_* mount flag bits overlap");
