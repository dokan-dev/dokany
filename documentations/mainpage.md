Dokan Doxygen {#mainpage}
==================================================

This is the homepage of the Doxygen generated documentation for
Dokany.

We recommend you take a look at [our wiki](https://github.com/dokan-dev/dokany/wiki) for
an introduction of how to use the library. You may find mirror samples using Dokan API or Fuse API [here](https://github.com/dokan-dev/dokany/tree/master/samples) useful.


## How to create file systems

### Dokan operations

To create a file system, an application needs to include the standalone public
header `dokan/dokan.h` (which requires only `<windows.h>` and `<ntstatus.h>`,
with no WDK or internal Dokan headers) and implement functions in the
DOKAN_OPERATIONS structure (declared in dokan.h). Once implemented,
the  \ref DokanMain function can be invoked with DOKAN_OPERATIONS as a parameter
in order to mount the file system. The semantics of functions in
DOKAN_OPERATIONS are similar to corresponding Windows APIs with the same
name. The parameters for these functions are therefore the same as for
their counterpart Windows APIs. These functions are called from many
threads so they need to be thread-safe, otherwise many problems may
occur.

These functions are typically invoked in this sequence:

1. \ref DOKAN_OPERATIONS.ZwCreateFile
2. Other functions (like DOKAN_OPERATIONS.ReadFile or DOKAN_OPERATIONS.WriteFile)
3. \ref DOKAN_OPERATIONS.Cleanup
4. \ref DOKAN_OPERATIONS.CloseFile

Before file access operations (listing directory entries, reading file
attributes, etc.), DOKAN_OPERATIONS.ZwCreateFile is always invoked. On the other hand, the function DOKAN_OPERATIONS.Cleanup always
gets called by the Dokan file system driver when the file is closed by
the \c CloseHandle Windows API.

Each function should return \c STATUS_SUCCESS when the operation succeeds, otherwise if an error occurs, return the proper and most precise \c NTSTATUS (https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-erref/596a1078-e883-4972-9bbc-49e60bebca55).
For example, when ZwCreateFile can't open a file (Win32 error \c ERROR_FILE_NOT_FOUND), it should return \c STATUS_OBJECT_NAME_NOT_FOUND.
Dokan has an exported helper that can be used to convert Win32 Error to \c NTSTATUS with \ref DokanNtStatusFromWin32.

There is a case with DOKAN_OPERATIONS.ZwCreateFile that should return \c STATUS_OBJECT_NAME_COLLISION instead of \c STATUS_SUCCESS when the
param CreationDisposition is \c CREATE_ALWAYS or \c OPEN_ALWAYS and the file requested successfully opened already existed. 

Note: when applications make use of memory mapped
files, WriteFile or ReadFile functions may be invoked after Cleanup in
order to complete the I/O operations. The file system application
should also properly work in this case.

### Dokan File Info Life Time

The last parameter of each DOKAN_OPERATIONS functions is a DOKAN_FILE_INFO struct.
Each file handle from user mode is associated with a DOKAN_FILE_INFO
struct. Hence, the content of the struct does not change if the same
file handle is used. The struct is created when the file is opened by
\c CreateFile system call and destroyed when the file is closed by
\c CloseHandle system call. It stores all file information on the current operation.

DOKAN_FILE_INFO.Context is an arbitrary value assigned by the file system
application. File system applications can freely use this variable to
store values that are constant in a file access session (the period
from \c CreateFile to \c CloseFile), such as file handle, etc.

When the DOKAN_FILE_INFO.IsDirectory is set to \c TRUE, the file under the
operation is a directory. When it is \c FALSE, the file system
application programmers are required to set the variable to \c TRUE if
the current operation acts on a directory. If the value is \c FALSE and
the current operation is not acting on a directory, the programmers
should not change the variable. Note that setting the variable to \c TRUE
when a directory is accessed is very important for the Dokan
library. If it is not set correctly, the library does not know the
operation is acting on a directory and many problems may occur.

DOKAN_OPERATIONS.Cleanup is invoked when the function CloseHandle in the Windows API is
executed. If the file system application stored a file handle in the
Context variable when the function DOKAN_OPERATIONS.ZwCreateFile is invoked, this should
be closed in the \c Cleanup function, not in \c CloseFile function. If the
user application calls CloseHandle and subsequently opens the same
file, the \c CloseFile function of the file system application may not be
invoked before the \c CreateFile API is called and therefore may cause a sharing
violation error since the \c HANDLE has not been closed. 

### Find Files

DOKAN_OPERATIONS.FindFiles or DOKAN_OPERATIONS.FindFilesWithPattern are called in order to respond to
directory listing requests. One of the two functions should be implemented. 

For each directory entry, file system applications should call the function FillFindData (passed as a
function pointer to FindFiles, FindFilesWithPattern) with the
\ref DOKAN_FIND_DATA structure filled with directory information:
\c FillFindData( &dokanFindData, DokanFileInfo ).  \ref DOKAN_FIND_DATA.FileName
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

As stated above, the file system can be mounted by invoking \ref DokanMain function or \ref DokanCreateFileSystem.
The function \ref DokanMain blocks until the file system is unmounted while \ref DokanCreateFileSystem only blocks until the file system is mounted.
File system applications should fill \ref DOKAN_OPTIONS struct to describe the future device and \ref DOKAN_OPERATIONS with function pointers for file system operations (such as ZwCreateFile, ReadFile, CloseFile, ...) before passing these parameters to one of the functions.
Functions in \ref DOKAN_OPERATIONS struct need to be thread-safe, because they are called in several threads (unless the \ref DOKAN_OPTIONS.SingleThread is used) with different execution contexts.

\ref DokanMain can instantly return a \ref DokanMainResult status in case of mount failure.
\ref DokanCreateFileSystem will provide a \ref DOKAN_HANDLE that can be used with \ref DokanWaitForFileSystemClosed to wait until the filesystem is unmount or with \ref DokanIsFileSystemRunning to check if the filesystem is still running. \ref DokanCloseHandle will trigger an unmount and wait for it to be completed.

 \ref DOKAN_OPTIONS.Options with \ref DOKAN_OPTION flags describe the behavior of the device.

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
