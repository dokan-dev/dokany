// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Dokan Project Contributors

#include "workload.h"
#include "workload_io.h"

#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/ntdll.h"
#include "fstest/core/path.h"
#include "fstest/core/status.h"
#include "fstest/core/temp_dir.h"
#include "fstest/core/win_headers.h"

#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace dokan_bench {
namespace {

inline constexpr size_t kDirQueryBufferBytes = 64U * 1024U;

std::string FormatEntrySizeTag(uint32_t entries) {
  if (entries >= 1000U && (entries % 1000U) == 0U) {
    return std::to_string(entries / 1000U) + "k";
  }
  return std::to_string(entries);
}

// Lazily creates a directory populated with N empty files (1% match_*.txt,
// 99% entry_*.bin) under shared_scratch_dir and removes it as soon as the final
// referencing workload completes Teardown.
class SharedDirCorpus {
 public:
  explicit SharedDirCorpus(uint32_t entry_count) : entry_count_(entry_count) {}

  bool EnsureCreated(std::wstring_view shared_scratch_dir,
                     std::string *error_out) {
    if (ready_) {
      return true;
    }
    auto td = fstest::core::ScopedTempDir::Create(shared_scratch_dir, L"dir");
    if (!td.ok()) {
      *error_out = "ScopedTempDir::Create failed: " +
                   fstest::core::FormatWin32Error(td.error);
      return false;
    }

    const std::wstring dir_path = td.value->Path();
    wchar_t name_buf[64];
    for (uint32_t i = 0; i < entry_count_; ++i) {
      if ((i % 100U) == 0U) {
        std::swprintf(name_buf, sizeof(name_buf) / sizeof(name_buf[0]),
                      L"match_%05u.txt", i);
      } else {
        std::swprintf(name_buf, sizeof(name_buf) / sizeof(name_buf[0]),
                      L"entry_%05u.bin", i);
      }
      const std::wstring file_path = fstest::core::JoinPath(dir_path, name_buf);
      fstest::core::UniqueHandle h(::CreateFileW(
          file_path.c_str(), GENERIC_WRITE, fstest::core::kShareAll, nullptr,
          CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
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

  const std::wstring &Path() const noexcept { return temp_dir_.Path(); }
  uint32_t EntryCount() const noexcept { return entry_count_; }
  uint32_t ExpectedWildcardMatches() const noexcept {
    return (entry_count_ + 99U) / 100U;
  }

 private:
  uint32_t entry_count_;
  bool ready_ = false;
  fstest::core::ScopedTempDir temp_dir_;
};

fstest::core::UniqueHandle OpenDirForQuery(const std::wstring &path,
                                           DWORD *error_out) {
  fstest::core::UniqueHandle h(::CreateFileW(
      path.c_str(), FILE_LIST_DIRECTORY | SYNCHRONIZE, fstest::core::kShareAll,
      nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  if (!h.valid() && error_out != nullptr) {
    *error_out = ::GetLastError();
  }
  return h;
}

enum class DirEnumMode {
  kTtfe,
  kFirstPage,
  kFullScan,
  kWildcard,
};

class DirEnumWorkload final : public Workload {
 public:
  DirEnumWorkload(std::shared_ptr<SharedDirCorpus> corpus, DirEnumMode mode)
      : corpus_(std::move(corpus)),
        entry_count_(corpus_->EntryCount()),
        mode_(mode) {}

  std::string Id() const override {
    const std::string tag = FormatEntrySizeTag(entry_count_);
    switch (mode_) {
      case DirEnumMode::kTtfe:
        return "dir_enum.ttfe." + tag;
      case DirEnumMode::kFirstPage:
        return "dir_enum.first_page." + tag;
      case DirEnumMode::kFullScan:
        return "dir_enum.full." + tag;
      case DirEnumMode::kWildcard:
        return "dir_enum.wildcard." + tag;
    }
    return "dir_enum.unknown." + tag;
  }

  std::string Category() const override { return "dir_enum"; }

  std::string PrimaryMetric() const override {
    if (mode_ == DirEnumMode::kTtfe || mode_ == DirEnumMode::kFirstPage) {
      return "p50_us";
    }
    return "ops_per_sec";
  }

  bool HigherIsBetter() const override {
    return mode_ == DirEnumMode::kFullScan || mode_ == DirEnumMode::kWildcard;
  }

  bool ReportsBandwidth() const override { return false; }

  nlohmann::json Params() const override {
    nlohmann::json p = {
        {"entries", entry_count_},
        {"buffer_bytes", kDirQueryBufferBytes},
    };
    if (mode_ == DirEnumMode::kTtfe) {
      p["mode"] = "ttfe";
      p["return_single_entry"] = true;
    } else if (mode_ == DirEnumMode::kFirstPage) {
      p["mode"] = "first_page";
      p["return_single_entry"] = false;
    } else if (mode_ == DirEnumMode::kFullScan) {
      p["mode"] = "full";
      p["ops_unit"] = "entries";
    } else {
      p["mode"] = "wildcard";
      p["pattern"] = "match_*.txt";
      p["ops_unit"] = "scans";
    }
    return p;
  }

  bool Setup(const WorkloadRunContext &ctx, std::string *error_out) override {
    if (fstest::core::Ntdll().NtQueryDirectoryFile == nullptr) {
      *error_out = "ntdll!NtQueryDirectoryFile is unavailable";
      return false;
    }
    return corpus_->EnsureCreated(ctx.shared_scratch_dir, error_out);
  }

  RepetitionOutcome RunRepetition(const WorkloadRunContext &ctx,
                                  uint32_t rep_index, bool is_warmup) override {
    (void)rep_index;
    (void)is_warmup;
    RepetitionOutcome out{};
    std::vector<uint64_t> aligned_buf(kDirQueryBufferBytes / sizeof(uint64_t),
                                      0U);
    auto *raw_buf = reinterpret_cast<uint8_t *>(aligned_buf.data());
    const ULONG buf_len = static_cast<ULONG>(kDirQueryBufferBytes);

    const uint64_t target_ns =
        static_cast<uint64_t>(ctx.config.target_rep_ms) * 1000000ULL;
    const uint64_t min_scans =
        (mode_ == DirEnumMode::kTtfe || mode_ == DirEnumMode::kFirstPage) ? 8U
                                                                          : 1U;
    const uint64_t max_scans =
        (mode_ == DirEnumMode::kTtfe || mode_ == DirEnumMode::kFirstPage)
            ? 2048U
            : 128U;

    const uint64_t rep_start = ctx.clock.NowTicks();
    uint64_t scans = 0;
    uint64_t total_ops = 0;

    while (scans < min_scans ||
           (scans < max_scans && ctx.clock.TicksToNs(ctx.clock.NowTicks() -
                                                     rep_start) < target_ns)) {
      const uint64_t op_start = ctx.clock.NowTicks();
      uint32_t scanned_entries = 0;
      if (!RunSingleScan(raw_buf, buf_len, &scanned_entries, &out)) {
        return out;
      }
      const uint64_t op_ns =
          ctx.clock.TicksToNs(ctx.clock.NowTicks() - op_start);
      RecordLatencySample(&out.latencies_ns, op_ns, scans);
      ++scans;
      if (mode_ == DirEnumMode::kFullScan) {
        total_ops += scanned_entries;
      } else {
        ++total_ops;
      }
    }

    out.elapsed_ns = ctx.clock.TicksToNs(ctx.clock.NowTicks() - rep_start);
    out.ops = total_ops;
    return out;
  }

  void Teardown(const WorkloadRunContext &ctx) override {
    (void)ctx;
    corpus_.reset();
  }

 private:
  bool RunSingleScan(uint8_t *buf, ULONG buf_len, uint32_t *entries_out,
                     RepetitionOutcome *err_out) const {
    DWORD open_err = ERROR_SUCCESS;
    fstest::core::UniqueHandle dir =
        OpenDirForQuery(corpus_->Path(), &open_err);
    if (!dir.valid()) {
      err_out->ok = false;
      err_out->win32_error = open_err;
      err_out->error_message =
          "OpenDirForQuery failed: " + fstest::core::FormatWin32Error(open_err);
      return false;
    }

    const auto &ntdll = fstest::core::Ntdll();
    fstest::nt::IoStatusBlock iosb{};

    if (mode_ == DirEnumMode::kTtfe || mode_ == DirEnumMode::kFirstPage) {
      const BOOLEAN single = static_cast<BOOLEAN>(mode_ == DirEnumMode::kTtfe);
      const NTSTATUS st = ntdll.NtQueryDirectoryFile(
          dir.get(), nullptr, nullptr, nullptr, &iosb, buf, buf_len,
          fstest::nt::FileInfoClass::FileBothDirectoryInformation, single,
          nullptr, TRUE);
      if (!fstest::nt::NtSuccess(st) || iosb.information == 0U ||
          iosb.information > buf_len) {
        err_out->ok = false;
        err_out->ntstatus = static_cast<int32_t>(st);
        err_out->error_message =
            "NtQueryDirectoryFile initial page failed (info=" +
            std::to_string(static_cast<uint64_t>(iosb.information)) +
            "): " + fstest::core::FormatNtStatus(st);
        return false;
      }
      *entries_out = 1U;
      return true;
    }

    std::wstring pattern(L"match_*.txt");
    fstest::nt::UnicodeString pattern_us =
        fstest::nt::MakeUnicodeString(pattern.data(), pattern.size());
    fstest::nt::UnicodeString *first_pattern =
        (mode_ == DirEnumMode::kWildcard) ? &pattern_us : nullptr;

    uint32_t count = 0;
    BOOLEAN restart = TRUE;
    for (;;) {
      iosb = {};
      const NTSTATUS st = ntdll.NtQueryDirectoryFile(
          dir.get(), nullptr, nullptr, nullptr, &iosb, buf, buf_len,
          fstest::nt::FileInfoClass::FileBothDirectoryInformation, FALSE,
          restart != FALSE ? first_pattern : nullptr, restart);
      restart = FALSE;
      if (st == STATUS_NO_MORE_FILES) {
        break;
      }
      if (!fstest::nt::NtSuccess(st)) {
        err_out->ok = false;
        err_out->ntstatus = static_cast<int32_t>(st);
        err_out->error_message = "NtQueryDirectoryFile scan failed: " +
                                 fstest::core::FormatNtStatus(st);
        return false;
      }
      if (iosb.information == 0U || iosb.information > buf_len) {
        err_out->ok = false;
        err_out->ntstatus = static_cast<int32_t>(st);
        err_out->error_message =
            "NtQueryDirectoryFile returned invalid byte count (info=" +
            std::to_string(static_cast<uint64_t>(iosb.information)) +
            ", buf_len=" + std::to_string(buf_len) + ")";
        return false;
      }
      count +=
          CountNonDotDirEntries(buf, static_cast<size_t>(iosb.information));
    }

    const uint32_t expected = (mode_ == DirEnumMode::kWildcard)
                                  ? corpus_->ExpectedWildcardMatches()
                                  : corpus_->EntryCount();
    if (count != expected) {
      err_out->ok = false;
      err_out->error_message =
          "Directory scan entry count mismatch: expected " +
          std::to_string(expected) + ", observed " + std::to_string(count);
      return false;
    }
    *entries_out = count;
    return true;
  }

  std::shared_ptr<SharedDirCorpus> corpus_;
  uint32_t entry_count_;
  DirEnumMode mode_;
};

}  // namespace

void RegisterDirEnumWorkloads(const BenchConfig &config,
                              std::vector<std::unique_ptr<Workload>> *out) {
  for (uint32_t entries : config.dir_sizes) {
    auto corpus = std::make_shared<SharedDirCorpus>(entries);
    out->push_back(
        std::make_unique<DirEnumWorkload>(corpus, DirEnumMode::kTtfe));
    out->push_back(
        std::make_unique<DirEnumWorkload>(corpus, DirEnumMode::kFirstPage));
    out->push_back(
        std::make_unique<DirEnumWorkload>(corpus, DirEnumMode::kFullScan));
    out->push_back(
        std::make_unique<DirEnumWorkload>(corpus, DirEnumMode::kWildcard));
  }
}

}  // namespace dokan_bench
