Dokan Doxygen {#mainpage}
==================================================

This is the homepage of the Doxygen generated documentation for
Dokany.

We recommend you take a look at [our wiki](https://github.com/dokan-dev/dokany/wiki) for
an introduction of how to use the library. You may find mirror samples using Dokan API or Fuse API [here](https://github.com/dokan-dev/dokany/tree/master/samples) useful.
When upgrading an existing Dokan 2.x file system, language binding, or
standalone wire client, see the
[Dokan 2.x to 3.0 Migration Guide](migration-3.0.md).


## How to create file systems

### Dokan operations

To create a file system, an application needs to include the standalone public
header `dokan/dokan.h` (which requires only `<windows.h>` and `<ntstatus.h>`,
with no WDK or internal Dokan headers) and implement functions in the
DOKAN_OPERATIONS structure (declared in dokan.h). After initializing the
library with \ref DokanInit, invoke \ref DokanMain (or
\ref DokanCreateFileSystem) with \ref DOKAN_OPTIONS and \ref DOKAN_OPERATIONS
to mount the file system, and pair each successful \ref DokanInit with
\ref DokanShutdown. The semantics of functions in DOKAN_OPERATIONS are modeled
on the corresponding Windows/NT APIs, using `StructSize`-versioned Dokan
structures and a trailing \ref DOKAN_FILE_INFO parameter. These functions are
called from many threads so they need to be thread-safe, otherwise many
problems may occur.

These functions are typically invoked in this sequence:

1. \ref DOKAN_OPERATIONS.ZwCreateFile
2. Other functions (like DOKAN_OPERATIONS.ReadFile or DOKAN_OPERATIONS.WriteFile)
3. \ref DOKAN_OPERATIONS.Cleanup
4. \ref DOKAN_OPERATIONS.CloseFile

Before file access operations (listing directory entries, reading file
attributes, etc.), DOKAN_OPERATIONS.ZwCreateFile is always invoked. Normally,
DOKAN_OPERATIONS.Cleanup is called when the last user-mode handle for the file
object is closed via \c CloseHandle; see "Dokan File Info Life Time" below for
exceptions where \c CloseFile runs without a prior \c Cleanup.

Except for \ref DOKAN_OPERATIONS.Cleanup and \ref DOKAN_OPERATIONS.CloseFile
(which return \c VOID), each function should return \c STATUS_SUCCESS when the
operation succeeds, or the most precise failing \c NTSTATUS
(https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-erref/596a1078-e883-4972-9bbc-49e60bebca55).
\c STATUS_PENDING is reserved for future asynchronous completion and, along with
other non-zero \c NT_SUCCESS statuses, is rejected with
\c STATUS_INVALID_PARAMETER on \ref DOKAN_OPERATIONS.ZwCreateFile,
\ref DOKAN_OPERATIONS.WriteFile, \ref DOKAN_OPERATIONS.SetAllocationSize,
\ref DOKAN_OPERATIONS.GetVolumeInformation, \ref DOKAN_OPERATIONS.LockFile, and
\ref DOKAN_OPERATIONS.UnlockFile.
For example, when ZwCreateFile can't open a file (Win32 error \c ERROR_FILE_NOT_FOUND), it should return \c STATUS_OBJECT_NAME_NOT_FOUND.
Dokan has an exported helper that can be used to convert Win32 Error to \c NTSTATUS with \ref DokanNtStatusFromWin32.

In \ref DOKAN_OPERATIONS.ZwCreateFile, always return \c STATUS_SUCCESS when an
open or create succeeds and report the outcome in
\ref DOKAN_CREATE_RESULT.Information with
\ref DOKAN_CREATE_RESULT_HAS_INFORMATION set in \ref DOKAN_CREATE_RESULT.Flags
(required for \c FILE_OPEN_IF, \c FILE_OVERWRITE_IF, and \c FILE_SUPERSEDE,
for example \c FILE_OPENED, \c FILE_OVERWRITTEN, or \c FILE_SUPERSEDED when an
existing object was opened, or \c FILE_CREATED when a new object was created).
\c STATUS_OBJECT_NAME_COLLISION is always treated as a failure status.

Likewise, \ref DOKAN_OPERATIONS.WriteFile receives a library-initialized
\ref DOKAN_WRITE_RESULT (requiring \ref DOKAN_WRITE_RESULT_HAS_END_OFFSET on
non-empty non-paging append writes), and \ref DOKAN_OPERATIONS.Cleanup and
\ref DOKAN_OPERATIONS.SetAllocationSize receive a library-initialized
\ref DOKAN_MUTATION_RESULT (reporting \ref DOKAN_CLEANUP_OUTCOME in
\c Result->Outcome on \c Cleanup while outward \c IRP_MJ_CLEANUP always
completes with \c STATUS_SUCCESS, and effective post-operation sizes via
\ref DOKAN_MUTATION_RESULT_HAS_SIZES on \c SetAllocationSize).
\ref DOKAN_OPERATIONS.GetVolumeInformation receives a library-initialized
\ref DOKAN_VOLUME_INFORMATION (supporting a 64-bit \c VolumeSerialNumber,
optional \c VolumeCreationTime via \ref DOKAN_VOLUME_INFO_HAS_CREATION_TIME,
\c SupportsObjects, and \c WCHAR-counted name buffers), and
\ref DOKAN_OPERATIONS.LockFile / \ref DOKAN_OPERATIONS.UnlockFile take unsigned
64-bit ranges and the NT lock \c Key (mirrored in
\ref DOKAN_FILE_INFO.LockKey), plus \ref DOKAN_LOCK_FLAG on \c LockFile.

Note: when applications make use of memory mapped files, WriteFile or ReadFile
functions may be invoked concurrently with or after Cleanup in order to complete
the I/O operations. The file system application should also properly work in
this case.

### Dokan File Info Life Time

The last parameter of each DOKAN_OPERATIONS function is a DOKAN_FILE_INFO
struct. Each callback borrows a per-request DOKAN_FILE_INFO descriptor valid
only for the duration of that call, carrying the open's shared fields alongside
flags for the current operation; the library may reuse the same descriptor
across sequential callbacks dispatched for a single request. Only
DOKAN_OPERATIONS.ZwCreateFile receives a mutable `PDOKAN_FILE_INFO`; all other
callbacks (as well as \ref PFillFindData, \ref PFillFindStreamData,
\ref DokanResetTimeout, and \ref DokanOpenRequestorToken) receive
`const DOKAN_FILE_INFO *`.

DOKAN_FILE_INFO.Context is a write-once value assigned by the file system
application in DOKAN_OPERATIONS.ZwCreateFile. The stored per-open value remains
fixed until DOKAN_OPERATIONS.CloseFile; mutating it from any other callback
(including through a cast or FFI binding) is unsupported and is never persisted
to the open across requests or to `IRP_MJ_CLOSE`.
Because callbacks on the same handle can run concurrently with each other and
both concurrently with and after Cleanup, store an immutable identifier or a
pointer to a per-open struct holding its own synchronization (for example, an
`SRWLOCK` guarding a backing `HANDLE`, as in `samples/dokan_mirror`), and free
that struct in CloseFile. Do not store a raw `HANDLE`, pointer, or managed
handle (such as a `GCHandle`) directly in Context if Cleanup closes or frees
it.

In DOKAN_OPERATIONS.ZwCreateFile, when DOKAN_FILE_INFO.IsDirectory is set to
\c TRUE, the request targets a directory. When it is \c FALSE, the file system
application must set it to \c TRUE if the opened object is a directory, and
leave it \c FALSE otherwise. Setting \c IsDirectory accurately in ZwCreateFile
is required so the Dokan library and driver know the open refers to a
directory; on later callbacks the field is read-only.

DOKAN_OPERATIONS.Cleanup is invoked when the last user-mode handle for the
file object is closed via CloseHandle. Any backing OS file handle held inside
your per-open context struct should be closed in \c Cleanup (while holding the
struct's lock, then marking the inner handle invalid), not deferred to
\c CloseFile. If the user application calls CloseHandle and immediately
reopens the same file, \c CloseFile may not have run yet, which would cause a
sharing violation if the backing \c HANDLE were still open. Keep the per-open
context struct itself alive until \c CloseFile, and close any still-open
backing handle there as a fallback because \c CloseFile can run without a prior
\c Cleanup if `IRP_MJ_CLEANUP` was skipped, canceled, or timed out.

### Find Files

DOKAN_OPERATIONS.FindFiles or DOKAN_OPERATIONS.FindFilesWithPattern are called in order to respond to
directory listing requests. One of the two functions should be implemented. 

For each directory entry, file system applications should call the function FillFindData (passed as a
function pointer to FindFiles, FindFilesWithPattern) with the
\ref DOKAN_FIND_DATA structure (zero-initialized with `StructSize` set to
`sizeof(DOKAN_FIND_DATA)`) filled with directory information:
`FillFindData(&dokanFindData, DokanFileInfo)`. Both \ref PFillFindData and
\ref PFillFindStreamData return \c NTSTATUS (\c STATUS_SUCCESS to continue,
\c STATUS_BUFFER_OVERFLOW to stop when the output buffer is full, or an
\c NT_ERROR status on invalid input or allocation failure).
\ref DOKAN_FIND_DATA.FileName
(and \ref DOKAN_STREAM_DATA.StreamName for \ref DOKAN_OPERATIONS.FindStreams) is
a pointer to a NUL-terminated string copied by the fill callback before
returning, so the buffer only needs to remain valid for the duration of that
call.  It is the
responsibility of file systems to process wildcard patterns because
shells in Windows are not designed to work properly with pattern
matching. When file system applications only implement FindFiles, the
wildcard patterns are automatically processed by the Dokan
library. Wildcard matching can be controlled by implementing
DOKAN_OPERATIONS.FindFilesWithPattern function.  The function \ref DokanIsNameInExpression
exported can be used to process wildcard matching.

### Mounting

Call \ref DokanInit (passing \c NULL for defaults or a zero-initialized
\ref DOKAN_INIT_OPTIONS with `StructSize` set) before mounting, and pair each
successful call with \ref DokanShutdown after all mounts are closed. Both
functions are reference-counted and return an `int` \ref DokanMainResult status
code instead of raising SEH exceptions.

The file system can then be mounted by invoking \ref DokanMain or
\ref DokanCreateFileSystem. \ref DokanMain blocks until the file system is
unmounted, while \ref DokanCreateFileSystem returns once the file system is
mounted (or fails). Zero-initialize \ref DOKAN_OPTIONS and
\ref DOKAN_OPERATIONS, set `StructSize` on both (`sizeof(DOKAN_OPTIONS)` and
`sizeof(DOKAN_OPERATIONS)`), set `Version` to \ref DOKAN_VERSION, and fill in
the mount parameters and callback pointers. Both functions take `const` pointers
and deep-copy the inputs into a library-owned snapshot without mutating caller
memory. Functions in \ref DOKAN_OPERATIONS need to be thread-safe because they
are called from multiple threads with different execution contexts
(\ref DOKAN_OPTIONS.SingleThread limits normal event dispatch to one
non-batching pull worker, while \ref DOKAN_OPERATIONS.Mounted still runs on the
caller thread after dispatch is armed and can overlap I/O).

\ref DokanMain immediately returns a \ref DokanMainResult status on mount
failure. \ref DokanCreateFileSystem provides an opaque \ref DOKAN_HANDLE that
can be used with \ref DokanGetActiveFeatures to inspect negotiated
\ref DOKAN_FEATURE bits, \ref DokanWaitForFileSystemClosed to wait until the
file system is unmounted, or \ref DokanIsFileSystemRunning to check whether it
is still running. \ref DokanCloseHandle triggers an unmount and waits for it to
complete (call it only after \ref DokanCreateFileSystem and all other external
calls using the handle have returned).

\ref DOKAN_OPTIONS.Options with \ref DOKAN_OPTION flags describe the behavior
of the device.

### Unmounting

A file system can be unmounted by calling the function \ref DokanUnmount or
\ref DokanRemoveMountPoint.  In most cases when the programs or shells using
the file system hang, the unmount operation will solve the problem by
bringing the system to a previous state when the file system was not
mounted.

Users can use the command line to unmount file system like this:
   > dokanctl.exe /u DriveLetter

Global unmount requests (\ref DokanUnmount, \ref DokanRemoveMountPoint, and
`dokanctl.exe /u`) require an elevated administrator, a caller holding
`SeLoadDriverPrivilege`, or the non-sandboxed user account that created the
mount (at Medium integrity level or higher); unauthorized callers receive
`ERROR_ACCESS_DENIED`.

## Network Provider

If mounting is done with \ref DOKAN_OPTION_NETWORK, Dokan Network Provider must be used to ensure correct functionality.
The files `dokan3.dll` & `dokannp3.dll` *must* be copied to `%%WINDIR%\system32` and the provider can be registered on a system with `dokanctl.exe /i n` command.

Without this [Network Provider](https://learn.microsoft.com/en-us/windows/win32/secauthn/network-provider-api), Windows Explorer will not properly handle virtual drives mounted as network shares and drives could appear disconnected.

If Network Redirector is setup using a UNC Name, Dokan Network Provider will assign a UNC Name to the drive label automatically.

## Testing a File System

File systems can be tested using different tools.
Microsoft has their own tools like [Runkarr](https://learn.microsoft.com/en-us/previous-versions/windows/hardware/hck/hh998457%28v=vs.85%29), [IFSTest](https://learn.microsoft.com/en-us/previous-versions/windows/hardware/wlk/gg607473%28v=vs.85%29) or [Device Fundamentals](https://learn.microsoft.com/en-us/windows-hardware/drivers/develop/how-to-select-and-configure-the-device-fundamental-tests).

Dokany also includes an in-repo C++20 NTFS conformance test suite in [tests/fstest](https://github.com/dokan-dev/dokany/blob/master/tests/fstest/README.md), which runs in GitHub Actions CI against real NTFS volumes as well as the `memfs` and `mirror` samples across x64 and x86 targets. Known Dokan conformance gaps and Microsoft specification references are tracked in [tests/fstest/CONFORMANCE_GAPS.md](https://github.com/dokan-dev/dokany/blob/master/tests/fstest/CONFORMANCE_GAPS.md).

For C# developers, there is [DokanNet.Tests](https://github.com/dokan-dev/dokan-dotnet/tree/master/DokanNet.Tests) made by viciousviper that currently only test C# Mirror sample but can easily be changed to test a C# Dokan FS.

## Misc

If there are bugs in the Dokan library or file system applications which
use the library, the Windows blue screen will occur. Therefore, it
is strongly recommended to use a Virtual Machine when developing file
system applications.
