/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2020 - 2025 Google, Inc.
  Copyright (C) 2015 - 2019 Adrien J. <liryna.stark@gmail.com> and Maxime C.
<maxime@islog.com> Copyright (C) 2007 - 2011 Hiroki Asakawa <info@dokan-dev.net>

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
 * mirror_path.h - Verbatim NT path layer and scratch buffers (NTFS backend)
 *
 * Layer: NTFS backend plumbing.
 *
 * Canonicalizes the /r backing root directory once at startup into verbatim NT
 * object-namespace form (\??\... or \??\UNC\...) so backing NtCreateFile calls
 * preserve paths beyond MAX_PATH, 255-character components and stream names,
 * trailing dots/spaces, and literal DOS device names without Win32 path
 * normalization. Stack-first buffers with heap fallback avoid large stack
 * frames while supporting full 32,766-WCHAR UNICODE_STRING paths.
 */

#ifndef MIRROR_PATH_H_
#define MIRROR_PATH_H_

#include "mirror_nt.h"

// Maximum path buffer capacity (extended-length NT verbatim paths).
#define DOKAN_MAX_PATH 32768
// Maximum UTF-16 code units representable in a NUL-terminated UNICODE_STRING
// without overflowing 16-bit MaximumLength.
#define MIRROR_MAX_NT_PATH_CHARS ((USHRT_MAX / sizeof(WCHAR)) - 1)
#define MIRROR_MAX_COMPONENT_CHARS (USHRT_MAX / sizeof(WCHAR))
#define MIRROR_PATH_STACK_CHARS 512
#define MIRROR_NAME_STACK_CHARS 260

// Verbatim NT path buffer: zero heap allocations for typical paths, automatic
// heap fallback up to MIRROR_MAX_NT_PATH_CHARS UTF-16 code units.
typedef struct _MIRROR_NT_PATH {
  WCHAR StackBuf[MIRROR_PATH_STACK_CHARS];
  PWCHAR HeapBuf;
  PWCHAR Buffer;
  UNICODE_STRING Us;
} MIRROR_NT_PATH, *PMIRROR_NT_PATH;

// Reusable NUL-terminated scratch buffer for byte-counted NT directory entry
// and alternate data stream names.
typedef struct _MIRROR_NAME_BUFFER {
  WCHAR StackBuf[MIRROR_NAME_STACK_CHARS];
  PWCHAR HeapBuf;
  size_t HeapCap;
} MIRROR_NAME_BUFFER, *PMIRROR_NAME_BUFFER;

// Bounds-checked string copy that never invokes CRT invalid-parameter aborts.
BOOL MirrorCopyString(_Out_writes_(DestCap) PWCHAR Dest, _In_ size_t DestCap,
                      _In_ LPCWSTR Src);

// Canonicalizes the /r root argument into display and verbatim NT root paths.
BOOL MirrorCanonicalizeRootDirectory(_In_ LPCWSTR RawRoot);

// Returns the canonicalized display path (e.g. "C:\", "C:\data", "\\s\sh") or
// verbatim NT root ("\??\C:", "\??\UNC\s\sh") set by
// MirrorCanonicalizeRootDirectory.
LPCWSTR MirrorGetRootDisplay(void);
LPCWSTR MirrorGetRootNtVerbatim(void);

// Initializes a MIRROR_NT_PATH to an empty stack-backed state safe to pass to
// MirrorFreeNtPath.
VOID MirrorInitNtPath(_Out_ PMIRROR_NT_PATH Path);
// Builds a verbatim NT UNICODE_STRING path by joining DokanRelPath onto the
// canonicalized NT root (omitting '\' before ':' for mount-root streams on
// subdirectory-backed mounts while preserving it on volume/share roots);
// returns STATUS_NAME_TOO_LONG if it exceeds 16-bit UNICODE_STRING bounds.
NTSTATUS MirrorBuildNtPath(_Out_ PMIRROR_NT_PATH Path,
                           _In_ LPCWSTR DokanRelPath);
// Builds the Win32 verbatim root path ("\\?\<body>\" or "\\?\UNC\...\")
// from the canonicalized NT root (for Win32 volume APIs on >MAX_PATH roots).
// Release with MirrorFreeNtPath.
NTSTATUS MirrorBuildRootWin32VerbatimPath(_Out_ PMIRROR_NT_PATH Path);
VOID MirrorFreeNtPath(_Inout_ PMIRROR_NT_PATH Path);

// Initializes, populates, and frees a MIRROR_NAME_BUFFER for counted WCHAR
// names returned by NtQueryDirectoryFile / FileStreamInformation.
VOID MirrorInitNameBuffer(_Out_ PMIRROR_NAME_BUFFER NameBuf);
VOID MirrorFreeNameBuffer(_Inout_ PMIRROR_NAME_BUFFER NameBuf);
NTSTATUS MirrorCopyCountedName(_In_reads_bytes_(ByteLength) const WCHAR *Src,
                               _In_ ULONG ByteLength,
                               _Inout_ PMIRROR_NAME_BUFFER NameBuf,
                               _Out_ LPCWSTR *OutName);

// Splits a Dokan path at the first ':' in its final component (for ADS rename
// detection). *StreamSuffix points to ':' or NULL if no stream suffix exists.
VOID MirrorSplitStreamSuffix(_In_ LPCWSTR Path, _Out_ size_t *BaseLenChars,
                             _Out_ LPCWSTR *StreamSuffix);

// Resolves the backing volume root path (with trailing '\') for
// GetVolumeInformationW and GetDiskFreeSpaceExW.
BOOL MirrorGetVolumeRoot(_Out_writes_(CapChars) PWCHAR OutRoot,
                         _In_ size_t CapChars);

#endif  // MIRROR_PATH_H_
