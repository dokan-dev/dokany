/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2026 Dokan Project Contributors

  http://dokan-dev.github.io

This program is free software; you can redistribute it and/or modify it under
the terms of the GNU Lesser General Public License as published by the Free
Software Foundation; either version 3 of the License, or (at your option) any
later version.

This program is distributed in the hope that it will be useful, but WITHOUT ANY
WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
FOR A PARTICULAR PURPOSE. See the GNU Lesser General Public License for more
details.

You should have received a copy of the GNU Lesser General Public License along
with this program. If not, see <http://www.gnu.org/licenses/>.
*/

#include "harness/token_helpers.h"

#include "harness/gate.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/status.h"

#include <sddl.h>

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

namespace dokan_driver_test {
namespace {

struct LocalFreeDeleter {
  void operator()(void *ptr) const noexcept {
    if (ptr != nullptr) {
      ::LocalFree(ptr);
    }
  }
};

using UniqueLocalPtr = std::unique_ptr<void, LocalFreeDeleter>;

// Matches WDK PUBLIC_OBJECT_BASIC_INFORMATION for NtQueryObject class 0.
struct PublicObjectBasicInfo {
  ULONG attributes;
  ACCESS_MASK granted_access;
  ULONG handle_count;
  ULONG pointer_count;
  ULONG reserved[10];
};
static_assert(sizeof(PublicObjectBasicInfo) == 56);
static_assert(offsetof(PublicObjectBasicInfo, granted_access) == 4);

constexpr ULONG kObjectBasicInformation = 0;
using FnNtQueryObject = NTSTATUS(NTAPI *)(HANDLE handle,
                                          ULONG object_information_class,
                                          PVOID object_information,
                                          ULONG object_information_length,
                                          PULONG return_length);

template <typename Fn>
Fn ResolveNtdllProc(const char *name) noexcept {
  HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
  if (ntdll == nullptr) {
    return nullptr;
  }
  const FARPROC proc = ::GetProcAddress(ntdll, name);
  if (proc == nullptr) {
    return nullptr;
  }
  Fn fn = nullptr;
  static_assert(sizeof(fn) == sizeof(FARPROC));
  std::memcpy(&fn, &proc, sizeof(fn));
  return fn;
}

FnNtQueryObject ResolveNtQueryObject() noexcept {
  static const FnNtQueryObject cached =
      ResolveNtdllProc<FnNtQueryObject>("NtQueryObject");
  return cached;
}

bool OpenCurrentProcessToken(DWORD access,
                             fstest::core::UniqueHandle *token_out,
                             std::string *error_out) {
  HANDLE raw = nullptr;
  if (::OpenProcessToken(::GetCurrentProcess(), access, &raw) == FALSE) {
    *error_out = "OpenProcessToken failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  token_out->reset(raw);
  return true;
}

bool CreateIntegrityLevelToken(const wchar_t *sid_string, const char *label,
                               fstest::core::UniqueHandle *token_out,
                               std::string *error_out) {
  fstest::core::UniqueHandle base;
  if (!OpenCurrentProcessToken(TOKEN_DUPLICATE | TOKEN_QUERY, &base,
                               error_out)) {
    return false;
  }
  PSID il_sid_raw = nullptr;
  if (::ConvertStringSidToSidW(sid_string, &il_sid_raw) == FALSE) {
    *error_out = std::string("ConvertStringSidToSidW(") + label + ") failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  UniqueLocalPtr il_sid(il_sid_raw);

  HANDLE dup_raw = nullptr;
  if (::DuplicateTokenEx(base.get(),
                         TOKEN_ASSIGN_PRIMARY | TOKEN_DUPLICATE | TOKEN_QUERY |
                             TOKEN_ADJUST_DEFAULT | TOKEN_ADJUST_SESSIONID,
                         nullptr, SecurityImpersonation, TokenPrimary,
                         &dup_raw) == FALSE) {
    *error_out = std::string("DuplicateTokenEx(") + label + ") failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  fstest::core::UniqueHandle dup(dup_raw);

  const DWORD sid_len = ::GetLengthSid(il_sid.get());
  static_assert(sizeof(TOKEN_MANDATORY_LABEL) % alignof(DWORD) == 0);
  const DWORD total_len =
      static_cast<DWORD>(sizeof(TOKEN_MANDATORY_LABEL)) + sid_len;
  std::vector<uint8_t> label_buf(total_len, 0);
  auto *tml = reinterpret_cast<TOKEN_MANDATORY_LABEL *>(label_buf.data());
  uint8_t *sid_dst = label_buf.data() + sizeof(TOKEN_MANDATORY_LABEL);
  std::memcpy(sid_dst, il_sid.get(), sid_len);
  tml->Label.Sid = sid_dst;
  tml->Label.Attributes = SE_GROUP_INTEGRITY;
  if (::SetTokenInformation(dup.get(), TokenIntegrityLevel, label_buf.data(),
                            total_len) == FALSE) {
    *error_out = "SetTokenInformation(TokenIntegrityLevel) failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  *token_out = std::move(dup);
  return true;
}

using FnNtCreateLowBoxToken = NTSTATUS(NTAPI *)(
    PHANDLE token_handle, HANDLE existing_token_handle,
    ACCESS_MASK desired_access, PVOID object_attributes, PSID package_sid,
    ULONG capability_count, PSID_AND_ATTRIBUTES capabilities,
    ULONG handle_count, HANDLE *handles);

FnNtCreateLowBoxToken ResolveNtCreateLowBoxToken() noexcept {
  static const FnNtCreateLowBoxToken cached =
      ResolveNtdllProc<FnNtCreateLowBoxToken>("NtCreateLowBoxToken");
  return cached;
}

}  // namespace

bool CreateFilteredAdminToken(fstest::core::UniqueHandle *token_out,
                              std::string *error_out) {
  fstest::core::UniqueHandle base;
  if (!OpenCurrentProcessToken(
          TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY | TOKEN_QUERY, &base,
          error_out)) {
    return false;
  }
  BYTE admin_sid_buf[SECURITY_MAX_SID_SIZE] = {};
  DWORD sid_size = sizeof(admin_sid_buf);
  if (::CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, admin_sid_buf,
                           &sid_size) == FALSE) {
    *error_out = "CreateWellKnownSid(Administrators) failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  SID_AND_ATTRIBUTES deny_sids[1] = {};
  deny_sids[0].Sid = admin_sid_buf;
  deny_sids[0].Attributes = 0;

  HANDLE filtered_raw = nullptr;
  if (::CreateRestrictedToken(base.get(), DISABLE_MAX_PRIVILEGE,
                              /*DisableSidCount=*/1, deny_sids,
                              /*DeletePrivilegeCount=*/0, nullptr,
                              /*RestrictedSidCount=*/0, nullptr,
                              &filtered_raw) == FALSE) {
    *error_out = "CreateRestrictedToken(filtered) failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  token_out->reset(filtered_raw);
  return true;
}

bool CreateTrueRestrictedToken(fstest::core::UniqueHandle *token_out,
                               std::string *error_out) {
  fstest::core::UniqueHandle base;
  if (!OpenCurrentProcessToken(TOKEN_DUPLICATE | TOKEN_QUERY, &base,
                               error_out)) {
    return false;
  }
  constexpr std::array<WELL_KNOWN_SID_TYPE, 4> kSidTypes = {
      WinBuiltinAdministratorsSid,
      WinWorldSid,
      WinBuiltinUsersSid,
      WinRestrictedCodeSid,
  };
  std::array<std::array<BYTE, SECURITY_MAX_SID_SIZE>, kSidTypes.size()>
      sid_bufs{};
  std::array<SID_AND_ATTRIBUTES, kSidTypes.size()> restrict_sids{};
  for (size_t i = 0; i < kSidTypes.size(); ++i) {
    DWORD sid_size = SECURITY_MAX_SID_SIZE;
    if (::CreateWellKnownSid(kSidTypes[i], nullptr, sid_bufs[i].data(),
                             &sid_size) == FALSE) {
      *error_out = "CreateWellKnownSid failed: " +
                   fstest::core::FormatWin32Error(::GetLastError());
      return false;
    }
    restrict_sids[i].Sid = sid_bufs[i].data();
    restrict_sids[i].Attributes = 0;
  }
  HANDLE restricted_raw = nullptr;
  if (::CreateRestrictedToken(base.get(), /*Flags=*/0, /*DisableSidCount=*/0,
                              nullptr,
                              /*DeletePrivilegeCount=*/0, nullptr,
                              static_cast<DWORD>(restrict_sids.size()),
                              restrict_sids.data(), &restricted_raw) == FALSE) {
    *error_out = "CreateRestrictedToken(restricted SIDs) failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  token_out->reset(restricted_raw);
  return true;
}

bool CreateLowIntegrityToken(fstest::core::UniqueHandle *token_out,
                             std::string *error_out) {
  return CreateIntegrityLevelToken(L"S-1-16-4096", "Low IL", token_out,
                                   error_out);
}

bool CreateUntrustedIntegrityToken(fstest::core::UniqueHandle *token_out,
                                   std::string *error_out) {
  return CreateIntegrityLevelToken(L"S-1-16-0", "Untrusted IL", token_out,
                                   error_out);
}

bool CreateAppContainerToken(fstest::core::UniqueHandle *token_out,
                             std::string *error_out) {
  const FnNtCreateLowBoxToken nt_create_low_box = ResolveNtCreateLowBoxToken();
  if (nt_create_low_box == nullptr) {
    *error_out = "NtCreateLowBoxToken is unavailable in ntdll.dll";
    return false;
  }
  fstest::core::UniqueHandle base;
  if (!OpenCurrentProcessToken(TOKEN_DUPLICATE | TOKEN_QUERY, &base,
                               error_out)) {
    return false;
  }
  PSID pkg_sid_raw = nullptr;
  if (::ConvertStringSidToSidW(L"S-1-15-2-1-2-3-4-5-6-7", &pkg_sid_raw) ==
      FALSE) {
    *error_out = "ConvertStringSidToSidW(AppContainer) failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  UniqueLocalPtr pkg_sid(pkg_sid_raw);

  HANDLE low_box_raw = nullptr;
  const NTSTATUS st = nt_create_low_box(
      &low_box_raw, base.get(), TOKEN_ALL_ACCESS, nullptr, pkg_sid.get(),
      /*capability_count=*/0, nullptr, /*handle_count=*/0, nullptr);
  if (!fstest::nt::NtSuccess(st)) {
    *error_out =
        "NtCreateLowBoxToken failed: " + fstest::core::FormatNtStatus(st);
    return false;
  }
  token_out->reset(low_box_raw);
  return true;
}

bool CreateIdentificationImpersonationToken(
    fstest::core::UniqueHandle *token_out, std::string *error_out) {
  fstest::core::UniqueHandle base;
  if (!OpenCurrentProcessToken(TOKEN_DUPLICATE | TOKEN_QUERY, &base,
                               error_out)) {
    return false;
  }
  HANDLE imp_raw = nullptr;
  if (::DuplicateTokenEx(base.get(), TOKEN_IMPERSONATE | TOKEN_QUERY, nullptr,
                         SecurityIdentification, TokenImpersonation,
                         &imp_raw) == FALSE) {
    *error_out = "DuplicateTokenEx(SecurityIdentification) failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  token_out->reset(imp_raw);
  return true;
}

bool LogonLocalUserPrimaryToken(std::wstring_view username,
                                std::wstring_view password,
                                fstest::core::UniqueHandle *token_out,
                                std::string *error_out) {
  const std::wstring user(username);
  std::wstring pass(password);
  ScopedWstringScrub scrub_pass{&pass};
  constexpr DWORD kLogonTypes[] = {
      LOGON32_LOGON_INTERACTIVE,
      LOGON32_LOGON_BATCH,
      LOGON32_LOGON_NETWORK_CLEARTEXT,
  };
  DWORD last_err = ERROR_SUCCESS;
  for (const DWORD logon_type : kLogonTypes) {
    HANDLE raw = nullptr;
    if (::LogonUserW(user.c_str(), L".", pass.c_str(), logon_type,
                     LOGON32_PROVIDER_DEFAULT, &raw) != FALSE) {
      fstest::core::UniqueHandle logged_on(raw);
      // LOGON32_LOGON_NETWORK_CLEARTEXT yields an impersonation token;
      // normalize every logon result to a primary token uniformly.
      HANDLE primary_raw = nullptr;
      if (::DuplicateTokenEx(logged_on.get(), MAXIMUM_ALLOWED, nullptr,
                             SecurityImpersonation, TokenPrimary,
                             &primary_raw) == FALSE) {
        *error_out = "DuplicateTokenEx(LogonUserW) failed: " +
                     fstest::core::FormatWin32Error(::GetLastError());
        return false;
      }
      token_out->reset(primary_raw);
      return true;
    }
    last_err = ::GetLastError();
  }
  *error_out = "LogonUserW failed for local user '" +
               fstest::core::WideToUtf8(user) +
               "': " + fstest::core::FormatWin32Error(last_err);
  return false;
}

fstest::core::NtResult<ACCESS_MASK> QueryObjectGrantedAccess(HANDLE handle) {
  fstest::core::NtResult<ACCESS_MASK> result{};
  const FnNtQueryObject nt_query_object = ResolveNtQueryObject();
  if (nt_query_object == nullptr) {
    result.status = STATUS_PROCEDURE_NOT_FOUND;
    return result;
  }
  PublicObjectBasicInfo basic{};
  ULONG returned_len = 0;
  result.status =
      nt_query_object(handle, kObjectBasicInformation, &basic,
                      static_cast<ULONG>(sizeof(basic)), &returned_len);
  result.information = returned_len;
  if (fstest::nt::NtSuccess(result.status)) {
    result.value = basic.granted_access;
  }
  return result;
}

ScopedThreadImpersonation::~ScopedThreadImpersonation() { Revert(); }

bool ScopedThreadImpersonation::Impersonate(HANDLE impersonation_token,
                                            std::string *error_out) {
  Revert();
  if (::SetThreadToken(nullptr, impersonation_token) == FALSE) {
    *error_out = "SetThreadToken failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  active_ = true;
  return true;
}

void ScopedThreadImpersonation::Revert() noexcept {
  if (active_) {
    static_cast<void>(::RevertToSelf());
    active_ = false;
  }
}

void RunImpersonatedCheck(
    const char *label, HANDLE primary_or_imp_token, bool is_primary,
    DWORD timeout_ms,
    std::function<bool(std::string *detail_out)> check_in_context) {
  SCOPED_TRACE(label);
  HANDLE dup = nullptr;
  if (is_primary) {
    ASSERT_NE(::DuplicateTokenEx(
                  primary_or_imp_token, TOKEN_IMPERSONATE | TOKEN_QUERY,
                  nullptr, SecurityImpersonation, TokenImpersonation, &dup),
              FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
  } else {
    ASSERT_NE(
        ::DuplicateHandle(::GetCurrentProcess(), primary_or_imp_token,
                          ::GetCurrentProcess(), &dup, 0,
                          /*bInheritHandle=*/FALSE, DUPLICATE_SAME_ACCESS),
        FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
  }
  auto imp_token = std::make_shared<fstest::core::UniqueHandle>(dup);
  auto ok_flag = std::make_shared<std::atomic<bool>>(false);
  auto detail = std::make_shared<std::string>();
  ScopedWorker worker(timeout_ms);
  ASSERT_TRUE(worker.Start([imp_token, is_primary,
                            check_in_context = std::move(check_in_context),
                            ok_flag, detail] {
    ScopedThreadImpersonation imp;
    if (!imp.Impersonate(imp_token->get(), detail.get())) {
      return;
    }
    if (is_primary) {
      // Guard against silent SetThreadToken downgrade to
      // SecurityIdentification (for example if SeImpersonatePrivilege is
      // absent), which would mask the intended authorization branch.
      HANDLE thread_tok_raw = nullptr;
      if (::OpenThreadToken(::GetCurrentThread(), TOKEN_QUERY,
                            /*OpenAsSelf=*/TRUE, &thread_tok_raw) == FALSE) {
        *detail = "OpenThreadToken failed: " +
                  fstest::core::FormatWin32Error(::GetLastError());
        return;
      }
      fstest::core::UniqueHandle thread_tok(thread_tok_raw);
      SECURITY_IMPERSONATION_LEVEL level = SecurityAnonymous;
      DWORD returned = 0;
      if (::GetTokenInformation(thread_tok.get(), TokenImpersonationLevel,
                                &level, sizeof(level), &returned) == FALSE) {
        *detail = "GetTokenInformation(TokenImpersonationLevel) failed: " +
                  fstest::core::FormatWin32Error(::GetLastError());
        return;
      }
      if (level != SecurityImpersonation) {
        *detail = "Thread impersonation silently degraded to level " +
                  std::to_string(static_cast<int>(level));
        return;
      }
    }
    ok_flag->store(check_in_context(detail.get()), std::memory_order_release);
  }));
  ASSERT_TRUE(worker.Join(timeout_ms));
  EXPECT_TRUE(ok_flag->load(std::memory_order_acquire)) << *detail;
}

}  // namespace dokan_driver_test
