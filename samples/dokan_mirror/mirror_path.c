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
 * mirror_path.c - Verbatim NT path layer and scratch buffers (NTFS backend)
 *
 * Layer: NTFS backend plumbing.
 *
 * Implements /r root canonicalization, bounds-checked UNICODE_STRING path
 * construction without Win32 normalization, counted-name scratch buffers for
 * directory and stream enumeration, alternate data stream suffix splitting,
 * and backing volume root resolution.
 */

#include "mirror_path.h"
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <winbase.h>

static WCHAR gRootDisplay[DOKAN_MAX_PATH] = L"C:\\";
static WCHAR gRootNtVerbatim[DOKAN_MAX_PATH] = L"\\??\\C:";
static size_t gRootNtVerbatimLen = 6;
static BOOL gRootIsVolumeRoot = TRUE;

static BOOL MirrorIsAsciiDriveLetter(WCHAR ch) {
  return (ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z');
}

BOOL MirrorCopyString(_Out_writes_(DestCap) PWCHAR Dest, _In_ size_t DestCap,
                      _In_ LPCWSTR Src) {
  if (Dest == NULL || DestCap == 0) {
    return FALSE;
  }
  Dest[0] = L'\0';
  if (Src == NULL) {
    return FALSE;
  }
  size_t len = wcsnlen(Src, DestCap);
  if (len >= DestCap) {
    return FALSE;
  }
  if (len > 0) {
    memcpy(Dest, Src, len * sizeof(WCHAR));
  }
  Dest[len] = L'\0';
  return TRUE;
}

static BOOL MirrorValidateUncBody(_In_ LPCWSTR Body) {
  if (Body == NULL || Body[0] == L'\0' || Body[0] == L'\\') {
    return FALSE;
  }
  const WCHAR *slash = wcschr(Body, L'\\');
  if (slash == NULL || slash == Body || slash[1] == L'\0' ||
      slash[1] == L'\\') {
    return FALSE;
  }
  // Reject Win32 device namespace paths ("\\.\...").
  if (Body[0] == L'.' && slash == Body + 1) {
    return FALSE;
  }
  return TRUE;
}

// Copies the body following a pre-prefixed "\\?\" or "\\?\UNC\" root and
// strips any trailing backslashes so joining L"\\" never creates "\\\\".
static BOOL MirrorCopyAndTrimPrefixBody(_In_ LPCWSTR Src,
                                        _In_ size_t PrefixChars,
                                        _Out_ PWCHAR *OutBuf,
                                        _Out_ size_t *OutLen) {
  *OutBuf = NULL;
  *OutLen = 0;

  if (PrefixChars >= MIRROR_MAX_NT_PATH_CHARS) {
    return FALSE;
  }
  size_t maxLen = MIRROR_MAX_NT_PATH_CHARS - PrefixChars;
  size_t len = wcsnlen(Src, maxLen + 1);
  if (len == 0 || len > maxLen) {
    return FALSE;
  }

  PWCHAR buf = (PWCHAR)malloc((len + 1) * sizeof(WCHAR));
  if (buf == NULL) {
    return FALSE;
  }
  memcpy(buf, Src, len * sizeof(WCHAR));
  buf[len] = L'\0';
  while (len > 0 && buf[len - 1] == L'\\') {
    buf[--len] = L'\0';
  }
  if (len == 0) {
    free(buf);
    return FALSE;
  }

  *OutBuf = buf;
  *OutLen = len;
  return TRUE;
}

static BOOL MirrorResolveRootBody(_In_ LPCWSTR RawRoot,
                                  _Out_ PWCHAR *OutWorkBuf,
                                  _Out_ LPCWSTR *OutBody,
                                  _Out_ size_t *OutBodyLen,
                                  _Out_ PBOOL OutIsUnc) {
  *OutWorkBuf = NULL;
  *OutBody = NULL;
  *OutBodyLen = 0;
  *OutIsUnc = FALSE;

  if (_wcsnicmp(RawRoot, L"\\\\?\\UNC\\", 8) == 0) {
    PWCHAR workBuf = NULL;
    size_t bodyLen = 0;
    if (!MirrorCopyAndTrimPrefixBody(RawRoot + 8, 8, &workBuf, &bodyLen) ||
        workBuf == NULL) {
      return FALSE;
    }
    if (!MirrorValidateUncBody(workBuf)) {
      free(workBuf);
      return FALSE;
    }
    *OutWorkBuf = workBuf;
    *OutBody = workBuf;
    *OutBodyLen = bodyLen;
    *OutIsUnc = TRUE;
    return TRUE;
  }

  if (wcsncmp(RawRoot, L"\\\\?\\", 4) == 0) {
    PWCHAR workBuf = NULL;
    size_t bodyLen = 0;
    if (!MirrorCopyAndTrimPrefixBody(RawRoot + 4, 4, &workBuf, &bodyLen) ||
        workBuf == NULL) {
      return FALSE;
    }
    *OutWorkBuf = workBuf;
    *OutBody = workBuf;
    *OutBodyLen = bodyLen;
    *OutIsUnc = FALSE;
    return TRUE;
  }

  // Treat a bare drive specifier ("X:") as the drive root ("X:\") rather
  // than the process's per-drive current working directory.
  WCHAR driveRootBuf[4];
  LPCWSTR pathForFull = RawRoot;
  if (MirrorIsAsciiDriveLetter(RawRoot[0]) && RawRoot[1] == L':' &&
      RawRoot[2] == L'\0') {
    driveRootBuf[0] = RawRoot[0];
    driveRootBuf[1] = L':';
    driveRootBuf[2] = L'\\';
    driveRootBuf[3] = L'\0';
    pathForFull = driveRootBuf;
  }

  DWORD needed = GetFullPathNameW(pathForFull, 0, NULL, NULL);
  // Any valid Windows root path requires at least 2 characters ("X:") plus
  // a terminating NUL.
  if (needed < 3 || needed > MIRROR_MAX_NT_PATH_CHARS) {
    return FALSE;
  }
  size_t bufChars = (size_t)needed;
  PWCHAR workBuf = (PWCHAR)malloc(bufChars * sizeof(WCHAR));
  if (workBuf == NULL) {
    return FALSE;
  }
  DWORD written = GetFullPathNameW(pathForFull, needed, workBuf, NULL);
  if (written < 2 || (size_t)written >= bufChars) {
    free(workBuf);
    return FALSE;
  }
  size_t bodyLen = (size_t)written;
  while (bodyLen > 0 && bodyLen < bufChars && workBuf[bodyLen - 1] == L'\\') {
    bodyLen--;
    workBuf[bodyLen] = L'\0';
  }
  if (bodyLen < 2) {
    free(workBuf);
    return FALSE;
  }
  if (workBuf[0] == L'\\' && workBuf[1] == L'\\') {
    // Reject device or verbatim prefixes normalized from forward-slash
    // inputs (e.g. "//?/..." or "//./...") rather than treating them as UNC.
    if (bufChars < 4 || bodyLen < 3 || workBuf[2] == L'?' ||
        workBuf[2] == L'.') {
      free(workBuf);
      return FALSE;
    }
    LPCWSTR body = workBuf + 2;
    bodyLen -= 2;
    if (!MirrorValidateUncBody(body)) {
      free(workBuf);
      return FALSE;
    }
    *OutWorkBuf = workBuf;
    *OutBody = body;
    *OutBodyLen = bodyLen;
    *OutIsUnc = TRUE;
    return TRUE;
  }
  if (!MirrorIsAsciiDriveLetter(workBuf[0]) || workBuf[1] != L':') {
    free(workBuf);
    return FALSE;
  }
  *OutWorkBuf = workBuf;
  *OutBody = workBuf;
  *OutBodyLen = bodyLen;
  *OutIsUnc = FALSE;
  return TRUE;
}

// Returns TRUE when the canonicalized backing root body addresses a volume or
// UNC share root (drive root "X:", verbatim single-component volume root such
// as "Volume{GUID}", verbatim "GLOBALROOT\Device\<device>" volume/VSS root, or
// UNC share root "server\share") rather than a backing subdirectory. On NTFS,
// streams attached to a volume/share root require '\' before ':'
// ("\??\C:\:ads"), whereas subdirectories attach streams directly to the
// directory name ("\??\C:\data:ads").
static BOOL MirrorIsBackingVolumeRoot(_In_reads_(BodyLen) LPCWSTR Body,
                                      _In_ size_t BodyLen, _In_ BOOL IsUnc) {
  if (IsUnc) {
    const WCHAR *shareSep = wmemchr(Body, L'\\', BodyLen);
    if (shareSep == NULL) {
      return FALSE;
    }
    size_t afterSep = (size_t)(shareSep - Body) + 1;
    return wmemchr(Body + afterSep, L'\\', BodyLen - afterSep) == NULL;
  }
  if (BodyLen >= 2 && MirrorIsAsciiDriveLetter(Body[0]) && Body[1] == L':') {
    return BodyLen == 2;
  }
  static const WCHAR kGlobalRootDevicePrefix[] = L"GLOBALROOT\\Device\\";
  const size_t prefixLen = ARRAYSIZE(kGlobalRootDevicePrefix) - 1;
  if (BodyLen > prefixLen &&
      CompareStringOrdinal(Body, (int)prefixLen, kGlobalRootDevicePrefix,
                           (int)prefixLen, TRUE) == CSTR_EQUAL) {
    return wmemchr(Body + prefixLen, L'\\', BodyLen - prefixLen) == NULL;
  }
  return wmemchr(Body, L'\\', BodyLen) == NULL;
}

static BOOL MirrorStoreCanonicalRoot(_In_reads_(BodyLen) LPCWSTR Body,
                                     _In_ size_t BodyLen, _In_ BOOL IsUnc) {
  BOOL isVolumeRoot = MirrorIsBackingVolumeRoot(Body, BodyLen, IsUnc);

  if (IsUnc) {
    // Prefix length is 8 ("\??\UNC\"); reserve at least 1 WCHAR so joining
    // L"\\" stays within MIRROR_MAX_NT_PATH_CHARS.
    if (BodyLen > MIRROR_MAX_NT_PATH_CHARS - 9 ||
        BodyLen + 2 >= ARRAYSIZE(gRootDisplay)) {
      return FALSE;
    }
    memcpy(gRootNtVerbatim, L"\\??\\UNC\\", 8 * sizeof(WCHAR));
    memcpy(gRootNtVerbatim + 8, Body, BodyLen * sizeof(WCHAR));
    gRootNtVerbatimLen = 8 + BodyLen;
    gRootNtVerbatim[gRootNtVerbatimLen] = L'\0';
    gRootIsVolumeRoot = isVolumeRoot;

    memcpy(gRootDisplay, L"\\\\", 2 * sizeof(WCHAR));
    memcpy(gRootDisplay + 2, Body, BodyLen * sizeof(WCHAR));
    gRootDisplay[2 + BodyLen] = L'\0';
    return TRUE;
  }

  // Prefix length is 4 ("\??\"); reserve at least 1 WCHAR for L"\\".
  if (BodyLen > MIRROR_MAX_NT_PATH_CHARS - 5 ||
      BodyLen + 5 >= ARRAYSIZE(gRootDisplay)) {
    return FALSE;
  }
  BOOL isDriveRooted =
      BodyLen >= 2 && MirrorIsAsciiDriveLetter(Body[0]) && Body[1] == L':';

  memcpy(gRootNtVerbatim, L"\\??\\", 4 * sizeof(WCHAR));
  memcpy(gRootNtVerbatim + 4, Body, BodyLen * sizeof(WCHAR));
  gRootNtVerbatimLen = 4 + BodyLen;
  gRootNtVerbatim[gRootNtVerbatimLen] = L'\0';
  gRootIsVolumeRoot = isVolumeRoot;

  if (isDriveRooted) {
    if (BodyLen == 2) {
      gRootDisplay[0] = Body[0];
      gRootDisplay[1] = L':';
      gRootDisplay[2] = L'\\';
      gRootDisplay[3] = L'\0';
    } else {
      memcpy(gRootDisplay, Body, BodyLen * sizeof(WCHAR));
      gRootDisplay[BodyLen] = L'\0';
    }
  } else {
    // Non-drive verbatim roots (e.g. \\?\Volume{GUID}\...) must retain
    // their \\?\ prefix and trailing backslash for Win32 volume APIs.
    memcpy(gRootDisplay, L"\\\\?\\", 4 * sizeof(WCHAR));
    memcpy(gRootDisplay + 4, Body, BodyLen * sizeof(WCHAR));
    gRootDisplay[4 + BodyLen] = L'\\';
    gRootDisplay[5 + BodyLen] = L'\0';
  }
  return TRUE;
}

BOOL MirrorCanonicalizeRootDirectory(_In_ LPCWSTR RawRoot) {
  if (RawRoot == NULL || RawRoot[0] == L'\0') {
    return FALSE;
  }

  PWCHAR workBuf = NULL;
  LPCWSTR body = NULL;
  size_t bodyLen = 0;
  BOOL isUnc = FALSE;
  if (!MirrorResolveRootBody(RawRoot, &workBuf, &body, &bodyLen, &isUnc) ||
      body == NULL) {
    free(workBuf);
    return FALSE;
  }

  BOOL ok = MirrorStoreCanonicalRoot(body, bodyLen, isUnc);
  free(workBuf);
  return ok;
}

LPCWSTR MirrorGetRootDisplay(void) { return gRootDisplay; }

LPCWSTR MirrorGetRootNtVerbatim(void) { return gRootNtVerbatim; }

VOID MirrorInitNtPath(_Out_ PMIRROR_NT_PATH Path) {
  Path->HeapBuf = NULL;
  Path->Buffer = Path->StackBuf;
  Path->StackBuf[0] = L'\0';
  Path->Us.Length = 0;
  Path->Us.MaximumLength = 0;
  Path->Us.Buffer = Path->StackBuf;
}

NTSTATUS MirrorBuildNtPath(_Out_ PMIRROR_NT_PATH Path,
                           _In_ LPCWSTR DokanRelPath) {
  MirrorInitNtPath(Path);

  if (DokanRelPath == NULL) {
    return STATUS_OBJECT_NAME_INVALID;
  }

  LPCWSTR relPath = DokanRelPath;
  size_t needSep = 0;
  if (relPath[0] == L':') {
    // Root-relative stream on the mount root (e.g. ":ads",
    // "::$INDEX_ALLOCATION"): NTFS requires '\' before ':' only on a backing
    // volume/share root, never on a backing subdirectory.
    needSep = gRootIsVolumeRoot ? 1 : 0;
  } else if (relPath[0] == L'\\' && relPath[1] == L':') {
    // Slash-prefixed stream on the mount root (e.g. "\:ads",
    // "\::$INDEX_ALLOCATION"): drop the '\' for subdirectory-backed mounts so
    // the stream attaches directly to the backing directory name.
    if (!gRootIsVolumeRoot) {
      relPath++;
    }
  } else if (relPath[0] != L'\\') {
    needSep = 1;
  }

  size_t rootLen = gRootNtVerbatimLen;
  if (rootLen + needSep > MIRROR_MAX_NT_PATH_CHARS) {
    return STATUS_NAME_TOO_LONG;
  }

  size_t maxRelLen = MIRROR_MAX_NT_PATH_CHARS - rootLen - needSep;
  size_t relLen = wcsnlen(relPath, maxRelLen + 1);
  if (relLen > maxRelLen) {
    return STATUS_NAME_TOO_LONG;
  }

  size_t totalChars = rootLen + needSep + relLen;
  PWCHAR dst = Path->StackBuf;
  if (totalChars + 1 > MIRROR_PATH_STACK_CHARS) {
    Path->HeapBuf = (PWCHAR)malloc((totalChars + 1) * sizeof(WCHAR));
    if (Path->HeapBuf == NULL) {
      return STATUS_INSUFFICIENT_RESOURCES;
    }
    dst = Path->HeapBuf;
  }

  if (rootLen > 0) {
    memcpy(dst, gRootNtVerbatim, rootLen * sizeof(WCHAR));
  }
  if (needSep != 0) {
    dst[rootLen] = L'\\';
  }
  if (relLen > 0) {
    memcpy(dst + rootLen + needSep, relPath, relLen * sizeof(WCHAR));
  }
  dst[totalChars] = L'\0';

  Path->Buffer = dst;
  Path->Us.Buffer = dst;
  Path->Us.Length = (USHORT)(totalChars * sizeof(WCHAR));
  Path->Us.MaximumLength = (USHORT)((totalChars + 1) * sizeof(WCHAR));
  return STATUS_SUCCESS;
}

NTSTATUS MirrorBuildRootWin32VerbatimPath(_Out_ PMIRROR_NT_PATH Path) {
  MirrorInitNtPath(Path);

  size_t rootLen = gRootNtVerbatimLen;
  if (rootLen < 4 || rootLen >= MIRROR_MAX_NT_PATH_CHARS) {
    return (rootLen < 4) ? STATUS_OBJECT_NAME_INVALID : STATUS_NAME_TOO_LONG;
  }

  size_t totalChars = rootLen + 1;
  PWCHAR dst = Path->StackBuf;
  if (totalChars + 1 > MIRROR_PATH_STACK_CHARS) {
    Path->HeapBuf = (PWCHAR)malloc((totalChars + 1) * sizeof(WCHAR));
    if (Path->HeapBuf == NULL) {
      return STATUS_INSUFFICIENT_RESOURCES;
    }
    dst = Path->HeapBuf;
  }

  memcpy(dst, L"\\\\?\\", 4 * sizeof(WCHAR));
  if (rootLen > 4) {
    memcpy(dst + 4, gRootNtVerbatim + 4, (rootLen - 4) * sizeof(WCHAR));
  }
  dst[rootLen] = L'\\';
  dst[totalChars] = L'\0';

  Path->Buffer = dst;
  Path->Us.Buffer = dst;
  Path->Us.Length = (USHORT)(totalChars * sizeof(WCHAR));
  Path->Us.MaximumLength = (USHORT)((totalChars + 1) * sizeof(WCHAR));
  return STATUS_SUCCESS;
}

VOID MirrorFreeNtPath(_Inout_ PMIRROR_NT_PATH Path) {
  if (Path->HeapBuf != NULL) {
    free(Path->HeapBuf);
    Path->HeapBuf = NULL;
  }
  Path->Buffer = NULL;
  Path->Us.Buffer = NULL;
  Path->Us.Length = 0;
  Path->Us.MaximumLength = 0;
}

VOID MirrorInitNameBuffer(_Out_ PMIRROR_NAME_BUFFER NameBuf) {
  NameBuf->StackBuf[0] = L'\0';
  NameBuf->HeapBuf = NULL;
  NameBuf->HeapCap = 0;
}

VOID MirrorFreeNameBuffer(_Inout_ PMIRROR_NAME_BUFFER NameBuf) {
  if (NameBuf->HeapBuf != NULL) {
    free(NameBuf->HeapBuf);
    NameBuf->HeapBuf = NULL;
  }
  NameBuf->HeapCap = 0;
}

NTSTATUS MirrorCopyCountedName(_In_reads_bytes_(ByteLength) const WCHAR *Src,
                               _In_ ULONG ByteLength,
                               _Inout_ PMIRROR_NAME_BUFFER NameBuf,
                               _Out_ LPCWSTR *OutName) {
  *OutName = NULL;
  if (ByteLength == 0 || (ByteLength & (sizeof(WCHAR) - 1)) != 0) {
    return STATUS_INVALID_PARAMETER;
  }
  size_t chars = (size_t)(ByteLength / sizeof(WCHAR));
  if (chars > MIRROR_MAX_COMPONENT_CHARS) {
    return STATUS_NAME_TOO_LONG;
  }

  if (chars < MIRROR_NAME_STACK_CHARS) {
    memcpy(NameBuf->StackBuf, Src, chars * sizeof(WCHAR));
    NameBuf->StackBuf[chars] = L'\0';
    *OutName = NameBuf->StackBuf;
    return STATUS_SUCCESS;
  }

  size_t neededCap = chars + 1;
  if (NameBuf->HeapBuf == NULL || neededCap > NameBuf->HeapCap) {
    PWCHAR newBuf =
        (PWCHAR)realloc(NameBuf->HeapBuf, neededCap * sizeof(WCHAR));
    if (newBuf == NULL) {
      return STATUS_INSUFFICIENT_RESOURCES;
    }
    NameBuf->HeapBuf = newBuf;
    NameBuf->HeapCap = neededCap;
  }

  memcpy(NameBuf->HeapBuf, Src, chars * sizeof(WCHAR));
  NameBuf->HeapBuf[chars] = L'\0';
  *OutName = NameBuf->HeapBuf;
  return STATUS_SUCCESS;
}

VOID MirrorSplitStreamSuffix(_In_ LPCWSTR Path, _Out_ size_t *BaseLenChars,
                             _Out_ LPCWSTR *StreamSuffix) {
  const WCHAR *lastSep = wcsrchr(Path, L'\\');
  const WCHAR *compStart = (lastSep != NULL) ? (lastSep + 1) : Path;
  const WCHAR *colon = wcschr(compStart, L':');
  if (colon != NULL) {
    *BaseLenChars = (size_t)(colon - Path);
    *StreamSuffix = colon;
  } else {
    *BaseLenChars = wcslen(Path);
    *StreamSuffix = NULL;
  }
}

BOOL MirrorGetVolumeRoot(_Out_writes_(CapChars) PWCHAR OutRoot,
                         _In_ size_t CapChars) {
  if (OutRoot == NULL || CapChars == 0) {
    return FALSE;
  }
  OutRoot[0] = L'\0';
  if (CapChars < 4) {
    return FALSE;
  }

  if (GetVolumePathNameW(gRootDisplay, OutRoot, (DWORD)CapChars)) {
    size_t len = wcslen(OutRoot);
    if (len > 0) {
      if (OutRoot[len - 1] != L'\\' && len + 1 < CapChars) {
        OutRoot[len] = L'\\';
        OutRoot[len + 1] = L'\0';
      }
      return TRUE;
    }
  }

  if (gRootDisplay[0] == L'\\' && gRootDisplay[1] == L'\\') {
    const WCHAR *server = gRootDisplay + 2;
    const WCHAR *shareSep = wcschr(server, L'\\');
    if (shareSep != NULL && shareSep[1] != L'\0') {
      const WCHAR *shareEnd = wcschr(shareSep + 1, L'\\');
      size_t rootLen = wcslen(gRootDisplay);
      if (shareEnd != NULL) {
        rootLen = (size_t)(shareEnd - gRootDisplay);
      }
      if (rootLen + 2 <= CapChars) {
        memcpy(OutRoot, gRootDisplay, rootLen * sizeof(WCHAR));
        OutRoot[rootLen] = L'\\';
        OutRoot[rootLen + 1] = L'\0';
        return TRUE;
      }
    }
  } else if (MirrorIsAsciiDriveLetter(gRootDisplay[0]) &&
             gRootDisplay[1] == L':') {
    OutRoot[0] = gRootDisplay[0];
    OutRoot[1] = L':';
    OutRoot[2] = L'\\';
    OutRoot[3] = L'\0';
    return TRUE;
  }

  return FALSE;
}
