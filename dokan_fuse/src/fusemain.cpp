#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#include <errno.h>
#include <sys/utime.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <limits.h>
#ifndef _MSC_VER
#include <unistd.h>
#endif
#include <limits>
#include <map>

#include "fusemain.h"
#include "utils.h"

#ifndef S_ISLNK
#define S_ISLNK(mode) __S_ISTYPE((mode), __S_IFLNK)
#endif
#define __S_IFLNK 0120000 /* Symbolic link.  */
#define __S_ISTYPE(mode, mask) (((mode)&__S_IFMT) == (mask))
#define __S_IFMT 0170000 /* These bits determine file type.  */

#define ACCESS_READ                                                            \
  (STANDARD_RIGHTS_EXECUTE | STANDARD_RIGHTS_READ | GENERIC_READ |             \
   GENERIC_EXECUTE | FILE_GENERIC_EXECUTE | FILE_GENERIC_READ | READ_CONTROL | \
   FILE_EXECUTE | FILE_LIST_DIRECTORY | FILE_READ_DATA | FILE_READ_EA)
#define ACCESS_WRITE                                                           \
  (GENERIC_WRITE | WRITE_DAC | WRITE_OWNER | FILE_APPEND_DATA |                \
   FILE_WRITE_ATTRIBUTES | FILE_WRITE_DATA | FILE_WRITE_EA | FILE_ADD_FILE |   \
   FILE_ADD_SUBDIRECTORY | FILE_APPEND_DATA)

///////////////////////////////////////////////////////////////////////////////////////
////// FUSE frames chain
///////////////////////////////////////////////////////////////////////////////////////

#ifdef _MSC_VER
__declspec(thread) impl_chain_link *cur_impl_chain_link = nullptr;
#else
static __thread impl_chain_link *cur_impl_chain_link = NULL;
#endif

impl_chain_guard::impl_chain_guard(impl_fuse_context *ctx, int caller_pid) {
  link.call_ctx_.pid = caller_pid;
  link.call_ctx_.private_data = ctx->user_data_;
  link.call_ctx_.fuse = ctx->fuse_;

  link.prev_link_ = cur_impl_chain_link;

  // Push current context on the chain stack.
  // Note, this is thread-safe since we work with a thread-local variable
  cur_impl_chain_link = &link;
}

impl_chain_guard::~impl_chain_guard() {
  if (&link != cur_impl_chain_link)
    abort(); //"FUSE frames stack is damaged!"
  cur_impl_chain_link = link.prev_link_;
}

struct fuse_context *fuse_get_context(void) {
  if (cur_impl_chain_link == nullptr)
    return nullptr;
  return &cur_impl_chain_link->call_ctx_;
}

///////////////////////////////////////////////////////////////////////////////////////
////// FUSE bridge
///////////////////////////////////////////////////////////////////////////////////////
impl_fuse_context::impl_fuse_context(fuse *fuse,
                                     const struct fuse_operations *ops,
                                     void *user_data, bool debug,
                                     unsigned int filemask,
                                     unsigned int dirmask, const char *fsname,
    const char *volname, const char *uncname, unsigned long max_read)
    : ops_(*ops), user_data_(user_data), fuse_(fuse), debug_(debug),
      filemask_(filemask), dirmask_(dirmask), fsname_(fsname),
      volname_(volname), uncname_(uncname), max_read_(max_read) // Use current user data
{
  // Reset connection info
  memset(&conn_info_, 0, sizeof(fuse_conn_info));
  conn_info_.max_write = UINT_MAX;
  conn_info_.max_readahead = UINT_MAX;
  conn_info_.proto_major = FUSE_MAJOR_VERSION;
  conn_info_.proto_minor = FUSE_MINOR_VERSION;

  if (ops_.init) {
    // Create a special FUSE frame
    impl_chain_guard guard(this, -1);

    // Run constructor and replace private data
    user_data_ = ops_.init(&conn_info_);
  }
}

int impl_fuse_context::cast_from_longlong(LONGLONG src, FUSE_OFF_T *res) {
#ifndef WIDE_OFF_T
  if (src > LONG_MAX || src < LONG_MIN)
    return -E2BIG;
#endif
  *res = static_cast<FUSE_OFF_T>(src);
  return 0;
}

int impl_fuse_context::do_open_dir(LPCWSTR FileName,
                                   PDOKAN_FILE_INFO DokanFileInfo) {
  if (ops_.opendir) {
    std::string fname = unixify(wchar_to_utf8_cstr(FileName));
    std::unique_ptr<impl_file_handle> file;
    // TODO access_mode
    CHECKED(file_locks.get_file(
        fname, true, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        file));

    fuse_file_info finfo = {0};
    CHECKED(ops_.opendir(fname.c_str(), &finfo));

    file->set_finfo(finfo);
    DokanFileInfo->Context = reinterpret_cast<ULONG64>(file.release());
    return 0;
  }

  DokanFileInfo->Context = 0;
  return 0;
}

int impl_fuse_context::do_open_file(LPCWSTR FileName, DWORD share_mode,
                                    DWORD Flags,
                                    PDOKAN_FILE_INFO DokanFileInfo) {
  if (!ops_.open)
    return -EINVAL;
  std::string fname = unixify(wchar_to_utf8_cstr(FileName));
  CHECKED(check_and_resolve(&fname));

  std::unique_ptr<impl_file_handle> file;
  CHECKED(file_locks.get_file(fname, false, Flags, share_mode, file));

  file->set_open_flags(convert_flags(Flags));
  fuse_file_info finfo = {0};
  finfo.flags = file->open_flags();

  CHECKED(ops_.open(fname.c_str(), &finfo));

  file->set_finfo(finfo);
  DokanFileInfo->Context = reinterpret_cast<ULONG64>(file.release());
  return 0;
}

namespace {

impl_file_handle *get_file_handle(const DOKAN_FILE_INFO *dokan_file_info) {
  if (dokan_file_info == nullptr || dokan_file_info->Context == 0) {
    return nullptr;
  }
  return reinterpret_cast<impl_file_handle *>(
      static_cast<UINT_PTR>(dokan_file_info->Context));
}

struct scoped_srw_exclusive {
  SRWLOCK *lock;
  explicit scoped_srw_exclusive(SRWLOCK *target) : lock(target) {
    AcquireSRWLockExclusive(lock);
  }
  ~scoped_srw_exclusive() { ReleaseSRWLockExclusive(lock); }
  scoped_srw_exclusive(const scoped_srw_exclusive &) = delete;
  scoped_srw_exclusive &operator=(const scoped_srw_exclusive &) = delete;
};

enum class srw_mode { none, shared, exclusive };

struct scoped_srw_lock {
  SRWLOCK *lock;
  srw_mode mode;
  scoped_srw_lock(SRWLOCK *target, srw_mode target_mode) noexcept
      : lock(target), mode(target != nullptr ? target_mode : srw_mode::none) {
    if (mode == srw_mode::exclusive) {
      AcquireSRWLockExclusive(lock);
    } else if (mode == srw_mode::shared) {
      AcquireSRWLockShared(lock);
    }
  }
  ~scoped_srw_lock() {
    if (mode == srw_mode::exclusive) {
      ReleaseSRWLockExclusive(lock);
    } else if (mode == srw_mode::shared) {
      ReleaseSRWLockShared(lock);
    }
  }
  scoped_srw_lock(const scoped_srw_lock &) = delete;
  scoped_srw_lock &operator=(const scoped_srw_lock &) = delete;
};

srw_mode select_write_size_lock_mode(bool is_paging, bool is_append,
                                     DWORD num_bytes_to_write) noexcept {
  if (is_paging || num_bytes_to_write == 0) {
    return srw_mode::none;
  }
  return is_append ? srw_mode::exclusive : srw_mode::shared;
}

struct scoped_critical_section {
  CRITICAL_SECTION *lock;
  explicit scoped_critical_section(CRITICAL_SECTION *target) noexcept
      : lock(target) {
    EnterCriticalSection(lock);
  }
  ~scoped_critical_section() { LeaveCriticalSection(lock); }
  scoped_critical_section(const scoped_critical_section &) = delete;
  scoped_critical_section &operator=(const scoped_critical_section &) = delete;
};

struct scoped_file_lock_detach {
  impl_file_lock *lock;
  impl_file_handle *handle;
  scoped_file_lock_detach(impl_file_lock *target_lock,
                          impl_file_handle *target_handle)
      : lock(target_lock), handle(target_handle) {}
  ~scoped_file_lock_detach() {
    if (lock != nullptr) {
      lock->remove_file(handle);
    }
  }
  scoped_file_lock_detach(const scoped_file_lock_detach &) = delete;
  scoped_file_lock_detach &operator=(const scoped_file_lock_detach &) = delete;
};

bool is_truncating_disposition(DWORD disposition) {
  return disposition == FILE_SUPERSEDE || disposition == FILE_OVERWRITE ||
         disposition == FILE_OVERWRITE_IF;
}

int truncate_opened_file(const struct fuse_operations &ops,
                         const std::string &fallback_name,
                         const DOKAN_FILE_INFO *dokan_file_info) {
  impl_file_handle *raw_hndl = get_file_handle(dokan_file_info);
  impl_file_handle::scoped_use hndl(raw_hndl);
  if (raw_hndl != nullptr && !hndl) {
    return -EBADF;
  }
  std::shared_ptr<const std::string> opened_name =
      hndl ? hndl->get_name() : std::shared_ptr<const std::string>();
  const char *target =
      opened_name ? opened_name->c_str() : fallback_name.c_str();
  scoped_srw_lock size_guard(hndl ? hndl->size_lock() : nullptr,
                             srw_mode::exclusive);
  // Prefer handle-based ftruncate when the opened handle is writable (or when
  // path-based truncate is absent); FILE_SUPERSEDE with read-only DesiredAccess
  // opens O_RDONLY, where POSIX ftruncate rejects the descriptor while
  // path-based truncate preserves prior behavior.
  if (ops.ftruncate && hndl &&
      (hndl->open_flags() != O_RDONLY || !ops.truncate)) {
    fuse_file_info finfo(hndl->make_finfo());
    return ops.ftruncate(target, 0, &finfo);
  }
  if (!ops.truncate) {
    return -EINVAL;
  }
  return ops.truncate(target, 0);
}

void set_create_result_sizes(DOKAN_CREATE_RESULT *result, LONGLONG eof,
                             const DOKAN_FILE_INFO *dokan_file_info) {
  if (eof < 0) {
    return;
  }
  result->EndOfFile.QuadPart = eof;
  result->AllocationSize.QuadPart =
      impl_fuse_context::align_allocation_size(eof, dokan_file_info);
  result->Flags |= DOKAN_CREATE_RESULT_HAS_SIZES;
}

int query_fuse_file_size(const struct fuse_operations &ops, const char *path,
                         fuse_file_info *finfo, LONGLONG *size_out) {
  if (ops.fgetattr == nullptr && ops.getattr == nullptr) {
    return -EINVAL;
  }
  struct FUSE_STAT st = {0};
  int rc = -ENOSYS;
  if (ops.fgetattr != nullptr) {
    rc = ops.fgetattr(path, &st, finfo);
  }
  if (rc == -ENOSYS && ops.getattr != nullptr) {
    st = {};
    rc = ops.getattr(path, &st);
  }
  if (rc != 0) {
    return (rc < 0) ? rc : -EIO;
  }
  if (st.st_size < 0) {
    return -EINVAL;
  }
  *size_out = static_cast<LONGLONG>(st.st_size);
  return 0;
}

void populate_opened_file_sizes(const struct fuse_operations &ops,
                                const std::string &fallback_name,
                                DOKAN_CREATE_RESULT *result,
                                const DOKAN_FILE_INFO *dokan_file_info) {
  // Query the opened handle via fgetattr rather than reusing the pre-open
  // path-based getattr result so a concurrent replacement cannot publish stale
  // sizes; leave optional HAS_SIZES clear when fgetattr is unavailable.
  if (!ops.fgetattr) {
    return;
  }
  impl_file_handle::scoped_use hndl(get_file_handle(dokan_file_info));
  if (!hndl) {
    return;
  }
  std::shared_ptr<const std::string> opened_name = hndl->get_name();
  const char *target =
      opened_name ? opened_name->c_str() : fallback_name.c_str();
  fuse_file_info finfo(hndl->make_finfo());
  struct FUSE_STAT opened_st = {0};
  if (ops.fgetattr(target, &opened_st, &finfo) == 0 &&
      (opened_st.st_mode & S_IFMT) != S_IFDIR) {
    set_create_result_sizes(result, static_cast<LONGLONG>(opened_st.st_size),
                            dokan_file_info);
  }
}

ULONG existing_file_information(DWORD creation_disposition) {
  if (creation_disposition == FILE_SUPERSEDE) {
    return FILE_SUPERSEDED;
  }
  if (creation_disposition == FILE_OVERWRITE ||
      creation_disposition == FILE_OVERWRITE_IF) {
    return FILE_OVERWRITTEN;
  }
  return FILE_OPENED;
}

bool is_creating_disposition(DWORD creation_disposition) {
  return creation_disposition == FILE_CREATE ||
         creation_disposition == FILE_SUPERSEDE ||
         creation_disposition == FILE_OPEN_IF ||
         creation_disposition == FILE_OVERWRITE_IF;
}

win_error create_missing_file(impl_fuse_context *ctx, LPCWSTR file_name,
                              const DOKAN_CREATE_PARAMS *params,
                              DWORD effective_access, int stat_res,
                              DOKAN_CREATE_RESULT *result,
                              PDOKAN_FILE_INFO dokan_file_info) {
  if (dokan_file_info->IsDirectory) {
    return -EINVAL;  // We can't create directories using CreateFile
  }
  const DWORD disp = params->CreateDisposition;
  if ((params->Flags & DOKAN_CREATE_PARAM_SD_ASSIGN_FAILED) != 0 &&
      is_creating_disposition(disp)) {
    if (stat_res == -ENOENT) {
      return win_error(static_cast<int>(ctx->resolve_sd_assign_missing_status(
                           file_name, params->SdAssignStatus)),
                       true);
    }
    return win_error(stat_res);
  }
  const int res = ctx->do_create_file(file_name, disp, params->ShareAccess,
                                      effective_access, dokan_file_info);
  if (res == 0) {
    result->Information = FILE_CREATED;
    result->Flags |= DOKAN_CREATE_RESULT_HAS_INFORMATION;
    set_create_result_sizes(result, 0, dokan_file_info);
  }
  return res;
}

win_error open_existing_directory_entry(impl_fuse_context *ctx,
                                        LPCWSTR file_name,
                                        const DOKAN_CREATE_PARAMS *params,
                                        DOKAN_CREATE_RESULT *result,
                                        PDOKAN_FILE_INFO dokan_file_info) {
  // TODO: add access control
  dokan_file_info->IsDirectory = TRUE;
  if ((params->CreateOptions & FILE_NON_DIRECTORY_FILE) != 0) {
    return -ENOENT;
  }
  if (params->CreateDisposition == FILE_CREATE) {
    return win_error(static_cast<int>(STATUS_OBJECT_NAME_COLLISION), true);
  }
  if (is_truncating_disposition(params->CreateDisposition)) {
    return win_error(static_cast<int>(STATUS_FILE_IS_A_DIRECTORY), true);
  }
  const int res = ctx->do_open_dir(file_name, dokan_file_info);
  if (res == 0) {
    result->Information = FILE_OPENED;
    result->Flags |= DOKAN_CREATE_RESULT_HAS_INFORMATION;
  }
  return res;
}

win_error finalize_existing_file_open(impl_fuse_context *ctx,
                                      const struct fuse_operations &ops,
                                      LPCWSTR file_name,
                                      const std::string &resolved_name,
                                      DWORD creation_disposition,
                                      DOKAN_CREATE_RESULT *result,
                                      PDOKAN_FILE_INFO dokan_file_info) {
  if (is_truncating_disposition(creation_disposition)) {
    const int trunc_res =
        truncate_opened_file(ops, resolved_name, dokan_file_info);
    if (trunc_res < 0) {
      ctx->close_file(file_name, dokan_file_info);
      dokan_file_info->Context = 0;
      return trunc_res;
    }
  }
  result->Information = existing_file_information(creation_disposition);
  result->Flags |= DOKAN_CREATE_RESULT_HAS_INFORMATION;
  return 0;
}

}  // namespace

LONGLONG impl_fuse_context::align_allocation_size(
    LONGLONG size, const DOKAN_FILE_INFO *dokan_file_info) {
  if (size <= 0) {
    return 0;
  }
  const LONGLONG unit =
      (dokan_file_info != nullptr && dokan_file_info->DokanOptions != nullptr)
          ? static_cast<LONGLONG>(
                dokan_file_info->DokanOptions->AllocationUnitSize)
          : 0;
  if (unit <= 0) {
    return size;
  }
  const LONGLONG rem = size % unit;
  if (rem == 0) {
    return size;
  }
  const LONGLONG pad = unit - rem;
  return (size > MAXLONGLONG - pad) ? MAXLONGLONG : (size + pad);
}

int impl_fuse_context::do_delete_directory(
    LPCWSTR file_name, const DOKAN_FILE_INFO *dokan_file_info) {
  std::string fname = unixify(wchar_to_utf8_cstr(file_name));

  if (!ops_.rmdir || !ops_.getattr)
    return -EINVAL;

  // Make sure directory is NOT opened
  // TODO: potential race here - Unix filesystems typically allow
  // to delete open files and directories.
  {
    impl_file_handle::scoped_use hndl(get_file_handle(dokan_file_info));
    if (hndl) return -EBUSY;
  }

  // A special case: symlinks are deleted by unlink, not rmdir
  struct FUSE_STAT stbuf = {0};
  CHECKED(ops_.getattr(fname.c_str(), &stbuf));
  if (S_ISLNK(stbuf.st_mode) && ops_.unlink)
    return ops_.unlink(fname.c_str());

  // Ok, try to rmdir it.
  return ops_.rmdir(fname.c_str());
}

int impl_fuse_context::do_delete_file(LPCWSTR file_name,
                                      const DOKAN_FILE_INFO *dokan_file_info) {
  if (!ops_.unlink)
    return -EINVAL;

  // Note: we do not try to resolve symlink target
  std::string fname = unixify(wchar_to_utf8_cstr(file_name));
  return ops_.unlink(fname.c_str());
}

int impl_fuse_context::do_create_file(LPCWSTR FileName, DWORD Disposition,
                                      DWORD share_mode, DWORD Flags,
                                      PDOKAN_FILE_INFO DokanFileInfo)
// Kernel mappsings:
// Disposition = CreateDisposition
// Flags = DesiredAccess
// share_mode = ShareAccess
{
  std::string fname = unixify(wchar_to_utf8_cstr(FileName));

  // Create file?
  if (Disposition != FILE_CREATE && Disposition != FILE_SUPERSEDE &&
      Disposition != FILE_OPEN_IF && Disposition != FILE_OVERWRITE_IF) {
    return -ENOENT; // No, we're trying to open an existing file!
  }

  if (!ops_.create) {
    // Use mknod+open.
    if (!ops_.mknod || !ops_.open)
      return -EINVAL;

    CHECKED(ops_.mknod(fname.c_str(), filemask_, 0));

    return do_open_file(FileName, share_mode, Flags, DokanFileInfo);
  }

  std::unique_ptr<impl_file_handle> file;
  CHECKED(file_locks.get_file(fname, false, Flags, share_mode, file));

  fuse_file_info finfo = {0};
  finfo.flags =
      O_CREAT | O_EXCL |
      convert_flags(Flags); // TODO: these flags should be OK for new files?

  CHECKED(ops_.create(fname.c_str(), filemask_, &finfo));

  file->set_finfo(finfo);
  DokanFileInfo->Context = reinterpret_cast<ULONG64>(file.release());
  return 0;
}

int impl_fuse_context::convert_flags(DWORD Flags) {
  bool read = (Flags & ACCESS_READ) != 0;
  bool write = (Flags & ACCESS_WRITE) != 0;
  if (read && !write)
    return O_RDONLY;
  if (!read && write)
    return O_WRONLY;
  return O_RDWR;
}

int impl_fuse_context::resolve_symlink(const std::string &name,
                                       std::string *res) {
  if (!ops_.readlink)
    return -EINVAL;

  char buf[MAX_PATH * 2] = {0};
  CHECKED(ops_.readlink(name.c_str(), buf, MAX_PATH * 2));
  if (buf[0] == '/')
    *res = buf;
  else {
    // TODO: add full path normalization here
    *res = extract_dir_name(name) + buf;
  }

  return 0;
}

int impl_fuse_context::check_and_resolve(std::string *name) {
  if (!ops_.getattr)
    return -EINVAL;

  struct FUSE_STAT stat = {0};
  CHECKED(ops_.getattr(name->c_str(), &stat));
  if (S_ISLNK(stat.st_mode)) {
    CHECKED(resolve_symlink(*name, name));
  }

  return 0;
}

namespace {

void assignUnixTimeToLargeInteger(time_t t, LARGE_INTEGER *dest) {
  if (t != 0) {
    FILETIME ft = unixTimeToFiletime(t);
    dest->LowPart = ft.dwLowDateTime;
    dest->HighPart = static_cast<LONG>(ft.dwHighDateTime);
  }
}

// Local v3.0 conversion helper for DOKAN_FILE_INFORMATION and DOKAN_FIND_DATA.
// The legacy convertStatlikeBuf helper in installed dokan_fuse/include/utils.h
// is intentionally retained untouched for public-header backwards compatibility.
template <class T>
void convertStatlikeToDokan(const struct FUSE_STAT *stbuf,
                            const std::string &name, T *out) {
  if (stbuf == nullptr)
    return;

  if ((stbuf->st_mode & S_IFDIR) == S_IFDIR)
    out->FileAttributes = FILE_ATTRIBUTE_DIRECTORY;
  else
    out->FileAttributes = FILE_ATTRIBUTE_NORMAL;

  out->EndOfFile.QuadPart = static_cast<LONGLONG>(stbuf->st_size);
  out->FileIndex = static_cast<ULONG64>(stbuf->st_ino);

  assignUnixTimeToLargeInteger(stbuf->st_ctim.tv_sec, &out->CreationTime);
  assignUnixTimeToLargeInteger(stbuf->st_atim.tv_sec, &out->LastAccessTime);
  assignUnixTimeToLargeInteger(stbuf->st_mtim.tv_sec, &out->LastWriteTime);

  // Partial support for read-only files - currently done for files without
  // write permission only.
  if (!(stbuf->st_mode & 0222))
    out->FileAttributes |= FILE_ATTRIBUTE_READONLY;
  std::string fname = extract_file_name(name);
  if (!fname.empty() && fname.at(0) == '.') // UNIX hidden files
    out->FileAttributes |= FILE_ATTRIBUTE_HIDDEN;
}

} // namespace

int impl_fuse_context::walk_directory(void *buf, const char *name,
                                      const struct FUSE_STAT *stbuf,
                                      FUSE_OFF_T off) {
  walk_data *wd = static_cast<walk_data *>(buf);
  DOKAN_FIND_DATA find_data;
  ZeroMemory(&find_data, sizeof(DOKAN_FIND_DATA));
  find_data.StructSize = sizeof(DOKAN_FIND_DATA);

  fuse_context* context = fuse_get_context();
  if(context == nullptr && wd->delegateSetFuseContext != nullptr)
  {
    return wd->delegateSetFuseContext(wd->DokanFileInfo,buf, name,stbuf, off);
  }

  impl_fuse_context* ctx = wd->ctx;
  PFillFindData p_fill_find_data = wd->delegate;
  const DOKAN_FILE_INFO *DokanFileInfo = wd->DokanFileInfo;
  std::string dirname = wd->dirname;

  WCHAR file_name_buf[MAX_PATH] = {0};
  utf8_to_wchar_buf(name, file_name_buf, MAX_PATH);
  // fix name if wrong encoding
  if (!file_name_buf[0]) {
    struct FUSE_STAT rename_stbuf = {0};
    utf8_to_wchar_buf_old(name, file_name_buf, MAX_PATH);
    std::string new_name = wchar_to_utf8_cstr(file_name_buf);
    if (ctx->ops_.getattr && ctx->ops_.rename && new_name.length() &&
        ctx->ops_.getattr(new_name.c_str(), &rename_stbuf) == -ENOENT)
      ctx->ops_.rename(name, new_name.c_str());
  }
  find_data.FileName = file_name_buf;

  struct FUSE_STAT stat = {0};

  // stat (*stbuf) has only st_ino and st_mode -> request other info with getattr
  if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {// Special entries
    stat.st_mode |= S_IFDIR; // TODO: fill directory params here!!!
  }
  else if (stbuf != nullptr) {
    memcpy(&stat, stbuf, sizeof(FUSE_STAT));
  }
  else if (ctx->ops_.getattr) {
    CHECKED(ctx->ops_.getattr((dirname + name).c_str(), &stat));
  }

  if (S_ISLNK(stat.st_mode)
      && ctx->ops_.getattr) {
    std::string resolved;
    CHECKED(ctx->resolve_symlink(dirname + name, &resolved));
    CHECKED(ctx->ops_.getattr(resolved.c_str(), &stat));
  }

  convertStatlikeToDokan(&stat, name, &find_data);

  uint32_t attrs = 0xFFFFFFFFu;
  if (ctx->ops_.win_get_attributes)
      attrs = ctx->ops_.win_get_attributes((dirname + name).c_str());
  if (attrs != 0xFFFFFFFFu)
    find_data.FileAttributes = attrs;

  // fuse_fill_dir_t returns 0 to continue and 1 to stop; dokan3.dll latches
  // any NT_ERROR from PFillFindData for the active dispatch (avoid returning a
  // raw negative NTSTATUS that callers could treat as -errno).
  const NTSTATUS fill_status = p_fill_find_data(&find_data, DokanFileInfo);
  return fill_status == STATUS_SUCCESS ? 0 : 1;
}

int impl_fuse_context::walk_directory_getdir(fuse_dirh_t hndl, const char *name,
                                             int type, ino_t ino) {
  walk_data *wd = reinterpret_cast<walk_data *>(hndl);
  wd->getdir_data.push_back(name); // Add this name to list
  return 0; // Get more entries
}

int impl_fuse_context::find_files(
    LPCWSTR file_name, PFillFindData fill_find_data,
    PWalkDirectoryWithSetFuseContext walk_set_fuse_context,
    const DOKAN_FILE_INFO *dokan_file_info) {
  if ((!ops_.readdir && !ops_.getdir) || !ops_.getattr)
    return -EINVAL;

  // Reject a handle already closed by delete-pending cleanup rather than
  // falling back to a path-only call that could target a replacement entry.
  impl_file_handle *raw_hndl = get_file_handle(dokan_file_info);
  impl_file_handle::scoped_use hndl(raw_hndl);
  if (raw_hndl != nullptr && !hndl) {
    return -EBADF;
  }

  std::string fname = unixify(wchar_to_utf8_cstr(file_name));
  CHECKED(check_and_resolve(&fname));

  walk_data wd;
  wd.ctx = this;
  wd.dirname = fname;
  if (*fname.rbegin() != '/')
    wd.dirname.append("/");
  wd.delegate = fill_find_data;
  wd.delegateSetFuseContext = walk_set_fuse_context;
  wd.DokanFileInfo = dokan_file_info;

  if (ops_.readdir) {
    if (hndl) {
      fuse_file_info finfo(hndl->make_finfo());
      return ops_.readdir(fname.c_str(), &wd, &walk_directory, 0, &finfo);
    }
    return ops_.readdir(fname.c_str(), &wd, &walk_directory, 0, nullptr);
  } else {
    CHECKED(
        ops_.getdir(fname.c_str(), reinterpret_cast<fuse_dirh_t>(&wd), &walk_directory_getdir));
    // Convert returned data The getdir_data array will be filled during
    // getdir() call.
    // We emulate FUSE behavior and do not pass information directly to Dokan
    // in walk_directory_getdir callback. This can cause excessive network
    // traffic
    // in sshfs because it populates stat buffer cache AFTER calling our
    // callback.
    // See: cache.c file, function cache_dirfill() in SSHFS 2.2
    for (std::vector<std::string>::const_iterator f = wd.getdir_data.begin();
         f != wd.getdir_data.end(); ++f) {
      const int rc = walk_directory(&wd, f->c_str(), nullptr, 0);
      if (rc < 0) {
        return rc;
      }
      if (rc != 0) {
        break;
      }
    }
  }

  return 0;
}

int impl_fuse_context::open_directory(LPCWSTR file_name,
                                      PDOKAN_FILE_INFO dokan_file_info) {
  std::string fname = unixify(wchar_to_utf8_cstr(file_name));

  if (ops_.opendir)
    return do_open_dir(file_name, dokan_file_info);

  // We don't have opendir(), so the most we can do is make sure
  // that the target is indeed a directory
  struct FUSE_STAT st = {0};
  CHECKED(ops_.getattr(fname.c_str(), &st));
  if (S_ISLNK(st.st_mode)) {
    std::string resolved;
    CHECKED(resolve_symlink(fname, &resolved));
    CHECKED(ops_.getattr(resolved.c_str(), &st));
  }

  // Not a directory
  if ((st.st_mode & S_IFDIR) != S_IFDIR)
    return -ENOTDIR;

  dokan_file_info->Context = 0; // Do not want to attach anything
  return 0; // Use readdir here?
}

int impl_fuse_context::cleanup(LPCWSTR file_name, DOKAN_MUTATION_RESULT *result,
                               const DOKAN_FILE_INFO *dokan_file_info) {
  // TODO:
  // There's a subtle race condition possible here. 'Cleanup' is called when the
  // system closes the last handle from user space. However, there might still
  // be outstanding handles from kernel-space. So when userspace tries to
  // make CreateFile call - it might get error because the file is still locked
  // by the kernel space.

  // The one way to solve this is to keep a table of files 'still in flight'
  // and block until the file is closed. We're not doing this yet.

  // Directories may have Context == 0 both when ops_.opendir is unset and after
  // FILE_CREATE / new FILE_OPEN_IF (which call mkdir without opendir).
  if (!dokan_file_info->Context && !dokan_file_info->IsDirectory) {
    return 0;
  }

  if (dokan_file_info->DeletePending) {
    // Release the FUSE handle before unlinking, but keep the
    // impl_file_handle object alive until close_file() deletes it.
    impl_file_handle *hndl = get_file_handle(dokan_file_info);
    if (hndl != nullptr) {
      hndl->close(&ops_);
    }
    const int del_res = dokan_file_info->IsDirectory
                            ? do_delete_directory(file_name, dokan_file_info)
                            : do_delete_file(file_name, dokan_file_info);
    if (result != nullptr && del_res == 0) {
      result->Outcome = DOKAN_CLEANUP_OUTCOME_REMOVED;
    } else if (result != nullptr && del_res < 0 && del_res != -ENOENT) {
      result->Outcome = DOKAN_CLEANUP_OUTCOME_DECLINED;
    }
    return 0;
  }

  if (result != nullptr &&
      (dokan_file_info->Flags & DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE) !=
          0u) {
    if (!dokan_file_info->IsDirectory) {
      result->Outcome = DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING;
      return 0;
    }
    const int probe_res = delete_directory(file_name, dokan_file_info);
    if (probe_res == -ENOTEMPTY || probe_res == -EEXIST) {
      result->Outcome = DOKAN_CLEANUP_OUTCOME_DECLINED;
    } else if (probe_res == 0) {
      result->Outcome = DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING;
    }
  }

  return 0;
}

int impl_fuse_context::create_directory(LPCWSTR file_name,
                                        PDOKAN_FILE_INFO dokan_file_info) {
  std::string fname = unixify(wchar_to_utf8_cstr(file_name));

  if (!ops_.mkdir)
    return -EINVAL;

  return ops_.mkdir(fname.c_str(), dirmask_);
}

int impl_fuse_context::readdir_filler_set_has_files(void *buf, const char *name,
                                      const struct FUSE_STAT *stbuf,
                                      FUSE_OFF_T off) {
  bool *has_files = static_cast<bool *>(buf);
  int ret = 0;
  if (strcmp(name, ".") && strcmp(name, "..")) {
    *has_files = true;
    ret = 1;
  }
  return ret;
}

int impl_fuse_context::getdir_filler_set_has_files(fuse_dirh_t hndl, const char *name,
                                             int type, ino_t ino) {
    bool *has_files = reinterpret_cast<bool *>(hndl);
    int ret = 0;
    if (readdir_filler_set_has_files(has_files, name, nullptr, 0))
      ret = -ECANCELED;
    return ret;
}

int impl_fuse_context::delete_directory(
    LPCWSTR file_name, const DOKAN_FILE_INFO *dokan_file_info) {
  std::string fname = unixify(wchar_to_utf8_cstr(file_name));
  if (!ops_.getattr || !ops_.rmdir || (!ops_.readdir && !ops_.getdir))
    return -EINVAL;

  impl_file_handle *raw_hndl = get_file_handle(dokan_file_info);
  impl_file_handle::scoped_use hndl(raw_hndl);
  if (raw_hndl != nullptr && !hndl) {
    return -EBADF;
  }

  struct FUSE_STAT stbuf = {0};
  int ret = ops_.getattr(fname.c_str(), &stbuf);

  /* TODO: Should we check if the parent-dir is writable and return -EACCESS?
   * (by using ops_.access or alternatively other means such as getattr)
   */
  if (ret < 0)
    return ret;

  bool has_files = false;
  if (ops_.readdir) {
    fuse_file_info *p_finfo = nullptr;
    fuse_file_info finfo = {0};
    bool opened_temp_dir = false;
    if (hndl) {
      finfo = hndl->make_finfo();
      p_finfo = &finfo;
    } else if (ops_.opendir) {
      // Directories created via FILE_CREATE / new FILE_OPEN_IF leave
      // Context == 0; open a temporary handle for backends whose readdir
      // requires a valid fi->fh.
      const int open_rc = ops_.opendir(fname.c_str(), &finfo);
      if (open_rc < 0) {
        return open_rc;
      }
      p_finfo = &finfo;
      opened_temp_dir = true;
    }
    ret = ops_.readdir(fname.c_str(), &has_files, &readdir_filler_set_has_files,
                       0, p_finfo);
    if (opened_temp_dir && ops_.releasedir) {
      ops_.releasedir(fname.c_str(), &finfo);
    }
  } else {
    ret = ops_.getdir(fname.c_str(), reinterpret_cast<fuse_dirh_t>(&has_files), &getdir_filler_set_has_files);
    /* We only propagate the return value of getdir() when has_files is set.
     * To avoid reading the whole directory, we return an error in our callback
     * and set has_files after we encountered the first regular directory entry.
     * It is not exactly clear what getdir() is supposed to return in this case,
     * but given that we return -ENOTEMPTY anyways, we do not need to care.
     */
  }
  if (has_files) {
    ret = -ENOTEMPTY;
  }

  return ret;
}

NTSTATUS impl_fuse_context::resolve_sd_assign_missing_status(
    LPCWSTR file_name, NTSTATUS sd_assign_status) {
  if (!ops_.getattr) {
    return sd_assign_status;
  }
  std::string fname = unixify(wchar_to_utf8_cstr(file_name));
  while (fname.size() > 1 && fname.back() == '/') {
    fname.pop_back();
  }
  const std::string::size_type slash = fname.find_last_of('/');
  if (slash == std::string::npos || fname == "/") {
    return sd_assign_status;
  }
  std::string parent = (slash == 0) ? "/" : fname.substr(0, slash);
  struct FUSE_STAT parent_st = {0};
  int rc = ops_.getattr(parent.c_str(), &parent_st);
  if (rc == 0 && S_ISLNK(parent_st.st_mode)) {
    rc = resolve_symlink(parent, &parent);
    if (rc == 0) {
      rc = ops_.getattr(parent.c_str(), &parent_st);
    }
  }
  if (rc == -ENOENT || rc == -ENOTDIR) {
    return STATUS_OBJECT_PATH_NOT_FOUND;
  }
  if (rc < 0) {
    return errno_to_ntstatus_error(rc);
  }
  if ((parent_st.st_mode & S_IFMT) != S_IFDIR) {
    return STATUS_OBJECT_PATH_NOT_FOUND;
  }
  return sd_assign_status;
}

win_error impl_fuse_context::create_file(LPCWSTR file_name,
                                         const DOKAN_CREATE_PARAMS *params,
                                         DWORD effective_access,
                                         DOKAN_CREATE_RESULT *result,
                                         PDOKAN_FILE_INFO dokan_file_info) {
  std::string fname = unixify(wchar_to_utf8_cstr(file_name));
  dokan_file_info->Context = 0;

  if (!ops_.getattr)
    return -EINVAL;

  const DWORD creation_disposition = params->CreateDisposition;

  struct FUSE_STAT stbuf = {0};
  // Check if the target file/directory exists
  const int stat_res = ops_.getattr(fname.c_str(), &stbuf);
  if (stat_res < 0) {
    return create_missing_file(this, file_name, params, effective_access,
                               stat_res, result, dokan_file_info);
  }

  if (S_ISLNK(stbuf.st_mode)) {
    // Get link's target
    CHECKED(resolve_symlink(fname, &fname));
    CHECKED(ops_.getattr(fname.c_str(), &stbuf));
  }

  if ((stbuf.st_mode & S_IFDIR) == S_IFDIR) {
    return open_existing_directory_entry(this, file_name, params, result,
                                         dokan_file_info);
  }

  // Existing file
  if (creation_disposition == FILE_CREATE) {
    return win_error(static_cast<int>(STATUS_OBJECT_NAME_COLLISION), true);
  }
  // Open before truncating so a missing/failing open or share conflict does
  // not discard existing file contents; check truncate support upfront so
  // we do not open a handle that cannot be truncated.
  const bool truncating = is_truncating_disposition(creation_disposition);
  if (truncating && !ops_.ftruncate && !ops_.truncate) {
    return -EINVAL;
  }

  const int res = do_open_file(file_name, params->ShareAccess, effective_access,
                               dokan_file_info);
  if (res != 0) {
    return res;
  }

  const win_error fin = finalize_existing_file_open(this, ops_, file_name,
                                                    fname, creation_disposition,
                                                    result, dokan_file_info);
  if (static_cast<long>(fin) == STATUS_SUCCESS) {
    if (truncating) {
      set_create_result_sizes(result, 0, dokan_file_info);
    } else {
      populate_opened_file_sizes(ops_, fname, result, dokan_file_info);
    }
  }
  return fin;
}

int impl_fuse_context::close_file(LPCWSTR file_name,
                                  const DOKAN_FILE_INFO *dokan_file_info) {
  std::unique_ptr<impl_file_handle> hndl(get_file_handle(dokan_file_info));
  if (!hndl) {
    return 0;
  }
  return hndl->close(&ops_);
}

int impl_fuse_context::read_file(LPCWSTR /*file_name*/, LPVOID buffer,
                                 DWORD num_bytes_to_read, LPDWORD read_bytes,
                                 LONGLONG offset,
                                 const DOKAN_FILE_INFO *dokan_file_info) {
  // Please note, that we ignore file_name here, because it might
  // have been retargeted by a symlink.
  if (!ops_.read)
    return -EINVAL;

  *read_bytes = 0; // Conform to ReadFile semantics

  impl_file_handle::scoped_use hndl(get_file_handle(dokan_file_info));
  if (!hndl)
    return -EINVAL;
  if (hndl->is_dir())
    return -EACCES;

  // check locking
  if (hndl->check_lock(offset, num_bytes_to_read))
    return -EACCES;

  FUSE_OFF_T off;
  CHECKED(cast_from_longlong(offset, &off));
  fuse_file_info finfo(hndl->make_finfo());

  const std::shared_ptr<const std::string> file_name = hndl->get_name();
  DWORD total_read = 0;
  while (total_read < num_bytes_to_read) {
    DWORD to_read = num_bytes_to_read - total_read;
    if (max_read_ && to_read > max_read_)
      to_read = max_read_;

    int res = ops_.read(file_name->c_str(), static_cast<char *>(buffer),
                        to_read, off, &finfo);
    if (res < 0)
      return res; // Error
    if (res == 0)
      break; // End of file reached

    total_read += res;
    off += res;
    buffer = static_cast<char *>(buffer) + res;
  }
  // OK!
  *read_bytes = total_read;
  return 0;
}

int impl_fuse_context::write_file(LPCWSTR /*file_name*/, LPCVOID buffer,
                                  DWORD num_bytes_to_write, LONGLONG offset,
                                  DOKAN_WRITE_RESULT *result,
                                  const DOKAN_FILE_INFO *dokan_file_info) {
  // Please note, that we ignore file_name here, because it might
  // have been retargeted by a symlink.
  if (result == nullptr || !ops_.write) {
    return -EINVAL;
  }
  result->BytesWritten = 0;

  const bool is_paging = dokan_file_info->PagingIo != 0;
  const bool is_append = dokan_file_info->WriteToEndOfFile != 0 || offset == -1;
  if (is_append && is_paging) {
    return 0;
  }
  if (!is_append && offset < 0) {
    return -EINVAL;
  }

  impl_file_handle::scoped_use hndl(get_file_handle(dokan_file_info));
  if (!hndl) {
    return -EINVAL;
  }
  if (hndl->is_dir()) {
    return -EACCES;
  }
  const std::shared_ptr<const std::string> target_name = hndl->get_name();
  if (!target_name) {
    return -EINVAL;
  }

  if (is_append && num_bytes_to_write == 0) {
    return 0;
  }

  // Serialize append EOF resolution + positional write (exclusive) against
  // concurrent appends, truncations, and non-paging positional writes (shared)
  // on the same file, since FUSE 2.x ops.write always takes an explicit offset.
  // Skip extra fgetattr calls on non-append writes to avoid adding two
  // synchronous backend round trips per write (and non-atomic GROWTH_KNOWN
  // snapshots); dokan3.sys falls back to cached FileSize when GROWTH_KNOWN is
  // clear.
  scoped_srw_lock size_guard(
      hndl->size_lock(),
      select_write_size_lock_mode(is_paging, is_append, num_bytes_to_write));

  fuse_file_info finfo(hndl->make_finfo());
  if (is_append) {
    CHECKED(query_fuse_file_size(ops_, target_name->c_str(), &finfo, &offset));
  }

  // Clip the maximum write size and reject end-offset overflow before mutating
  // the backend.
  if (num_bytes_to_write > conn_info_.max_write) {
    num_bytes_to_write = conn_info_.max_write;
  }
  if (static_cast<ULONGLONG>(num_bytes_to_write) >
      static_cast<ULONGLONG>(MAXLONGLONG - offset)) {
    return -EINVAL;
  }

  // Check locking.
  if (hndl->check_lock(offset, num_bytes_to_write)) {
    return -EACCES;
  }

  FUSE_OFF_T off;
  CHECKED(cast_from_longlong(offset, &off));

  const int res =
      ops_.write(target_name->c_str(), static_cast<const char *>(buffer),
                 num_bytes_to_write, off, &finfo);
  if (res < 0) {
    return res;
  }
  const DWORD written = static_cast<DWORD>(res);
  if (written > num_bytes_to_write) {
    return -EIO;
  }

  result->BytesWritten = written;
  if (is_paging || written == 0) {
    return 0;
  }
  const LONGLONG end_offset = offset + static_cast<LONGLONG>(written);
  result->EndOffset.QuadPart = end_offset;
  result->Flags |= DOKAN_WRITE_RESULT_HAS_END_OFFSET;
  if (is_append) {
    result->EndOfFile.QuadPart = end_offset;
    result->AllocationSize.QuadPart =
        align_allocation_size(end_offset, dokan_file_info);
    result->Flags |= DOKAN_WRITE_RESULT_GROWTH_KNOWN |
                     DOKAN_WRITE_RESULT_EOF_EXTENDED |
                     DOKAN_WRITE_RESULT_HAS_SIZES;
  }
  return 0;
}

int impl_fuse_context::flush_file_buffers(
    LPCWSTR /*file_name*/, const DOKAN_FILE_INFO *dokan_file_info) {
  // Please note, that we ignore file_name here, because it might
  // have been retargeted by a symlink.
  impl_file_handle::scoped_use hndl(get_file_handle(dokan_file_info));
  if (!hndl)
    return -EINVAL;

  if (hndl->is_dir()) {
    if (!ops_.fsyncdir)
      return -EINVAL;
    fuse_file_info finfo(hndl->make_finfo());
    return ops_.fsyncdir(hndl->get_name()->c_str(), 0, &finfo);
  } else {
    if (!ops_.fsync)
      return -EINVAL;
    fuse_file_info finfo(hndl->make_finfo());
    return ops_.fsync(hndl->get_name()->c_str(), 0, &finfo);
  }
}

int impl_fuse_context::get_file_information(
    LPCWSTR file_name, PDOKAN_FILE_INFORMATION handle_file_information,
    const DOKAN_FILE_INFO *dokan_file_info) {
  std::string fname = unixify(wchar_to_utf8_cstr(file_name));

  if (!ops_.getattr)
    return -EINVAL;

  struct FUSE_STAT st = {0};
  CHECKED(ops_.getattr(fname.c_str(), &st));
  if (S_ISLNK(st.st_mode)) {
    std::string resolved;
    CHECKED(resolve_symlink(fname, &resolved));
    CHECKED(ops_.getattr(resolved.c_str(), &st));
  }

  handle_file_information->NumberOfLinks = static_cast<ULONG>(st.st_nlink);
  convertStatlikeToDokan(&st, fname, handle_file_information);

  uint32_t attrs = 0xFFFFFFFFu;
  if (ops_.win_get_attributes)
    attrs = ops_.win_get_attributes(fname.c_str());
  if (attrs != 0xFFFFFFFFu)
    handle_file_information->FileAttributes = attrs;

  return 0;
}

int impl_fuse_context::delete_file(LPCWSTR file_name,
                                   const DOKAN_FILE_INFO *dokan_file_info) {
  std::string fname = unixify(wchar_to_utf8_cstr(file_name));

  if (!ops_.getattr)
    return -EINVAL;

  struct FUSE_STAT stbuf = {0};
  return ops_.getattr(fname.c_str(), &stbuf);
}

int impl_fuse_context::move_file(LPCWSTR file_name, LPCWSTR new_file_name,
                                 BOOL replace_existing,
                                 const DOKAN_FILE_INFO *dokan_file_info) {
  if (!ops_.rename || !ops_.getattr)
    return -EINVAL;

  std::string name = unixify(wchar_to_utf8_cstr(file_name));
  std::string new_name = unixify(wchar_to_utf8_cstr(new_file_name));

  struct FUSE_STAT stbuf = {0};
  if (ops_.getattr(new_name.c_str(), &stbuf) != -ENOENT) {
    if (!replace_existing)
      return -EEXIST;

    // Cannot delete directory
    if ((stbuf.st_mode & S_IFDIR) != 0)
      return -EISDIR;
    if (!ops_.unlink)
      return -EINVAL;
    CHECKED(ops_.unlink(new_name.c_str()));
  }

  // this can happen cause DeleteFile in Windows can return success even if
  // file is still in the file system
  if (ops_.getattr(new_name.c_str(), &stbuf) != -ENOENT) {
    return -EEXIST;
  }

  CHECKED(ops_.rename(name.c_str(), new_name.c_str()));
  file_locks.renamed_file(name, new_name);
  return 0;
}

static_assert(F_RDLCK != F_WRLCK && F_RDLCK != F_UNLCK && F_WRLCK != F_UNLCK &&
                  F_SETLK != F_SETLKW,
              "POSIX flock lock constants must be distinct");

static bool fits_posix_flock_range(ULONGLONG byte_offset,
                                   ULONGLONG length) noexcept {
  using flock_t = struct flock;
  typedef decltype(flock_t::l_start) start_t;
  typedef decltype(flock_t::l_len) len_t;
  constexpr ULONGLONG max_start =
      static_cast<ULONGLONG>((std::numeric_limits<start_t>::max)());
  constexpr ULONGLONG max_len =
      static_cast<ULONGLONG>((std::numeric_limits<len_t>::max)());
  // Reject length == 0 because POSIX flock treats l_len == 0 as "to EOF",
  // whereas NT treats Length == 0 as a distinct zero-byte lock range.
  return length != 0u && byte_offset <= max_start && length <= max_len &&
         length <= max_start - byte_offset;
}

// Caller must have already verified fits_posix_flock_range(byte_offset, length)
// (via supports_lock_range when ops_.lock != nullptr).
static struct flock make_posix_flock(short type, ULONGLONG byte_offset,
                                     ULONGLONG length, ULONG pid) noexcept {
  struct flock lock = {};
  lock.l_type = type;
  lock.l_whence = SEEK_SET;
  lock.l_start = static_cast<decltype(lock.l_start)>(byte_offset);
  lock.l_len = static_cast<decltype(lock.l_len)>(length);
  lock.l_pid = static_cast<decltype(lock.l_pid)>(pid);
  return lock;
}

bool impl_fuse_context::supports_lock_range(ULONGLONG byte_offset,
                                            ULONGLONG length,
                                            ULONG key) const noexcept {
  if (key != 0u || length == 0u) {
    return false;
  }
  if (ops_.lock != nullptr) {
    return fits_posix_flock_range(byte_offset, length);
  }
  const ULONGLONG max_ll = static_cast<ULONGLONG>(LLONG_MAX);
  return byte_offset <= max_ll && length <= max_ll - byte_offset;
}

bool impl_fuse_context::supports_lock_flags(ULONG lock_flags) const noexcept {
  if ((lock_flags & ~(DOKAN_LOCK_EXCLUSIVE | DOKAN_LOCK_FAIL_IMMEDIATELY)) !=
      0u) {
    return false;
  }
  if (ops_.lock != nullptr) {
    return true;
  }
  // impl_file_lock only models exclusive, non-blocking ranges.
  return (lock_flags & DOKAN_LOCK_EXCLUSIVE) != 0u &&
         (lock_flags & DOKAN_LOCK_FAIL_IMMEDIATELY) != 0u;
}

int impl_fuse_context::lock_file(LPCWSTR file_name, ULONGLONG byte_offset,
                                 ULONGLONG length, ULONG key, ULONG lock_flags,
                                 const DOKAN_FILE_INFO *dokan_file_info) {
  // FuseLockFile rejects these earlier with STATUS_NOT_SUPPORTED; keep the
  // check here to guard direct callers of this public impl_fuse_context method.
  if (!supports_lock_range(byte_offset, length, key) ||
      !supports_lock_flags(lock_flags)) {
    return -EINVAL;
  }

  impl_file_handle::scoped_use hndl(get_file_handle(dokan_file_info));
  if (!hndl)
    return -EINVAL;
  if (hndl->is_dir())
    return -EACCES;

  const bool exclusive = (lock_flags & DOKAN_LOCK_EXCLUSIVE) != 0u;
  const bool fail_immediately =
      (lock_flags & DOKAN_LOCK_FAIL_IMMEDIATELY) != 0u;

  if (ops_.lock) {
    struct flock lock =
        make_posix_flock(static_cast<short>(exclusive ? F_WRLCK : F_RDLCK),
                         byte_offset, length, dokan_file_info->ProcessId);

    fuse_file_info finfo(hndl->make_finfo());
    const int cmd = fail_immediately ? F_SETLK : F_SETLKW;
    return ops_.lock(hndl->get_name()->c_str(), &finfo, cmd, &lock);
  }

  return hndl->lock(static_cast<long long>(byte_offset),
                    static_cast<long long>(length));
}

int impl_fuse_context::unlock_file(LPCWSTR file_name, ULONGLONG byte_offset,
                                   ULONGLONG length, ULONG key,
                                   const DOKAN_FILE_INFO *dokan_file_info) {
  // FuseUnlockFile rejects this earlier with STATUS_NOT_SUPPORTED; keep the
  // check here to guard direct callers of this public impl_fuse_context method.
  if (!supports_lock_range(byte_offset, length, key)) {
    return -EINVAL;
  }

  impl_file_handle::scoped_use hndl(get_file_handle(dokan_file_info));
  if (!hndl)
    return -EINVAL;
  if (hndl->is_dir())
    return -EACCES;

  if (ops_.lock) {
    struct flock lock =
        make_posix_flock(static_cast<short>(F_UNLCK), byte_offset, length,
                         dokan_file_info->ProcessId);

    fuse_file_info finfo(hndl->make_finfo());
    return ops_.lock(hndl->get_name()->c_str(), &finfo, F_SETLK, &lock);
  }

  return hndl->unlock(static_cast<long long>(byte_offset),
                      static_cast<long long>(length));
}

int impl_fuse_context::set_end_of_file(LPCWSTR file_name, LONGLONG byte_offset,
                                       const DOKAN_FILE_INFO *dokan_file_info) {
  FUSE_OFF_T off;
  CHECKED(cast_from_longlong(byte_offset, &off));

  // Keep an open handle pinned across path-only truncate too, and reject a
  // handle already closed by delete-pending cleanup so a racing request cannot
  // resize a replacement file at the same path.
  impl_file_handle *raw_hndl = get_file_handle(dokan_file_info);
  impl_file_handle::scoped_use hndl(raw_hndl);
  if (raw_hndl != nullptr && !hndl) {
    return -EBADF;
  }

  std::string fname = unixify(wchar_to_utf8_cstr(file_name));
  CHECKED(check_and_resolve(&fname));

  scoped_srw_lock size_guard(hndl ? hndl->size_lock() : nullptr,
                             srw_mode::exclusive);
  if (ops_.ftruncate && hndl) {
    fuse_file_info finfo(hndl->make_finfo());
    return ops_.ftruncate(hndl->get_name()->c_str(), off, &finfo);
  }

  if (!ops_.truncate)
    return -EINVAL;
  return ops_.truncate(fname.c_str(), off);
}

int impl_fuse_context::set_file_attributes(
    LPCWSTR file_name, DWORD file_attributes,
    const DOKAN_FILE_INFO *dokan_file_info) {
  // This method is unlikely to be implemented since we do not support
  // advanced properties
  // TODO: maybe use extended properties of underlying FS?

  // Just return 'success' since returning -EINVAL interferes with modification
  // time
  // setting from FAR Manager.
  if (ops_.win_set_attributes) {
    std::string fname = unixify(wchar_to_utf8_cstr(file_name));
    CHECKED(check_and_resolve(&fname));
    return ops_.win_set_attributes(fname.c_str(), file_attributes);
  }
  return 0;
}

int impl_fuse_context::helper_set_time_struct(const FILETIME *filetime,
                                              const time_t backup,
                                              time_t *dest) {
  if (is_filetime_set(filetime))
    *dest = filetimeToUnixTime(filetime);
  else if (backup != 0)
    *dest = backup;
  else
    return -EINVAL;

  return 0;
}

int impl_fuse_context::set_file_time(PCWSTR file_name,
                                     const FILETIME *creation_time,
                                     const FILETIME *last_access_time,
                                     const FILETIME *last_write_time,
                                     const DOKAN_FILE_INFO *dokan_file_info) {
  if (!ops_.utimens && !ops_.utime && !ops_.win_set_times)
    return -EINVAL;

  impl_file_handle *raw_hndl = get_file_handle(dokan_file_info);
  impl_file_handle::scoped_use hndl(raw_hndl);
  if (raw_hndl != nullptr && !hndl) {
    return -EBADF;
  }

  if (ops_.win_set_times) {
    std::string fname = unixify(wchar_to_utf8_cstr(file_name));
    CHECKED(check_and_resolve(&fname));

    if (!hndl)
      return ops_.win_set_times(fname.c_str(), nullptr, creation_time,
                                last_access_time, last_write_time);

    if (hndl->is_dir())
      return -EACCES;

    fuse_file_info finfo(hndl->make_finfo());

    return ops_.win_set_times(fname.c_str(), &finfo, creation_time,
                              last_access_time, last_write_time);
  }

  if (!ops_.getattr)
    return -EINVAL;

  std::string fname = unixify(wchar_to_utf8_cstr(file_name));
  CHECKED(check_and_resolve(&fname));

  struct FUSE_STAT st = {0};
  CHECKED(ops_.getattr(fname.c_str(), &st));

  if (ops_.utimens) {
    struct timespec tv[2] = {0};
    // TODO: support nanosecond resolution
    // Access time
    CHECKED(helper_set_time_struct(last_access_time, st.st_atim.tv_sec,
                                   &(tv[0].tv_sec)));
    // Modification time
    CHECKED(helper_set_time_struct(last_write_time, st.st_mtim.tv_sec,
                                   &(tv[1].tv_sec)));

    return ops_.utimens(fname.c_str(), tv);
  } else {
    struct utimbuf ut = {0};
    // Access time
    CHECKED(helper_set_time_struct(last_access_time, st.st_atim.tv_sec,
                                   &(ut.actime)));
    // Modification time
    CHECKED(helper_set_time_struct(last_write_time, st.st_mtim.tv_sec,
                                   &(ut.modtime)));

    return ops_.utime(fname.c_str(), &ut);
  }
}

int impl_fuse_context::get_disk_free_space(
    PULONGLONG free_bytes_available, PULONGLONG number_of_bytes,
    PULONGLONG number_of_free_bytes, const DOKAN_FILE_INFO *dokan_file_info) {
  if (!ops_.statfs) {
    *free_bytes_available = 0;
    *number_of_bytes = 0;
    *number_of_free_bytes = 0;
    return 0;
  }

  struct statvfs vfs = {0};
  CHECKED(ops_.statfs("/", &vfs));

  if (free_bytes_available != nullptr)
    *free_bytes_available = uint64_t(vfs.f_bsize) * vfs.f_bavail;
  if (number_of_free_bytes != nullptr)
    *number_of_free_bytes = uint64_t(vfs.f_bsize) * vfs.f_bfree;
  if (number_of_bytes != nullptr)
    *number_of_bytes = uint64_t(vfs.f_bsize) * vfs.f_blocks;

  return 0;
}

int impl_fuse_context::get_volume_information(
    LPWSTR volume_name_buffer, DWORD volume_name_size,
    LPWSTR file_system_name_buffer, DWORD file_system_name_size,
    const DOKAN_FILE_INFO *dokan_file_info, LPDWORD volume_flags) {
  // case sensitive
  *volume_flags = 3;

  if (volume_name_buffer != nullptr && volume_name_size > 0u) {
    const int max_vol = volume_name_size > static_cast<DWORD>(INT_MAX)
                            ? INT_MAX
                            : static_cast<int>(volume_name_size);
    utf8_to_wchar_buf(volname_ ? volname_ : DEFAULT_FUSE_VOLUME_NAME,
                      volume_name_buffer, max_vol);
  }

  if (file_system_name_buffer != nullptr && file_system_name_size > 0u) {
    const int max_fs = file_system_name_size > static_cast<DWORD>(INT_MAX)
                           ? INT_MAX
                           : static_cast<int>(file_system_name_size);
    utf8_to_wchar_buf(fsname_ ? fsname_ : DEFAULT_FUSE_FILESYSTEM_NAME,
                      file_system_name_buffer, max_fs);
  }

  return 0;
}

int impl_fuse_context::mounted(const DOKAN_FILE_INFO *DokanFileInfo) {
  return 0;
}

int impl_fuse_context::unmounted(const DOKAN_FILE_INFO *DokanFileInfo) {
  if (ops_.destroy)
    ops_.destroy(user_data_); // Ignoring result
  return 0;
}

///////////////////////////////////////////////////////////////////////////////////////
////// File lock
///////////////////////////////////////////////////////////////////////////////////////

// get required shared mode given an access mode
static DWORD required_share(DWORD access_mode) {
  DWORD share = 0;
  if (access_mode & (FILE_EXECUTE | FILE_READ_DATA))
    share |= FILE_SHARE_READ;
  if (access_mode & (FILE_WRITE_DATA | FILE_APPEND_DATA))
    share |= FILE_SHARE_WRITE;
  if (access_mode & DELETE)
    share |= FILE_SHARE_DELETE;
  return share;
}

int impl_file_locks::get_file(const std::string &name, bool is_dir,
                              DWORD access_mode, DWORD shared_mode,
                              std::unique_ptr<impl_file_handle> &file) {
  int res = 0;
  file.reset(new impl_file_handle(is_dir, shared_mode));

  // check previous files with same names
  impl_file_lock *lock, *old_lock = nullptr;
  EnterCriticalSection(&this->lock);
  file_locks_t::iterator i = file_locks.find(name);
  if (i != file_locks.end()) {
    old_lock = lock = i->second;
    EnterCriticalSection(&lock->lock);
  } else {
    lock = new impl_file_lock(this, name);
    file_locks[name] = lock;
    lock->add_file_unlocked(file.get());
  }
  file->file_lock = lock;

  if (!old_lock) {
    LeaveCriticalSection(&this->lock);
    return res;
  }

  // check previous files with same names
  DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
  for (impl_file_handle *p = lock->first; p; p = p->next_file)
	  if (file.get() != p) {
		  share &= p->shared_mode_;
	  }
  if ((required_share(access_mode) | share) != share) {
    file.reset();
    res = -EACCES;
  } else {
    lock->add_file_unlocked(file.get());
  }
  LeaveCriticalSection(&lock->lock);
  LeaveCriticalSection(&this->lock);
  return res;
}

std::shared_ptr<const std::string> impl_file_lock::get_name() const noexcept {
  scoped_critical_section guard(&lock);
  return name_;
}

void impl_file_lock::add_file_unlocked(impl_file_handle *file) {
  file->next_file = first;
  first = file;
}

void impl_file_lock::remove_file(impl_file_handle *file) {
  impl_file_handle *first_locked;
  std::shared_ptr<const std::string> name_locked;

  EnterCriticalSection(&lock);
  impl_file_handle **p = &first;
  while (*p != nullptr) {
    if (*p == file) {
      *p = file->next_file;
      file->next_file = nullptr;
      continue;
    }
    p = &(*p)->next_file;
  }
  first_locked = first;
  if (!first_locked) {
    name_locked = name_;
  }
  // avoid dead lock
  LeaveCriticalSection(&lock);

  // empty ??
  if (first_locked)
    return;

  locks->remove_file(*name_locked);
}

void impl_file_locks::remove_file(const std::string &name) {
  EnterCriticalSection(&lock);
  file_locks_t::iterator i = file_locks.find(name);
  if (i != file_locks.end() && !i->second->first) {
    if (i->second)
      delete i->second;
    file_locks.erase(i);
  }
  LeaveCriticalSection(&lock);
}

void impl_file_locks::renamed_file(const std::string &name,
                                   const std::string &new_name) {
  if (name == new_name)
    return;

  // Allocate before taking locks so the swap under lock->lock is noexcept and
  // any replaced string is destroyed after both locks are released.
  std::shared_ptr<const std::string> updated_name =
      std::make_shared<std::string>(new_name);

  EnterCriticalSection(&lock);
  // TODO what happen if new_name exists ??
  file_locks_t::iterator i = file_locks.find(name);
  if (i != file_locks.end()) {
    impl_file_lock *lock = i->second;
    EnterCriticalSection(&lock->lock);
    lock->name_.swap(updated_name);
    LeaveCriticalSection(&lock->lock);
    file_locks[new_name] = lock;
    file_locks.erase(i);
  }
  LeaveCriticalSection(&lock);
}

int impl_file_lock::lock_file(impl_file_handle *file, long long start,
                              long long len, bool mark) {
  if (start < 0 || len <= 0)
    return -EINVAL;

  bool locked = false;
  EnterCriticalSection(&lock);
  // multiple locks are not allowed
  for (impl_file_handle *i = first; i; i = i->next_file) {
    if (!mark && i == file)
      continue;
    impl_file_handle::locks_t::iterator j = i->locks.lower_bound(start);
    if (j != i->locks.end()) {
      // we found a range which start after our start
      if (len > j->first - start)
        locked = true;
      // check previous not override
      if (j != i->locks.begin()) {
        --j;
        if (j->second > start - j->first)
          locked = true;
      }
    } else {
      // check last
      impl_file_handle::locks_t::reverse_iterator p = i->locks.rbegin();
      if (p != i->locks.rend() && start - p->first < p->second)
        locked = true;
    }
  }
  if (!locked && mark)
    file->locks[start] = len;
  LeaveCriticalSection(&lock);
  return locked ? -EACCES : 0;
}

int impl_file_lock::unlock_file(impl_file_handle *file, long long start,
                                long long len) {
  if (len == 0)
    return 0;

  if (start < 0 || len <= 0)
    return -EINVAL;

  EnterCriticalSection(&lock);
  bool locked = false;
  impl_file_handle::locks_t::iterator i = file->locks.find(start);
  if (i != file->locks.end()) {
    // we found a range which start as our, is our ??
    if (i->second == len) {
      file->locks.erase(i);
      locked = true;
    }
  }
  LeaveCriticalSection(&lock);
  return locked ? 0 : -EACCES;
}

///////////////////////////////////////////////////////////////////////////////////////
////// File handle
///////////////////////////////////////////////////////////////////////////////////////
impl_file_handle::scoped_use::scoped_use(impl_file_handle *handle)
    : handle_(nullptr) {
  if (handle == nullptr) {
    return;
  }
  AcquireSRWLockShared(&handle->state_lock_);
  if (handle->closed_) {
    ReleaseSRWLockShared(&handle->state_lock_);
    return;
  }
  handle_ = handle;
}

impl_file_handle::scoped_use::~scoped_use() {
  if (handle_ != nullptr) {
    ReleaseSRWLockShared(&handle_->state_lock_);
  }
}

impl_file_handle::impl_file_handle(bool is_dir, DWORD shared_mode)
    : is_dir_(is_dir),
      closed_(false),
      open_flags_(0),
      fh_(-1),
      next_file(nullptr),
      file_lock(nullptr),
      shared_mode_(shared_mode) {
  InitializeSRWLock(&state_lock_);
}

impl_file_handle::~impl_file_handle() {
  if (file_lock != nullptr) {
    file_lock->remove_file(this);
  }
}

int impl_file_handle::close(const struct fuse_operations *ops) {
  impl_file_lock *detached_lock = nullptr;
  fuse_file_info base_finfo{};
  bool is_dir = false;
  {
    scoped_srw_exclusive guard(&state_lock_);
    if (closed_) {
      return 0;
    }
    closed_ = true;
    is_dir = is_dir_;
    base_finfo = make_finfo();
    detached_lock = file_lock;
    file_lock = nullptr;
  }

  // Release state_lock_ before invoking user FUSE callbacks so concurrent
  // operations observe closed_ without stalling. Keep `this` linked in
  // detached_lock until callbacks finish so remove_file cannot free it early,
  // and detach even on early return or unwind.
  scoped_file_lock_detach detach_guard(detached_lock, this);
  std::shared_ptr<const std::string> name;
  if (detached_lock != nullptr) {
    name = detached_lock->get_name();
  }
  const char *name_cstr = name ? name->c_str() : "";
  if (is_dir) {
    if (ops->releasedir) {
      fuse_file_info finfo(base_finfo);
      ops->releasedir(name_cstr, &finfo);
    }
    return 0;
  }

  int flush_err = 0;
  if (ops->flush) {
    fuse_file_info finfo(base_finfo);
    finfo.flush = 1;
    flush_err = ops->flush(name_cstr, &finfo);
  }
  if (ops->release) {  // Ignoring result.
    fuse_file_info finfo(base_finfo);
    ops->release(name_cstr, &finfo);
  }
  return flush_err;
}

fuse_file_info impl_file_handle::make_finfo() {
  fuse_file_info res = {0};
  res.fh = fh_;
  res.flags = open_flags_;
  return res;
}
