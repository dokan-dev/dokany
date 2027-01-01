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

#include "memfs_security.h"

#include <sddl.h>
#include <array>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <vector>

namespace memfs {
namespace {

// Standard NTFS file and directory generic rights mapping
// (IoGetFileObjectGenericMapping).
constexpr GENERIC_MAPPING kFileGenericMapping = {
    FILE_GENERIC_READ, FILE_GENERIC_WRITE, FILE_GENERIC_EXECUTE,
    FILE_ALL_ACCESS};

// Rights bypassed by SeBackupPrivilege and SeRestorePrivilege when opening an
// object with FILE_OPEN_FOR_BACKUP_INTENT per [MS-FSA] 2.1.5.1.2.1.
constexpr ACCESS_MASK kBackupReadBypassRights =
    FILE_GENERIC_READ | FILE_TRAVERSE;
constexpr ACCESS_MASK kRestoreWriteBypassRights =
    FILE_GENERIC_WRITE | WRITE_DAC | WRITE_OWNER | DELETE;

// Protected NTFS data-volume-root DACL:
//   BA (BUILTIN\Administrators): Full Control (FA)
//   SY (NT AUTHORITY\SYSTEM):    Full Control (FA)
//   AU (Authenticated Users):    Modify (0x1301bf)
//   BU (BUILTIN\Users):          Read & Execute (0x1200a9)
constexpr LPCWSTR kRootDaclSddl =
    L"D:PAI(A;OICI;FA;;;BA)(A;OICI;FA;;;SY)(A;OICI;0x1301bf;;;AU)"
    L"(A;OICI;0x1200a9;;;BU)";

// RAII owner for memory allocated with LocalAlloc / SDDL conversion APIs.
struct scoped_local_mem {
  HLOCAL ptr = nullptr;

  explicit scoped_local_mem(HLOCAL mem = nullptr) : ptr(mem) {}
  scoped_local_mem(const scoped_local_mem&) = delete;
  scoped_local_mem& operator=(const scoped_local_mem&) = delete;

  ~scoped_local_mem() {
    if (ptr != nullptr) {
      LocalFree(ptr);
    }
  }
};

NTSTATUS win32_error_to_failure_status(DWORD error) {
  const NTSTATUS status = DokanNtStatusFromWin32(error);
  return status < 0 ? status : STATUS_ACCESS_DENIED;
}

bool query_token_info(HANDLE token, TOKEN_INFORMATION_CLASS info_class,
                      std::vector<BYTE> *out) {
  DWORD required = 0;
  GetTokenInformation(token, info_class, nullptr, 0, &required);
  if (required == 0 || GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
    return false;
  }
  out->assign(required, 0);
  return GetTokenInformation(token, info_class, out->data(), required,
                             &required) != FALSE;
}

struct cached_privilege_luids {
  std::array<LUID, 6> luids{};
  std::array<bool, 6> valid{};
};

const cached_privilege_luids &get_privilege_luids() {
  static cached_privilege_luids cache;
  static std::once_flag init_flag;
  std::call_once(init_flag, []() {
    constexpr std::array<LPCWSTR, 6> kNames = {
        SE_CHANGE_NOTIFY_NAME,  SE_BACKUP_NAME,   SE_RESTORE_NAME,
        SE_TAKE_OWNERSHIP_NAME, SE_SECURITY_NAME, SE_RELABEL_NAME};
    for (size_t i = 0; i < kNames.size(); ++i) {
      cache.valid[i] =
          LookupPrivilegeValueW(nullptr, kNames[i], &cache.luids[i]) != FALSE;
    }
  });
  return cache;
}

bool get_sid_integrity_rid(PSID sid, DWORD *rid_out) {
  if (sid == nullptr || !IsValidSid(sid)) {
    return false;
  }
  const PUCHAR count_ptr = GetSidSubAuthorityCount(sid);
  if (count_ptr == nullptr || *count_ptr == 0) {
    return false;
  }
  constexpr SID_IDENTIFIER_AUTHORITY kMandatoryLabelAuthority =
      SECURITY_MANDATORY_LABEL_AUTHORITY;
  const PSID_IDENTIFIER_AUTHORITY auth = GetSidIdentifierAuthority(sid);
  if (auth == nullptr ||
      std::memcmp(auth, &kMandatoryLabelAuthority, sizeof(*auth)) != 0) {
    return false;
  }
  *rid_out = *GetSidSubAuthority(sid, static_cast<DWORD>(*count_ptr - 1));
  return true;
}

bool get_token_integrity_rid(HANDLE imp_token, DWORD *rid_out) {
  std::vector<BYTE> buf;
  if (!query_token_info(imp_token, TokenIntegrityLevel, &buf) ||
      buf.size() < sizeof(TOKEN_MANDATORY_LABEL)) {
    return false;
  }
  const auto *label =
      reinterpret_cast<const TOKEN_MANDATORY_LABEL *>(buf.data());
  return get_sid_integrity_rid(label->Label.Sid, rid_out);
}

// Takes non-const ACE_HEADER* because Win32 SID inspection APIs require PSID
// (PVOID); the caller's ACE buffer comes from GetAce on a mutable descriptor.
NTSTATUS validate_mandatory_label_ace(HANDLE imp_token, ACE_HEADER *header) {
  constexpr size_t kSidOffset = offsetof(SYSTEM_MANDATORY_LABEL_ACE, SidStart);
  if (header->AceSize < kSidOffset + sizeof(SID)) {
    return STATUS_INVALID_SECURITY_DESCR;
  }
  auto *label_ace = reinterpret_cast<SYSTEM_MANDATORY_LABEL_ACE *>(header);
  PSID label_sid = &label_ace->SidStart;
  if (!IsValidSid(label_sid) ||
      kSidOffset + GetLengthSid(label_sid) > header->AceSize) {
    return STATUS_INVALID_LABEL;
  }
  DWORD label_rid = 0;
  if (!get_sid_integrity_rid(label_sid, &label_rid)) {
    return STATUS_INVALID_LABEL;
  }
  if (!has_enabled_privilege(imp_token, privilege_kind::kRelabel)) {
    DWORD caller_il = 0;
    if (!get_token_integrity_rid(imp_token, &caller_il) ||
        label_rid > caller_il) {
      return STATUS_INVALID_LABEL;
    }
  }
  return STATUS_SUCCESS;
}

// Win32 security-descriptor APIs declare read-only inputs as non-const
// PSECURITY_DESCRIPTOR (PVOID); confine the cast here and pass the result only
// to APIs that do not mutate the descriptor.
PSECURITY_DESCRIPTOR as_win32_readonly_sd(const VOID *sd) {
  return const_cast<PSECURITY_DESCRIPTOR>(sd);
}

// Enforces caller privileges for explicit SACL ACEs because
// CreatePrivateObjectSecurityEx / SetPrivateObjectSecurityEx run with
// SEF_AVOID_PRIVILEGE_CHECK so parent SACL inheritance and non-audit labels
// do not require SeSecurityPrivilege.
NTSTATUS validate_sacl_privileges(HANDLE imp_token, PSECURITY_DESCRIPTOR sd,
                                  bool check_audit_aces) {
  if (sd == nullptr) {
    return STATUS_SUCCESS;
  }
  BOOL sacl_present = FALSE;
  BOOL sacl_defaulted = FALSE;
  PACL sacl = nullptr;
  if (!GetSecurityDescriptorSacl(sd, &sacl_present, &sacl, &sacl_defaulted) ||
      sacl_present == FALSE || sacl == nullptr) {
    return STATUS_SUCCESS;
  }

  ACL_SIZE_INFORMATION acl_info{};
  if (!GetAclInformation(sacl, &acl_info, sizeof(acl_info),
                         AclSizeInformation)) {
    return STATUS_INVALID_SECURITY_DESCR;
  }

  for (DWORD i = 0; i < acl_info.AceCount; ++i) {
    LPVOID raw_ace = nullptr;
    if (!GetAce(sacl, i, &raw_ace) || raw_ace == nullptr) {
      return STATUS_INVALID_SECURITY_DESCR;
    }
    auto *header = static_cast<ACE_HEADER *>(raw_ace);
    if (header->AceType == SYSTEM_MANDATORY_LABEL_ACE_TYPE) {
      const NTSTATUS label_status =
          validate_mandatory_label_ace(imp_token, header);
      if (label_status != STATUS_SUCCESS) {
        return label_status;
      }
      continue;
    }
    if (header->AceType == SYSTEM_RESOURCE_ATTRIBUTE_ACE_TYPE ||
        header->AceType == SYSTEM_SCOPED_POLICY_ID_ACE_TYPE) {
      continue;
    }
    if (check_audit_aces &&
        !has_enabled_privilege(imp_token, privilege_kind::kSecurity)) {
      return STATUS_PRIVILEGE_NOT_HELD;
    }
  }
  return STATUS_SUCCESS;
}

bool run_access_check(PSECURITY_DESCRIPTOR sd, HANDLE imp_token,
                      ACCESS_MASK desired, ACCESS_MASK *granted_out) {
  if (sd == nullptr || imp_token == nullptr) {
    return false;
  }
  GENERIC_MAPPING mapping = kFileGenericMapping;
  PRIVILEGE_SET priv_set{};
  DWORD priv_set_len = sizeof(priv_set);
  ACCESS_MASK granted = 0;
  BOOL access_status = FALSE;
  if (!AccessCheck(sd, imp_token, desired, &mapping, &priv_set, &priv_set_len,
                   &granted, &access_status)) {
    return false;
  }
  if (access_status == FALSE) {
    return false;
  }
  if (granted_out != nullptr) {
    *granted_out = granted;
  }
  return true;
}

ACCESS_MASK compute_privilege_bypass_mask(HANDLE imp_token,
                                          ULONG create_options) {
  ACCESS_MASK mask = 0;
  const bool backup_intent =
      (create_options & FILE_OPEN_FOR_BACKUP_INTENT) != 0;
  if (backup_intent) {
    if (has_enabled_privilege(imp_token, privilege_kind::kBackup)) {
      mask |= kBackupReadBypassRights;
    }
    if (has_enabled_privilege(imp_token, privilege_kind::kRestore)) {
      mask |= kRestoreWriteBypassRights;
    }
  }
  if (has_enabled_privilege(imp_token, privilege_kind::kTakeOwnership)) {
    mask |= WRITE_OWNER;
  }
  return mask;
}

// Computes AutoInheritFlags for CreatePrivateObjectSecurityEx. Unconditionally
// passing SEF_DACL_AUTO_INHERIT / SEF_SACL_AUTO_INHERIT stamps
// SE_DACL_AUTO_INHERITED / SE_SACL_AUTO_INHERITED even on explicit non-AI
// descriptors (such as D:P(...) or S:P(...)); only request auto-inheritance
// when the creator omitted an explicit ACL (or defaulted it) or explicitly
// requested auto-inheritance.
ULONG compute_create_auto_inherit_flags(PSECURITY_DESCRIPTOR creator_sd) {
  ULONG flags = SEF_AVOID_PRIVILEGE_CHECK;
  if (creator_sd == nullptr) {
    return flags | SEF_DACL_AUTO_INHERIT | SEF_SACL_AUTO_INHERIT;
  }

  SECURITY_DESCRIPTOR_CONTROL ctrl = 0;
  DWORD revision = 0;
  if (!GetSecurityDescriptorControl(creator_sd, &ctrl, &revision)) {
    return flags;
  }

  const bool explicit_dacl =
      (ctrl & SE_DACL_PRESENT) != 0 && (ctrl & SE_DACL_DEFAULTED) == 0;
  const bool dacl_auto =
      (ctrl & (SE_DACL_AUTO_INHERIT_REQ | SE_DACL_AUTO_INHERITED)) != 0;
  if (!explicit_dacl || dacl_auto) {
    flags |= SEF_DACL_AUTO_INHERIT;
  }

  const bool explicit_sacl =
      (ctrl & SE_SACL_PRESENT) != 0 && (ctrl & SE_SACL_DEFAULTED) == 0;
  const bool sacl_auto =
      (ctrl & (SE_SACL_AUTO_INHERIT_REQ | SE_SACL_AUTO_INHERITED)) != 0;
  if (!explicit_sacl || sacl_auto) {
    flags |= SEF_SACL_AUTO_INHERIT;
  }
  return flags;
}

// Computes AutoInheritFlags for SetPrivateObjectSecurityEx. Only enable
// SEF_DACL_AUTO_INHERIT / SEF_SACL_AUTO_INHERIT when the incoming modification
// descriptor carries a non-null ACL and requests auto-inheritance (for example
// via SetNamedSecurityInfoW); passing SEF_DACL_AUTO_INHERIT unconditionally
// stamps SE_DACL_AUTO_INHERITED onto explicit D:P(...) sets and rejects NULL
// DACLs (D:NO_ACCESS_CONTROL) with ERROR_INVALID_ACL.
ULONG compute_set_auto_inherit_flags(SECURITY_INFORMATION security_information,
                                     PSECURITY_DESCRIPTOR modification) {
  ULONG flags = SEF_AVOID_PRIVILEGE_CHECK | SEF_AVOID_OWNER_CHECK;
  SECURITY_DESCRIPTOR_CONTROL ctrl = 0;
  DWORD revision = 0;
  if (!GetSecurityDescriptorControl(modification, &ctrl, &revision)) {
    return flags;
  }

  if ((security_information & DACL_SECURITY_INFORMATION) != 0 &&
      (ctrl & (SE_DACL_AUTO_INHERIT_REQ | SE_DACL_AUTO_INHERITED)) != 0) {
    BOOL present = FALSE;
    BOOL defaulted = FALSE;
    PACL dacl = nullptr;
    if (GetSecurityDescriptorDacl(modification, &present, &dacl, &defaulted) &&
        present != FALSE && dacl != nullptr) {
      flags |= SEF_DACL_AUTO_INHERIT;
    }
  }

  if ((security_information & SACL_SECURITY_INFORMATION) != 0 &&
      (ctrl & (SE_SACL_AUTO_INHERIT_REQ | SE_SACL_AUTO_INHERITED)) != 0) {
    BOOL present = FALSE;
    BOOL defaulted = FALSE;
    PACL sacl = nullptr;
    if (GetSecurityDescriptorSacl(modification, &present, &sacl, &defaulted) &&
        present != FALSE && sacl != nullptr) {
      flags |= SEF_SACL_AUTO_INHERIT;
    }
  }
  return flags;
}

// Reconciles SE_*_PROTECTED and SE_*_AUTO_INHERITED control bits after
// CreatePrivateObjectSecurityEx / SetPrivateObjectSecurityEx: when
// SEF_*_AUTO_INHERIT is omitted (for explicit non-auto-inherited ACLs such as
// D:P(...) or NULL DACLs), Win32 does not propagate SE_*_PROTECTED from the
// source descriptor and can leave stale SE_*_AUTO_INHERITED bits behind.
void sync_acl_control_bits(PSECURITY_DESCRIPTOR target_sd,
                           PSECURITY_DESCRIPTOR source_sd,
                           SECURITY_INFORMATION security_information,
                           ULONG applied_auto_inherit_flags) {
  SECURITY_DESCRIPTOR_CONTROL src_ctrl = 0;
  DWORD revision = 0;
  if (!GetSecurityDescriptorControl(source_sd, &src_ctrl, &revision)) {
    return;
  }

  SECURITY_DESCRIPTOR_CONTROL mask = 0;
  SECURITY_DESCRIPTOR_CONTROL bits = 0;

  if ((security_information & DACL_SECURITY_INFORMATION) != 0) {
    if ((security_information & (PROTECTED_DACL_SECURITY_INFORMATION |
                                 UNPROTECTED_DACL_SECURITY_INFORMATION)) == 0) {
      mask |= SE_DACL_PROTECTED;
      if ((src_ctrl & SE_DACL_PROTECTED) != 0) {
        bits |= SE_DACL_PROTECTED;
      }
    }
    if ((applied_auto_inherit_flags & SEF_DACL_AUTO_INHERIT) == 0) {
      mask |= SE_DACL_AUTO_INHERITED;
    }
  }

  if ((security_information & SACL_SECURITY_INFORMATION) != 0) {
    if ((security_information & (PROTECTED_SACL_SECURITY_INFORMATION |
                                 UNPROTECTED_SACL_SECURITY_INFORMATION)) == 0) {
      mask |= SE_SACL_PROTECTED;
      if ((src_ctrl & SE_SACL_PROTECTED) != 0) {
        bits |= SE_SACL_PROTECTED;
      }
    }
    if ((applied_auto_inherit_flags & SEF_SACL_AUTO_INHERIT) == 0) {
      mask |= SE_SACL_AUTO_INHERITED;
    }
  }

  if (mask != 0) {
    SetSecurityDescriptorControl(target_sd, mask, bits);
  }
}

}  // namespace

NTSTATUS duplicate_to_impersonation_token(HANDLE source_token,
                                          scoped_handle *imp_token_out) {
  if (imp_token_out == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  imp_token_out->reset();
  if (source_token == nullptr || source_token == INVALID_HANDLE_VALUE) {
    return STATUS_ACCESS_DENIED;
  }

  TOKEN_TYPE token_type = TokenPrimary;
  DWORD returned = 0;
  if (!GetTokenInformation(source_token, TokenType, &token_type,
                           sizeof(token_type), &returned)) {
    return win32_error_to_failure_status(GetLastError());
  }

  HANDLE dup = nullptr;
  if (token_type == TokenImpersonation) {
    SECURITY_IMPERSONATION_LEVEL level = SecurityAnonymous;
    if (!GetTokenInformation(source_token, TokenImpersonationLevel, &level,
                             sizeof(level), &returned)) {
      return win32_error_to_failure_status(GetLastError());
    }
    if (level < SecurityIdentification) {
      return STATUS_BAD_IMPERSONATION_LEVEL;
    }
    // Identification-tier tokens from DokanOpenRequestorToken omit
    // TOKEN_DUPLICATE, so duplicate the handle with DUPLICATE_SAME_ACCESS.
    const HANDLE self = GetCurrentProcess();
    if (!DuplicateHandle(self, source_token, self, &dup, 0,
                         /*bInheritHandle=*/FALSE, DUPLICATE_SAME_ACCESS)) {
      return win32_error_to_failure_status(GetLastError());
    }
  } else if (!DuplicateTokenEx(source_token, TOKEN_QUERY, nullptr,
                               SecurityIdentification, TokenImpersonation,
                               &dup)) {
    return win32_error_to_failure_status(GetLastError());
  }

  imp_token_out->reset(dup);
  return STATUS_SUCCESS;
}

bool has_enabled_privilege(HANDLE imp_token, privilege_kind privilege) {
  if (imp_token == nullptr || imp_token == INVALID_HANDLE_VALUE) {
    return false;
  }
  const size_t idx = static_cast<size_t>(privilege);
  const cached_privilege_luids &cache = get_privilege_luids();
  if (idx >= cache.luids.size() || !cache.valid[idx]) {
    return false;
  }
  PRIVILEGE_SET priv_set{};
  priv_set.PrivilegeCount = 1;
  priv_set.Control = PRIVILEGE_SET_ALL_NECESSARY;
  priv_set.Privilege[0].Luid = cache.luids[idx];
  priv_set.Privilege[0].Attributes = 0;
  BOOL held = FALSE;
  if (!PrivilegeCheck(imp_token, &priv_set, &held)) {
    return false;
  }
  return held != FALSE;
}

bool can_bypass_traverse(HANDLE imp_token, bool backup_intent) {
  if (has_enabled_privilege(imp_token, privilege_kind::kChangeNotify)) {
    return true;
  }
  if (!backup_intent) {
    return false;
  }
  return has_enabled_privilege(imp_token, privilege_kind::kBackup) ||
         has_enabled_privilege(imp_token, privilege_kind::kRestore);
}

ACCESS_MASK map_generic_file_access(ACCESS_MASK desired_access) {
  GENERIC_MAPPING mapping = kFileGenericMapping;
  MapGenericMask(&desired_access, &mapping);
  return desired_access;
}

NTSTATUS resolve_create_granted_access(ACCESS_MASK desired_access,
                                       ACCESS_MASK *granted_access_out) {
  if (granted_access_out == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  *granted_access_out = 0;
  const ACCESS_MASK sacl_bit = desired_access & ACCESS_SYSTEM_SECURITY;
  ACCESS_MASK mapped = map_generic_file_access(
      desired_access & ~static_cast<ACCESS_MASK>(ACCESS_SYSTEM_SECURITY));
  if ((mapped & MAXIMUM_ALLOWED) != 0) {
    const ACCESS_MASK extra_explicit =
        mapped & ~static_cast<ACCESS_MASK>(MAXIMUM_ALLOWED);
    if ((extra_explicit & ~static_cast<ACCESS_MASK>(FILE_ALL_ACCESS)) != 0) {
      return STATUS_ACCESS_DENIED;
    }
    mapped = FILE_ALL_ACCESS;
  }
  *granted_access_out = mapped | sacl_bit;
  return STATUS_SUCCESS;
}

ACCESS_MASK required_access_for_query_security(
    SECURITY_INFORMATION security_information) {
  ACCESS_MASK required = 0;
  constexpr SECURITY_INFORMATION kReadControlParts =
      OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION |
      DACL_SECURITY_INFORMATION | LABEL_SECURITY_INFORMATION |
      ATTRIBUTE_SECURITY_INFORMATION | SCOPE_SECURITY_INFORMATION |
      BACKUP_SECURITY_INFORMATION;
  constexpr SECURITY_INFORMATION kSaclParts =
      SACL_SECURITY_INFORMATION | BACKUP_SECURITY_INFORMATION;
  if ((security_information & kReadControlParts) != 0) {
    required |= READ_CONTROL;
  }
  if ((security_information & kSaclParts) != 0) {
    required |= ACCESS_SYSTEM_SECURITY;
  }
  return required;
}

ACCESS_MASK required_access_for_set_security(
    SECURITY_INFORMATION security_information) {
  ACCESS_MASK required = 0;
  constexpr SECURITY_INFORMATION kWriteDacParts =
      DACL_SECURITY_INFORMATION | ATTRIBUTE_SECURITY_INFORMATION |
      SCOPE_SECURITY_INFORMATION | BACKUP_SECURITY_INFORMATION;
  constexpr SECURITY_INFORMATION kWriteOwnerParts =
      OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION |
      LABEL_SECURITY_INFORMATION | BACKUP_SECURITY_INFORMATION;
  constexpr SECURITY_INFORMATION kSaclParts =
      SACL_SECURITY_INFORMATION | BACKUP_SECURITY_INFORMATION;
  if ((security_information & kWriteDacParts) != 0) {
    required |= WRITE_DAC;
  }
  if ((security_information & kWriteOwnerParts) != 0) {
    required |= WRITE_OWNER;
  }
  if ((security_information & kSaclParts) != 0) {
    required |= ACCESS_SYSTEM_SECURITY;
  }
  return required;
}

NTSTATUS validate_owner_assignable(HANDLE imp_token, const VOID *modification) {
  PSECURITY_DESCRIPTOR mod_sd = as_win32_readonly_sd(modification);
  if (mod_sd == nullptr || !IsValidSecurityDescriptor(mod_sd)) {
    return STATUS_INVALID_SECURITY_DESCR;
  }
  PSID owner_sid = nullptr;
  BOOL owner_defaulted = FALSE;
  if (!GetSecurityDescriptorOwner(mod_sd, &owner_sid, &owner_defaulted) ||
      owner_sid == nullptr || !IsValidSid(owner_sid)) {
    return STATUS_INVALID_SECURITY_DESCR;
  }

  std::vector<BYTE> user_buf;
  if (query_token_info(imp_token, TokenUser, &user_buf) &&
      user_buf.size() >= sizeof(TOKEN_USER)) {
    const auto *user = reinterpret_cast<const TOKEN_USER *>(user_buf.data());
    if (user->User.Sid != nullptr && EqualSid(owner_sid, user->User.Sid)) {
      return STATUS_SUCCESS;
    }
  }

  std::vector<BYTE> groups_buf;
  if (query_token_info(imp_token, TokenGroups, &groups_buf) &&
      groups_buf.size() >= sizeof(TOKEN_GROUPS)) {
    const auto *groups =
        reinterpret_cast<const TOKEN_GROUPS *>(groups_buf.data());
    constexpr DWORD kAssignableGroupFlags = SE_GROUP_OWNER | SE_GROUP_ENABLED;
    for (DWORD i = 0; i < groups->GroupCount; ++i) {
      const SID_AND_ATTRIBUTES &entry = groups->Groups[i];
      if ((entry.Attributes & kAssignableGroupFlags) == kAssignableGroupFlags &&
          entry.Sid != nullptr && EqualSid(owner_sid, entry.Sid)) {
        return STATUS_SUCCESS;
      }
    }
  }

  if (has_enabled_privilege(imp_token, privilege_kind::kRestore)) {
    return STATUS_SUCCESS;
  }
  return STATUS_INVALID_OWNER;
}

NTSTATUS validate_label_assignable(HANDLE imp_token, const VOID *modification) {
  PSECURITY_DESCRIPTOR mod_sd = as_win32_readonly_sd(modification);
  if (mod_sd == nullptr || !IsValidSecurityDescriptor(mod_sd)) {
    return STATUS_INVALID_SECURITY_DESCR;
  }
  return validate_sacl_privileges(imp_token, mod_sd,
                                  /*check_audit_aces=*/false);
}

security_descriptor::~security_descriptor() { reset(); }

void security_descriptor::reset() noexcept {
  if (descriptor_ != nullptr) {
    DestroyPrivateObjectSecurity(&descriptor_);
    descriptor_ = nullptr;
  }
}

NTSTATUS security_descriptor::init_for_child(PSECURITY_DESCRIPTOR parent_sd,
                                             const VOID *creator_sd,
                                             bool is_directory,
                                             HANDLE imp_token) {
  if (imp_token == nullptr || imp_token == INVALID_HANDLE_VALUE) {
    return STATUS_ACCESS_DENIED;
  }
  PSECURITY_DESCRIPTOR creator_win32 = as_win32_readonly_sd(creator_sd);
  if (creator_win32 != nullptr) {
    const NTSTATUS sacl_status = validate_sacl_privileges(
        imp_token, creator_win32, /*check_audit_aces=*/true);
    if (sacl_status != STATUS_SUCCESS) {
      return sacl_status;
    }
  }
  GENERIC_MAPPING mapping = kFileGenericMapping;
  PSECURITY_DESCRIPTOR new_sd = nullptr;
  // Pass SEF_AVOID_PRIVILEGE_CHECK so parent SACL inheritance and non-audit
  // labels succeed without SeSecurityPrivilege (explicit creator SACL ACEs are
  // gated above), and omit SEF_DEFAULT_OWNER_FROM_PARENT /
  // SEF_DEFAULT_GROUP_FROM_PARENT so children default owner and primary group
  // from imp_token for CREATOR OWNER / CREATOR GROUP ACE expansion.
  const ULONG auto_inherit_flags =
      compute_create_auto_inherit_flags(creator_win32);
  if (!CreatePrivateObjectSecurityEx(parent_sd, creator_win32, &new_sd, nullptr,
                                     static_cast<BOOL>(is_directory),
                                     auto_inherit_flags, imp_token, &mapping)) {
    return win32_error_to_failure_status(GetLastError());
  }
  if (creator_win32 != nullptr) {
    SECURITY_INFORMATION sync_info = 0;
    if ((auto_inherit_flags & SEF_DACL_AUTO_INHERIT) == 0) {
      sync_info |= DACL_SECURITY_INFORMATION;
    }
    if ((auto_inherit_flags & SEF_SACL_AUTO_INHERIT) == 0) {
      sync_info |= SACL_SECURITY_INFORMATION;
    }
    if (sync_info != 0) {
      sync_acl_control_bits(new_sd, creator_win32, sync_info,
                            auto_inherit_flags);
    }
  }
  reset();
  descriptor_ = new_sd;
  return STATUS_SUCCESS;
}

NTSTATUS security_descriptor::query(SECURITY_INFORMATION security_information,
                                    PSECURITY_DESCRIPTOR out_buffer,
                                    ULONG buffer_length,
                                    PULONG length_needed) const {
  if (length_needed == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  if (buffer_length > 0 && out_buffer == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  if (descriptor_ == nullptr) {
    return STATUS_INVALID_SECURITY_DESCR;
  }

  DWORD needed = 0;
  if (!GetPrivateObjectSecurity(descriptor_, security_information, out_buffer,
                                buffer_length, &needed)) {
    const DWORD error = GetLastError();
    *length_needed = needed;
    if (error == ERROR_INSUFFICIENT_BUFFER) {
      return STATUS_BUFFER_OVERFLOW;
    }
    return win32_error_to_failure_status(error);
  }

  *length_needed = needed;
  return STATUS_SUCCESS;
}

NTSTATUS security_descriptor::update(SECURITY_INFORMATION security_information,
                                     const VOID *modification,
                                     HANDLE imp_token) {
  if (modification == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  if (descriptor_ == nullptr) {
    return STATUS_INVALID_SECURITY_DESCR;
  }
  if (imp_token == nullptr || imp_token == INVALID_HANDLE_VALUE) {
    return STATUS_ACCESS_DENIED;
  }

  PSECURITY_DESCRIPTOR mod_sd = as_win32_readonly_sd(modification);
  GENERIC_MAPPING mapping = kFileGenericMapping;
  // Handle access masks (WRITE_DAC / WRITE_OWNER / ACCESS_SYSTEM_SECURITY) and
  // OWNER_SECURITY_INFORMATION assignability (including SeRestorePrivilege) are
  // enforced before calling SetPrivateObjectSecurityEx.
  const ULONG set_flags =
      compute_set_auto_inherit_flags(security_information, mod_sd);
  if (!SetPrivateObjectSecurityEx(security_information, mod_sd, &descriptor_,
                                  set_flags, &mapping, imp_token)) {
    return win32_error_to_failure_status(GetLastError());
  }
  sync_acl_control_bits(descriptor_, mod_sd, security_information, set_flags);
  return STATUS_SUCCESS;
}

bool security_descriptor::check_single_right(HANDLE imp_token,
                                             ACCESS_MASK right) const {
  return run_access_check(descriptor_, imp_token, right, nullptr);
}

ACCESS_MASK security_descriptor::compute_effective_access(
    HANDLE imp_token) const {
  ACCESS_MASK granted = 0;
  if (!run_access_check(descriptor_, imp_token, MAXIMUM_ALLOWED, &granted)) {
    return 0;
  }
  return granted;
}

NTSTATUS security_descriptor::check_open_access(
    HANDLE imp_token, ACCESS_MASK desired_access,
    ACCESS_MASK synthesized_access, ULONG create_options,
    ACCESS_MASK parent_granted_rights, ACCESS_MASK *granted_access_out) const {
  if (granted_access_out == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  *granted_access_out = 0;

  // Bypass DACL evaluation only when DesiredAccess == 0 (never for
  // SYNCHRONIZE-only opens).
  if (desired_access == 0 && synthesized_access == 0) {
    return STATUS_SUCCESS;
  }

  const bool wants_sacl = (desired_access & ACCESS_SYSTEM_SECURITY) != 0;
  if (wants_sacl &&
      !has_enabled_privilege(imp_token, privilege_kind::kSecurity)) {
    return STATUS_PRIVILEGE_NOT_HELD;
  }

  const ACCESS_MASK sacl_bit =
      wants_sacl ? static_cast<ACCESS_MASK>(ACCESS_SYSTEM_SECURITY) : 0;
  const ACCESS_MASK mapped_desired = map_generic_file_access(
      desired_access & ~static_cast<ACCESS_MASK>(ACCESS_SYSTEM_SECURITY));
  const ACCESS_MASK mapped_synth = map_generic_file_access(synthesized_access);
  // Privilege grants (backup/restore/take-ownership) and parent-derived grants
  // (FILE_DELETE_CHILD -> DELETE, FILE_LIST_DIRECTORY -> FILE_READ_ATTRIBUTES)
  // satisfy the corresponding requested bits even when the object's own DACL
  // denies them per [MS-FSA] 2.1.5.1.2.1.
  const ACCESS_MASK bypass_granted =
      compute_privilege_bypass_mask(imp_token, create_options) |
      parent_granted_rights;

  if ((mapped_desired & MAXIMUM_ALLOWED) != 0) {
    ACCESS_MASK max_granted =
        (compute_effective_access(imp_token) | bypass_granted) &
        FILE_ALL_ACCESS;
    const ACCESS_MASK extra_explicit =
        (mapped_desired & ~static_cast<ACCESS_MASK>(MAXIMUM_ALLOWED)) |
        mapped_synth;
    if ((extra_explicit & ~max_granted) != 0) {
      return STATUS_ACCESS_DENIED;
    }
    if (max_granted == 0 && !wants_sacl) {
      return STATUS_ACCESS_DENIED;
    }
    *granted_access_out = max_granted | sacl_bit;
    return STATUS_SUCCESS;
  }

  const ACCESS_MASK total_needed = mapped_desired | mapped_synth;
  const ACCESS_MASK dacl_needed = total_needed & ~bypass_granted;
  if (dacl_needed != 0 &&
      !run_access_check(descriptor_, imp_token, dacl_needed, nullptr)) {
    return STATUS_ACCESS_DENIED;
  }

  *granted_access_out = mapped_desired | sacl_bit;
  return STATUS_SUCCESS;
}

void init_root_security_descriptor(security_descriptor* root_sd) {
  if (root_sd == nullptr) {
    throw std::runtime_error("Null root security descriptor");
  }
  HANDLE raw_proc_token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY,
                        &raw_proc_token)) {
    throw std::runtime_error("Failed to open process token for root init");
  }
  scoped_handle proc_token(raw_proc_token);

  scoped_handle proc_imp_token;
  if (duplicate_to_impersonation_token(proc_token.get(), &proc_imp_token) !=
      STATUS_SUCCESS) {
    throw std::runtime_error("Failed to duplicate process token for root init");
  }

  PSECURITY_DESCRIPTOR template_sd = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          kRootDaclSddl, SDDL_REVISION_1, &template_sd, nullptr)) {
    throw std::runtime_error("Failed to parse root security descriptor SDDL");
  }
  scoped_local_mem template_guard(template_sd);

  // Set SE_DACL_AUTO_INHERIT_REQ so CreatePrivateObjectSecurityEx retains
  // SE_DACL_AUTO_INHERITED on the root descriptor and stamps INHERITED_ACE on
  // children created directly beneath "\".
  SetSecurityDescriptorControl(template_sd, SE_DACL_AUTO_INHERIT_REQ,
                               SE_DACL_AUTO_INHERIT_REQ);

  constexpr bool kIsDirectory = true;
  if (root_sd->init_for_child(/*parent_sd=*/nullptr, template_sd, kIsDirectory,
                              proc_imp_token.get()) != STATUS_SUCCESS) {
    throw std::runtime_error("Failed to build root security descriptor");
  }
}

}  // namespace memfs
