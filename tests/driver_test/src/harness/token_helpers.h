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

#pragma once

#include "harness/dokan_headers.h"
#include "fstest/core/handle.h"
#include "fstest/core/status.h"

#include <functional>
#include <string>
#include <string_view>

namespace dokan_driver_test {

// RAII helper that wipes a std::wstring's contents with SecureZeroMemory on
// scope exit.
struct ScopedWstringScrub {
  std::wstring *target = nullptr;
  explicit ScopedWstringScrub(std::wstring *t) noexcept : target(t) {}
  ~ScopedWstringScrub() {
    if (target != nullptr && !target->empty()) {
      ::SecureZeroMemory(target->data(), target->size() * sizeof(wchar_t));
      target->clear();
    }
  }
  ScopedWstringScrub(const ScopedWstringScrub &) = delete;
  ScopedWstringScrub &operator=(const ScopedWstringScrub &) = delete;
};

// Creates a primary filtered token derived from the current process token using
// DISABLE_MAX_PRIVILEGE with BUILTIN\Administrators marked deny-only
// (RestrictedSidCount = 0; exercises the non-admin/owner-mismatch path).
bool CreateFilteredAdminToken(fstest::core::UniqueHandle *token_out,
                              std::string *error_out);

// Creates a primary restricted token (non-empty restricting SIDs so
// SeTokenIsRestricted returns TRUE) without DISABLE_MAX_PRIVILEGE or deny-only
// Administrators, isolating the driver's restricted-token sandbox check.
bool CreateTrueRestrictedToken(fstest::core::UniqueHandle *token_out,
                               std::string *error_out);

// Creates a primary Low-integrity (S-1-16-4096) token directly duplicated from
// the unfiltered current process token, isolating the driver's integrity-level
// sandbox check.
bool CreateLowIntegrityToken(fstest::core::UniqueHandle *token_out,
                             std::string *error_out);

// Creates a primary Untrusted-integrity (S-1-16-0) token directly duplicated
// from the unfiltered current process token.
bool CreateUntrustedIntegrityToken(fstest::core::UniqueHandle *token_out,
                                   std::string *error_out);

// Creates a primary AppContainer (low-box) token via dynamically resolved
// NtCreateLowBoxToken (avoiding a static userenv.dll import) with zero
// capabilities. Low-box tokens also carry Low integrity, so this exercises the
// AppContainer sandbox class without isolating TokenIsAppContainer from the
// driver's integrity-level check.
bool CreateAppContainerToken(fstest::core::UniqueHandle *token_out,
                             std::string *error_out);

// Duplicates the current process token as a SecurityIdentification-level
// impersonation token suitable for SetThreadToken.
bool CreateIdentificationImpersonationToken(
    fstest::core::UniqueHandle *token_out, std::string *error_out);

// Logs on a distinct local standard user via LogonUserW
// (LOGON32_LOGON_INTERACTIVE, falling back to LOGON32_LOGON_BATCH and
// LOGON32_LOGON_NETWORK_CLEARTEXT, normalizing impersonation tokens from
// network-cleartext logons to a primary token via DuplicateTokenEx).
bool LogonLocalUserPrimaryToken(std::wstring_view username,
                                std::wstring_view password,
                                fstest::core::UniqueHandle *token_out,
                                std::string *error_out);

// Queries GrantedAccess for an NT object handle via
// NtQueryObject(ObjectBasicInformation).
fstest::core::NtResult<ACCESS_MASK> QueryObjectGrantedAccess(HANDLE handle);

// RAII wrapper for SetThreadToken(nullptr, impersonation_token) that
// unconditionally calls RevertToSelf() on scope exit.
class ScopedThreadImpersonation {
 public:
  ScopedThreadImpersonation() = default;
  ~ScopedThreadImpersonation();

  ScopedThreadImpersonation(const ScopedThreadImpersonation &) = delete;
  ScopedThreadImpersonation &operator=(const ScopedThreadImpersonation &) =
      delete;

  bool Impersonate(HANDLE impersonation_token, std::string *error_out);
  void Revert() noexcept;

 private:
  bool active_ = false;
};

// Runs check_in_context on a dedicated worker thread impersonating
// primary_or_imp_token (duplicating primary tokens at SecurityImpersonation and
// verifying the kernel did not silently downgrade the impersonation level).
void RunImpersonatedCheck(
    const char *label, HANDLE primary_or_imp_token, bool is_primary,
    DWORD timeout_ms,
    std::function<bool(std::string *detail_out)> check_in_context);

}  // namespace dokan_driver_test
