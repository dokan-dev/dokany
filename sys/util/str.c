/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2020 - 2025 Google, Inc.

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

#include "../core/path_rules.h"
#include "../dokan.h"
#include "str.h"

const UNICODE_STRING g_DosDevicesPrefix =
    RTL_CONSTANT_STRING(L"\\DosDevices\\");
const UNICODE_STRING g_VolumeGuidPrefix =
    RTL_CONSTANT_STRING(L"\\??\\Volume{");
const UNICODE_STRING g_ObjectManagerPrefix =
    RTL_CONSTANT_STRING(L"\\??\\");

PUNICODE_STRING
DokanAllocateUnicodeString(__in PCWSTR String) {
  PUNICODE_STRING unicode;
  PWSTR buffer;
  ULONG length;
  unicode = DokanAlloc(sizeof(UNICODE_STRING));
  if (unicode == NULL) {
    return NULL;
  }

  length = (ULONG)(wcslen(String) + 1) * sizeof(WCHAR);
  buffer = DokanAlloc(length);
  if (buffer == NULL) {
    DokanFree(unicode);
    return NULL;
  }
  RtlCopyMemory(buffer, String, length);
  NTSTATUS result = RtlUnicodeStringInitEx(unicode, buffer, 0);
  if (!NT_SUCCESS(result)) {
    DOKAN_LOG("Invalid string size received.");
    DokanFree(buffer);
    DokanFree(unicode);
    return NULL;
  }
  return unicode;
}

VOID DokanFreeUnicodeString(__in_opt PUNICODE_STRING UnicodeString) {
  if (UnicodeString != NULL) {
    if (UnicodeString->Buffer != NULL) {
      DokanFree(UnicodeString->Buffer);
    }
    DokanFree(UnicodeString);
  }
}

PUNICODE_STRING DokanAllocDuplicateString(__in const PUNICODE_STRING Src) {
  if (Src == NULL) {
    return NULL;
  }
  PUNICODE_STRING result = DokanAllocZero(sizeof(UNICODE_STRING));
  if (!result) {
    return NULL;
  }
  if (!DokanDuplicateUnicodeString(result, Src)) {
    DokanFree(result);
    return NULL;
  }
  return result;
}

BOOLEAN DokanDuplicateUnicodeString(__inout PUNICODE_STRING Dest,
                                    __in const PUNICODE_STRING Src) {
  if (Dest == NULL || Src == NULL || Src->Length > Src->MaximumLength ||
      (Src->MaximumLength > 0 && Src->Buffer == NULL)) {
    return FALSE;
  }

  PWSTR oldBuffer = Dest->Buffer;
  if (Src->MaximumLength == 0) {
    Dest->Buffer = NULL;
    Dest->Length = 0;
    Dest->MaximumLength = 0;
    if (oldBuffer != NULL) {
      DokanFree(oldBuffer);
    }
    return TRUE;
  }

  PWSTR newBuffer = DokanAlloc(Src->MaximumLength);
  if (newBuffer == NULL) {
    return FALSE;
  }
  RtlCopyMemory(newBuffer, Src->Buffer, Src->MaximumLength);
  Dest->Buffer = newBuffer;
  Dest->Length = Src->Length;
  Dest->MaximumLength = Src->MaximumLength;
  if (oldBuffer != NULL) {
    DokanFree(oldBuffer);
  }
  return TRUE;
}

BOOLEAN StartsWith(__in const UNICODE_STRING* Str,
                   __in const UNICODE_STRING* Prefix) {
  if (Prefix == NULL || Prefix->Length == 0) {
    return TRUE;
  }

  if (Str == NULL) {
    return FALSE;
  }

  return (BOOLEAN)DokanCoreStartsWithUtf16(
      (const uint16_t *)Str->Buffer, Str->Length,
      (const uint16_t *)Prefix->Buffer, Prefix->Length);
}

BOOLEAN StartsWithDosDevicesPrefix(__in const UNICODE_STRING* Str) {
  return StartsWith(Str, &g_DosDevicesPrefix);
}

BOOLEAN StartsWithVolumeGuidPrefix(__in const UNICODE_STRING* Str) {
  return StartsWith(Str, &g_VolumeGuidPrefix);
}

static BOOLEAN IsWellFormedUnicodeString(__in const UNICODE_STRING *Str) {
  return (BOOLEAN)((Str->Length % sizeof(WCHAR)) == 0 &&
                   (Str->Length == 0 || Str->Buffer != NULL));
}

PUNICODE_STRING ChangePrefix(const UNICODE_STRING* Str,
                             const UNICODE_STRING* Prefix, BOOLEAN HasPrefix,
                             const UNICODE_STRING* NewPrefix) {
  if (Str == NULL || NewPrefix == NULL) {
    return NULL;
  }

  const uint16_t *prefixBuf = NULL;
  size_t prefixLen = 0;
  if (Prefix != NULL) {
    prefixBuf = (const uint16_t *)Prefix->Buffer;
    prefixLen = Prefix->Length;
  }

  size_t stripBytes = 0;
  size_t resultBytes = 0;
  if (!DokanCorePlanChangePrefix(
          (const uint16_t *)Str->Buffer, Str->Length, prefixBuf, prefixLen,
          HasPrefix != FALSE, (const uint16_t *)NewPrefix->Buffer,
          NewPrefix->Length, &stripBytes, &resultBytes)) {
    if (HasPrefix && Prefix != NULL && IsWellFormedUnicodeString(Str) &&
        IsWellFormedUnicodeString(Prefix) && !StartsWith(Str, Prefix)) {
      DOKAN_LOG_("\"%wZ\" do not start with Prefix \"%wZ\"", Str, Prefix);
    }
    return NULL;
  }

  PUNICODE_STRING newStr = DokanAllocZero(sizeof(UNICODE_STRING));
  if (!newStr) {
    DOKAN_LOG("Failed to allocate unicode_string");
    return NULL;
  }

  const SIZE_T allocBytes = resultBytes + sizeof(WCHAR);
  USHORT maxLength = (USHORT)resultBytes;
  if (allocBytes <= MAXUSHORT) {
    maxLength = (USHORT)allocBytes;
  }
  newStr->Length = 0;
  newStr->MaximumLength = maxLength;
  newStr->Buffer = DokanAllocZero(allocBytes);
  if (!newStr->Buffer) {
    DOKAN_LOG("Failed to allocate unicode_string buffer");
    DokanFree(newStr);
    return NULL;
  }

  NTSTATUS status = STATUS_SUCCESS;
  if (NewPrefix->Length > 0) {
    status = RtlUnicodeStringCopy(newStr, NewPrefix);
  }
  if (NT_SUCCESS(status) && Str->Length > stripBytes) {
    UNICODE_STRING strAfterPrefix =
        DokanWrapUnicodeString((PWCHAR)((PCHAR)Str->Buffer + stripBytes),
                               (USHORT)(Str->Length - stripBytes));
    status = RtlUnicodeStringCat(newStr, &strAfterPrefix);
  }
  if (!NT_SUCCESS(status)) {
    DokanFreeUnicodeString(newStr);
    return NULL;
  }
  return newStr;
}

BOOLEAN IsMountPointDriveLetter(__in const UNICODE_STRING* MountPoint) {
  if (MountPoint == NULL) {
    return FALSE;
  }
  return (BOOLEAN)DokanCoreIsMountPointDriveLetter(
      (const uint16_t *)MountPoint->Buffer, MountPoint->Length);
}

BOOLEAN DokanNormalizeMountPoint(__in_opt PCWSTR RawMountPoint,
                                 _Out_writes_opt_z_(DestChars) PWCHAR Dest,
                                 __in SIZE_T DestChars) {
  if (Dest == NULL || DestChars == 0) {
    return FALSE;
  }
  Dest[0] = L'\0';
  if (RawMountPoint == NULL) {
    return FALSE;
  }

  SIZE_T len = 0;
  if (!NT_SUCCESS(RtlStringCchLengthW(RawMountPoint, DestChars, &len))) {
    return FALSE;
  }
  return (BOOLEAN)DokanCoreNormalizeMountPoint(
      (const uint16_t *)RawMountPoint, len * sizeof(WCHAR),
      /*allow_empty=*/true, /*strict_dir_syntax=*/true, (uint16_t *)Dest,
      DestChars, NULL, NULL);
}

ULONG DokanSearchWcharinUnicodeStringWithUlong(
    __in PUNICODE_STRING inputPUnicodeString, __in WCHAR targetWchar,
    __in ULONG offsetPosition, __in int isIgnoreTargetWchar) {
  if (inputPUnicodeString == NULL) {
    return 0;
  }
  return (ULONG)DokanCoreFindLastUtf16Char(
      (const uint16_t *)inputPUnicodeString->Buffer,
      inputPUnicodeString->Length, (uint16_t)targetWchar,
      (size_t)offsetPosition, isIgnoreTargetWchar != 0);
}

LONG DokanSearchUnicodeStringChar(__in PUNICODE_STRING UnicodeString,
                                  __in WCHAR Char) {
  return DokanSearchStringChar(UnicodeString->Buffer, UnicodeString->Length,
                               Char);
}

LONG DokanSearchStringChar(__in PWCHAR String, __in ULONG Length,
                           __in WCHAR Char) {
  return DokanCoreSearchUtf16Char((const uint16_t *)String, Length,
                                  (uint16_t)Char);
}