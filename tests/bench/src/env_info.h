// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Dokan Project Contributors

#pragma once

#include "fstest/core/os_info.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace dokan_bench {

struct CpuInfo {
  std::string brand;
  uint32_t logical_processors = 1;
  uint32_t physical_cores = 1;
};

struct DriverVerifierInfo {
  bool configured = false;
  std::vector<std::string> verify_drivers;
  uint32_t verify_level = 0;
  std::string verify_level_hex = "0x00000000";
  std::vector<std::string> warnings;
};

struct VolumeInfo {
  std::string filesystem_name;
  uint32_t bytes_per_sector = 512;
  uint32_t allocation_unit_bytes = 4096;
};

struct EnvironmentInfo {
  fstest::core::OsInfo os;
  CpuInfo cpu;
  uint64_t total_ram_bytes = 0;
  DriverVerifierInfo driver_verifier;
};

// Queries logical CPU count safely (returns >= 1).
uint32_t QueryLogicalProcessorCount() noexcept;

// Queries CPU brand, core counts, RAM, OS info, and Driver Verifier registry
// configuration.
EnvironmentInfo ProbeEnvironmentInfo();

// Probes volume filesystem name, sector size, and cluster/allocation unit size
// for a normalized directory or drive root.
VolumeInfo ProbeVolumeInfo(std::wstring_view root_path);

struct UtcTimestampPair {
  std::string iso8601;
  std::string compact;
};

// Captures one UTC SYSTEMTIME snapshot and formats both ISO-8601 and compact
// run-ID timestamps consistently.
UtcTimestampPair CurrentUtcTimestamps();
std::string CurrentUtcIso8601();

// Formats a 64-bit integer as lowercase 0x-prefixed 16-hex-digit string.
std::string FormatHexU64(uint64_t value);

}  // namespace dokan_bench
