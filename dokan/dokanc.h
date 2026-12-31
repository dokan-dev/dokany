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

#ifndef DOKANC_H_
#define DOKANC_H_

#include "dokan.h"
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DOKAN_GLOBAL_DEVICE_NAME L"\\\\.\\Dokan_" DOKAN_MAJOR_API_VERSION

#define DOKAN_DRIVER_SERVICE L"Dokan" DOKAN_MAJOR_API_VERSION

#define DOKAN_SERVICE_START 1
#define DOKAN_SERVICE_STOP 2
#define DOKAN_SERVICE_DELETE 3

#ifdef DOKAN_EXPORTING

// Internal process-default log sink implemented in dokan/dokan.c.
BOOL DokanIsDebugLogEnabled(VOID);
VOID DokanLogWriteA(_In_ ULONG Level, _In_z_ LPCSTR Message);
VOID DokanLogWriteW(_In_ ULONG Level, _In_z_ LPCWSTR Message);

#if defined(_MSC_VER) || (defined(__GNUC__) && !defined(__CYGWIN__))

static inline VOID DokanLogPrintVA(_In_ ULONG level, _In_z_ LPCSTR format,
                                   va_list args) {
  const DWORD savedError = GetLastError();
  const char *outputString = format;  // fallback
  char stackBuffer[512];
  char *heapBuffer = NULL;
  va_list countArgs;
  int count;

  va_copy(countArgs, args);
  count = _vscprintf(format, countArgs);
  va_end(countArgs);

  if (count >= 0) {
    size_t capacity = (size_t)count + 1u;
    char *target = stackBuffer;
    if (capacity > sizeof(stackBuffer)) {
      heapBuffer = (char *)malloc(capacity);
      target = heapBuffer;
    }
    if (target != NULL && vsprintf_s(target, capacity, format, args) != -1) {
      outputString = target;
    }
  }
  DokanLogWriteA(level, outputString);
  free(heapBuffer);
  SetLastError(savedError);
}

static inline VOID DokanLogPrintVW(_In_ ULONG level, _In_z_ LPCWSTR format,
                                   va_list args) {
  const DWORD savedError = GetLastError();
  const WCHAR *outputString = format;  // fallback
  WCHAR stackBuffer[256];
  WCHAR *heapBuffer = NULL;
  va_list countArgs;
  int count;

  va_copy(countArgs, args);
  count = _vscwprintf(format, countArgs);
  va_end(countArgs);

  if (count >= 0) {
    size_t capacity = (size_t)count + 1u;
    WCHAR *target = stackBuffer;
    if (capacity > ARRAYSIZE(stackBuffer)) {
      if (capacity <= SIZE_MAX / sizeof(WCHAR)) {
        heapBuffer = (WCHAR *)malloc(capacity * sizeof(WCHAR));
      }
      target = heapBuffer;
    }
    if (target != NULL && vswprintf_s(target, capacity, format, args) != -1) {
      outputString = target;
    }
  }
  DokanLogWriteW(level, outputString);
  free(heapBuffer);
  SetLastError(savedError);
}

static inline VOID DokanLogPrintA(_In_ ULONG level, _In_z_ LPCSTR format, ...) {
  va_list argp;
  va_start(argp, format);
  DokanLogPrintVA(level, format, argp);
  va_end(argp);
}

static inline VOID DokanLogPrintW(_In_ ULONG level, _In_z_ LPCWSTR format,
                                  ...) {
  va_list argp;
  va_start(argp, format);
  DokanLogPrintVW(level, format, argp);
  va_end(argp);
}

static inline VOID DokanDbgPrint(_In_z_ LPCSTR format, ...) {
  va_list argp;
  va_start(argp, format);
  DokanLogPrintVA(DOKAN_LOG_LEVEL_ERROR, format, argp);
  va_end(argp);
}

static inline VOID DokanDbgPrintW(_In_z_ LPCWSTR format, ...) {
  va_list argp;
  va_start(argp, format);
  DokanLogPrintVW(DOKAN_LOG_LEVEL_ERROR, format, argp);
  va_end(argp);
}

#if defined(_MSC_VER)

#define DbgPrint(...)                                                 \
  do {                                                                \
    if (DokanIsDebugLogEnabled()) {                                   \
      DokanLogPrintA(DOKAN_LOG_LEVEL_DEBUG, __VA_ARGS__);             \
    }                                                                 \
  }                                                                   \
  __pragma(warning(push)) __pragma(warning(disable : 4127)) while (0) \
      __pragma(warning(pop))

#define DbgPrintW(...)                                                \
  do {                                                                \
    if (DokanIsDebugLogEnabled()) {                                   \
      DokanLogPrintW(DOKAN_LOG_LEVEL_DEBUG, __VA_ARGS__);             \
    }                                                                 \
  }                                                                   \
  __pragma(warning(push)) __pragma(warning(disable : 4127)) while (0) \
      __pragma(warning(pop))

#elif defined(__GNUC__)

#define DbgPrint(format, ...)                                       \
  do {                                                              \
    if (DokanIsDebugLogEnabled()) {                                 \
      DokanLogPrintA(DOKAN_LOG_LEVEL_DEBUG, format, ##__VA_ARGS__); \
    }                                                               \
  } while (0)

#define DbgPrintW(format, ...)                                      \
  do {                                                              \
    if (DokanIsDebugLogEnabled()) {                                 \
      DokanLogPrintW(DOKAN_LOG_LEVEL_DEBUG, format, ##__VA_ARGS__); \
    }                                                               \
  } while (0)

#endif  // defined(_MSC_VER)

#endif  // defined(_MSC_VER) || (defined(__GNUC__) && !defined(__CYGWIN__))

#endif  // DOKAN_EXPORTING

#ifndef NT_SUCCESS
#define NT_SUCCESS(Status) (((NTSTATUS)(Status)) >= 0)
#endif

/*
 * Non-SDK control exports.
 *
 * The six functions below are exported from dokan3.dll with PRIVATE in
 * dokan/dokan.def, so they are intentionally omitted from the dokan3.lib import
 * library and are not part of the public SDK (dokanc.h is not installed).
 * External callers such as dokanctl must resolve them at runtime via
 * GetProcAddress rather than linking against dokan3.lib.
 */

/**
 * \brief Create and start a Windows service.
 *
 * Non-SDK PRIVATE export of dokan3.dll (omitted from dokan3.lib); resolve at
 * runtime via GetProcAddress. Used by dokanctl to install the Dokan driver.
 */
BOOL DOKANAPI DokanServiceInstall(LPCWSTR ServiceName, DWORD ServiceType,
                                  LPCWSTR ServiceFullPath);

/**
 * \brief Stop and delete a Windows service.
 *
 * Non-SDK PRIVATE export of dokan3.dll (omitted from dokan3.lib); resolve at
 * runtime via GetProcAddress. Used by dokanctl to remove the Dokan driver.
 */
BOOL DOKANAPI DokanServiceDelete(LPCWSTR ServiceName);

/**
 * \brief Request a clean unload of the Dokan kernel driver without rebooting.
 *
 * Non-SDK PRIVATE export of dokan3.dll (omitted from dokan3.lib); resolve at
 * runtime via GetProcAddress.
 *
 * Requires an elevated caller and opens the SCM service handle before sending
 * FSCTL_UNLOAD so failures prior to the request leave the driver untouched.
 * Fails with ERROR_BUSY while any mount, disk handle, extra control handle, or
 * driver work item remains active, or with ERROR_FILE_NOT_FOUND when the driver
 * is already stopped. Waits up to 5000 ms for the driver service to report
 * SERVICE_STOPPED; if this function returns FALSE with ERROR_TIMEOUT (or a
 * QueryServiceStatus error) after FSCTL_UNLOAD succeeds, teardown is already
 * committed and a reboot may still be required if an external filter prevents
 * the driver from unloading. While the driver is draining before
 * SERVICE_STOPPED, opening the global control device fails with
 * ERROR_FILE_NOT_FOUND or ERROR_ACCESS_DENIED. After SERVICE_STOPPED is
 * reported, image unmap may still be finishing after the driver object name is
 * unlinked; during that brief window, StartServiceW can fail with
 * ERROR_FILE_NOT_FOUND (even while the driver binary remains on disk),
 * ERROR_SERVICE_ALREADY_RUNNING, or ERROR_SERVICE_START_HANG, and replacing the
 * driver binary can fail with ERROR_SHARING_VIOLATION. Because
 * teardown completes via ZwUnloadDriver rather than SERVICE_CONTROL_STOP, SCM
 * reports WIN32_EXIT_CODE 31 (ERROR_GEN_FAILURE) while stopped. A plain stop
 * request (such as "sc stop") marks the control devices unload-pending without
 * unloading the driver and prevents subsequent DokanDriverUnload calls from
 * opening the global device.
 */
BOOL DOKANAPI DokanDriverUnload(VOID);

/**
 * \brief Install dokan network provider.
 *
 * Non-SDK PRIVATE export of dokan3.dll (omitted from dokan3.lib); resolve at
 * runtime via GetProcAddress. Used by dokanctl.
 */
BOOL DOKANAPI DokanNetworkProviderInstall(VOID);

/**
 * \brief Uninstall dokan network provider.
 *
 * Non-SDK PRIVATE export of dokan3.dll (omitted from dokan3.lib); resolve at
 * runtime via GetProcAddress. Used by dokanctl.
 */
BOOL DOKANAPI DokanNetworkProviderUninstall(VOID);

/**
 * \brief Change the current debug log level in the driver.
 *
 * Non-SDK PRIVATE export of dokan3.dll (omitted from dokan3.lib); resolve at
 * runtime via GetProcAddress. See DOKAN_DEBUG_* in sys/public.h for the valid
 * mode bits.
 */
BOOL DOKANAPI DokanSetDebugMode(ULONG Mode);

// Function-pointer typedefs for GetProcAddress callers of the six PRIVATE
// control exports above (checked against the prototypes in dokan/dokan.c).
// Uses __stdcall directly because DOKANAPI includes __declspec(dllimport)
// outside DOKAN_EXPORTING.
typedef BOOL(__stdcall *DOKAN_SERVICE_INSTALL_FN)(LPCWSTR ServiceName,
                                                  DWORD ServiceType,
                                                  LPCWSTR ServiceFullPath);
typedef BOOL(__stdcall *DOKAN_SERVICE_DELETE_FN)(LPCWSTR ServiceName);
typedef BOOL(__stdcall *DOKAN_DRIVER_UNLOAD_FN)(VOID);
typedef BOOL(__stdcall *DOKAN_NETWORK_PROVIDER_INSTALL_FN)(VOID);
typedef BOOL(__stdcall *DOKAN_NETWORK_PROVIDER_UNINSTALL_FN)(VOID);
typedef BOOL(__stdcall *DOKAN_SET_DEBUG_MODE_FN)(ULONG Mode);

#ifdef __cplusplus
}
#endif

#endif // DOKANC_H_
