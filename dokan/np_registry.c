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

#include "dokan.h"

#include <winnetwk.h>
#include <npapi.h>

#include "np_registry.h"

#define DOKAN_NP_SERVICE_NAME L"dokan" DOKAN_MAJOR_API_VERSION
#define DOKAN_NP_PROVIDER_KEY                                                  \
  L"System\\CurrentControlSet\\Services"                                       \
  L"\\" DOKAN_NP_SERVICE_NAME L"\\NetworkProvider"
#define DOKAN_NP_DEVICE_NAME                                                   \
  L"\\Device\\DokanRedirector" DOKAN_MAJOR_API_VERSION
#define DOKAN_NP_PATH                                                          \
  L"%SystemRoot%\\System32\\dokannp" DOKAN_MAJOR_API_VERSION L".dll"
#define DOKAN_NP_ORDER_KEY                                                     \
  L"System\\CurrentControlSet\\Control\\NetworkProvider\\Order"
#define DOKAN_NP_HWORDER_KEY                                                   \
  L"System\\CurrentControlSet\\Control\\NetworkProvider\\HwOrder"
#define DOKAN_NP_ORDER_VALUE L"ProviderOrder"
// Legacy Dokan 2.x claims every UNC path in NPGetResourceInformation, so
// Dokan3 must precede Dokan2 when both are installed side by side.
#define DOKAN_NP_LEGACY_V2_NAME L"Dokan2"

// Largest ProviderOrder value accepted, in bytes and WCHARs.
#define DOKAN_NP_MAX_ORDER_BYTES (1024 * 1024)
#define DOKAN_NP_MAX_ORDER_CHARS (DOKAN_NP_MAX_ORDER_BYTES / sizeof(WCHAR))

static SIZE_T NpRegBoundedLength(LPCWSTR Text, SIZE_T Max) {
  SIZE_T length = 0;
  if (Text != NULL) {
    while (length < Max && Text[length] != L'\0') {
      ++length;
    }
  }
  return length;
}

static BOOL NpRegIsBlank(WCHAR Char) { return Char == L' ' || Char == L'\t'; }

static VOID NpRegTrim(LPCWSTR *Token, SIZE_T *Length) {
  while (*Length > 0 && NpRegIsBlank((*Token)[0])) {
    ++*Token;
    --*Length;
  }
  while (*Length > 0 && NpRegIsBlank((*Token)[*Length - 1])) {
    --*Length;
  }
}

static BOOL NpRegTrimmedEquals(LPCWSTR Token, SIZE_T Length, LPCWSTR Provider,
                               SIZE_T ProviderLength) {
  return Length > 0 && Length == ProviderLength &&
         CompareStringOrdinal(Token, (int)Length, Provider, (int)ProviderLength,
                              /*bIgnoreCase=*/TRUE) == CSTR_EQUAL;
}

static BOOL NpRegTokenEquals(LPCWSTR Token, SIZE_T Length, LPCWSTR Provider,
                             SIZE_T ProviderLength) {
  NpRegTrim(&Token, &Length);
  return NpRegTrimmedEquals(Token, Length, Provider, ProviderLength);
}

// A provider name is a single non-blank token.
static BOOL NpRegIsValidProvider(LPCWSTR Provider, SIZE_T *Length) {
  SIZE_T length = NpRegBoundedLength(Provider, DOKAN_NP_MAX_ORDER_CHARS + 1);
  if (length == 0 || length > DOKAN_NP_MAX_ORDER_CHARS) {
    return FALSE;
  }
  for (SIZE_T i = 0; i < length; ++i) {
    if (Provider[i] == L',' || NpRegIsBlank(Provider[i])) {
      return FALSE;
    }
  }
  *Length = length;
  return TRUE;
}

static LPWSTR NpRegAllocString(SIZE_T Length) {
  return (LPWSTR)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                           (Length + 1) * sizeof(WCHAR));
}

static VOID NpRegAppend(LPWSTR Destination, SIZE_T *Position, LPCWSTR Source,
                        SIZE_T Length) {
  for (SIZE_T i = 0; i < Length; ++i) {
    Destination[*Position + i] = Source[i];
  }
  *Position += Length;
}

VOID DokanProviderOrderFree(LPWSTR Order) {
  if (Order != NULL) {
    HeapFree(GetProcessHeap(), 0, Order);
  }
}

DWORD DokanProviderOrderAddBefore(LPCWSTR Order, LPCWSTR Provider,
                                  LPCWSTR BeforeProvider, LPWSTR *NewOrder) {
  SIZE_T providerLength = 0;
  SIZE_T beforeLength = 0;
  if (NewOrder == NULL) {
    return ERROR_INVALID_PARAMETER;
  }
  *NewOrder = NULL;
  if (!NpRegIsValidProvider(Provider, &providerLength)) {
    return ERROR_INVALID_PARAMETER;
  }
  if (BeforeProvider != NULL &&
      !NpRegIsValidProvider(BeforeProvider, &beforeLength)) {
    return ERROR_INVALID_PARAMETER;
  }
  if (Order == NULL) {
    Order = L"";
  }
  SIZE_T orderLength = NpRegBoundedLength(Order, DOKAN_NP_MAX_ORDER_CHARS + 1);
  if (orderLength > DOKAN_NP_MAX_ORDER_CHARS) {
    return ERROR_INVALID_DATA;
  }

  BOOL hasInsert = FALSE;
  SIZE_T insertAt = 0;
  SIZE_T start = 0;
  for (SIZE_T i = 0; i <= orderLength; ++i) {
    if (i == orderLength || Order[i] == L',') {
      SIZE_T tokenLength = i - start;
      if (NpRegTokenEquals(Order + start, tokenLength, Provider,
                           providerLength)) {
        return ERROR_SUCCESS;
      }
      if (!hasInsert && BeforeProvider != NULL &&
          NpRegTokenEquals(Order + start, tokenLength, BeforeProvider,
                           beforeLength)) {
        hasInsert = TRUE;
        insertAt = start;
      }
      start = i + 1;
    }
  }

  if (hasInsert) {
    if (orderLength + providerLength + 1 > DOKAN_NP_MAX_ORDER_CHARS) {
      return ERROR_INVALID_DATA;
    }
    LPWSTR result = NpRegAllocString(orderLength + providerLength + 1);
    if (result == NULL) {
      return ERROR_NOT_ENOUGH_MEMORY;
    }
    SIZE_T position = 0;
    NpRegAppend(result, &position, Order, insertAt);
    NpRegAppend(result, &position, Provider, providerLength);
    NpRegAppend(result, &position, L",", 1);
    NpRegAppend(result, &position, Order + insertAt, orderLength - insertAt);
    result[position] = L'\0';
    *NewOrder = result;
    return ERROR_SUCCESS;
  }

  // Drop trailing separators and blanks so that no empty token is created.
  SIZE_T keep = orderLength;
  while (keep > 0 &&
         (Order[keep - 1] == L',' || NpRegIsBlank(Order[keep - 1]))) {
    --keep;
  }
  SIZE_T newLength = keep + (keep > 0 ? 1 : 0) + providerLength;
  if (newLength > DOKAN_NP_MAX_ORDER_CHARS) {
    return ERROR_INVALID_DATA;
  }
  LPWSTR result = NpRegAllocString(newLength);
  if (result == NULL) {
    return ERROR_NOT_ENOUGH_MEMORY;
  }
  SIZE_T position = 0;
  NpRegAppend(result, &position, Order, keep);
  if (keep > 0) {
    NpRegAppend(result, &position, L",", 1);
  }
  NpRegAppend(result, &position, Provider, providerLength);
  result[position] = L'\0';
  *NewOrder = result;
  return ERROR_SUCCESS;
}

DWORD DokanProviderOrderAdd(LPCWSTR Order, LPCWSTR Provider, LPWSTR *NewOrder) {
  return DokanProviderOrderAddBefore(Order, Provider, NULL, NewOrder);
}

DWORD DokanProviderOrderRemove(LPCWSTR Order, LPCWSTR Provider,
                               LPWSTR *NewOrder) {
  SIZE_T providerLength = 0;
  if (NewOrder == NULL) {
    return ERROR_INVALID_PARAMETER;
  }
  *NewOrder = NULL;
  if (!NpRegIsValidProvider(Provider, &providerLength)) {
    return ERROR_INVALID_PARAMETER;
  }
  if (Order == NULL) {
    return ERROR_SUCCESS;
  }
  SIZE_T orderLength = NpRegBoundedLength(Order, DOKAN_NP_MAX_ORDER_CHARS + 1);
  if (orderLength > DOKAN_NP_MAX_ORDER_CHARS) {
    return ERROR_INVALID_DATA;
  }
  LPWSTR result = NpRegAllocString(orderLength);
  if (result == NULL) {
    return ERROR_NOT_ENOUGH_MEMORY;
  }

  // Keep every other non-empty token, without its surrounding blanks.
  BOOL found = FALSE;
  SIZE_T position = 0;
  SIZE_T start = 0;
  for (SIZE_T i = 0; i <= orderLength; ++i) {
    if (i == orderLength || Order[i] == L',') {
      LPCWSTR trimmed = Order + start;
      SIZE_T trimmedLength = i - start;
      NpRegTrim(&trimmed, &trimmedLength);
      if (NpRegTrimmedEquals(trimmed, trimmedLength, Provider,
                             providerLength)) {
        found = TRUE;
      } else if (trimmedLength > 0) {
        if (position > 0) {
          NpRegAppend(result, &position, L",", 1);
        }
        NpRegAppend(result, &position, trimmed, trimmedLength);
      }
      start = i + 1;
    }
  }

  if (!found) {
    DokanProviderOrderFree(result);
    return ERROR_SUCCESS;
  }
  result[position] = L'\0';
  *NewOrder = result;
  return ERROR_SUCCESS;
}

// Reads the ProviderOrder value as a NUL-terminated string.
static DWORD NpRegReadOrder(HKEY Key, LPWSTR *Value, DWORD *Type) {
  *Value = NULL;
  *Type = REG_SZ;
  // Retry if the value grows between the size query and the read.
  for (int attempt = 0; attempt < 4; ++attempt) {
    DWORD type = 0;
    DWORD size = 0;
    DWORD error =
        RegQueryValueExW(Key, DOKAN_NP_ORDER_VALUE, NULL, &type, NULL, &size);
    if (error != ERROR_SUCCESS) {
      return error;
    }
    if (type != REG_SZ && type != REG_EXPAND_SZ) {
      return ERROR_INVALID_DATATYPE;
    }
    if (size % sizeof(WCHAR) != 0 || size > DOKAN_NP_MAX_ORDER_BYTES) {
      return ERROR_INVALID_DATA;
    }

    // One extra WCHAR guarantees termination of unterminated data.
    LPWSTR buffer = NpRegAllocString(size / sizeof(WCHAR));
    if (buffer == NULL) {
      return ERROR_NOT_ENOUGH_MEMORY;
    }
    DWORD read = size;
    error = RegQueryValueExW(Key, DOKAN_NP_ORDER_VALUE, NULL, &type,
                             (LPBYTE)buffer, &read);
    if (error == ERROR_SUCCESS && type != REG_SZ && type != REG_EXPAND_SZ) {
      error = ERROR_INVALID_DATATYPE;
    }
    if (error == ERROR_SUCCESS && (read % sizeof(WCHAR) != 0 || read > size)) {
      error = ERROR_INVALID_DATA;
    }
    if (error != ERROR_SUCCESS) {
      DokanProviderOrderFree(buffer);
      if (error == ERROR_MORE_DATA) {
        continue;
      }
      return error;
    }
    buffer[read / sizeof(WCHAR)] = L'\0';
    *Value = buffer;
    *Type = type;
    return ERROR_SUCCESS;
  }
  return ERROR_MORE_DATA;
}

static DWORD NpRegSetString(HKEY Key, LPCWSTR Name, DWORD Type, LPCWSTR Value) {
  SIZE_T length = NpRegBoundedLength(Value, DOKAN_NP_MAX_ORDER_CHARS + 1);
  if (length > DOKAN_NP_MAX_ORDER_CHARS) {
    return ERROR_INVALID_DATA;
  }
  return RegSetValueExW(Key, Name, 0, Type, (const BYTE *)Value,
                        (DWORD)((length + 1) * sizeof(WCHAR)));
}

// Updates an existing HwOrder\ProviderOrder string value on a best-effort
// basis. Never creates a missing HwOrder value and never blocks install or
// uninstall when HwOrder is absent or malformed.
static VOID NpUpdateOptionalHwOrder(HKEY Root, BOOL Add) {
  HKEY hwKey = NULL;
  if (RegOpenKeyExW(Root, DOKAN_NP_HWORDER_KEY, 0,
                    KEY_QUERY_VALUE | KEY_SET_VALUE, &hwKey) != ERROR_SUCCESS) {
    return;
  }
  LPWSTR order = NULL;
  DWORD type = REG_SZ;
  if (NpRegReadOrder(hwKey, &order, &type) == ERROR_SUCCESS) {
    LPWSTR newOrder = NULL;
    DWORD error =
        Add ? DokanProviderOrderAddBefore(order, DOKAN_NP_NAME,
                                          DOKAN_NP_LEGACY_V2_NAME, &newOrder)
            : DokanProviderOrderRemove(order, DOKAN_NP_NAME, &newOrder);
    if (error == ERROR_SUCCESS && newOrder != NULL) {
      (void)NpRegSetString(hwKey, DOKAN_NP_ORDER_VALUE, type, newOrder);
    }
    DokanProviderOrderFree(newOrder);
    DokanProviderOrderFree(order);
  }
  RegCloseKey(hwKey);
}

static DWORD NpComputeInstallOrder(HKEY OrderKey, LPWSTR *NewOrder,
                                   DWORD *Type) {
  *NewOrder = NULL;
  DWORD type = REG_SZ;
  LPWSTR order = NULL;
  DWORD error = NpRegReadOrder(OrderKey, &order, &type);
  if (error == ERROR_FILE_NOT_FOUND) {
    // A missing ProviderOrder value under Order is treated as an empty list.
    error = ERROR_SUCCESS;
  }
  if (error == ERROR_SUCCESS) {
    error = DokanProviderOrderAddBefore(order, DOKAN_NP_NAME,
                                        DOKAN_NP_LEGACY_V2_NAME, NewOrder);
  }
  if (Type != NULL) {
    *Type = type;
  }
  DokanProviderOrderFree(order);
  return error;
}

DWORD DokanNetworkProviderInstallAt(HKEY Root) {
  if (Root == NULL) {
    return ERROR_INVALID_HANDLE;
  }

  // Validate the primary Order list before mutating any key so a missing or
  // malformed Order value leaves the registry untouched.
  HKEY orderKey = NULL;
  DWORD error = RegOpenKeyExW(Root, DOKAN_NP_ORDER_KEY, 0,
                              KEY_QUERY_VALUE | KEY_SET_VALUE, &orderKey);
  if (error != ERROR_SUCCESS) {
    return error;
  }

  LPWSTR probeOrder = NULL;
  error = NpComputeInstallOrder(orderKey, &probeOrder, NULL);
  DokanProviderOrderFree(probeOrder);
  if (error != ERROR_SUCCESS) {
    RegCloseKey(orderKey);
    return error;
  }

  HKEY key = NULL;
  error =
      RegCreateKeyExW(Root, DOKAN_NP_PROVIDER_KEY, 0, NULL,
                      REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, NULL, &key, NULL);
  if (error == ERROR_SUCCESS) {
    DWORD providerClass = WN_NETWORK_CLASS;
    error = NpRegSetString(key, L"DeviceName", REG_SZ, DOKAN_NP_DEVICE_NAME);
    if (error == ERROR_SUCCESS) {
      error = NpRegSetString(key, L"Name", REG_SZ, DOKAN_NP_NAME);
    }
    if (error == ERROR_SUCCESS) {
      error =
          NpRegSetString(key, L"ProviderPath", REG_EXPAND_SZ, DOKAN_NP_PATH);
    }
    if (error == ERROR_SUCCESS) {
      error =
          RegSetValueExW(key, L"Class", 0, REG_DWORD,
                         (const BYTE *)&providerClass, sizeof(providerClass));
    }
    RegCloseKey(key);
  }

  // Re-read and update Order only after the provider key exists so MPR never
  // sees Dokan3 before its metadata is written, while minimizing the read/write
  // race window.
  if (error == ERROR_SUCCESS) {
    LPWSTR newOrder = NULL;
    DWORD type = REG_SZ;
    error = NpComputeInstallOrder(orderKey, &newOrder, &type);
    if (error == ERROR_SUCCESS && newOrder != NULL) {
      error = NpRegSetString(orderKey, DOKAN_NP_ORDER_VALUE, type, newOrder);
    }
    DokanProviderOrderFree(newOrder);
  }
  RegCloseKey(orderKey);

  if (error == ERROR_SUCCESS) {
    NpUpdateOptionalHwOrder(Root, /*Add=*/TRUE);
  }
  return error;
}

DWORD DokanNetworkProviderUninstallAt(HKEY Root) {
  if (Root == NULL) {
    return ERROR_INVALID_HANDLE;
  }

  // Remove Dokan3 from Order before deleting the provider key. If a foreign
  // ProviderOrder value is missing or malformed, leave it untouched and finish
  // removing Dokan's own key so MSI uninstall cannot become trapped.
  DWORD orderError = ERROR_SUCCESS;
  HKEY orderKey = NULL;
  DWORD openError = RegOpenKeyExW(Root, DOKAN_NP_ORDER_KEY, 0,
                                  KEY_QUERY_VALUE | KEY_SET_VALUE, &orderKey);
  if (openError == ERROR_SUCCESS) {
    LPWSTR order = NULL;
    DWORD type = REG_SZ;
    DWORD readError = NpRegReadOrder(orderKey, &order, &type);
    if (readError == ERROR_SUCCESS) {
      LPWSTR newOrder = NULL;
      DWORD removeError =
          DokanProviderOrderRemove(order, DOKAN_NP_NAME, &newOrder);
      if (removeError == ERROR_SUCCESS && newOrder != NULL) {
        orderError =
            NpRegSetString(orderKey, DOKAN_NP_ORDER_VALUE, type, newOrder);
      } else if (removeError != ERROR_SUCCESS) {
        orderError = removeError;
      }
      DokanProviderOrderFree(newOrder);
      DokanProviderOrderFree(order);
    } else if (readError != ERROR_FILE_NOT_FOUND &&
               readError != ERROR_INVALID_DATATYPE &&
               readError != ERROR_INVALID_DATA) {
      orderError = readError;
    }
    RegCloseKey(orderKey);
  } else if (openError != ERROR_FILE_NOT_FOUND) {
    orderError = openError;
  }

  NpUpdateOptionalHwOrder(Root, /*Add=*/FALSE);

  DWORD deleteError = RegDeleteKeyW(Root, DOKAN_NP_PROVIDER_KEY);
  if (deleteError == ERROR_FILE_NOT_FOUND) {
    deleteError = ERROR_SUCCESS;
  }
  return orderError != ERROR_SUCCESS ? orderError : deleteError;
}
