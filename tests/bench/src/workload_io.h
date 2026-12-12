// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Dokan Project Contributors

#pragma once

#include "fstest/core/temp_dir.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>

namespace dokan_bench {

struct AlignedDeleter {
  void operator()(uint8_t *ptr) const noexcept {
    if (ptr != nullptr) {
      ::_aligned_free(ptr);
    }
  }
};

using AlignedBuffer = std::unique_ptr<uint8_t, AlignedDeleter>;

// Rounds requested_mb (in MiB) up to a 4 MiB multiple so all data I/O block
// sizes up to 4 MiB divide the file size evenly.
uint64_t AlignIoFileSizeBytes(uint32_t requested_mb) noexcept;

// Allocates a buffer aligned to max(alignment, 4096) bytes for
// FILE_FLAG_NO_BUFFERING I/O.
AlignedBuffer AllocateAlignedBuffer(size_t size, size_t alignment) noexcept;

// Writes total_bytes of deterministic SplitMix64 incompressible payload to path
// and flushes buffers before closing.
bool PopulateIncompressibleFile(const std::wstring &path, uint64_t total_bytes,
                                uint64_t seed, std::string *error_out);

// Reads total_bytes sequentially from path without FILE_FLAG_SEQUENTIAL_SCAN or
// FILE_FLAG_NO_BUFFERING so buffered read workloads begin fully cache-resident.
bool WarmFileIntoCache(const std::wstring &path, uint64_t total_bytes,
                       std::string *error_out);

// Counts FileBothDirectoryInformation entries in buf excluding "." and "..".
uint32_t CountNonDotDirEntries(const uint8_t *buf, size_t valid_bytes) noexcept;

// Lazily creates a shared pre-populated incompressible file under
// shared_scratch_dir and cleans it up when the final referencing workload ends.
class SharedIncompressibleFile {
 public:
  SharedIncompressibleFile(uint64_t file_bytes, uint64_t seed,
                           std::wstring dir_prefix, std::wstring file_name);

  bool EnsureCreated(std::wstring_view shared_scratch_dir,
                     std::string *error_out);

  const std::wstring &FilePath() const noexcept { return file_path_; }
  uint64_t FileBytes() const noexcept { return file_bytes_; }

 private:
  uint64_t file_bytes_;
  uint64_t seed_;
  std::wstring dir_prefix_;
  std::wstring file_name_;
  bool ready_ = false;
  fstest::core::ScopedTempDir temp_dir_;
  std::wstring file_path_;
};

// Lazily creates a directory populated with N empty files under
// shared_scratch_dir (optionally 1% match_*.txt / 99% entry_*.bin for wildcard
// enumeration) and removes it when the final referencing workload ends.
class SharedDirCorpus {
 public:
  SharedDirCorpus(uint32_t entry_count, std::wstring dir_prefix,
                  bool with_wildcard_pattern);

  bool EnsureCreated(std::wstring_view shared_scratch_dir,
                     std::string *error_out);

  const std::wstring &Path() const noexcept { return temp_dir_.Path(); }
  uint32_t EntryCount() const noexcept { return entry_count_; }
  uint32_t ExpectedWildcardMatches() const noexcept {
    return with_wildcard_pattern_ ? ((entry_count_ + 99U) / 100U) : 0U;
  }

 private:
  uint32_t entry_count_;
  std::wstring dir_prefix_;
  bool with_wildcard_pattern_;
  bool ready_ = false;
  fstest::core::ScopedTempDir temp_dir_;
};

}  // namespace dokan_bench
