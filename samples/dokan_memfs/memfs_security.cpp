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
#include <cstring>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace memfs {
namespace {

// RAII owner for a Win32 kernel HANDLE.
struct scoped_handle {
  HANDLE handle = nullptr;

  scoped_handle() = default;
  scoped_handle(const scoped_handle&) = delete;
  scoped_handle& operator=(const scoped_handle&) = delete;

  ~scoped_handle() {
    if (handle != nullptr && handle != INVALID_HANDLE_VALUE) {
      CloseHandle(handle);
    }
  }
};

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

// RAII owner for a process-heap security descriptor buffer (including buffers
// reallocated in place by SetPrivateObjectSecurity).
struct scoped_heap_mem {
  HANDLE heap = nullptr;
  PSECURITY_DESCRIPTOR ptr = nullptr;

  scoped_heap_mem(HANDLE target_heap, PSECURITY_DESCRIPTOR mem)
      : heap(target_heap), ptr(mem) {}
  scoped_heap_mem(const scoped_heap_mem&) = delete;
  scoped_heap_mem& operator=(const scoped_heap_mem&) = delete;

  ~scoped_heap_mem() {
    if (heap != nullptr && ptr != nullptr) {
      HeapFree(heap, 0, ptr);
    }
  }
};

std::vector<BYTE> query_token_info(HANDLE token,
                                   TOKEN_INFORMATION_CLASS info_class) {
  DWORD required = 0;
  GetTokenInformation(token, info_class, nullptr, 0, &required);
  if (required == 0 || GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
    throw std::runtime_error("Failed to size root token information");
  }
  std::vector<BYTE> buf(required);
  if (!GetTokenInformation(token, info_class, buf.data(), required,
                           &required)) {
    throw std::runtime_error("Failed to query root token information");
  }
  return buf;
}

}  // namespace

void security_descriptor::assign(PSECURITY_DESCRIPTOR source) {
  if (source == nullptr || !IsValidSecurityDescriptor(source)) {
    return;
  }
  const DWORD length = GetSecurityDescriptorLength(source);
  if (length == 0) {
    return;
  }
  auto copy = std::make_unique<BYTE[]>(length);
  std::memcpy(copy.get(), source, length);
  data = std::move(copy);
  size = length;
}

NTSTATUS security_descriptor::query(SECURITY_INFORMATION security_information,
                                    PSECURITY_DESCRIPTOR out_buffer,
                                    ULONG buffer_length,
                                    PULONG length_needed) const {
  if (length_needed == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  // Returning STATUS_NOT_IMPLEMENTED lets Dokan synthesize a default security
  // descriptor when no explicit descriptor has been stored.
  if (!data || size == 0) {
    return STATUS_NOT_IMPLEMENTED;
  }

  // Minimal sample implementation: round-trips through SDDL to project the
  // requested SECURITY_INFORMATION bits. Production or full-ACL filesystems
  // should query directly with GetPrivateObjectSecurity.
  LPWSTR sddl_str = nullptr;
  if (!ConvertSecurityDescriptorToStringSecurityDescriptorW(
          data.get(), SDDL_REVISION_1, security_information, &sddl_str,
          nullptr)) {
    return STATUS_NOT_IMPLEMENTED;
  }
  scoped_local_mem sddl_guard(sddl_str);

  PSECURITY_DESCRIPTOR filtered_sd = nullptr;
  ULONG filtered_size = 0;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          sddl_str, SDDL_REVISION_1, &filtered_sd, &filtered_size)) {
    return STATUS_NOT_IMPLEMENTED;
  }
  scoped_local_mem filtered_guard(filtered_sd);

  *length_needed = filtered_size;
  if (filtered_size > buffer_length) {
    return STATUS_BUFFER_OVERFLOW;
  }
  if (out_buffer == nullptr || filtered_sd == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  if (filtered_size > 0) {
    std::memcpy(out_buffer, filtered_sd, filtered_size);
  }
  return STATUS_SUCCESS;
}

NTSTATUS security_descriptor::update(SECURITY_INFORMATION security_information,
                                     PSECURITY_DESCRIPTOR modification) {
  if (modification == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  if (!data || size == 0) {
    return STATUS_INVALID_SECURITY_DESCR;
  }

  GENERIC_MAPPING memfs_mapping = {FILE_GENERIC_READ, FILE_GENERIC_WRITE,
                                   FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS};

  HANDLE heap = GetProcessHeap();
  if (heap == nullptr) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  scoped_heap_mem heap_sd(heap, HeapAlloc(heap, 0, size));
  if (heap_sd.ptr == nullptr) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  std::memcpy(heap_sd.ptr, data.get(), size);

  if (!SetPrivateObjectSecurity(security_information, modification,
                                &heap_sd.ptr, &memfs_mapping, nullptr)) {
    return DokanNtStatusFromWin32(GetLastError());
  }

  assign(heap_sd.ptr);
  return STATUS_SUCCESS;
}

void init_root_security_descriptor(security_descriptor* root_sd) {
  if (root_sd == nullptr) {
    throw std::runtime_error("Null root security descriptor");
  }
  scoped_handle token;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_READ, &token.handle)) {
    throw std::runtime_error("Failed to open process token for root init");
  }

  const std::vector<BYTE> user_buf = query_token_info(token.handle, TokenUser);
  if (user_buf.size() < sizeof(TOKEN_USER)) {
    throw std::runtime_error("Truncated root user token information");
  }
  const auto* user_token = reinterpret_cast<const TOKEN_USER*>(user_buf.data());
  LPWSTR user_sid_str = nullptr;
  if (!ConvertSidToStringSidW(user_token->User.Sid, &user_sid_str)) {
    throw std::runtime_error("Failed to format root owner SID");
  }
  scoped_local_mem user_sid_mem(user_sid_str);

  const std::vector<BYTE> group_buf =
      query_token_info(token.handle, TokenPrimaryGroup);
  if (group_buf.size() < sizeof(TOKEN_PRIMARY_GROUP)) {
    throw std::runtime_error("Truncated root primary group token information");
  }
  const auto* primary_group =
      reinterpret_cast<const TOKEN_PRIMARY_GROUP*>(group_buf.data());

  std::wstring sddl = L"O:";
  sddl += user_sid_str;
  if (primary_group->PrimaryGroup != nullptr) {
    LPWSTR group_sid_str = nullptr;
    if (!ConvertSidToStringSidW(primary_group->PrimaryGroup, &group_sid_str)) {
      throw std::runtime_error("Failed to format root primary group SID");
    }
    scoped_local_mem group_sid_mem(group_sid_str);
    sddl += L"G:";
    sddl += group_sid_str;
  }
  sddl += L"D:PAI(A;OICI;FA;;;AU)";

  PSECURITY_DESCRIPTOR sd = nullptr;
  ULONG sd_size = 0;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          sddl.c_str(), SDDL_REVISION_1, &sd, &sd_size)) {
    throw std::runtime_error("Failed to build root security descriptor");
  }
  scoped_local_mem sd_mem(sd);
  root_sd->assign(sd);
}

}  // namespace memfs
