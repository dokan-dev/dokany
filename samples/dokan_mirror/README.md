# Dokan Mirror Sample (`dokan_mirror`)

`mirror.exe` is the reference C user-mode filesystem sample for Dokan. It
mounts an existing local folder, drive root, or UNC share at a drive letter,
NTFS directory mount point, or network UNC share by forwarding Windows
filesystem requests to the backing NTFS volume through native NT APIs.

It is structured as a practical learning reference for engineers building custom
Dokan filesystems (databases, cloud object stores, encrypted vaults, or
archives) as well as passthrough mirrors.

## Architecture: Dokan Contracts vs. Storage Backend

The sample is split into two acyclic layers so you can tell at a glance what
every Dokan filesystem must implement versus what is specific to mirroring NTFS:

### 1. Dokan Entry Point & Callback Contracts (Study & Adapt)

| File | Responsibility |
| :--- | :--- |
| `mirror.h` / `mirror.c` | `wmain`, CLI option parsing, `DOKAN_OPTIONS` setup, `CtrlHandler` unmount hook, process privilege setup (`SE_SECURITY_NAME`, `SE_MANAGE_VOLUME_NAME`), diagnostic logging, and `DokanInit` / `DokanMain` / `DokanShutdown`. |
| `mirror_operations.h` / `mirror_operations.c` | All `DOKAN_OPERATIONS` callbacks and `MirrorInitOperations`. Every callback documents the Windows / Dokan contract it satisfies. |

If you are building a non-NTFS backend (such as a cloud store or database),
start with `mirror.c` and `mirror_operations.c` and replace the storage calls
with your own backend.

### 2. NTFS Backend Plumbing (Replace for Non-NTFS Backends)

| File | Responsibility |
| :--- | :--- |
| `mirror_io.h` / `mirror_io.c` | `MIRROR_HANDLE_CONTEXT`, `SRWLOCK` handle lifetime synchronization, native `Nt*` query/set/directory wrappers, async-safe `OVERLAPPED` I/O completion, transient verbatim handle opens (including scoped `SE_BACKUP_NAME` reads for execute-only image sections), `NoBuffering` bounce buffers, and read-only directory emptiness probing. |
| `mirror_path.h` / `mirror_path.c` | `/r` root canonicalization (`\??\...` / `\??\UNC\...`), stack-first `MIRROR_NT_PATH` (`UNICODE_STRING`) builder with heap fallback up to 32,766 UTF-16 code units, `MIRROR_NAME_BUFFER` counted-name scratch buffer, ADS `:stream` suffix splitting, and volume-root resolution. |
| `mirror_nt.h` | Standalone `[MS-FSCC]` / WDK wire structs (`C_ASSERT`-checked for 32-bit and 64-bit), `ntdll.lib` prototypes, and `#ifndef`-guarded oplock constants so the sample builds with only `<dokan/dokan.h>` + `<winternl.h>`. |

Include hierarchy (strictly acyclic):

```text
<dokan/dokan.h>
  ├── mirror.h
  ├── mirror_operations.h
  └── mirror_nt.h (<winternl.h> + [MS-FSCC]/WDK wire structs)
        ├── mirror_path.h
        └── mirror_io.h        (mirror_io.c -> mirror.h, mirror_path.h)

mirror.c            -> mirror.h, mirror_operations.h, mirror_path.h
mirror_operations.c -> mirror_operations.h, mirror.h, mirror_io.h, mirror_path.h
```

## Core Windows & Dokan Contracts Demonstrated

- **`Create` → `Cleanup` → `Close` Handle Lifetime & `PagingIo`:**
  `Cleanup` (`IRP_MJ_CLEANUP`) runs when the last user handle closes and must
  release backing share locks immediately (`NtClose(ctx->Handle)` under
  exclusive `SRWLOCK`). However, `DokanFileInfo->Context` must stay allocated
  until `CloseFile` (`IRP_MJ_CLOSE`), because the Windows Memory Manager can
  still issue `PagingIo` reads/writes after `Cleanup`. All active callbacks
  borrow `ctx->Handle` under a shared `SRWLOCK` and release it before opening
  any transient fallback handle.
- **Create Dispositions & `FILE_DELETE_ON_CLOSE`:**
  For `FILE_OPEN_IF`, `FILE_OVERWRITE_IF`, and `FILE_SUPERSEDE`, returning
  `STATUS_OBJECT_NAME_COLLISION` when an existing object was opened tells Dokan
  to complete with `FILE_OPENED` / `FILE_OVERWRITTEN` / `FILE_SUPERSEDED`
  (setting Win32 `ERROR_ALREADY_EXISTS`). `FILE_DELETE_ON_CLOSE` is rejected
  with `STATUS_CANNOT_DELETE` on read-only targets and the mount root `L"\\"`
  (while allowing `FILE_OPEN_IF` on an existing writable file even when
  `FILE_ATTRIBUTE_READONLY` is passed), and transferred to NTFS in `Cleanup`
  before closing the backing handle.
- **`FILE_NO_INTERMEDIATE_BUFFERING` & Paging EOF Clamping:**
  Because Dokan IPC buffers may not satisfy backing volume address alignment,
  `MirrorReadFile` and `MirrorWriteFile` allocate an aligned bounce buffer only
  when `NoBuffering` is active and the buffer address is unaligned—always
  passing the caller's exact `BufferLength` so unaligned lengths still fail
  with `STATUS_INVALID_PARAMETER`. Paging writes clamp to current `EndOfFile`
  and fall back to a transient buffered handle if clamping yields a
  non-sector-aligned length.
- **Independent `AllocationSize` (`DOKAN_ALLOCATION_SIZE_ZERO`):**
  `GetFileInformation`, `FindFiles`, and `FindStreams` report NTFS's real
  `AllocationSize`, encoding `AllocationSize == 0` with `EndOfFile > 0`
  (resident or sparse files) as `DOKAN_ALLOCATION_SIZE_ZERO` so `dokan3.dll`
  does not auto-align `EndOfFile`.
- **Directory Enumeration (`FindFiles`):**
  With `FindFilesWithPattern = NULL`, `MirrorFindFiles` enumerates every entry
  in one call (skipping `.` and `..` on `L"\\"`) and stops immediately with
  `STATUS_NO_MEMORY` if `FillFindData` returns non-zero.
- **Mount-Root Delete Protection:**
  `SetFileDisposition` on `L"\\"` never marks the backing root directory
  delete-pending; it probes emptiness read-only via a dedicated transient
  handle (`FileNamesInformation`) so active caller enumeration cursors are
  never reset, returning `STATUS_DIRECTORY_NOT_EMPTY` or
  `STATUS_CANNOT_DELETE`.
- **Alternate Data Streams (`:stream`):**
  `FindStreams` returns `STATUS_SUCCESS` with zero entries for directories
  without named streams (and `STATUS_BUFFER_OVERFLOW` if `FillFindStreamData`
  returns `FALSE`). `MoveFile` detects same-base-file stream renames and passes
  only the `:stream` suffix to NTFS `FileRenameInformation`.
- **Security Descriptor Sizing (`GetFileSecurity`):**
  `NtQuerySecurityObject`'s `STATUS_BUFFER_TOO_SMALL` is mapped to
  `STATUS_BUFFER_OVERFLOW` with `*LengthNeeded` populated so Dokan forwards the
  required buffer size to the caller.
- **Verbatim NT Paths (`\??\...` / `\??\UNC\...`):**
  Bypassing Win32 path normalization preserves extended paths beyond
  `MAX_PATH`, 255-character components and stream names, trailing dots/spaces,
  and literal filenames matching legacy DOS device names (`NUL`, `CON`, `AUX`).

## Building & Running

Build `dokan_mirror.vcxproj` as part of `dokan.sln` (Win32, x64, or ARM64), or
standalone from an installed Dokan SDK (`sample\mirror\dokan_mirror.vcxproj`):

```powershell
# In-repository build
msbuild dokan.sln /p:Configuration=Release /p:Platform=x64

# Standalone SDK build (from sample\mirror\)
msbuild dokan_mirror.vcxproj /p:Configuration=Release /p:Platform=x64
```

Mount a directory on a drive letter, an empty NTFS directory, or a UNC share:

```powershell
# Mount C:\data as drive M:\
mirror.exe /r C:\data /l M:

# Mount C:\data on an empty NTFS folder with Mount Manager registration
mirror.exe /r C:\data /l C:\mount\dokan /o

# Mount C:\data as a network drive with UNC name \\myfs\dokan and stderr debug logs
mirror.exe /r C:\data /l M: /n \myfs\dokan /d /s
```

Press `Ctrl+C` in the console or run `dokanctl /u M:` to unmount.
