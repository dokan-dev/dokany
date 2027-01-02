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

#ifndef LOG_H_
#define LOG_H_

#include <ntifs.h>

#include "../public.h"

// Build-time override for the initial g_Debug mask (see DOKAN_DEBUG_* in
// public.h).
#ifndef DOKAN_INITIAL_DEBUG_MODE
#define DOKAN_INITIAL_DEBUG_MODE DOKAN_DEBUG_DEFAULT
#endif

// Active DOKAN_DEBUG_* bitmask. Updated atomically via InterlockedExchange in
// FSCTL_SET_DEBUG_MODE and read via ReadNoFence.
extern volatile ULONG g_Debug;

FORCEINLINE ULONG DokanGetDebugMode(VOID) {
  return (ULONG)ReadNoFence((const volatile LONG *)&g_Debug);
}

// Internal cached driver log message payload. Outbound DOKAN_IRP_LOG_MESSAGE
// wire frames carry raw CHAR bytes described by EVENT_CONTEXT.Operation.Log.
typedef struct _DOKAN_LOG_MESSAGE {
  ULONG MessageLength;
  CHAR Message[1];
} DOKAN_LOG_MESSAGE, *PDOKAN_LOG_MESSAGE;

typedef struct _DOKAN_LOG_ENTRY {
  LIST_ENTRY ListEntry;
  PVOID Vcb;
  DOKAN_LOG_MESSAGE Log;
} DOKAN_LOG_ENTRY, *PDOKAN_LOG_ENTRY;

typedef struct _DOKAN_LOG_CACHE {
  LONG NumberOfCachedEntries;
  ERESOURCE Resource;
  LIST_ENTRY Log;
} DOKAN_LOG_CACHE, *PDOKAN_LOG_CACHE;

// Maximum number of entries retained in the global driver log cache, and
// maximum number of DOKAN_IRP_LOG_MESSAGE events queued per DCB NotifyEvent.
#define DOKAN_LOG_MAX_ENTRY_CACHED 1024

// Global cache for driver global and specific volume logs.
extern DOKAN_LOG_CACHE g_DokanLogEntryList;

// Push log into the global log entry cache list.
VOID PushDokanLogEntry(_In_opt_ PVOID RequestContext,
                       _In_ PCSTR Format, ...);

// Remove all logs attached to a specific volume from the global cache.
VOID CleanDokanLogEntry(_In_ PVOID Vcb);

// Whether driver log caching is active (at least one logging volume exists).
// Used as an early check to avoid computing log arguments when caching is off.
BOOLEAN IsLogCacheEnabled(VOID);

// Increment the active volume count for driver log caching (paired once per
// mount via Dcb->LogCacheCounted), enabling caching on 0 -> 1. Must be called
// at <= APC_LEVEL.
_IRQL_requires_max_(APC_LEVEL) VOID IncrementVcbLogCacheCount(VOID);

// Decrement the active volume count for driver log caching (paired once per
// mount via Dcb->LogCacheCounted). On 1 -> 0, disables caching and drains
// cached global (Vcb == NULL) entries. Must be called at <= APC_LEVEL.
_IRQL_requires_max_(APC_LEVEL) VOID DecrementVcbLogCacheCount(VOID);

// Disable driver log caching, free any queued entries, and delete the global
// log cache resource. Must be called at PASSIVE_LEVEL during DriverUnload or
// DriverEntry failure cleanup with no subsequent cached logs.
VOID DokanShutdownLogCache(VOID);

// Stringify variable name
#define STR(x) #x

// Build-time override for the KdPrintEx log prefix.
#ifndef DOKAN_DRIVER_NAME_STR
#define DOKAN_DRIVER_NAME_STR "dokan3"
#endif

// Main print function which should not be used directly.
// Uses __VA_OPT__ (supported by MSVC's conforming preprocessor under /std:c11).
// Guarded by #if DBG because KdPrintEx expands to nothing when !DBG; skipping
// DokanGetDebugMode() avoids an un-eliminable volatile load in Release builds.
#if DBG
// Returns TRUE when a narrow printf-style format string contains a Unicode
// conversion specifier (%C, %S, %lc, %ls, %lC, %lS, %lZ, or %w*). Strictly
// non-paged so DDbgPrint can skip KdPrintEx for wide formats above
// PASSIVE_LEVEL (per the WDK DbgPrintEx IRQL contract).
_IRQL_requires_max_(HIGH_LEVEL) BOOLEAN
    DokanDbgFormatHasWideSpecifier(_In_z_ PCSTR Format);

#define DOKAN_DBG_PRINT_AT_IRQL(Irql, Format, ...)                            \
  do {                                                                        \
    if (DokanGetDebugMode() != 0u &&                                          \
        ((Irql) == PASSIVE_LEVEL ||                                           \
         !DokanDbgFormatHasWideSpecifier("[" DOKAN_DRIVER_NAME_STR "]" Format \
                                         "\n"))) {                            \
      KdPrintEx((DPFLTR_IHVDRIVER_ID, DPFLTR_TRACE_LEVEL,                     \
                 "[" DOKAN_DRIVER_NAME_STR "]" Format "\n" __VA_OPT__(, )     \
                     __VA_ARGS__));                                           \
    }                                                                         \
  } while (0)

#define DDbgPrint(Format, ...) \
  DOKAN_DBG_PRINT_AT_IRQL(KeGetCurrentIrql(), Format __VA_OPT__(, ) __VA_ARGS__)
#else
#define DOKAN_DBG_PRINT_AT_IRQL(Irql, Format, ...) ((void)0)
#define DDbgPrint(Format, ...) ((void)0)
#endif

#define DOKAN_PUSH_LOG(RequestContext, Format, ...)                          \
  {                                                                          \
    LARGE_INTEGER SysTime;                                                   \
    LARGE_INTEGER LocalTime;                                                 \
    TIME_FIELDS TimeFields;                                                  \
    KeQuerySystemTimePrecise(&SysTime);                                      \
    ExSystemTimeToLocalTime(&SysTime, &LocalTime);                           \
    RtlTimeToTimeFields(&LocalTime, &TimeFields);                            \
    PushDokanLogEntry(RequestContext, "[%02d:%02d:%02d.%03d]" Format,        \
                      TimeFields.Hour, TimeFields.Minute, TimeFields.Second, \
                      TimeFields.Milliseconds __VA_OPT__(, ) __VA_ARGS__);   \
  }

// Log and push to the cache the log message
#define DOKAN_CACHED_LOG(RequestContext, Format, ...)                   \
  {                                                                     \
    KIRQL Kirql = KeGetCurrentIrql();                                   \
    DOKAN_DBG_PRINT_AT_IRQL(Kirql, "[%d]" Format,                       \
                            Kirql __VA_OPT__(, ) __VA_ARGS__);          \
    if (Kirql == PASSIVE_LEVEL && IsLogCacheEnabled()) {                \
      DOKAN_PUSH_LOG(RequestContext, Format __VA_OPT__(, ) __VA_ARGS__) \
    }                                                                   \
  }

// Log without caching the message. Must be only used for logging during the log
// caching workflow.
#define DOKAN_NO_CACHE_LOG(Format)                                      \
  {                                                                     \
    DDbgPrint("[%d]" DOKAN_LOG_HEADER ": " Format, KeGetCurrentIrql()); \
  }

// Debug print header that should always be used by the print function.
#define DOKAN_LOG_HEADER "[" __FUNCTION__ "]"

// Internal formating log function.
#define DOKAN_LOG_INTERNAL(RequestContext, Format, ...)                  \
  if (!RequestContext || !RequestContext->DoNotLogActivity) {            \
    DOKAN_CACHED_LOG(RequestContext,                                     \
                     DOKAN_LOG_HEADER Format __VA_OPT__(, ) __VA_ARGS__) \
  }

// Default log function.
#define DOKAN_LOG(Format)                                           \
  do {                                                              \
    PREQUEST_CONTEXT dRequestContext = NULL;                        \
    DOKAN_CACHED_LOG(dRequestContext, DOKAN_LOG_HEADER ": " Format) \
  } while (0)

// Default log function with variable params.
#define DOKAN_LOG_(Format, ...)                                \
  do {                                                         \
    PREQUEST_CONTEXT dRequestContext = NULL;                   \
    DOKAN_LOG_INTERNAL(dRequestContext,                        \
                       ": " Format __VA_OPT__(, ) __VA_ARGS__) \
  } while (0)

// Logging function that should be used in an Irp context.
#define DOKAN_LOG_FINE_IRP(RequestContext, Format, ...)                       \
  DOKAN_LOG_INTERNAL(RequestContext, "[%p]: " Format,                         \
                     (RequestContext ? RequestContext->Irp : 0)__VA_OPT__(, ) \
                         __VA_ARGS__)

// Logging function that should be used in an VCB context.
#define DOKAN_LOG_VCB(dVcb, Format, ...)                        \
  do {                                                          \
    REQUEST_CONTEXT vcbRequestContext;                          \
    RtlZeroMemory(&vcbRequestContext, sizeof(REQUEST_CONTEXT)); \
    vcbRequestContext.DoNotLogActivity = FALSE;                 \
    vcbRequestContext.Vcb = (dVcb);                             \
    vcbRequestContext.Dcb = (dVcb)->Dcb;                        \
    DOKAN_LOG_INTERNAL((&vcbRequestContext),                    \
                       ": " Format __VA_OPT__(, ) __VA_ARGS__)  \
  } while (0)

// Only allow logging events that are not pulling events to avoid unnecessary log
// flood
#define DOKAN_DENIED_LOG_EVENT(IrpSp)                                          \
  (IrpSp->MajorFunction == IRP_MJ_FILE_SYSTEM_CONTROL &&                       \
   IrpSp->MinorFunction == IRP_MN_USER_FS_REQUEST &&                           \
   IrpSp->Parameters.FileSystemControl.FsControlCode ==                        \
       FSCTL_EVENT_PROCESS_N_PULL)

// Log the Irp FSCTL or IOCTL Control code.
#define DOKAN_LOG_IOCTL(RequestContext, ControlCode, format, ...)   \
  do {                                                              \
    if (!RequestContext->DoNotLogActivity) {                        \
      DOKAN_LOG_INTERNAL(                                           \
          RequestContext, "[%p][%s]: " format, RequestContext->Irp, \
          DokanGetIoctlStr(ControlCode) __VA_OPT__(, ) __VA_ARGS__) \
    }                                                               \
  } while (0)

// Log the whole Irp informations.
#define DOKAN_LOG_MJ_IRP(RequestContext, Format, ...)                   \
  DOKAN_LOG_INTERNAL(                                                   \
      RequestContext, "[%p][%s][%s][%s]: " Format, RequestContext->Irp, \
      DokanGetIdTypeStr(RequestContext->DeviceObject->DeviceExtension), \
      DokanGetMajorFunctionStr(RequestContext->IrpSp->MajorFunction),   \
      DokanGetMinorFunctionStr(RequestContext->IrpSp->MajorFunction,    \
                               RequestContext->IrpSp->MinorFunction)    \
          __VA_OPT__(, ) __VA_ARGS__)

// Log the Irp at dispatch time.
#define DOKAN_LOG_BEGIN_MJ(RequestContext)                                     \
  DOKAN_LOG_MJ_IRP(RequestContext, "Begin ProcessId=%lu",                      \
                   RequestContext->ProcessId)

// Log the Irp on exit of the dispatch. When DoNotComplete is set or Status is
// STATUS_PENDING, IRP ownership has already transferred and a racing
// completion, close, and unmount may have freed Vcb, so emit DDbgPrint only
// using the stack-copied Irp pointer value (avoiding PushDokanLogEntry's Vcb
// dereference and avoiding flooding the global Vcb == NULL log cache).
#define DOKAN_LOG_END_MJ(RequestContext, Status)                               \
  do {                                                                         \
    if ((RequestContext)->DoNotComplete) {                                     \
      if (!(RequestContext)->DoNotLogActivity) {                               \
        DDbgPrint("[%d]" DOKAN_LOG_HEADER "[%p]: End - Irp not completed %s",  \
                  KeGetCurrentIrql(), (RequestContext)->Irp,                   \
                  DokanGetNTSTATUSStr(Status));                                \
      }                                                                        \
    } else if ((Status) == STATUS_PENDING) {                                   \
      if (!(RequestContext)->DoNotLogActivity) {                               \
        DDbgPrint("[%d]" DOKAN_LOG_HEADER "[%p]: End - Irp is marked pending", \
                  KeGetCurrentIrql(), (RequestContext)->Irp);                  \
      }                                                                        \
    } else {                                                                   \
      DOKAN_LOG_FINE_IRP((RequestContext), "End - %s Information=%llx",        \
                         DokanGetNTSTATUSStr(Status),                          \
                         (RequestContext)->Irp->IoStatus.Information);         \
      DokanCompleteIrpRequest((RequestContext)->Irp, (Status));                \
    }                                                                          \
  } while (0)

// Return the NTSTATUS define string name.
PCHAR DokanGetNTSTATUSStr(NTSTATUS Status);
// Return Identifier Type string name.
PCHAR DokanGetIdTypeStr(__in VOID *Id);
// Return IRP Major function string name.
PCHAR DokanGetMajorFunctionStr(UCHAR MajorFunction);
// Return IRP Minor function string name.
PCHAR DokanGetMinorFunctionStr(UCHAR MajorFunction, UCHAR MinorFunction);
// Return File Information class string name.
PCHAR DokanGetFileInformationClassStr(
    FILE_INFORMATION_CLASS FileInformationClass);
// Return Fs Information class string name.
PCHAR DokanGetFsInformationClassStr(FS_INFORMATION_CLASS FsInformationClass);
// Return NtCreateFile Information string name.
PCHAR DokanGetCreateInformationStr(ULONG_PTR Information);

// Return IOCTL string name.
PCHAR DokanGetIoctlStr(ULONG ControlCode);

typedef struct _DOKAN_LOGGER {
  PDRIVER_OBJECT DriverObject;
  UCHAR MajorFunctionCode;

} DOKAN_LOGGER, *PDOKAN_LOGGER;

#define DOKAN_INIT_LOGGER(logger, driverObject, majorFunctionCode) \
  DOKAN_LOGGER logger;                                             \
  logger.DriverObject = driverObject;                              \
  logger.MajorFunctionCode = majorFunctionCode;

// Logs an error to the Windows event log, even in production, with the given
// status, and returns the status passed in.
NTSTATUS DokanLogError(__in PDOKAN_LOGGER Logger, __in NTSTATUS Status,
                       __in LPCTSTR Format, ...);

// Logs an informational message to the Windows event log, even in production.
VOID DokanLogInfo(__in PDOKAN_LOGGER Logger, __in LPCTSTR Format, ...);

// A compact stack trace that can be easily logged.
typedef struct _DokanBackTrace {
  // The full address of a point-of-reference instruction near where the logging
  // occurs. One should be able to find this instruction in the disassembly of
  // the driver by seeing the log message content aside from this value. This
  // value then tells you the absolute address of that instruction at runtime.
  ULONG64 Address;

  // Three return addresses truncated to their lowest 20 bits. The lowest 20
  // bits of this value is the most distant return address, the next 20 bits are
  // the next frame up, etc. To find each of the 3 instructions referenced here,
  // one replaces the lowest 20 bits of Ip.
  ULONG64 ReturnAddresses;
} DokanBackTrace, *PDokanBackTrace;

// Captures a trace where Address is the full address of the call site
// instruction after the DokanCaptureBackTrace call, and ReturnAddresses
// indicates the 3 return addresses below that.
VOID DokanCaptureBackTrace(__out PDokanBackTrace Trace);

#endif  // LOG_H_
