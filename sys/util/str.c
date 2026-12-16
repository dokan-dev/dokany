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
    DokanFree(UnicodeString->Buffer);
    DokanFree(UnicodeString);
  }
}

PUNICODE_STRING DokanAllocDuplicateString(__in const PUNICODE_STRING Src) {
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

BOOLEAN DokanDuplicateUnicodeString(__out PUNICODE_STRING Dest,
                                    __in const PUNICODE_STRING Src) {
  if (Dest->Buffer) {
    DokanFree(Dest->Buffer);
  }
  Dest->Buffer = DokanAlloc(Src->MaximumLength);
  if (!Dest->Buffer) {
    Dest->Length = 0;
    Dest->MaximumLength = 0;
    return FALSE;
  }
  Dest->MaximumLength = Src->MaximumLength;
  Dest->Length = Src->Length;
  RtlCopyMemory(Dest->Buffer, Src->Buffer, Dest->MaximumLength);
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

PUNICODE_STRING ChangePrefix(const UNICODE_STRING* Str,
                             const UNICODE_STRING* Prefix, BOOLEAN HasPrefix,
                             const UNICODE_STRING* NewPrefix) {
  PUNICODE_STRING newStr = NULL;
  BOOLEAN startWithPrefix = FALSE;
  USHORT prefixLength = 0;

  startWithPrefix = StartsWith(Str, Prefix);
  if (!startWithPrefix && HasPrefix) {
    DOKAN_LOG_("\"%wZ\" do not start with Prefix \"%wZ\"", Str, Prefix);
    return NULL;
  }

  USHORT length = Str->Length + NewPrefix->Length;
  if (startWithPrefix) {
    prefixLength = Prefix->Length;
    length -= Prefix->Length;
  }
  newStr = DokanAllocZero(sizeof(UNICODE_STRING));
  if (!newStr) {
    DOKAN_LOG("Failed to allocate unicode_string");
    return NULL;
  }
  newStr->Length = 0;
  newStr->MaximumLength = length;
  newStr->Buffer = DokanAllocZero(length);
  if (!newStr->Buffer) {
    DOKAN_LOG("Failed to allocate unicode_string buffer");
    DokanFree(newStr);
    return NULL;
  }

  RtlUnicodeStringCopy(newStr, NewPrefix);
  UNICODE_STRING strAfterPrefix = DokanWrapUnicodeString(
      (PWCHAR)((PCHAR)Str->Buffer + prefixLength), Str->Length - prefixLength);
  RtlUnicodeStringCat(newStr, &strAfterPrefix);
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
  static const WCHAR kDosDevicesPrefix[] = L"\\DosDevices\\";
  const SIZE_T prefixChars = RTL_NUMBER_OF(kDosDevicesPrefix) - 1;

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
  if (len == 0) {
    return TRUE;
  }

  if (len < 4) {
    WCHAR ch = RawMountPoint[0];
    BOOLEAN isUpper = (ch >= L'A' && ch <= L'Z');
    BOOLEAN isLower = (ch >= L'a' && ch <= L'z');
    if ((!isUpper && !isLower) || (len >= 2 && RawMountPoint[1] != L':') ||
        (len == 3 && RawMountPoint[2] != L'\\')) {
      return FALSE;
    }
    if (DestChars <= prefixChars + 2) {
      return FALSE;
    }
    RtlCopyMemory(Dest, kDosDevicesPrefix, prefixChars * sizeof(WCHAR));
    Dest[prefixChars] = isLower ? (WCHAR)(ch - L'a' + L'A') : ch;
    Dest[prefixChars + 1] = L':';
    Dest[prefixChars + 2] = L'\0';
    return TRUE;
  }

  if (!NT_SUCCESS(RtlStringCchCopyW(Dest, DestChars, kDosDevicesPrefix)) ||
      !NT_SUCCESS(RtlStringCchCatW(Dest, DestChars, RawMountPoint))) {
    Dest[0] = L'\0';
    return FALSE;
  }
  return TRUE;
}

ULONG DokanSearchWcharinUnicodeStringWithUlong(
    __in PUNICODE_STRING inputPUnicodeString, __in WCHAR targetWchar,
    __in ULONG offsetPosition, __in int isIgnoreTargetWchar) {
  ASSERT(inputPUnicodeString != NULL);

  if (offsetPosition > inputPUnicodeString->MaximumLength) {
    // trying to prevent BSOD for invalid input parameter
    offsetPosition = inputPUnicodeString->Length;
    // if inputPUnicodeString->Length == 0, the while loop will be skiped
    // directly. So, the return value will be 0.
  }

  // 0 > 0 will return false and end the loop
  while (offsetPosition > 0) {
    offsetPosition--;

    if (inputPUnicodeString->Buffer[offsetPosition] == targetWchar) {
      if (isIgnoreTargetWchar == 1) {
        offsetPosition++;  // the next is the beginning of filename
      }
      break;
    }
  }
  return offsetPosition;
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