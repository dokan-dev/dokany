/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2020 - 2025 Google, Inc.
  Copyright (C) 2015 - 2019 Adrien J. <liryna.stark@gmail.com>
  Copyright (C) 2015 - 2019 Maxime C. <maxime@islog.com>
  Copyright (C) 2007 - 2011 Hiroki Asakawa <info@dokan-dev.net>

  http://dokan-dev.github.io

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
*/

/*
 * mirror_security.h - Scoped caller impersonation and NT object identity
 *
 * Layer: NTFS backend plumbing.
 *
 * Centralizes fail-closed thread impersonation (MIRROR_IMPERSONATION),
 * OBJECT_ATTRIBUTES flags (case sensitivity and /p device-map isolation),
 * verbatim NT opens with optional SecurityIdentification QoS, backing file
 * identity/grant queries (FileIdInformation, FileAccessInformation), and
 * scoped SE_BACKUP_NAME reads for execute-only SEC_IMAGE paging I/O.
 */

#ifndef MIRROR_SECURITY_H_
#define MIRROR_SECURITY_H_

#include "mirror_nt.h"

// Scoped thread impersonation state returned by MirrorBeginImpersonation and
// unconditionally released by MirrorEndImpersonation.
typedef struct _MIRROR_IMPERSONATION {
  BOOL Active;
} MIRROR_IMPERSONATION, *PMIRROR_IMPERSONATION;

static __inline BOOL MirrorIsValidHandle(_In_opt_ HANDLE Handle) {
  return Handle != NULL && Handle != INVALID_HANDLE_VALUE;
}

// When g_ImpersonateCallerUser is FALSE, sets State->Active = FALSE and returns
// STATUS_SUCCESS. When g_ImpersonateCallerUser is TRUE, fails closed with
// STATUS_ACCESS_DENIED if Token is invalid or ImpersonateLoggedOnUser fails
// (never falling back to the mirror process token).
NTSTATUS MirrorBeginImpersonation(_In_opt_ HANDLE Token,
                                  _Out_ PMIRROR_IMPERSONATION State);

// Unconditionally clears thread impersonation via SetThreadToken(NULL, NULL)
// (with RevertToSelf fallback, terminating the process fail-closed if both
// fail) when State->Active is TRUE.
VOID MirrorEndImpersonation(_Inout_ PMIRROR_IMPERSONATION State);

// Converts a Win32 error code to a guaranteed-failing NTSTATUS (mapping any
// accidental NT_SUCCESS status to STATUS_ACCESS_DENIED).
NTSTATUS MirrorWin32ErrorToFailureStatus(_In_ DWORD Error);

// Returns OBJECT_ATTRIBUTES flags matching mount-wide case sensitivity and /p
// device-map isolation (OBJ_IGNORE_IMPERSONATED_DEVICEMAP).
ULONG MirrorGetObjectAttributesFlags(void);

// Opens an existing backing NTFS object at FileName using the current thread
// security context. When UseIdentificationQos is TRUE, caps the open's
// impersonation level to SecurityIdentification. Guarantees *OutHandle is a
// valid handle whenever NT_SUCCESS(status).
NTSTATUS MirrorNtOpenExistingHandle(_In_ LPCWSTR FileName,
                                    _In_ ACCESS_MASK DesiredAccess,
                                    _In_ ULONG ShareAccess,
                                    _In_ ULONG CreateOptions,
                                    _In_ BOOL UseIdentificationQos,
                                    _Out_ PHANDLE OutHandle);

// Queries the backing volume serial number and 128-bit file identifier on
// Handle via FileIdInformation (class 59).
NTSTATUS MirrorQueryFileIdentity(_In_ HANDLE Handle,
                                 _Out_ PMIRROR_NT_FILE_ID_INFORMATION OutId);

// Queries the actual NTFS-granted access mask on Handle via
// FileAccessInformation (class 8).
NTSTATUS MirrorQueryGrantedAccess(_In_ HANDLE Handle,
                                  _Out_ ACCESS_MASK* OutGrantedAccess);

// Returns TRUE iff Handle resolves to the exact same (VolumeSerialNumber,
// 128-bit FileId) backing object as Expected.
BOOL MirrorVerifyFileIdentity(
    _In_ HANDLE Handle, _In_ const MIRROR_NT_FILE_ID_INFORMATION* Expected);

// Opens a transient verbatim read handle under a scoped thread impersonation
// token with SE_BACKUP_NAME enabled and SecurityIdentification QoS (strictly
// for execute-only SEC_IMAGE PagingIo reads denied on a plain FILE_READ_DATA
// open), reverts the thread token unconditionally, and verifies exact
// FileIdInformation equality against ExpectedIdentity before returning.
NTSTATUS MirrorOpenScopedBackupReadHandle(
    _In_ LPCWSTR FileName,
    _In_ const MIRROR_NT_FILE_ID_INFORMATION* ExpectedIdentity,
    _Out_ PHANDLE OutHandle);

#endif  // MIRROR_SECURITY_H_
