#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <sddl.h>
#include "utils.h"
#include "fusemain.h"
#include "dokanfuse.h"
#include <cerrno>
#include <cstring>
#include <stdio.h>

#if defined(__GNUC__)
#define FPRINTF(f, args...)                                                   \
  do {                                                                         \
    fprintf(f, args);                                                         \
    fflush(f);                                                                 \
  } while (0)
#else
#define FPRINTF fprintf
#endif

#define the_impl                                                               \
  reinterpret_cast<impl_fuse_context *>(                                       \
      DokanFileInfo->DokanOptions->GlobalContext)

static_assert(sizeof(DOKAN_CREATE_PARAMS) ==
                      (sizeof(void *) == 8 ? 56u : 48u) &&
                  sizeof(DOKAN_CREATE_PARAMS) == DOKAN_CREATE_PARAMS_V3_0_SIZE,
              "DOKAN_CREATE_PARAMS ABI size mismatch");
static_assert(sizeof(DOKAN_CREATE_RESULT) == 32u &&
                  sizeof(DOKAN_CREATE_RESULT) == DOKAN_CREATE_RESULT_V3_0_SIZE,
              "DOKAN_CREATE_RESULT ABI size mismatch");
static_assert(sizeof(DOKAN_WRITE_RESULT) == 40u &&
                  sizeof(DOKAN_WRITE_RESULT) == DOKAN_WRITE_RESULT_V3_0_SIZE,
              "DOKAN_WRITE_RESULT ABI size mismatch");
static_assert(sizeof(DOKAN_MUTATION_RESULT) == 32u &&
                  sizeof(DOKAN_MUTATION_RESULT) ==
                      DOKAN_MUTATION_RESULT_V3_0_SIZE,
              "DOKAN_MUTATION_RESULT ABI size mismatch");
static_assert(sizeof(DOKAN_VOLUME_INFORMATION) ==
                      (sizeof(void *) == 8 ? 64u : 56u) &&
                  sizeof(DOKAN_VOLUME_INFORMATION) ==
                      DOKAN_VOLUME_INFORMATION_V3_0_SIZE,
              "DOKAN_VOLUME_INFORMATION ABI size mismatch");
static_assert(sizeof(DOKAN_FILE_INFORMATION) == 80u &&
                  sizeof(DOKAN_FILE_INFORMATION) ==
                      DOKAN_FILE_INFORMATION_V3_0_SIZE,
              "DOKAN_FILE_INFORMATION ABI size mismatch");
static_assert(sizeof(DOKAN_FIND_DATA) == (sizeof(void *) == 8 ? 88u : 80u) &&
                  sizeof(DOKAN_FIND_DATA) == DOKAN_FIND_DATA_V3_0_SIZE,
              "DOKAN_FIND_DATA ABI size mismatch");
static_assert(sizeof(DOKAN_BASIC_INFORMATION) == 40u &&
                  sizeof(DOKAN_BASIC_INFORMATION) ==
                      DOKAN_BASIC_INFORMATION_V3_0_SIZE,
              "DOKAN_BASIC_INFORMATION ABI size mismatch");
static_assert(sizeof(DOKAN_STREAM_DATA) == (sizeof(void *) == 8 ? 40u : 32u) &&
                  sizeof(DOKAN_STREAM_DATA) == DOKAN_STREAM_DATA_V3_0_SIZE,
              "DOKAN_STREAM_DATA ABI size mismatch");

HINSTANCE hFuseDllInstance;

extern "C" BOOL WINAPI DllMain(HINSTANCE hInstance, DWORD dwReason,
                               LPVOID lpReserved) {
  if (dwReason == DLL_PROCESS_ATTACH) {
    hFuseDllInstance = hInstance;
    DisableThreadLibraryCalls(hInstance);
  }
  return TRUE;
}

static int WalkDirectoryWithSetFuseContext(const DOKAN_FILE_INFO *DokanFileInfo,
                                           void *buf, const char *name,
                                           const struct FUSE_STAT *stbuf,
                                           FUSE_OFF_T off) {
  impl_fuse_context *impl = the_impl;
  if (impl->debug())
    FPRINTF(stderr, "WalkDirectoryWithSetFuseContext on thread " PRIuDWORD "\n",
            GetCurrentThreadId());

  impl_chain_guard guard(impl, DokanFileInfo->ProcessId);
  return impl->walk_directory(buf, name, stbuf, off);
}

static NTSTATUS DOKAN_CALLBACK
FuseFindFiles(LPCWSTR FileName,
              PFillFindData FillFindData,  // function pointer
              ULONG /*FindFlags*/, const DOKAN_FILE_INFO *DokanFileInfo) {
  impl_fuse_context *impl = the_impl;
  if (impl->debug())
    FPRINTF(stderr, "FindFiles: %ls\n", FileName);

  impl_chain_guard guard(impl, DokanFileInfo->ProcessId);
  return errno_to_ntstatus_error(
      impl->find_files(FileName, FillFindData, &WalkDirectoryWithSetFuseContext, DokanFileInfo));
}

static VOID DOKAN_CALLBACK FuseCleanup(LPCWSTR FileName,
                                       DOKAN_MUTATION_RESULT *Result,
                                       const DOKAN_FILE_INFO *DokanFileInfo) {
  impl_fuse_context *impl = the_impl;
  if (impl->debug())
	  FPRINTF(stderr, "Cleanup: %ls\n\n", FileName);

  impl_chain_guard guard(impl, DokanFileInfo->ProcessId);
  impl->cleanup(FileName, Result, DokanFileInfo);
}

struct Constant {
  DWORD value;
  const char *name;
};

#define CONST_START(name) Constant name[] = {
#define CONST_VAL(val) {val, #val},
#define CONST_END(name)                                                        \
  { 0, NULL }                                                                  \
  }                                                                            \
  ;

CONST_START(cAccessMode)
CONST_VAL(GENERIC_READ)
CONST_VAL(GENERIC_WRITE)
CONST_VAL(GENERIC_ALL)
CONST_VAL(GENERIC_EXECUTE)
CONST_VAL(DELETE)
CONST_VAL(READ_CONTROL)
CONST_VAL(WRITE_DAC)
CONST_VAL(WRITE_OWNER)
CONST_VAL(SYNCHRONIZE)
CONST_VAL(FILE_GENERIC_EXECUTE)
CONST_VAL(FILE_GENERIC_READ)
CONST_VAL(FILE_GENERIC_WRITE)
CONST_VAL(FILE_EXECUTE)
CONST_VAL(FILE_READ_ATTRIBUTES)
CONST_VAL(STANDARD_RIGHTS_EXECUTE)
CONST_VAL(FILE_READ_ATTRIBUTES)
CONST_VAL(FILE_READ_DATA)
CONST_VAL(FILE_READ_EA)
CONST_VAL(STANDARD_RIGHTS_READ)
CONST_VAL(FILE_APPEND_DATA)
CONST_VAL(FILE_WRITE_ATTRIBUTES)
CONST_VAL(FILE_WRITE_DATA)
CONST_VAL(FILE_WRITE_EA)
CONST_VAL(STANDARD_RIGHTS_WRITE)
CONST_VAL(FILE_ADD_FILE)
CONST_VAL(FILE_ADD_SUBDIRECTORY)
CONST_VAL(FILE_ALL_ACCESS)
CONST_VAL(FILE_APPEND_DATA)
CONST_VAL(FILE_CREATE_PIPE_INSTANCE)
CONST_VAL(FILE_DELETE_CHILD)
CONST_VAL(FILE_LIST_DIRECTORY)
CONST_VAL(FILE_TRAVERSE)
CONST_END(cAccessMode)

CONST_START(cShareMode)
CONST_VAL(FILE_SHARE_DELETE)
CONST_VAL(FILE_SHARE_READ)
CONST_VAL(FILE_SHARE_WRITE)
CONST_END(cShareMode)

CONST_START(cDisposition)
CONST_VAL(FILE_SUPERSEDE)
CONST_VAL(FILE_CREATE)
CONST_VAL(FILE_OPEN)
CONST_VAL(FILE_OPEN_IF)
CONST_VAL(FILE_OVERWRITE)
CONST_VAL(FILE_OVERWRITE_IF)
CONST_END(cDisposition)

void DebugConstant(const char *name, ULONG value, Constant *c) {
  while (c->name != nullptr && c->value != value)
    ++c;
  fprintf(stderr, "%s: %s (" PRIxULONG ")\n", name, c->name ? c->name : "unknown!",
          value);
}

void DebugConstantBit(const char *name, DWORD value, Constant *cs) {
  // check sorted and sort
  for (Constant *c = cs; c[1].name;) {
    if (c[0].value < c[1].value) {
      std::swap(c[0], c[1]);
      c = cs;
      continue;
    }
    ++c;
  }

  DWORD left = value;
  bool started = false;
  const char *sep = "";
  fprintf(stderr, "%s: ", name);
  for (Constant *c = cs; c->name; ++c) {
    if ((value & c->value) == c->value && (left & c->value) != 0) {
      fprintf(stderr, "%s%s", sep, c->name);
      sep = "|";
      left &= ~c->value;
      started = true;
    }
  }
  if (left || !started)
    fprintf(stderr, "%s0x%lX", sep, static_cast<long unsigned>(left));
  fprintf(stderr, "\n");
}

static ACCESS_MASK FuseMapGenericAccess(ACCESS_MASK access) {
  ACCESS_MASK mapped =
      access & ~static_cast<ACCESS_MASK>(GENERIC_READ | GENERIC_WRITE |
                                         GENERIC_EXECUTE | GENERIC_ALL);
  if ((access & GENERIC_READ) != 0) mapped |= FILE_GENERIC_READ;
  if ((access & GENERIC_WRITE) != 0) mapped |= FILE_GENERIC_WRITE;
  if ((access & GENERIC_EXECUTE) != 0) mapped |= FILE_GENERIC_EXECUTE;
  if ((access & GENERIC_ALL) != 0) mapped |= FILE_ALL_ACCESS;
  return mapped;
}

static NTSTATUS FuseResolveMaxAllowed(const DOKAN_CREATE_PARAMS *Params,
                                      const DOKAN_FILE_INFO *DokanFileInfo,
                                      ACCESS_MASK *GrantedOut) {
  const bool write_protected =
      DokanFileInfo->DokanOptions != nullptr &&
      (DokanFileInfo->DokanOptions->Options & DOKAN_OPTION_WRITE_PROTECT) != 0;
  ACCESS_MASK granted =
      write_protected
          ? static_cast<ACCESS_MASK>(FILE_GENERIC_READ | FILE_GENERIC_EXECUTE)
          : static_cast<ACCESS_MASK>(FILE_ALL_ACCESS);
  ACCESS_MASK remaining = Params->DesiredAccess;
  ACCESS_MASK prev = 0;
  if (Params->SecurityContext != nullptr) {
    const DOKAN_ACCESS_STATE &as = Params->SecurityContext->AccessState;
    if (as.RemainingDesiredAccess != 0 || as.PreviouslyGrantedAccess != 0) {
      remaining = as.RemainingDesiredAccess;
      prev = as.PreviouslyGrantedAccess;
    }
  }
  if (((remaining | prev) & ACCESS_SYSTEM_SECURITY) != 0) {
    granted |= ACCESS_SYSTEM_SECURITY;
  }
  const ACCESS_MASK required = FuseMapGenericAccess(remaining) &
                               ~static_cast<ACCESS_MASK>(MAXIMUM_ALLOWED);
  if ((required & ~(granted | prev)) != 0) {
    return STATUS_ACCESS_DENIED;
  }
  *GrantedOut = granted;
  return STATUS_SUCCESS;
}

static NTSTATUS FuseCreateOrOpenDirectory(impl_fuse_context *impl,
                                          LPCWSTR FileName,
                                          const DOKAN_CREATE_PARAMS *Params,
                                          DOKAN_CREATE_RESULT *Result,
                                          DOKAN_FILE_INFO *DokanFileInfo) {
  const ULONG disp = Params->CreateDisposition;
  const bool sd_failed =
      (Params->Flags & DOKAN_CREATE_PARAM_SD_ASSIGN_FAILED) != 0;
  if (disp == FILE_OPEN) {
    const int rc = impl->open_directory(FileName, DokanFileInfo);
    if (rc == 0) {
      Result->Information = FILE_OPENED;
      Result->Flags |= DOKAN_CREATE_RESULT_HAS_INFORMATION;
    }
    return errno_to_ntstatus_error(rc);
  }
  if (disp == FILE_CREATE) {
    if (sd_failed) {
      return Params->SdAssignStatus;
    }
    const int rc = impl->create_directory(FileName, DokanFileInfo);
    if (rc == 0) {
      Result->Information = FILE_CREATED;
      Result->Flags |= DOKAN_CREATE_RESULT_HAS_INFORMATION;
    }
    return errno_to_ntstatus_error(rc);
  }
  if (disp != FILE_OPEN_IF) {
    return STATUS_INVALID_PARAMETER;
  }
  if (sd_failed) {
    const int rc = impl->open_directory(FileName, DokanFileInfo);
    if (rc == -ENOENT) {
      return impl->resolve_sd_assign_missing_status(FileName,
                                                    Params->SdAssignStatus);
    }
    if (rc == 0) {
      Result->Information = FILE_OPENED;
      Result->Flags |= DOKAN_CREATE_RESULT_HAS_INFORMATION;
    }
    return errno_to_ntstatus_error(rc);
  }
  int rc = impl->create_directory(FileName, DokanFileInfo);
  if (rc == 0) {
    Result->Information = FILE_CREATED;
    Result->Flags |= DOKAN_CREATE_RESULT_HAS_INFORMATION;
    return STATUS_SUCCESS;
  }
  if (rc == -EEXIST) {
    rc = impl->open_directory(FileName, DokanFileInfo);
    if (rc == 0) {
      Result->Information = FILE_OPENED;
      Result->Flags |= DOKAN_CREATE_RESULT_HAS_INFORMATION;
    }
  }
  return errno_to_ntstatus_error(rc);
}

static NTSTATUS DOKAN_CALLBACK FuseCreateFile(LPCWSTR FileName,
                                              const DOKAN_CREATE_PARAMS *Params,
                                              DOKAN_CREATE_RESULT *Result,
                                              DOKAN_FILE_INFO *DokanFileInfo) {
  impl_fuse_context *impl = the_impl;

  if (impl->debug()) {
    FPRINTF(stderr, "CreateFile: %ls\n", FileName);
    DebugConstantBit("\tDesiredAccess", Params->DesiredAccess, cAccessMode);
    DebugConstantBit("\tShareAccess", Params->ShareAccess, cShareMode);
    DebugConstant("\tDisposition", Params->CreateDisposition, cDisposition);
    FPRINTF(stderr, "\tAttributes: " PRIuULONG " (0x" PRIxULONG ")\n",
            Params->FileAttributes, Params->FileAttributes);
    FPRINTF(stderr, "\tOptions: " PRIuULONG " (0x" PRIxULONG ")\n",
            Params->CreateOptions, Params->CreateOptions);
    fflush(stderr);
  }

  if (Params->AllocationSize.QuadPart < 0) {
    return STATUS_INVALID_PARAMETER;
  }

  const bool has_max_allowed = (Params->DesiredAccess & MAXIMUM_ALLOWED) != 0;
  ACCESS_MASK granted_access = 0;
  DWORD effective_access = Params->DesiredAccess;
  if (has_max_allowed) {
    const NTSTATUS access_status =
        FuseResolveMaxAllowed(Params, DokanFileInfo, &granted_access);
    if (access_status != STATUS_SUCCESS) {
      return access_status;
    }
    effective_access = granted_access;
  }

  impl_chain_guard guard(impl, DokanFileInfo->ProcessId);

  NTSTATUS status;
  if ((Params->CreateOptions & FILE_DIRECTORY_FILE) == FILE_DIRECTORY_FILE) {
    status = FuseCreateOrOpenDirectory(impl, FileName, Params, Result,
                                       DokanFileInfo);
  } else {
    status = impl->create_file(FileName, Params, effective_access, Result,
                               DokanFileInfo);
  }
  if (status == STATUS_SUCCESS && has_max_allowed) {
    Result->GrantedAccess = granted_access;
    Result->Flags |= DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS;
  }
  return status;
}

static VOID DOKAN_CALLBACK FuseCloseFile(LPCWSTR FileName,
                                         const DOKAN_FILE_INFO *DokanFileInfo) {
  impl_fuse_context *impl = the_impl;
  if (impl->debug())
    FPRINTF(stderr, "Close: %ls\n\n", FileName);

  impl_chain_guard guard(impl, DokanFileInfo->ProcessId);
  impl->close_file(FileName, DokanFileInfo);
}

static NTSTATUS DOKAN_CALLBACK FuseReadFile(
    LPCWSTR FileName, LPVOID Buffer, DWORD BufferLength, LPDWORD ReadLength,
    LONGLONG Offset, const DOKAN_FILE_INFO *DokanFileInfo) {
  impl_fuse_context *impl = the_impl;
  if (impl->debug())
    FPRINTF(stderr, "ReadFile: %ls from %lld len %u\n", FileName,
             static_cast<__int64>(Offset), static_cast<unsigned>(BufferLength));

  impl_chain_guard guard(impl, DokanFileInfo->ProcessId);
  return errno_to_ntstatus_error(impl->read_file(
      FileName, Buffer, BufferLength, ReadLength, Offset, DokanFileInfo));
}

static NTSTATUS DOKAN_CALLBACK
FuseWriteFile(LPCWSTR FileName, LPCVOID Buffer, DWORD NumberOfBytesToWrite,
              LONGLONG Offset, DOKAN_WRITE_RESULT *Result,
              const DOKAN_FILE_INFO *DokanFileInfo) {
  impl_fuse_context *impl = the_impl;
  if (impl->debug())
    FPRINTF(stderr, "WriteFile: %ls, offset %lld, length " PRIuDWORD "\n", FileName,
             Offset, NumberOfBytesToWrite);

  impl_chain_guard guard(impl, DokanFileInfo->ProcessId);
  return errno_to_ntstatus_error(impl->write_file(
      FileName, Buffer, NumberOfBytesToWrite, Offset, Result, DokanFileInfo));
}

static NTSTATUS DOKAN_CALLBACK
FuseFlushFileBuffers(LPCWSTR FileName, const DOKAN_FILE_INFO *DokanFileInfo) {
  impl_fuse_context *impl = the_impl;
  if (impl->debug())
    FPRINTF(stderr, "FlushFileBuffers: %ls\n", FileName);

  impl_chain_guard guard(impl, DokanFileInfo->ProcessId);
  return errno_to_ntstatus_error(
      impl->flush_file_buffers(FileName, DokanFileInfo));
}

static NTSTATUS DOKAN_CALLBACK FuseGetFileInformation(
    LPCWSTR FileName, PDOKAN_FILE_INFORMATION HandleFileInformation,
    const DOKAN_FILE_INFO *DokanFileInfo) {
  impl_fuse_context *impl = the_impl;
  if (impl->debug())
    FPRINTF(stderr, "GetFileInfo: : %ls\n", FileName);

  impl_chain_guard guard(impl, DokanFileInfo->ProcessId);
  return errno_to_ntstatus_error(impl->get_file_information(
      FileName, HandleFileInformation, DokanFileInfo));
}

static NTSTATUS DOKAN_CALLBACK
FuseSetFileDisposition(LPCWSTR FileName, ULONG DispositionFlags,
                       const DOKAN_FILE_INFO *DokanFileInfo) {
  impl_fuse_context *impl = the_impl;
  if (impl->debug())
    FPRINTF(stderr, "SetFileDisposition: %ls\n", FileName);

  if ((DispositionFlags & FILE_DISPOSITION_DELETE) == 0) {
    return STATUS_SUCCESS;
  }

  impl_chain_guard guard(impl, DokanFileInfo->ProcessId);
  if (DokanFileInfo->IsDirectory) {
    return errno_to_ntstatus_error(
        impl->delete_directory(FileName, DokanFileInfo));
  }
  return errno_to_ntstatus_error(impl->delete_file(FileName, DokanFileInfo));
}

static NTSTATUS DOKAN_CALLBACK
FuseMoveFile(LPCWSTR FileName,  // existing file name
             LPCWSTR NewFileName, ULONG RenameFlags,
             const DOKAN_FILE_INFO *DokanFileInfo) {
  impl_fuse_context *impl = the_impl;
  if (impl->debug())
    FPRINTF(stderr, "MoveFile: %ls -> %ls\n\n", FileName, NewFileName);

  impl_chain_guard guard(impl, DokanFileInfo->ProcessId);
  // Legacy FUSE 2.x move_file maps only FILE_RENAME_REPLACE_IF_EXISTS.
  // FILE_RENAME_POSIX_SEMANTICS and FILE_RENAME_IGNORE_READONLY_ATTRIBUTE
  // handling is deferred to the dokan_fuse rewrite (#1384); pin-state and
  // storage-reserve flags have no FUSE equivalent.
  BOOL replaceIfExisting =
      (RenameFlags & FILE_RENAME_REPLACE_IF_EXISTS) != 0 ? TRUE : FALSE;
  return errno_to_ntstatus_error(
      impl->move_file(FileName, NewFileName, replaceIfExisting, DokanFileInfo));
}

static NTSTATUS DOKAN_CALLBACK
FuseLockFile(LPCWSTR FileName, ULONGLONG ByteOffset, ULONGLONG Length,
             ULONG Key, ULONG LockFlags, const DOKAN_FILE_INFO *DokanFileInfo) {
  impl_fuse_context *impl = the_impl;
  if (impl->debug())
    FPRINTF(stderr, "LockFile: %ls\n", FileName);

  if ((LockFlags & ~(DOKAN_LOCK_EXCLUSIVE | DOKAN_LOCK_FAIL_IMMEDIATELY)) != 0u)
    return STATUS_INVALID_PARAMETER;
  // POSIX struct flock and impl_file_lock cannot represent NT lock keys,
  // zero-length ranges, or overflowing/unsigned-high ranges, and the built-in
  // fallback supports only exclusive non-blocking locks. Reject upfront with
  // STATUS_NOT_SUPPORTED because errno_to_ntstatus_error maps EINVAL to
  // STATUS_NOT_IMPLEMENTED.
  if (!impl->supports_lock_range(ByteOffset, Length, Key) ||
      !impl->supports_lock_flags(LockFlags))
    return STATUS_NOT_SUPPORTED;

  impl_chain_guard guard(impl, DokanFileInfo->ProcessId);
  return errno_to_ntstatus_error(impl->lock_file(
      FileName, ByteOffset, Length, Key, LockFlags, DokanFileInfo));
}

static NTSTATUS DOKAN_CALLBACK
FuseUnlockFile(LPCWSTR FileName, ULONGLONG ByteOffset, ULONGLONG Length,
               ULONG Key, const DOKAN_FILE_INFO *DokanFileInfo) {
  impl_fuse_context *impl = the_impl;
  if (impl->debug())
    FPRINTF(stderr, "UnlockFile: %ls\n", FileName);

  if (!impl->supports_lock_range(ByteOffset, Length, Key))
    return STATUS_NOT_SUPPORTED;

  impl_chain_guard guard(impl, DokanFileInfo->ProcessId);
  return errno_to_ntstatus_error(
      impl->unlock_file(FileName, ByteOffset, Length, Key, DokanFileInfo));
}

static NTSTATUS DOKAN_CALLBACK
FuseSetEndOfFile(LPCWSTR FileName, LONGLONG ByteOffset,
                 const DOKAN_FILE_INFO *DokanFileInfo) {
  impl_fuse_context *impl = the_impl;
  if (impl->debug())
    FPRINTF(stderr, "SetEndOfFile: %ls, %lld\n", FileName, ByteOffset);

  impl_chain_guard guard(impl, DokanFileInfo->ProcessId);
  return errno_to_ntstatus_error(
      impl->set_end_of_file(FileName, ByteOffset, DokanFileInfo));
}

static NTSTATUS DOKAN_CALLBACK FuseSetAllocationSize(
    LPCWSTR FileName, LONGLONG ByteOffset, DOKAN_MUTATION_RESULT *Result,
    const DOKAN_FILE_INFO *DokanFileInfo) {
  if (ByteOffset < 0 || Result == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  impl_fuse_context *impl = the_impl;
  if (impl->debug())
    FPRINTF(stderr, "SetAllocationSize: %ls, %lld\n", FileName, ByteOffset);

  impl_chain_guard guard(impl, DokanFileInfo->ProcessId);

  DOKAN_FILE_INFORMATION dokanFileInfo;
  ZeroMemory(&dokanFileInfo, sizeof(DOKAN_FILE_INFORMATION));
  dokanFileInfo.StructSize = sizeof(DOKAN_FILE_INFORMATION);

  NTSTATUS ret = errno_to_ntstatus_error(
      impl->get_file_information(FileName, &dokanFileInfo, DokanFileInfo));
  if (ret != STATUS_SUCCESS) {
    return ret;
  }

  LONGLONG newEof = dokanFileInfo.EndOfFile.QuadPart;
  if (ByteOffset < newEof) {
    // End-of-file must remain <= allocation size; truncate when shrinking below
    // the current EOF.
    ret = errno_to_ntstatus_error(
        impl->set_end_of_file(FileName, ByteOffset, DokanFileInfo));
    if (ret != STATUS_SUCCESS) {
      return ret;
    }
    newEof = ByteOffset;
  }
  // FUSE 2.x has no fallocate hook, so report aligned newEof to match
  // get_file_information's auto-aligned AllocationSize.
  if (newEof >= 0) {
    Result->EndOfFile.QuadPart = newEof;
    Result->AllocationSize.QuadPart =
        impl_fuse_context::align_allocation_size(newEof, DokanFileInfo);
    Result->Flags |= DOKAN_MUTATION_RESULT_HAS_SIZES;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS DOKAN_CALLBACK FuseSetFileBasicInformation(
    LPCWSTR FileName, const DOKAN_BASIC_INFORMATION *BasicInfo,
    const DOKAN_FILE_INFO *DokanFileInfo) {
  impl_fuse_context *impl = the_impl;
  if (impl->debug())
    FPRINTF(stderr, "SetFileBasicInformation: %ls\n", FileName);

  impl_chain_guard guard(impl, DokanFileInfo->ProcessId);
  if (BasicInfo->FileAttributes != 0) {
    NTSTATUS attrStatus = errno_to_ntstatus_error(impl->set_file_attributes(
        FileName, BasicInfo->FileAttributes, DokanFileInfo));
    if (attrStatus != STATUS_SUCCESS) {
      return attrStatus;
    }
  }

  if (BasicInfo->CreationTime.QuadPart != 0 ||
      BasicInfo->LastAccessTime.QuadPart != 0 ||
      BasicInfo->LastWriteTime.QuadPart != 0) {
    FILETIME creation;
    FILETIME lastAccess;
    FILETIME lastWrite;
    creation.dwLowDateTime = BasicInfo->CreationTime.LowPart;
    creation.dwHighDateTime =
        static_cast<DWORD>(BasicInfo->CreationTime.HighPart);
    lastAccess.dwLowDateTime = BasicInfo->LastAccessTime.LowPart;
    lastAccess.dwHighDateTime =
        static_cast<DWORD>(BasicInfo->LastAccessTime.HighPart);
    lastWrite.dwLowDateTime = BasicInfo->LastWriteTime.LowPart;
    lastWrite.dwHighDateTime =
        static_cast<DWORD>(BasicInfo->LastWriteTime.HighPart);

    return errno_to_ntstatus_error(impl->set_file_time(
        FileName, &creation, &lastAccess, &lastWrite, DokanFileInfo));
  }

  return STATUS_SUCCESS;
}

static NTSTATUS DOKAN_CALLBACK FuseGetDiskFreeSpace(
    PULONGLONG FreeBytesAvailable, PULONGLONG TotalNumberOfBytes,
    PULONGLONG TotalNumberOfFreeBytes, const DOKAN_FILE_INFO *DokanFileInfo) {
  impl_fuse_context *impl = the_impl;
  if (impl->debug())
    FPRINTF(stderr, "GetDiskFreeSpace\n");

  impl_chain_guard guard(impl, DokanFileInfo->ProcessId);
  return errno_to_ntstatus_error(
      impl->get_disk_free_space(FreeBytesAvailable, TotalNumberOfBytes,
                                TotalNumberOfFreeBytes, DokanFileInfo));
}

static NTSTATUS DOKAN_CALLBACK
GetVolumeInformation(DOKAN_VOLUME_INFORMATION *VolumeInfo,
                     const DOKAN_FILE_INFO *DokanFileInfo) {
  if (VolumeInfo == nullptr) return STATUS_INVALID_PARAMETER;

  impl_fuse_context *impl = the_impl;
  if (impl->debug())
    FPRINTF(stderr, "GetVolumeInformation\n");

  impl_chain_guard guard(impl, DokanFileInfo->ProcessId);
  VolumeInfo->VolumeSerialNumber = 0;
  VolumeInfo->MaximumComponentLength = 255;
  DWORD fsFlags = 0;
  const int rc = impl->get_volume_information(
      VolumeInfo->VolumeNameBuffer, VolumeInfo->VolumeNameSize,
      VolumeInfo->FileSystemNameBuffer, VolumeInfo->FileSystemNameSize,
      DokanFileInfo, &fsFlags);
  VolumeInfo->FileSystemFlags = fsFlags;
  return errno_to_ntstatus_error(rc);
}

static NTSTATUS DOKAN_CALLBACK
FuseMounted(LPCWSTR /*MountPoint*/, const DOKAN_FILE_INFO *DokanFileInfo) {
  impl_fuse_context *impl = the_impl;
  if (impl->debug())
    FPRINTF(stderr, "Mounted\n");

  impl_chain_guard guard(impl, DokanFileInfo->ProcessId);
  return errno_to_ntstatus_error(impl->mounted(DokanFileInfo));
}

static NTSTATUS DOKAN_CALLBACK
FuseUnmounted(const DOKAN_FILE_INFO *DokanFileInfo) {
  impl_fuse_context *impl = the_impl;
  if (impl->debug())
    FPRINTF(stderr, "Unmount\n");

  impl_chain_guard guard(impl, DokanFileInfo->ProcessId);
  return errno_to_ntstatus_error(impl->unmounted(DokanFileInfo));
}

int fuse_interrupted(void) {
  return 0; // TODO: fix this
}

static DOKAN_OPERATIONS make_dokan_operations() {
  DOKAN_OPERATIONS ops;
  ZeroMemory(&ops, sizeof(DOKAN_OPERATIONS));
  ops.StructSize = sizeof(ops);
  ops.ZwCreateFile = FuseCreateFile;
  ops.Cleanup = FuseCleanup;
  ops.CloseFile = FuseCloseFile;
  ops.ReadFile = FuseReadFile;
  ops.WriteFile = FuseWriteFile;
  ops.FlushFileBuffers = FuseFlushFileBuffers;
  ops.GetFileInformation = FuseGetFileInformation;
  ops.FindFiles = FuseFindFiles;
  ops.FindFilesWithPattern = nullptr;
  ops.SetFileBasicInformation = FuseSetFileBasicInformation;
  ops.SetFileDisposition = FuseSetFileDisposition;
  ops.MoveFile = FuseMoveFile;
  ops.SetEndOfFile = FuseSetEndOfFile;
  ops.SetAllocationSize = FuseSetAllocationSize;
  ops.SetValidDataLength = nullptr;
  ops.LockFile = FuseLockFile;
  ops.UnlockFile = FuseUnlockFile;
  ops.GetDiskFreeSpace = FuseGetDiskFreeSpace;
  ops.GetVolumeInformation = GetVolumeInformation;
  ops.Mounted = FuseMounted;
  ops.Unmounted = FuseUnmounted;
  ops.GetFileSecurity = nullptr;
  ops.SetFileSecurity = nullptr;
  ops.FindStreams = nullptr;
  return ops;
}

static DOKAN_OPERATIONS dokanOperations = make_dokan_operations();

int do_fuse_loop(struct fuse *fs, bool mt) {
  if (!fs->ch.get() || fs->ch->mountpoint.empty())
    return -1;

  // Calculate umasks
  int umask = fs->conf.umask;
  if (umask == 0)
    umask = 0777; // It's OCTAL! Really!
  int dirumask = fs->conf.dirumask;
  if (dirumask == 0)
    dirumask = umask;
  int fileumask = fs->conf.fileumask;
  if (fileumask == 0)
    fileumask = umask;

  impl_fuse_context impl(fs, &fs->ops, fs->user_data, fs->conf.debug != 0,
                         fileumask, dirumask, fs->conf.fsname, fs->conf.volname,
                         fs->conf.uncname, fs->conf.max_read);

  // Parse Dokan options (DokanMain deep-copies them into an owned snapshot).
  DOKAN_OPTIONS dokanOptions{};

  wchar_t uncName[MAX_PATH + 1];
  dokanOptions.GlobalContext = reinterpret_cast<ULONG64>(&impl);
  if (fs->conf.mountManager)
    dokanOptions.Options |= DOKAN_OPTION_MOUNT_MANAGER;
  else {
    if (fs->conf.removableDrive) {
      dokanOptions.Options |= DOKAN_OPTION_REMOVABLE;
    }
    if (fs->conf.networkDrive) {
      dokanOptions.Options |= DOKAN_OPTION_NETWORK;
      if (fs->conf.uncname) {
        mbstowcs(uncName, fs->conf.uncname, MAX_PATH);
        dokanOptions.UNCName = uncName;
      }
    }
  }

  wchar_t mount[MAX_PATH + 1];
  if (utf8_to_wchar_buf(fs->ch->mountpoint.c_str(), mount, MAX_PATH) == -1) {
    return -1;
  }

  dokanOptions.StructSize = sizeof(DOKAN_OPTIONS);
  dokanOptions.Version = DOKAN_VERSION;
  dokanOptions.MountPoint = mount;
  dokanOptions.SingleThread = !mt;
  dokanOptions.Timeout = fs->conf.timeoutInSec * 1000;
  dokanOptions.AllocationUnitSize = fs->conf.allocationUnitSize;
  dokanOptions.SectorSize = fs->conf.sectorSize;

  // Debug
  if (fs->conf.debug)
    dokanOptions.Options |= DOKAN_OPTION_DEBUG | DOKAN_OPTION_STDERR;

  // Read only
  if (fs->conf.readonly) dokanOptions.Options |= DOKAN_OPTION_WRITE_PROTECT;

  // Allow IPC batching
  if (fs->conf.allowIpcBatching)
    dokanOptions.Options |= DOKAN_OPTION_ALLOW_IPC_BATCHING;

  // Load Dokan DLL
  if (!fs->ch->init()) {
    return -1; // Couldn't load DLL. TODO: UGLY!!
  }

  // The main loop!
  fs->within_loop = true;
  int res = fs->ch->ResolvedDokanMain(&dokanOptions, &dokanOperations);
  fs->within_loop = false;
  return res;
}

namespace {

template <typename Fn>
bool ResolveDokanExport(HMODULE dll, const char *name, Fn *out) {
  static_assert(sizeof(Fn) == sizeof(FARPROC),
                "Function pointer size must match FARPROC");
  FARPROC proc = GetProcAddress(dll, name);
  if (!proc) return false;
  std::memcpy(out, &proc, sizeof(proc));
  return true;
}

}  // namespace

bool fuse_chan::init() {
  if (dokanInitialized) return true;
  if (!dokanDll) dokanDll = LoadLibraryW(DOKAN_DLL);
  if (!dokanDll)
    return false;

  // check version
  typedef ULONG(__stdcall * DokanVersionType)();
  DokanVersionType ResolvedDokanVersion = nullptr;
  if (!ResolveDokanExport(dokanDll, "DokanVersion", &ResolvedDokanVersion))
    return false;
  const ULONG loadedVersion = ResolvedDokanVersion();
  if (loadedVersion < DOKAN_VERSION || DOKAN_VERSION_MAJOR(loadedVersion) !=
                                           DOKAN_VERSION_MAJOR(DOKAN_VERSION)) {
    return false;
  }

  DokanInitType dokanInit = nullptr;
  DokanShutdownType dokanShutdown = nullptr;
  DokanMainType dokanMain = nullptr;
  DokanUnmountType dokanUnmount = nullptr;
  DokanRemoveMountPointType dokanRemoveMountPoint = nullptr;
  if (!ResolveDokanExport(dokanDll, "DokanInit", &dokanInit) ||
      !ResolveDokanExport(dokanDll, "DokanShutdown", &dokanShutdown) ||
      !ResolveDokanExport(dokanDll, "DokanMain", &dokanMain) ||
      !ResolveDokanExport(dokanDll, "DokanUnmount", &dokanUnmount) ||
      !ResolveDokanExport(dokanDll, "DokanRemoveMountPoint",
                          &dokanRemoveMountPoint)) {
    return false;
  }
  if (dokanInit(nullptr) != DOKAN_SUCCESS) return false;

  // Publish resolved entry points only after DokanInit succeeds so teardown
  // (fuse_teardown -> fuse_unmount) cannot unmount an unrelated filesystem at
  // the same mount point after an initialization failure.
  ResolvedDokanInit = dokanInit;
  ResolvedDokanShutdown = dokanShutdown;
  ResolvedDokanMain = dokanMain;
  ResolvedDokanUnmount = dokanUnmount;
  ResolvedDokanRemoveMountPoint = dokanRemoveMountPoint;
  dokanInitialized = true;
  return true;
}

fuse_chan::~fuse_chan() {
  if (dokanDll) {
    if (dokanInitialized && ResolvedDokanShutdown) {
      (void)ResolvedDokanShutdown();
    }
    FreeLibrary(dokanDll);
  }
}

///////////////////////////////////////////////////////////////////////////////////////
////// This are just "emulators" of native FUSE api for the sake of compatibility
///////////////////////////////////////////////////////////////////////////////////////
#define FUSE_LIB_OPT(t, p, v)                                                  \
  { t, offsetof(struct fuse_config, p), v }

enum { KEY_HELP };

static const struct fuse_opt fuse_lib_opts[] = {
    FUSE_OPT_KEY("-h", KEY_HELP),
    FUSE_OPT_KEY("--help", KEY_HELP),
    FUSE_OPT_KEY("debug", FUSE_OPT_KEY_KEEP),
    FUSE_OPT_KEY("-d", FUSE_OPT_KEY_KEEP),
    FUSE_LIB_OPT("debug", debug, 1),
    FUSE_LIB_OPT("-d", debug, 1),
    FUSE_LIB_OPT("rdonly", readonly, 1),
    FUSE_LIB_OPT("-r", readonly, 1),
    FUSE_LIB_OPT("umask=%o", umask, 0),
    FUSE_LIB_OPT("fileumask=%o", fileumask, 0),
    FUSE_LIB_OPT("dirumask=%o", dirumask, 0),
    FUSE_LIB_OPT("fsname=%s", fsname, 0),
    FUSE_LIB_OPT("volname=%s", volname, 0),
    FUSE_LIB_OPT("uncname=%s", uncname, 0),
    FUSE_LIB_OPT("setsignals=%s", setsignals, 0),
    FUSE_LIB_OPT("daemon_timeout=%d", timeoutInSec, 0),
    FUSE_LIB_OPT("alloc_unit_size=%lu", allocationUnitSize, 0),
    FUSE_LIB_OPT("sector_size=%lu", sectorSize, 0),
    FUSE_LIB_OPT("max_read=%lu", max_read, MAX_READ_SIZE),
    FUSE_LIB_OPT("-n", networkDrive, 1),
    FUSE_LIB_OPT("-m", mountManager, 1),
    FUSE_LIB_OPT("-p", removableDrive, 1),
    FUSE_LIB_OPT("-b", allowIpcBatching, 1),
    FUSE_OPT_END};

static void fuse_lib_help(void) {
  fprintf(
      stderr,
      "    -o umask=M             set file and directory permissions (octal)\n"
      "    -o fileumask=M         set file permissions (octal)\n"
      "    -o dirumask=M          set directory permissions (octal)\n"
      "    -o fsname=M            set filesystem name\n"
      "    -o volname=M           set volume name\n"
      "    -o uncname=M           set UNC name\n"
      "    -o setsignals=M        set signal usage (1 to use)\n"
      "    -o daemon_timeout=M    set timeout in seconds\n"
      "    -o alloc_unit_size=M   set allocation unit size\n"
      "    -o sector_size=M       set sector size\n"
      "    -o max_read=M          set max read size. 0 for not infinite\n"
      "    -n                     use network drive\n"
      "    -m                     use mount manager\n"
      "    -p                     use removable drive\n"
      "    -b                     enable ipc batching\n"
      "\n");
}

static int fuse_lib_opt_proc(void *data, const char *arg, int key,
                             struct fuse_args *outargs) {
  (void)arg;
  (void)outargs;

  if (key == KEY_HELP) {
    struct fuse_config *conf = static_cast<struct fuse_config *>(data);
    fuse_lib_help();
    conf->help = 1;
  }

  return 1;
}

int fuse_is_lib_option(const char *opt) {
  return fuse_opt_match(fuse_lib_opts, opt);
}

int fuse_loop_mt(struct fuse *f) { return do_fuse_loop(f, true); }

int fuse_loop(struct fuse *f) { return do_fuse_loop(f, false); }

struct fuse_chan *fuse_mount(const char *mountpoint, struct fuse_args *args) {
  if (mountpoint == nullptr || mountpoint[0] == '\0')
    return nullptr;

  std::unique_ptr<fuse_chan> chan(new fuse_chan());
  // NOTE: we used to do chan->init() here to check that Dokan DLLs can be
  // loaded.
  // However, this does not live well with Cygwin. It's common for filesystem
  // drivers
  // to daemon()ize themselves (which involves fork() call) and forking doesn't
  // work
  // with Dokan. So defer loading until the main loop.

  chan->mountpoint = mountpoint;
  return chan.release();
}

void fuse_unmount(const char *mountpoint, struct fuse_chan *ch) {
  if (mountpoint == nullptr || mountpoint[0] == '\0')
    return;

  fuse_chan chan;
  if (!ch) {
    ch = &chan;
    if (!ch->init()) return;
    ch->mountpoint = mountpoint;
  }

  // Unmount attached FUSE filesystem
  if (ch->ResolvedDokanRemoveMountPoint) {
    wchar_t wmountpoint[MAX_PATH + 1];
    if (utf8_to_wchar_buf(mountpoint, wmountpoint, MAX_PATH) == -1) {
      return;
    }
    wchar_t &last = wmountpoint[wcslen(wmountpoint) - 1];
    if (last == L'\\' || last == L'/')
      last = L'\0';
    ch->ResolvedDokanRemoveMountPoint(wmountpoint);
    return;
  }
  if (ch->ResolvedDokanUnmount)
    ch->ResolvedDokanUnmount(mountpoint[0]); // Ugly :(
}

// Used from fuse_helpers.c
extern "C" int fuse_session_exit(struct fuse_session *se) {
  fuse_unmount(se->ch->mountpoint.c_str(), se->ch);
  return 0;
}

struct fuse *fuse_new(struct fuse_chan *ch, struct fuse_args *args,
                      const struct fuse_operations *op, size_t op_size,
                      void *user_data) {
  std::unique_ptr<fuse> res(new fuse());
  res->sess.ch = ch;
  res->ch.reset(ch); // Attach channel
  res->user_data = user_data;

  // prepare 'safe' options
  fuse_operations safe_ops = {nullptr};
  memcpy(&safe_ops, op,
         op_size > sizeof(safe_ops) ? sizeof(safe_ops) : op_size);
  res->ops = safe_ops;

  // Get debug param and filesystem name
  if (fuse_opt_parse(args, &res->conf, fuse_lib_opts, fuse_lib_opt_proc) == -1)
    return nullptr;
  // res->conf.debug=1;

  return res.release();
}

void fuse_exit(struct fuse *f) {
  // A hack - unmount the attached filesystem, it will cause the loop to end
  if (f == nullptr || !f->ch.get() || f->ch->mountpoint.empty())
    return;
  // Unmount attached FUSE filesystem
  fuse_unmount(f->ch->mountpoint.c_str(), f->ch.get());
}

void fuse_destroy(struct fuse *f) { delete f; }

struct fuse *fuse_setup(int argc, char *argv[],
                        const struct fuse_operations *op, size_t op_size,
                        char **mountpoint, int *multithreaded,
                        void *user_data) {
  struct fuse_args args = FUSE_ARGS_INIT(argc, argv);
  struct fuse_chan *ch = nullptr;
  struct fuse *fuse;
  int foreground;
  int res;

  res = fuse_parse_cmdline(&args, mountpoint, multithreaded, &foreground);
  if (res == -1)
    return nullptr;

  ch = fuse_mount(*mountpoint, &args);

  fuse = fuse_new(ch, &args, op, op_size, user_data);
  fuse_opt_free_args(&args);
  if (fuse == nullptr || ch == nullptr)
    goto err_unmount;

  res = fuse_daemonize(foreground);
  if (res == -1)
    goto err_unmount;

  if (fuse->conf.setsignals) {
    res = fuse_set_signal_handlers(fuse_get_session(fuse));
    if (res == -1)
      goto err_unmount;
  }

  return fuse;

err_unmount:
  fuse_unmount(*mountpoint, ch);
  if (fuse)
    fuse_destroy(fuse);
  free(*mountpoint);
  return nullptr;
}

void fuse_teardown(struct fuse *fuse, char *mountpoint) {
  struct fuse_session *se = fuse_get_session(fuse);
  struct fuse_chan *ch = se->ch;
  if (fuse->conf.setsignals)
    fuse_remove_signal_handlers(se);
  fuse_unmount(mountpoint, ch);
  fuse_destroy(fuse);
  free(mountpoint);
}

int fuse_exited(struct fuse *f) { return !f->within_loop; }

struct fuse_session *fuse_get_session(struct fuse *f) {
  return &f->sess;
}

int fuse_main_real(int argc, char *argv[], const struct fuse_operations *op,
                   size_t op_size, void *user_data) {
  struct fuse *fuse;
  char *mountpoint;
  int multithreaded;
  int res;

  fuse = fuse_setup(argc, argv, op, op_size, &mountpoint, &multithreaded,
                    user_data);
  if (fuse == nullptr)
    return 1;

  // MT loops are only supported on MSVC
  if (multithreaded)
    res = fuse_loop_mt(fuse);
  else
    res = fuse_loop(fuse);

  fuse_teardown(fuse, mountpoint);
  if (res < 0)
    return 1;

  return 0;
}
