// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Dokan Project Contributors

#include "fstest/core/os_info.h"

#include "fstest/core/file_ops.h"
#include "fstest/core/ntdll.h"
#include "fstest/core/security.h"
#include "fstest/core/status.h"
#include "fstest/core/temp_dir.h"

#include <cstring>
#include <sstream>

namespace fstest::core {
namespace {

Arch DetectProcessArch() noexcept {
#if defined(_M_AMD64) || defined(__x86_64__)
  return Arch::kX64;
#elif defined(_M_ARM64) || defined(__aarch64__)
  return Arch::kArm64;
#elif defined(_M_IX86) || defined(__i386__)
  return Arch::kX86;
#else
  return Arch::kUnknown;
#endif
}

Arch MachineToArch(USHORT machine) noexcept {
  switch (machine) {
  case nt::kImageFileMachineI386:
    return Arch::kX86;
  case nt::kImageFileMachineAmd64:
    return Arch::kX64;
  case nt::kImageFileMachineArm64:
    return Arch::kArm64;
  default:
    return Arch::kUnknown;
  }
}

Arch DetectHostArch() noexcept {
  using FnIsWow64Process2 = BOOL(WINAPI *)(HANDLE, USHORT *, USHORT *);
  HMODULE kernel32 = ::GetModuleHandleW(L"kernel32.dll");
  if (kernel32 != nullptr) {
    FARPROC proc = ::GetProcAddress(kernel32, "IsWow64Process2");
    if (proc != nullptr) {
      FnIsWow64Process2 is_wow64_2 = nullptr;
      static_assert(sizeof(is_wow64_2) == sizeof(proc));
      std::memcpy(&is_wow64_2, &proc, sizeof(is_wow64_2));
      USHORT process_machine = 0;
      USHORT native_machine = 0;
      if (is_wow64_2(::GetCurrentProcess(), &process_machine,
                     &native_machine) != FALSE) {
        const Arch mapped = MachineToArch(native_machine);
        if (mapped != Arch::kUnknown) {
          return mapped;
        }
      }
    }
  }

  SYSTEM_INFO si{};
  ::GetNativeSystemInfo(&si);
  switch (si.wProcessorArchitecture) {
  case PROCESSOR_ARCHITECTURE_INTEL:
    return Arch::kX86;
  case PROCESSOR_ARCHITECTURE_AMD64:
    return Arch::kX64;
  case nt::kProcessorArchitectureArm64:
    return Arch::kArm64;
  default:
    return DetectProcessArch();
  }
}

uint32_t ReadWindowsUbr() noexcept {
  DWORD ubr = 0;
  DWORD size = sizeof(ubr);
  const LSTATUS st = ::RegGetValueW(
      HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion",
      L"UBR", RRF_RT_REG_DWORD, nullptr, &ubr, &size);
  return (st == ERROR_SUCCESS) ? ubr : 0;
}

bool GetHostTempPath(std::wstring *path_out, std::string *error_out) {
  constexpr size_t kMaxTempPathChars = 32768;
  std::wstring buf(MAX_PATH + 1, L'\0');
  for (int attempt = 0; attempt < 4; ++attempt) {
    ::SetLastError(ERROR_SUCCESS);
    const DWORD len =
        ::GetTempPathW(static_cast<DWORD>(buf.size()), buf.data());
    if (len == 0) {
      *error_out =
          "GetTempPathW failed: " + FormatWin32Error(CaptureLastWin32Error());
      return false;
    }
    if (len < buf.size()) {
      buf.resize(len);
      *path_out = std::move(buf);
      return true;
    }
    if (len >= kMaxTempPathChars) {
      *error_out = "GetTempPathW exceeded maximum supported length (" +
                   std::to_string(len) + " WCHARs)";
      return false;
    }
    buf.assign(static_cast<size_t>(len) + 1, L'\0');
  }
  *error_out = "GetTempPathW buffer did not stabilize";
  return false;
}

std::optional<ScopedTempDir> CreateHostProbeDir(std::wstring_view prefix,
                                                std::string *error_out) {
  std::wstring temp_dir;
  if (!GetHostTempPath(&temp_dir, error_out)) {
    return std::nullopt;
  }
  auto created = ScopedTempDir::Create(
      temp_dir, prefix,
      CleanupOptions{/*retries=*/1, /*initial_backoff_ms=*/10});
  if (!created) {
    const DWORD err =
        (created.error != ERROR_SUCCESS) ? created.error : ERROR_GEN_FAILURE;
    *error_out =
        "CreateDirectoryW failed in host %TEMP%: " + FormatWin32Error(err);
    return std::nullopt;
  }
  return std::move(*created.value);
}

// Host-only symlink creation probe: checks SeCreateSymbolicLinkPrivilege on the
// process token first, then (on Win10 1703+ / build >= 15063) probes Windows
// Developer Mode strictly inside host %TEMP% (NEVER on any test root_path).
bool ProbeHostCanCreateSymlinks(uint32_t os_build, std::string *error_out) {
  auto has_priv = HasPrivilegeInToken(SE_CREATE_SYMBOLIC_LINK_NAME);
  if (has_priv && *has_priv.value) {
    return true;
  }

  if (os_build < kBuildWin10_1703) {
    if (!has_priv) {
      *error_out =
          "HasPrivilegeInToken(SeCreateSymbolicLinkPrivilege) "
          "failed: " +
          FormatWin32Error(has_priv.error);
    }
    return false;
  }

  auto probe_dir = CreateHostProbeDir(L"fst_symprobe", error_out);
  if (!probe_dir) {
    return false;
  }

  const std::wstring link_path = probe_dir->ChildExtendedPath(L"probe_link");
  const std::wstring target_path =
      probe_dir->ChildExtendedPath(L"probe_target");
  const DWORD flags = nt::kSymbolicLinkFlagAllowUnprivilegedCreate;

  ::SetLastError(ERROR_SUCCESS);
  const BOOLEAN ok =
      ::CreateSymbolicLinkW(link_path.c_str(), target_path.c_str(), flags);
  if (ok != 0) {
    return true;
  }

  const DWORD err = CaptureLastWin32Error();
  if (err != static_cast<DWORD>(ERROR_PRIVILEGE_NOT_HELD)) {
    *error_out = "CreateSymbolicLinkW failed unexpectedly in host %TEMP%: " +
                 FormatWin32Error(err);
  } else if (!has_priv) {
    *error_out = "HasPrivilegeInToken(SeCreateSymbolicLinkPrivilege) failed: " +
                 FormatWin32Error(has_priv.error);
  }
  return false;
}

// Host-only per-directory case-sensitivity probe: on Windows 10/Server builds
// without WSL / NtfsCaseSensitiveDirectoriesEnabled, ntfs.sys returns
// STATUS_NOT_SUPPORTED even for elevated admins. Probe strictly inside host
// %TEMP% (NEVER on any test root_path) so target-FS failures are never masked.
bool ProbeHostCanSetCaseSensitiveDir(uint32_t os_build, bool is_elevated,
                                     std::string *error_out) {
  if (os_build < kBuildWin10_1809 || !is_elevated) {
    return false;
  }
  const auto &ntdll = Ntdll();
  if (ntdll.NtSetInformationFile == nullptr) {
    *error_out = "ntdll!NtSetInformationFile unavailable";
    return false;
  }

  auto probe_dir = CreateHostProbeDir(L"fst_csprobe", error_out);
  if (!probe_dir) {
    return false;
  }

  bool supported = false;
  auto dh = CreateWin32File(
      probe_dir->ExtendedPath(), FILE_WRITE_ATTRIBUTES | DELETE | SYNCHRONIZE,
      kShareAll, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  if (!dh) {
    *error_out = "CreateFileW failed on host %TEMP% probe directory: " +
                 FormatWin32Error(dh.error);
  } else {
    const NtResult<void> set_res = SetFixedFileInfo(
        dh.value->get(), nt::FileInfoClass::FileCaseSensitiveInformation,
        nt::FileCaseSensitiveInfo{nt::kFileCsFlagCaseSensitiveDir});
    if (set_res.status == STATUS_SUCCESS) {
      supported = true;
    } else if (set_res.status != STATUS_NOT_SUPPORTED &&
               set_res.status != STATUS_INVALID_PARAMETER) {
      *error_out =
          "NtSetInformationFile(FileCaseSensitiveInformation) failed "
          "unexpectedly in host %TEMP%: " +
          FormatNtStatus(set_res.status);
    }
    dh.value->reset();
  }
  return supported;
}

} // namespace

std::string_view ArchToString(Arch arch) noexcept {
  switch (arch) {
  case Arch::kX86:
    return "x86";
  case Arch::kX64:
    return "x64";
  case Arch::kArm64:
    return "arm64";
  case Arch::kUnknown:
    return "unknown";
  }
  return "unknown";
}

std::optional<Arch> ParseArch(std::string_view text) noexcept {
  if (text == "x64" || text == "X64" || text == "amd64" || text == "AMD64") {
    return Arch::kX64;
  }
  if (text == "x86" || text == "X86" || text == "win32" || text == "Win32") {
    return Arch::kX86;
  }
  if (text == "arm64" || text == "ARM64") {
    return Arch::kArm64;
  }
  return std::nullopt;
}

OsInfo ProbeOsInfo() {
  OsInfo info{};
  RTL_OSVERSIONINFOEXW osvi{};
  osvi.dwOSVersionInfoSize = sizeof(osvi);

  const auto &ntdll = Ntdll();
  if (ntdll.RtlGetVersion == nullptr) {
    info.version_probe_error = "ntdll!RtlGetVersion unavailable";
  } else {
    const NTSTATUS ver_st = ntdll.RtlGetVersion(&osvi);
    if (ver_st != STATUS_SUCCESS) {
      info.version_probe_error =
          "RtlGetVersion failed: " + FormatNtStatus(ver_st);
    } else if (osvi.dwBuildNumber == 0) {
      info.version_probe_error = "RtlGetVersion returned build 0";
    } else {
      info.major = osvi.dwMajorVersion;
      info.minor = osvi.dwMinorVersion;
      info.build = osvi.dwBuildNumber;
      info.is_server = (osvi.wProductType != VER_NT_WORKSTATION);
    }
  }
  info.ubr = ReadWindowsUbr();
  info.host_arch = DetectHostArch();
  info.process_arch = DetectProcessArch();

  if (auto elev = IsCurrentProcessElevated(); elev) {
    info.is_elevated = *elev.value;
  }
  if (auto sec = HasPrivilegeInToken(SE_SECURITY_NAME); sec) {
    info.has_security_privilege = *sec.value;
  }
  if (auto bak = HasPrivilegeInToken(SE_BACKUP_NAME); bak) {
    info.has_backup_privilege = *bak.value;
  }
  if (auto own = HasPrivilegeInToken(SE_TAKE_OWNERSHIP_NAME); own) {
    info.has_take_ownership_privilege = *own.value;
  }
  if (info.build != 0) {
    info.can_create_symlinks =
        ProbeHostCanCreateSymlinks(info.build, &info.symlink_probe_error);
    info.can_set_case_sensitive_dir = ProbeHostCanSetCaseSensitiveDir(
        info.build, info.is_elevated, &info.case_sensitive_probe_error);
  }

  std::ostringstream oss;
  oss << "Windows " << (info.is_server ? "Server " : "") << info.major << "."
      << info.minor << "." << info.build;
  if (info.ubr > 0) {
    oss << "." << info.ubr;
  }
  info.version_string = oss.str();
  return info;
}

const OsInfo &GetOsInfo() {
  static const OsInfo kInfo = ProbeOsInfo();
  return kInfo;
}

} // namespace fstest::core
