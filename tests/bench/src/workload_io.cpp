// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Dokan Project Contributors

#include "workload_io.h"

#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/path.h"
#include "fstest/core/status.h"
#include "fstest/core/win_headers.h"
#include "prng.h"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <utility>

namespace dokan_bench {

uint64_t AlignIoFileSizeBytes(uint32_t requested_mb) noexcept {
  constexpr uint64_t kAlignBytes = 4ULL * 1024ULL * 1024ULL;
  const uint64_t raw = static_cast<uint64_t>(requested_mb) * 1024ULL * 1024ULL;
  return ((raw + kAlignBytes - 1ULL) / kAlignBytes) * kAlignBytes;
}

AlignedBuffer AllocateAlignedBuffer(size_t size, size_t alignment) noexcept {
  const size_t align = std::max<size_t>(alignment, 4096U);
  return AlignedBuffer(static_cast<uint8_t *>(::_aligned_malloc(size, align)));
}

bool PopulateIncompressibleFile(const std::wstring &path, uint64_t total_bytes,
                                uint64_t seed, std::string *error_out) {
  fstest::core::UniqueHandle h(
      ::CreateFileW(path.c_str(), GENERIC_WRITE, fstest::core::kShareAll,
                    nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
  if (!h.valid()) {
    *error_out = "CreateFileW(populate) failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }

  constexpr size_t kChunk = 1024U * 1024U;
  AlignedBuffer buf = AllocateAlignedBuffer(kChunk, 4096U);
  if (!buf) {
    *error_out = "Aligned allocation failed";
    return false;
  }
  SplitMix64 rng(seed);

  uint64_t remaining = total_bytes;
  while (remaining > 0U) {
    const DWORD to_write =
        static_cast<DWORD>(std::min<uint64_t>(remaining, kChunk));
    rng.FillBytes(buf.get(), to_write);
    DWORD written = 0;
    const BOOL ok =
        ::WriteFile(h.get(), buf.get(), to_write, &written, nullptr);
    if (ok == FALSE || written != to_write) {
      const DWORD err = (ok == FALSE) ? ::GetLastError() : ERROR_WRITE_FAULT;
      *error_out =
          "WriteFile(populate) failed (written=" + std::to_string(written) +
          "/" + std::to_string(to_write) +
          "): " + fstest::core::FormatWin32Error(err);
      return false;
    }
    remaining -= written;
  }
  ::FlushFileBuffers(h.get());
  return true;
}

bool WarmFileIntoCache(const std::wstring &path, uint64_t total_bytes,
                       std::string *error_out) {
  // Omit FILE_FLAG_SEQUENTIAL_SCAN so Cache Manager retains read pages for
  // subsequent random buffered read measurements.
  fstest::core::UniqueHandle h(
      ::CreateFileW(path.c_str(), GENERIC_READ, fstest::core::kShareAll,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  if (!h.valid()) {
    *error_out = "CreateFileW(cache warm) failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  constexpr size_t kChunk = 1024U * 1024U;
  AlignedBuffer buf = AllocateAlignedBuffer(kChunk, 4096U);
  if (!buf) {
    *error_out = "Aligned allocation failed during cache warm";
    return false;
  }
  uint64_t remaining = total_bytes;
  while (remaining > 0U) {
    const DWORD to_read =
        static_cast<DWORD>(std::min<uint64_t>(remaining, kChunk));
    DWORD got = 0;
    const BOOL ok = ::ReadFile(h.get(), buf.get(), to_read, &got, nullptr);
    if (ok == FALSE || got == 0U) {
      const DWORD err = (ok == FALSE) ? ::GetLastError() : ERROR_HANDLE_EOF;
      *error_out = "ReadFile(cache warm) failed (remaining=" +
                   std::to_string(remaining) +
                   "): " + fstest::core::FormatWin32Error(err);
      return false;
    }
    remaining -= got;
  }
  return true;
}

uint32_t CountNonDotDirEntries(const uint8_t *buf,
                               size_t valid_bytes) noexcept {
  uint32_t count = 0;
  size_t offset = 0;
  const size_t min_header = offsetof(fstest::nt::FileBothDirInfo, file_name);
  while (offset <= valid_bytes && valid_bytes - offset >= min_header) {
    const auto *entry =
        reinterpret_cast<const fstest::nt::FileBothDirInfo *>(buf + offset);
    if (entry->file_name_length <= valid_bytes - offset - min_header) {
      const size_t chars = entry->file_name_length / sizeof(wchar_t);
      const bool is_dot = (chars == 1U && entry->file_name[0] == L'.') ||
                          (chars == 2U && entry->file_name[0] == L'.' &&
                           entry->file_name[1] == L'.');
      if (!is_dot) {
        ++count;
      }
    }
    if (entry->next_entry_offset == 0U ||
        entry->next_entry_offset > valid_bytes - offset) {
      break;
    }
    offset += entry->next_entry_offset;
  }
  return count;
}

SharedIncompressibleFile::SharedIncompressibleFile(uint64_t file_bytes,
                                                   uint64_t seed,
                                                   std::wstring dir_prefix,
                                                   std::wstring file_name)
    : file_bytes_(file_bytes),
      seed_(seed),
      dir_prefix_(std::move(dir_prefix)),
      file_name_(std::move(file_name)) {}

bool SharedIncompressibleFile::EnsureCreated(
    std::wstring_view shared_scratch_dir, std::string *error_out) {
  if (ready_) {
    return true;
  }
  auto td =
      fstest::core::ScopedTempDir::Create(shared_scratch_dir, dir_prefix_);
  if (!td.ok()) {
    *error_out = "ScopedTempDir::Create failed: " +
                 fstest::core::FormatWin32Error(td.error);
    return false;
  }
  const std::wstring path =
      fstest::core::JoinPath(td.value->Path(), file_name_);
  if (!PopulateIncompressibleFile(path, file_bytes_, seed_, error_out)) {
    td.value->Cleanup();
    return false;
  }
  temp_dir_ = std::move(*td.value);
  file_path_ = path;
  ready_ = true;
  return true;
}

SharedDirCorpus::SharedDirCorpus(uint32_t entry_count, std::wstring dir_prefix,
                                 bool with_wildcard_pattern)
    : entry_count_(entry_count),
      dir_prefix_(std::move(dir_prefix)),
      with_wildcard_pattern_(with_wildcard_pattern) {}

bool SharedDirCorpus::EnsureCreated(std::wstring_view shared_scratch_dir,
                                    std::string *error_out) {
  if (ready_) {
    return true;
  }
  auto td =
      fstest::core::ScopedTempDir::Create(shared_scratch_dir, dir_prefix_);
  if (!td.ok()) {
    *error_out = "ScopedTempDir::Create failed: " +
                 fstest::core::FormatWin32Error(td.error);
    return false;
  }

  const std::wstring dir_path = td.value->Path();
  wchar_t name_buf[64];
  for (uint32_t i = 0; i < entry_count_; ++i) {
    if (with_wildcard_pattern_ && (i % 100U) == 0U) {
      std::swprintf(name_buf, sizeof(name_buf) / sizeof(name_buf[0]),
                    L"match_%05u.txt", i);
    } else if (with_wildcard_pattern_) {
      std::swprintf(name_buf, sizeof(name_buf) / sizeof(name_buf[0]),
                    L"entry_%05u.bin", i);
    } else {
      std::swprintf(name_buf, sizeof(name_buf) / sizeof(name_buf[0]),
                    L"e_%05u.bin", i);
    }
    const std::wstring file_path = fstest::core::JoinPath(dir_path, name_buf);
    fstest::core::UniqueHandle h(
        ::CreateFileW(file_path.c_str(), GENERIC_WRITE, fstest::core::kShareAll,
                      nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!h.valid()) {
      *error_out = "Failed to populate directory entry: " +
                   fstest::core::FormatWin32Error(::GetLastError());
      td.value->Cleanup();
      return false;
    }
  }

  temp_dir_ = std::move(*td.value);
  ready_ = true;
  return true;
}

}  // namespace dokan_bench
