// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Dokan Project Contributors

#include "env_info.h"

#include "fstest/core/status.h"
#include "fstest/core/win_headers.h"

#include <cstddef>
#include <cstdio>
#include <iomanip>
#include <sstream>

namespace dokan_bench {
namespace {

std::string QueryRegistryString(HKEY root, const wchar_t *subkey,
                                const wchar_t *value_name) {
  constexpr DWORD kStringFlags =
      RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND;
  DWORD type = 0;
  DWORD bytes = 0;
  LSTATUS status = ::RegGetValueW(root, subkey, value_name, kStringFlags, &type,
                                  nullptr, &bytes);
  if (status != ERROR_SUCCESS || bytes < sizeof(wchar_t)) {
    return {};
  }
  std::wstring buf((bytes + sizeof(wchar_t) - 1U) / sizeof(wchar_t), L'\0');
  DWORD out_bytes = static_cast<DWORD>(buf.size() * sizeof(wchar_t));
  status = ::RegGetValueW(root, subkey, value_name, kStringFlags, &type,
                          buf.data(), &out_bytes);
  if (status != ERROR_SUCCESS) {
    return {};
  }
  buf.resize(out_bytes / sizeof(wchar_t));
  while (!buf.empty() && buf.back() == L'\0') {
    buf.pop_back();
  }
  // Trim leading/trailing ASCII spaces from CPU brand strings.
  size_t start = 0;
  while (start < buf.size() && buf[start] == L' ') {
    ++start;
  }
  size_t end = buf.size();
  while (end > start && buf[end - 1U] == L' ') {
    --end;
  }
  return fstest::core::WideToUtf8(
      std::wstring_view(buf).substr(start, end - start));
}

std::optional<uint32_t> QueryRegistryDword(HKEY root, const wchar_t *subkey,
                                           const wchar_t *value_name) {
  DWORD value = 0;
  DWORD bytes = sizeof(value);
  const LSTATUS status = ::RegGetValueW(
      root, subkey, value_name, RRF_RT_REG_DWORD, nullptr, &value, &bytes);
  if (status != ERROR_SUCCESS) {
    return std::nullopt;
  }
  return static_cast<uint32_t>(value);
}

uint32_t QueryPhysicalCoreCount(uint32_t fallback_logical) noexcept {
  DWORD length = 0;
  ::GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &length);
  if (length == 0U || ::GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
    return fallback_logical;
  }
  std::vector<uint8_t> buffer(length);
  if (::GetLogicalProcessorInformationEx(
          RelationProcessorCore,
          reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(
              buffer.data()),
          &length) == FALSE) {
    return fallback_logical;
  }

  uint32_t cores = 0;
  size_t offset = 0;
  constexpr size_t kHeaderSize =
      offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Processor);
  while (offset <= length && length - offset >= kHeaderSize) {
    const auto *entry =
        reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *>(
            buffer.data() + offset);
    if (entry->Size < kHeaderSize || entry->Size > length - offset) {
      break;
    }
    if (entry->Relationship == RelationProcessorCore) {
      ++cores;
    }
    offset += entry->Size;
  }
  return cores > 0U ? cores : fallback_logical;
}

std::vector<std::string> SplitWhitespaceTokens(std::string_view text) {
  std::vector<std::string> tokens;
  size_t pos = 0;
  while (pos < text.size()) {
    while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t' ||
                                 text[pos] == '\r' || text[pos] == '\n')) {
      ++pos;
    }
    const size_t start = pos;
    while (pos < text.size() && text[pos] != ' ' && text[pos] != '\t' &&
           text[pos] != '\r' && text[pos] != '\n') {
      ++pos;
    }
    if (pos > start) {
      tokens.emplace_back(text.substr(start, pos - start));
    }
  }
  return tokens;
}

std::string FormatHexU32(uint32_t value) {
  char buf[16];
  std::snprintf(buf, sizeof(buf), "0x%08x", value);
  return std::string(buf);
}

DriverVerifierInfo ProbeDriverVerifierInfo() {
  DriverVerifierInfo info{};
  static constexpr const wchar_t *kMemMgmtKey =
      L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Memory Management";

  const std::string drivers_raw =
      QueryRegistryString(HKEY_LOCAL_MACHINE, kMemMgmtKey, L"VerifyDrivers");
  info.verify_drivers = SplitWhitespaceTokens(drivers_raw);

  const auto level =
      QueryRegistryDword(HKEY_LOCAL_MACHINE, kMemMgmtKey, L"VerifyDriverLevel");
  if (level.has_value()) {
    info.verify_level = *level;
  }
  info.verify_level_hex = FormatHexU32(info.verify_level);

  info.configured = !info.verify_drivers.empty();
  if (info.configured) {
    std::string msg = "Driver Verifier is configured for: ";
    for (size_t i = 0; i < info.verify_drivers.size(); ++i) {
      if (i > 0U) {
        msg += ", ";
      }
      msg += info.verify_drivers[i];
    }
    msg += " (VerifyDriverLevel=" + info.verify_level_hex +
           "). SpecialPool and IRQL checks distort timing results.";
    info.warnings.push_back(std::move(msg));
  }
  return info;
}

std::wstring EnsureTrailingSlashForVolumeQuery(std::wstring_view path) {
  std::wstring query(path);
  if (query.empty()) {
    return query;
  }
  wchar_t volume_root[MAX_PATH] = {};
  if (::GetVolumePathNameW(query.c_str(), volume_root, MAX_PATH) != FALSE) {
    return std::wstring(volume_root);
  }
  if (query.back() != L'\\') {
    query.push_back(L'\\');
  }
  return query;
}

}  // namespace

uint32_t QueryLogicalProcessorCount() noexcept {
  const DWORD count = ::GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
  if (count > 0U) {
    return static_cast<uint32_t>(count);
  }
  SYSTEM_INFO si{};
  ::GetNativeSystemInfo(&si);
  return si.dwNumberOfProcessors > 0U
             ? static_cast<uint32_t>(si.dwNumberOfProcessors)
             : 1U;
}

EnvironmentInfo ProbeEnvironmentInfo() {
  EnvironmentInfo env{};
  env.os = fstest::core::GetOsInfo();
  env.cpu.logical_processors = QueryLogicalProcessorCount();
  env.cpu.physical_cores = QueryPhysicalCoreCount(env.cpu.logical_processors);
  env.cpu.brand = QueryRegistryString(
      HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
      L"ProcessorNameString");
  if (env.cpu.brand.empty()) {
    env.cpu.brand = "unknown";
  }

  MEMORYSTATUSEX mem{};
  mem.dwLength = sizeof(mem);
  if (::GlobalMemoryStatusEx(&mem) != FALSE) {
    env.total_ram_bytes = static_cast<uint64_t>(mem.ullTotalPhys);
  }

  env.driver_verifier = ProbeDriverVerifierInfo();
  return env;
}

VolumeInfo ProbeVolumeInfo(std::wstring_view root_path) {
  VolumeInfo info{};
  const std::wstring vol_root = EnsureTrailingSlashForVolumeQuery(root_path);
  if (vol_root.empty()) {
    return info;
  }

  wchar_t fs_name[MAX_PATH] = {};
  if (::GetVolumeInformationW(vol_root.c_str(), nullptr, 0, nullptr, nullptr,
                              nullptr, fs_name, MAX_PATH) != FALSE) {
    info.filesystem_name = fstest::core::WideToUtf8(fs_name);
  }

  DWORD sectors_per_cluster = 0;
  DWORD bytes_per_sector = 0;
  DWORD free_clusters = 0;
  DWORD total_clusters = 0;
  if (::GetDiskFreeSpaceW(vol_root.c_str(), &sectors_per_cluster,
                          &bytes_per_sector, &free_clusters,
                          &total_clusters) != FALSE &&
      bytes_per_sector > 0U && sectors_per_cluster > 0U) {
    info.bytes_per_sector = static_cast<uint32_t>(bytes_per_sector);
    info.allocation_unit_bytes =
        static_cast<uint32_t>(sectors_per_cluster * bytes_per_sector);
  }
  return info;
}

UtcTimestampPair CurrentUtcTimestamps() {
  SYSTEMTIME st{};
  ::GetSystemTime(&st);
  char iso[32];
  std::snprintf(iso, sizeof(iso), "%04u-%02u-%02uT%02u:%02u:%02uZ", st.wYear,
                st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
  char compact[32];
  std::snprintf(compact, sizeof(compact), "%04u%02u%02uT%02u%02u%02uZ",
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
  return {std::string(iso), std::string(compact)};
}

std::string CurrentUtcIso8601() { return CurrentUtcTimestamps().iso8601; }

std::string FormatHexU64(uint64_t value) {
  std::ostringstream oss;
  oss << "0x" << std::hex << std::setfill('0') << std::setw(16) << value;
  return oss.str();
}

}  // namespace dokan_bench
