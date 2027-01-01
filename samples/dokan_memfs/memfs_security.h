/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2019 Adrien J. <liryna.stark@gmail.com>
  Copyright (C) 2020 - 2026 Google, Inc.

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

#ifndef MEMFS_SECURITY_H_
#define MEMFS_SECURITY_H_

#include <dokan/dokan.h>

namespace memfs {

// Move-only RAII owner for a Win32 kernel HANDLE (treats both nullptr and
// INVALID_HANDLE_VALUE as empty).
class scoped_handle {
 public:
  scoped_handle() = default;
  explicit scoped_handle(HANDLE handle) : handle_(handle) {}
  scoped_handle(const scoped_handle &) = delete;
  scoped_handle &operator=(const scoped_handle &) = delete;

  scoped_handle(scoped_handle &&other) noexcept : handle_(other.release()) {}
  scoped_handle &operator=(scoped_handle &&other) noexcept {
    if (this != &other) {
      reset(other.release());
    }
    return *this;
  }

  ~scoped_handle() { reset(); }

  HANDLE get() const { return handle_; }
  bool valid() const {
    return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE;
  }

  HANDLE release() noexcept {
    HANDLE released = handle_;
    handle_ = nullptr;
    return released;
  }

  void reset(HANDLE handle = nullptr) noexcept {
    if (valid()) {
      CloseHandle(handle_);
    }
    handle_ = handle;
  }

 private:
  HANDLE handle_ = nullptr;
};

enum class privilege_kind {
  kChangeNotify,
  kBackup,
  kRestore,
  kTakeOwnership,
  kSecurity,
  kRelabel,
};

// Produces an owned TokenImpersonation handle (at least SecurityIdentification)
// suitable for AccessCheck, PrivilegeCheck, and Private Object Security APIs.
// Copies existing TokenImpersonation handles via DuplicateHandle without
// requiring TOKEN_DUPLICATE (supporting identification-tier requestor tokens),
// and converts TokenPrimary handles to SecurityIdentification with TOKEN_QUERY.
NTSTATUS duplicate_to_impersonation_token(HANDLE source_token,
                                          scoped_handle *imp_token_out);

// Returns true if imp_token currently holds privilege enabled.
bool has_enabled_privilege(HANDLE imp_token, privilege_kind privilege);

// Returns true if imp_token may bypass ancestor FILE_TRAVERSE checks
// (SeChangeNotifyPrivilege, or SeBackupPrivilege / SeRestorePrivilege when
// opened with FILE_OPEN_FOR_BACKUP_INTENT).
bool can_bypass_traverse(HANDLE imp_token, bool backup_intent);

// Maps GENERIC_* bits using the standard file/directory GENERIC_MAPPING.
ACCESS_MASK map_generic_file_access(ACCESS_MASK desired_access);

// Resolves the handle's granted access for a newly created file or directory,
// returning STATUS_ACCESS_DENIED when MAXIMUM_ALLOWED is combined with explicit
// non-SACL bits outside FILE_ALL_ACCESS.
NTSTATUS resolve_create_granted_access(ACCESS_MASK desired_access,
                                       ACCESS_MASK *granted_access_out);

// Returns the handle rights required to query or modify security_information.
ACCESS_MASK required_access_for_query_security(
    SECURITY_INFORMATION security_information);
ACCESS_MASK required_access_for_set_security(
    SECURITY_INFORMATION security_information);

// Validates that the owner SID in modification is assignable by imp_token
// (TokenUser, a TokenGroups entry with SE_GROUP_OWNER, or enabled
// SeRestorePrivilege), returning STATUS_INVALID_OWNER otherwise.
NTSTATUS validate_owner_assignable(HANDLE imp_token, const VOID *modification);

// Validates that any mandatory label ACE in modification does not exceed
// imp_token's integrity level unless SeRelabelPrivilege is enabled, returning
// STATUS_INVALID_LABEL otherwise.
NTSTATUS validate_label_assignable(HANDLE imp_token, const VOID *modification);

// Self-relative Win32 security descriptor managed by the Private Object
// Security API (CreatePrivateObjectSecurityEx / GetPrivateObjectSecurity /
// SetPrivateObjectSecurityEx / DestroyPrivateObjectSecurity).
// Callers must hold the owning filenode::node_mutex.
class security_descriptor {
 public:
  security_descriptor() = default;
  ~security_descriptor();
  security_descriptor(const security_descriptor&) = delete;
  security_descriptor& operator=(const security_descriptor&) = delete;

  void reset() noexcept;
  PSECURITY_DESCRIPTOR get() const { return descriptor_; }

  // Creates a child descriptor inheriting from parent_sd (merged with optional
  // creator_sd) using imp_token for default owner/group and CO/CG expansion.
  NTSTATUS init_for_child(PSECURITY_DESCRIPTOR parent_sd,
                          const VOID *creator_sd, bool is_directory,
                          HANDLE imp_token);

  NTSTATUS query(SECURITY_INFORMATION security_information,
                 PSECURITY_DESCRIPTOR out_buffer, ULONG buffer_length,
                 PULONG length_needed) const;

  NTSTATUS update(SECURITY_INFORMATION security_information,
                  const VOID *modification, HANDLE imp_token);

  // Checks whether imp_token is granted a single specific right against this
  // descriptor (used for FILE_TRAVERSE, FILE_ADD_*, FILE_DELETE_CHILD, DELETE).
  bool check_single_right(HANDLE imp_token, ACCESS_MASK right) const;

  // Evaluates AccessCheck(..., MAXIMUM_ALLOWED, ...) for EffectiveAccess.
  ACCESS_MASK compute_effective_access(HANDLE imp_token) const;

  // Evaluates open access against this descriptor, enforcing DesiredAccess == 0
  // bypass only, SeSecurityPrivilege for ACCESS_SYSTEM_SECURITY,
  // SeBackupPrivilege / SeRestorePrivilege under FILE_OPEN_FOR_BACKUP_INTENT,
  // SeTakeOwnershipPrivilege for WRITE_OWNER, and parent-derived grants
  // (FILE_DELETE_CHILD -> DELETE, FILE_LIST_DIRECTORY -> FILE_READ_ATTRIBUTES).
  NTSTATUS check_open_access(HANDLE imp_token, ACCESS_MASK desired_access,
                             ACCESS_MASK synthesized_access,
                             ULONG create_options,
                             ACCESS_MASK parent_granted_rights,
                             ACCESS_MASK *granted_access_out) const;

 private:
  PSECURITY_DESCRIPTOR descriptor_ = nullptr;
};

// Initializes the volume root security descriptor from a duplicated process
// impersonation token using the standard protected NTFS data-volume-root DACL.
void init_root_security_descriptor(security_descriptor* root_sd);

}  // namespace memfs

#endif  // MEMFS_SECURITY_H_
