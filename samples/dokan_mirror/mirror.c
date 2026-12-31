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
 * mirror.c - CLI entry point and Dokan mount lifecycle (Dokan entry layer)
 *
 * Layer: Dokan entry point and shared mount configuration.
 *
 * Parses command-line options, initializes DOKAN_OPTIONS, enables optional
 * process privileges (SE_SECURITY_NAME for SACL operations,
 * SE_MANAGE_VOLUME_NAME for FileValidDataLengthInformation, and
 * SE_IMPERSONATE_NAME when /p is enabled), registers the console Ctrl+C unmount
 * handler, and drives DokanInit / DokanMain / DokanShutdown. All filesystem
 * callbacks live in mirror_operations.c.
 */

#include "mirror.h"
#include "mirror_operations.h"
#include "mirror_path.h"
#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>
#include <wctype.h>
#include <winbase.h>

BOOL g_UseStdErr;
BOOL g_DebugMode;
BOOL g_CaseSensitive;
BOOL g_HasSeSecurityPrivilege;
BOOL g_ImpersonateCallerUser;
WCHAR g_VolumeName[MIRROR_VOLUME_NAME_CAPACITY] = L"DOKAN";

static WCHAR gMountPoint[DOKAN_MAX_PATH] = L"M:\\";
static WCHAR gUNCName[DOKAN_MAX_PATH] = L"";

void MirrorDbgPrint(_In_ LPCWSTR Format, ...) {
  if (g_DebugMode) {
    const WCHAR *outputString;
    WCHAR *buffer = NULL;
    int formattedLen;
    size_t length;
    va_list argp;

    va_start(argp, Format);
    formattedLen = _vscwprintf(Format, argp);
    va_end(argp);

    if (formattedLen >= 0) {
      length = (size_t)formattedLen + 1;
      buffer = (WCHAR *)_malloca(length * sizeof(WCHAR));
      if (buffer) {
        va_start(argp, Format);
        vswprintf_s(buffer, length, Format, argp);
        va_end(argp);
        outputString = buffer;
      } else {
        outputString = Format;
      }
    } else {
      outputString = Format;
    }

    if (g_UseStdErr) {
      fputws(outputString, stderr);
    } else {
      OutputDebugStringW(outputString);
    }
    if (buffer) {
      _freea(buffer);
    }
    if (g_UseStdErr) {
      fflush(stderr);
    }
  }
}

void MirrorPrintUserName(_In_ const DOKAN_FILE_INFO *DokanFileInfo) {
  HANDLE handle;
  UCHAR buffer[1024];
  DWORD returnLength;
  WCHAR accountName[256];
  WCHAR domainName[256];
  DWORD accountLength = ARRAYSIZE(accountName);
  DWORD domainLength = ARRAYSIZE(domainName);
  PTOKEN_USER tokenUser;
  SID_NAME_USE snu;

  if (!g_DebugMode) {
    return;
  }

  handle = DokanOpenRequestorToken(DokanFileInfo);
  if (handle == NULL || handle == INVALID_HANDLE_VALUE) {
    MirrorDbgPrint(L"  DokanOpenRequestorToken failed\n");
    return;
  }

  if (!GetTokenInformation(handle, TokenUser, buffer, sizeof(buffer),
                           &returnLength)) {
    MirrorDbgPrint(L"  GetTokenInformation failed: %lu\n", GetLastError());
    CloseHandle(handle);
    return;
  }

  CloseHandle(handle);

  tokenUser = (PTOKEN_USER)buffer;
  if (!LookupAccountSidW(NULL, tokenUser->User.Sid, accountName, &accountLength,
                         domainName, &domainLength, &snu)) {
    MirrorDbgPrint(L"  LookupAccountSidW failed: %lu\n", GetLastError());
    return;
  }

  MirrorDbgPrint(L"  AccountName: %ls, DomainName: %ls\n", accountName,
                 domainName);
}

static BOOL AddProcessPrivilege(_In_ LPCWSTR PrivilegeName) {
  HANDLE token = NULL;
  MirrorDbgPrint(L"## Attempting to enable %ls privilege on process token ##\n",
                 PrivilegeName);

  LUID luid;
  if (!LookupPrivilegeValueW(NULL, PrivilegeName, &luid)) {
    MirrorDbgPrint(L"  failed: Unable to lookup privilege value. error = %lu\n",
                   GetLastError());
    return FALSE;
  }

  TOKEN_PRIVILEGES priv;
  priv.PrivilegeCount = 1;
  priv.Privileges[0].Luid = luid;
  priv.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;

  if (!OpenProcessToken(GetCurrentProcess(),
                        TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
    MirrorDbgPrint(L"  failed: Unable to obtain process token. error = %lu\n",
                   GetLastError());
    return FALSE;
  }

  TOKEN_PRIVILEGES oldPriv;
  DWORD retSize = 0;
  SetLastError(ERROR_SUCCESS);
  if (!AdjustTokenPrivileges(token, FALSE, &priv, sizeof(TOKEN_PRIVILEGES),
                             &oldPriv, &retSize) ||
      GetLastError() != ERROR_SUCCESS) {
    MirrorDbgPrint(L"  failed: Unable to adjust token privileges: %lu\n",
                   GetLastError());
    CloseHandle(token);
    return FALSE;
  }

  BOOL privAlreadyPresent = FALSE;
  for (DWORD i = 0; i < oldPriv.PrivilegeCount; i++) {
    if (oldPriv.Privileges[i].Luid.HighPart == luid.HighPart &&
        oldPriv.Privileges[i].Luid.LowPart == luid.LowPart) {
      privAlreadyPresent = TRUE;
      break;
    }
  }
  if (privAlreadyPresent) {
    MirrorDbgPrint(L"  success: privilege already present\n");
  } else {
    MirrorDbgPrint(L"  success: privilege added\n");
  }
  CloseHandle(token);
  return TRUE;
}

static BOOL WINAPI CtrlHandler(DWORD dwCtrlType) {
  switch (dwCtrlType) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_LOGOFF_EVENT:
    case CTRL_SHUTDOWN_EVENT:
      SetConsoleCtrlHandler(CtrlHandler, FALSE);
      DokanRemoveMountPoint(gMountPoint);
      return TRUE;
    default:
      return FALSE;
  }
}

static void ShowUsage(void) {
  // clang-format off
  fprintf(stderr, "mirror.exe - Mirror a local device or folder to secondary device, an NTFS folder or a network device.\n"
          "  /r RootDirectory (ex. /r c:\\test)\t\t Directory source to mirror.\n"
          "  /l MountPoint (ex. /l m)\t\t\t Mount point. Can be M:\\ (drive letter) or empty NTFS folder C:\\mount\\dokan .\n"
          "  /t Single thread\t\t\t\t Only use a single thread to process events.\n\t\t\t\t\t\t This is highly not recommended as can easily create a bottleneck.\n"
          "  /g IPC Batching\t\t\t\t Pull batches of events from the driver instead of a single one and execute them parallelly.\n\t\t\t\t\t\t Only recommended for slow (remote) mirrored device.\n"
          "  /d (enable debug output)\t\t\t Enable debug output to an attached debugger.\n"
          "  /s (use stderr for output)\t\t\t Send log output to stderr (combine with /d for debug logs).\n"
          "  /m (use removable drive)\t\t\t Show device as removable media.\n"
          "  /w (write-protect drive)\t\t\t Read only filesystem.\n"
          "  /b (case sensitive drive)\t\t\t Supports case-sensitive file names.\n"
          "  /o (use mount manager)\t\t\t Register device to Windows mount manager.\n\t\t\t\t\t\t This enables advanced Windows features like recycle bin and more...\n"
          "  /c (mount for current session only)\t\t Drive letter uses the caller's DOS device map (global for LocalSystem); a non-empty /n UNC path remains machine-global.\n"
          "  /n (Network drive with UNC name ex. \\myfs\\fs1) Show device as network device with a UNC name (non-empty UNC registers a global MUP provider and requires an elevated administrator or SeLoadDriverPrivilege, even with /c).\n"
          "  /p (Impersonate Caller User)\t\t\t Impersonate Caller User (fail-closed) for CreateFile, MoveFile, SetFileSecurity, GetFileInformation, and transient opens.\n\t\t\t\t\t\t Impersonating other users, other logon/terminal sessions, or higher-privilege callers requires SeImpersonatePrivilege (for example, administrator rights).\n"
          "  /a Allocation unit size (ex. /a 4096)\t\t Allocation Unit Size of the volume (defaults to backing volume cluster size).\n"
          "  /k Sector size (ex. /k 512)\t\t\t Sector Size of the volume (defaults to backing volume sector size).\n"
          "  /f User mode Lock\t\t\t\t Enable Lockfile/Unlockfile operations. Otherwise Dokan will take care of it.\n"
          "  /i Timeout in Milliseconds (ex. /i 30000)\t Timeout until a running operation is aborted and the device is unmounted.\n"
          "  /x Network unmount\t\t\t\t Allows unmounting network drive from file explorer.\n"
          "  /e Enable Driver Logs\t\t\t\t Forward Driver logs to userland (requires an elevated administrator or SeLoadDriverPrivilege).\n"
          "  /v Volume name\t\t\t\t Personalize the volume name.\n\n"
          "Examples:\n"
          "\tmirror.exe /r C:\\Users /l M:\t\t\t# Mirror C:\\Users as RootDirectory into a drive of letter M:\\.\n"
          "\tmirror.exe /r C:\\Users /l C:\\mount\\dokan\t# Mirror C:\\Users as RootDirectory into NTFS folder C:\\mount\\dokan.\n"
          "\tmirror.exe /r C:\\Users /l M: /n \\myfs\\myfs1\t# Mirror C:\\Users as RootDirectory into a network drive M:\\ with UNC \\\\myfs\\myfs1\n\n"
          "Unmount the drive with CTRL + C in the console or alternatively via \"dokanctl /u MountPoint\".\n");
  // clang-format on
}

static BOOL QueryDiskGeometryForPath(_In_ LPCWSTR Path,
                                     _Out_ PULONG OutAllocationUnitSize,
                                     _Out_ PULONG OutSectorSize) {
  DWORD sectorsPerCluster = 0;
  DWORD bytesPerSector = 0;
  DWORD freeClusters = 0;
  DWORD totalClusters = 0;

  if (!GetDiskFreeSpaceW(Path, &sectorsPerCluster, &bytesPerSector,
                         &freeClusters, &totalClusters)) {
    return FALSE;
  }
  if (sectorsPerCluster == 0 || bytesPerSector == 0) {
    SetLastError(ERROR_INVALID_DATA);
    return FALSE;
  }
  ULONGLONG clusterBytes =
      (ULONGLONG)sectorsPerCluster * (ULONGLONG)bytesPerSector;
  if (clusterBytes > (ULONGLONG)ULONG_MAX) {
    SetLastError(ERROR_ARITHMETIC_OVERFLOW);
    return FALSE;
  }
  *OutAllocationUnitSize = (ULONG)clusterBytes;
  *OutSectorSize = (ULONG)bytesPerSector;
  return TRUE;
}

// Queries the backing root volume's cluster and sector sizes so Dokan's
// FileFsSizeInformation / FileFsFullSizeInformation geometry matches the
// AllocationSize values forwarded verbatim from backing NTFS.
static BOOL QueryBackingVolumeGeometry(_Out_ PULONG OutAllocationUnitSize,
                                       _Out_ PULONG OutSectorSize) {
  *OutAllocationUnitSize = 0;
  *OutSectorSize = 0;

  // Query the Win32 verbatim root first so >MAX_PATH roots and nested volume
  // mount points resolve to the mounted backing volume rather than the host
  // drive letter.
  MIRROR_NT_PATH win32Root;
  DWORD lastError = ERROR_SUCCESS;
  if (NT_SUCCESS(MirrorBuildRootWin32VerbatimPath(&win32Root))) {
    BOOL ok = QueryDiskGeometryForPath(win32Root.Buffer, OutAllocationUnitSize,
                                       OutSectorSize);
    if (!ok) {
      lastError = GetLastError();
    }
    MirrorFreeNtPath(&win32Root);
    if (ok) {
      return TRUE;
    }
  }

  WCHAR volumeRoot[MAX_PATH + 1];
  if (MirrorGetVolumeRoot(volumeRoot, ARRAYSIZE(volumeRoot))) {
    if (QueryDiskGeometryForPath(volumeRoot, OutAllocationUnitSize,
                                 OutSectorSize)) {
      return TRUE;
    }
    lastError = GetLastError();
  }

  MirrorDbgPrint(
      L"Unable to query backing volume geometry for %ls (error=%lu); "
      L"using Dokan defaults\n",
      MirrorGetRootDisplay(), lastError);
  return FALSE;
}

static BOOL IsPowerOfTwoInRange(_In_ ULONG Value, _In_ ULONG MinValue,
                                _In_ ULONG MaxValue) {
  return Value >= MinValue && Value <= MaxValue && (Value & (Value - 1u)) == 0u;
}

// Populates omitted /a and /k options from the backing root volume while
// preserving explicit CLI overrides independently and falling back cleanly to 0
// (Dokan defaults) if the backing volume cannot be queried or reports a value
// outside Dokan's accepted power-of-two bounds.
static void ApplyDefaultVolumeGeometry(_Inout_ PDOKAN_OPTIONS DokanOptions,
                                       _In_ BOOL ExplicitAllocationUnit,
                                       _In_ BOOL ExplicitSectorSize) {
  if (ExplicitAllocationUnit && ExplicitSectorSize) {
    return;
  }

  ULONG backingAllocUnit = 0;
  ULONG backingSectorSize = 0;
  if (!QueryBackingVolumeGeometry(&backingAllocUnit, &backingSectorSize)) {
    return;
  }

  // Dokan rejects non-zero geometry that is not a power of two in [512, 32768]
  // (SectorSize) or [512, 32 MiB] (AllocationUnitSize), or where
  // AllocationUnitSize < SectorSize. Adopt only valid backing values and do not
  // auto-fill a partner value that would conflict with an explicit /a or /k.
  const BOOL sectorValid = IsPowerOfTwoInRange(backingSectorSize, 512u, 32768u);
  const BOOL allocValid =
      IsPowerOfTwoInRange(backingAllocUnit, 512u, 32u * 1024u * 1024u);
  if (!ExplicitSectorSize && sectorValid &&
      (!ExplicitAllocationUnit ||
       backingSectorSize <= DokanOptions->AllocationUnitSize)) {
    DokanOptions->SectorSize = backingSectorSize;
  }
  const ULONG effectiveSector =
      (DokanOptions->SectorSize != 0u) ? DokanOptions->SectorSize : 512u;
  if (!ExplicitAllocationUnit && allocValid &&
      backingAllocUnit >= effectiveSector) {
    DokanOptions->AllocationUnitSize = backingAllocUnit;
  }

  MirrorDbgPrint(
      L"Backing volume geometry: AllocationUnitSize=%lu, SectorSize=%lu "
      L"(options: AllocationUnitSize=%lu, SectorSize=%lu)\n",
      backingAllocUnit, backingSectorSize, DokanOptions->AllocationUnitSize,
      DokanOptions->SectorSize);
}

#define CHECK_CMD_ARG(command, argc)                         \
  do {                                                       \
    if (++(command) == (argc)) {                             \
      fwprintf(stderr, L"Option is missing an argument.\n"); \
      return FALSE;                                          \
    }                                                        \
  } while (0)

static BOOL ParseCommandLine(ULONG argc, PWCHAR argv[],
                             _Out_ PDOKAN_OPTIONS DokanOptions) {
  LPCWSTR rawRootDirectory = L"C:\\";
  BOOL explicitAllocationUnit = FALSE;
  BOOL explicitSectorSize = FALSE;

  ZeroMemory(DokanOptions, sizeof(*DokanOptions));
  DokanOptions->StructSize = sizeof(*DokanOptions);
  DokanOptions->Version = DOKAN_VERSION;

  if (argc < 3) {
    ShowUsage();
    return FALSE;
  }

  g_DebugMode = FALSE;
  g_UseStdErr = FALSE;
  g_CaseSensitive = FALSE;
  g_ImpersonateCallerUser = FALSE;

  for (ULONG command = 1; command < argc; command++) {
    if (argv[command][0] == L'\0' || argv[command][1] == L'\0') {
      fwprintf(stderr, L"unknown command: %ls\n", argv[command]);
      return FALSE;
    }
    switch (towlower(argv[command][1])) {
      case L'r':
        CHECK_CMD_ARG(command, argc);
        rawRootDirectory = argv[command];
        if (rawRootDirectory[0] == L'\0') {
          fwprintf(stderr, L"Invalid RootDirectory\n");
          return FALSE;
        }
        break;
      case L'l':
        CHECK_CMD_ARG(command, argc);
        if (!MirrorCopyString(gMountPoint, ARRAYSIZE(gMountPoint),
                              argv[command])) {
          fwprintf(stderr, L"MountPoint is too long.\n");
          return FALSE;
        }
        DokanOptions->MountPoint = gMountPoint;
        break;
      case L't':
        DokanOptions->SingleThread = TRUE;
        break;
      case L'd':
        g_DebugMode = TRUE;
        break;
      case L's':
        g_UseStdErr = TRUE;
        break;
      case L'm':
        DokanOptions->Options |= DOKAN_OPTION_REMOVABLE;
        break;
      case L'w':
        DokanOptions->Options |= DOKAN_OPTION_WRITE_PROTECT;
        break;
      case L'o':
        DokanOptions->Options |= DOKAN_OPTION_MOUNT_MANAGER;
        break;
      case L'c':
        DokanOptions->Options |= DOKAN_OPTION_CURRENT_SESSION;
        break;
      case L'f':
        DokanOptions->Options |= DOKAN_OPTION_FILELOCK_USER_MODE;
        break;
      case L'x':
        DokanOptions->Options |= DOKAN_OPTION_ENABLE_UNMOUNT_NETWORK_DRIVE;
        break;
      case L'e':
        DokanOptions->Options |= DOKAN_OPTION_DISPATCH_DRIVER_LOGS;
        break;
      case L'g':
        DokanOptions->Options |= DOKAN_OPTION_ALLOW_IPC_BATCHING;
        break;
      case L'b':
        // Only works when mirroring a folder with per-directory case
        // sensitivity enabled on Windows 10+.
        DokanOptions->Options |= DOKAN_OPTION_CASE_SENSITIVE;
        g_CaseSensitive = TRUE;
        break;
      case L'n':
        CHECK_CMD_ARG(command, argc);
        DokanOptions->Options |= DOKAN_OPTION_NETWORK;
        if (!MirrorCopyString(gUNCName, ARRAYSIZE(gUNCName), argv[command])) {
          fwprintf(stderr, L"UNCName is too long.\n");
          return FALSE;
        }
        DokanOptions->UNCName = gUNCName;
        MirrorDbgPrint(L"UNC Name: %ls\n", gUNCName);
        break;
      case L'v':
        CHECK_CMD_ARG(command, argc);
        if (!MirrorCopyString(g_VolumeName, ARRAYSIZE(g_VolumeName),
                              argv[command])) {
          fwprintf(stderr, L"VolumeName is too long.\n");
          return FALSE;
        }
        MirrorDbgPrint(L"Volume Name: %ls\n", g_VolumeName);
        break;
      case L'p':
        g_ImpersonateCallerUser = TRUE;
        break;
      case L'i':
        CHECK_CMD_ARG(command, argc);
        DokanOptions->Timeout = (ULONG)_wtol(argv[command]);
        break;
      case L'a':
        CHECK_CMD_ARG(command, argc);
        DokanOptions->AllocationUnitSize = (ULONG)_wtol(argv[command]);
        explicitAllocationUnit = DokanOptions->AllocationUnitSize != 0;
        break;
      case L'k':
        CHECK_CMD_ARG(command, argc);
        DokanOptions->SectorSize = (ULONG)_wtol(argv[command]);
        explicitSectorSize = DokanOptions->SectorSize != 0;
        break;
      default:
        fwprintf(stderr, L"unknown command: %ls\n", argv[command]);
        return FALSE;
    }
  }

  if (!MirrorCanonicalizeRootDirectory(rawRootDirectory)) {
    fwprintf(stderr, L"Invalid RootDirectory: %ls\n", rawRootDirectory);
    return FALSE;
  }
  MirrorDbgPrint(L"RootDirectory: %ls (NT: %ls)\n", MirrorGetRootDisplay(),
                 MirrorGetRootNtVerbatim());

  if ((DokanOptions->Options & DOKAN_OPTION_NETWORK) &&
      (DokanOptions->Options & DOKAN_OPTION_MOUNT_MANAGER)) {
    fwprintf(stderr, L"Mount manager cannot be used on network drive.\n");
    return FALSE;
  }

  if (!(DokanOptions->Options & DOKAN_OPTION_MOUNT_MANAGER) &&
      wcscmp(gMountPoint, L"") == 0) {
    fwprintf(stderr, L"Mount Point required.\n");
    return FALSE;
  }

  if ((DokanOptions->Options & DOKAN_OPTION_MOUNT_MANAGER) &&
      (DokanOptions->Options & DOKAN_OPTION_CURRENT_SESSION)) {
    fwprintf(stderr,
             L"Mount Manager always mount the drive for all user sessions.\n");
    return FALSE;
  }

  if (g_DebugMode) {
    DokanOptions->Options |= DOKAN_OPTION_DEBUG;
  }
  if (g_UseStdErr) {
    DokanOptions->Options |= DOKAN_OPTION_STDERR;
  }
  // MirrorMoveFile forwards FILE_RENAME_POSIX_SEMANTICS to the backing volume
  // and resolves open-handle I/O through Context; without this opt-in,
  // dokan3.sys rejects POSIX renames with STATUS_NOT_SUPPORTED.
  DokanOptions->Options |=
      DOKAN_OPTION_ALT_STREAM | DOKAN_OPTION_POSIX_UNLINK_RENAME;

  ApplyDefaultVolumeGeometry(DokanOptions, explicitAllocationUnit,
                             explicitSectorSize);
  return TRUE;
}

static void PrintDokanStatus(int Status) {
  switch (Status) {
    case DOKAN_SUCCESS:
      fprintf(stderr, "Success\n");
      break;
    case DOKAN_ERROR:
      fprintf(stderr, "Error\n");
      break;
    case DOKAN_DRIVE_LETTER_ERROR:
      fprintf(stderr, "Bad Drive letter\n");
      break;
    case DOKAN_DRIVER_INSTALL_ERROR:
      fprintf(stderr, "Can't install driver\n");
      break;
    case DOKAN_START_ERROR:
      fprintf(stderr, "Driver something wrong\n");
      break;
    case DOKAN_MOUNT_ERROR:
      fprintf(stderr, "Can't assign a drive letter or mount point\n");
      break;
    case DOKAN_MOUNT_POINT_ERROR:
      fprintf(stderr, "Mount point error\n");
      break;
    case DOKAN_VERSION_ERROR:
      fprintf(stderr, "Version error\n");
      break;
    case DOKAN_NOT_INITIALIZED_ERROR:
      fprintf(stderr, "Dokan library is not initialized\n");
      break;
    case DOKAN_INVALID_PARAMETER_ERROR:
      fprintf(stderr, "Invalid parameter\n");
      break;
    case DOKAN_RESOURCE_ERROR:
      fprintf(stderr, "Resource allocation error\n");
      break;
    default:
      fprintf(stderr, "Unknown error: %d\n", Status);
      break;
  }
}

int __cdecl wmain(ULONG argc, PWCHAR argv[]) {
  DOKAN_OPERATIONS dokanOperations;
  DOKAN_OPTIONS dokanOptions;

  if (!ParseCommandLine(argc, argv, &dokanOptions)) {
    return EXIT_FAILURE;
  }

  if (!SetConsoleCtrlHandler(CtrlHandler, TRUE)) {
    fwprintf(stderr, L"Control Handler is not set.\n");
  }

  // Enable SE_SECURITY_NAME for SACL operations and SE_MANAGE_VOLUME_NAME so
  // backing handles can forward validated FileValidDataLengthInformation calls
  // (caller privilege is enforced centrally by Dokan on open).
  g_HasSeSecurityPrivilege = AddProcessPrivilege(SE_SECURITY_NAME);
  if (!g_HasSeSecurityPrivilege) {
    fwprintf(
        stderr,
        L"[Mirror] Failed to add security privilege to process\n"
        L"\t=> GetFileSecurity/SetFileSecurity may not work properly\n"
        L"\t=> Please restart mirror sample with administrator rights to fix "
        L"it\n");
  }
  (void)AddProcessPrivilege(SE_MANAGE_VOLUME_NAME);
  BOOL hasSeImpersonatePrivilege = FALSE;
  if (g_ImpersonateCallerUser) {
    hasSeImpersonatePrivilege = AddProcessPrivilege(SE_IMPERSONATE_NAME);
  }

  if (g_ImpersonateCallerUser && !hasSeImpersonatePrivilege) {
    fwprintf(stderr,
             L"[Mirror] Failed to enable SeImpersonatePrivilege for /p\n"
             L"\t=> Opens from other users, other logon/terminal sessions, or "
             L"higher-privilege callers will be denied\n"
             L"\t=> Restart mirror with SeImpersonatePrivilege (for example, "
             L"administrator rights) to allow cross-user impersonation\n");
  }

  MirrorInitOperations(&dokanOperations);

  NTSTATUS backendStatus = MirrorInitBackend();
  if (!NT_SUCCESS(backendStatus)) {
    fwprintf(stderr,
             L"[Mirror] Failed to initialize backend (root %ls): 0x%08lx\n",
             MirrorGetRootDisplay(), (unsigned long)backendStatus);
    return EXIT_FAILURE;
  }

  int status = DokanInit(NULL);
  if (status != DOKAN_SUCCESS) {
    fwprintf(stderr, L"[Mirror] DokanInit failed (status %d, error %lu)\n",
             status, GetLastError());
    MirrorShutdownBackend();
    PrintDokanStatus(status);
    return EXIT_FAILURE;
  }
  status = DokanMain(&dokanOptions, &dokanOperations);
  int shutdownStatus = DokanShutdown();
  if (shutdownStatus != DOKAN_SUCCESS) {
    fwprintf(stderr, L"[Mirror] DokanShutdown failed (status %d, error %lu)\n",
             shutdownStatus, GetLastError());
    if (status == DOKAN_SUCCESS) {
      status = shutdownStatus;
    }
  }
  MirrorShutdownBackend();
  PrintDokanStatus(status);
  return (status == DOKAN_SUCCESS) ? EXIT_SUCCESS : EXIT_FAILURE;
}
