// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Dokan Project Contributors

#include "workload.h"

#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/path.h"
#include "fstest/core/status.h"
#include "fstest/core/temp_dir.h"
#include "fstest/core/win_headers.h"
#include "prng.h"

#include <cstdio>
#include <string>
#include <vector>

namespace dokan_bench {
namespace {

std::wstring FormatIndexedName(const wchar_t *prefix, uint32_t index,
                               const wchar_t *ext) {
  wchar_t buf[64];
  std::swprintf(buf, sizeof(buf) / sizeof(buf[0]), L"%ls_%05u%ls", prefix,
                index, ext);
  return std::wstring(buf);
}

bool CreateSmallFile(const std::wstring &path, const uint8_t *payload,
                     DWORD payload_len, std::string *error_out) {
  fstest::core::UniqueHandle h(
      ::CreateFileW(path.c_str(), GENERIC_WRITE, fstest::core::kShareAll,
                    nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
  if (!h.valid()) {
    *error_out = "CreateFileW failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  if (payload_len > 0U) {
    DWORD written = 0;
    const BOOL ok =
        ::WriteFile(h.get(), payload, payload_len, &written, nullptr);
    if (ok == FALSE || written != payload_len) {
      const DWORD err = (ok == FALSE) ? ::GetLastError() : ERROR_WRITE_FAULT;
      *error_out = "WriteFile failed: " + fstest::core::FormatWin32Error(err);
      return false;
    }
  }
  return true;
}

bool PopulateFileBatch(const std::wstring &dir, uint32_t count, uint64_t seed,
                       std::vector<std::wstring> *paths_out,
                       std::string *error_out) {
  if (::CreateDirectoryW(dir.c_str(), nullptr) == FALSE &&
      ::GetLastError() != ERROR_ALREADY_EXISTS) {
    *error_out = "CreateDirectoryW failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  uint8_t payload[64];
  SplitMix64 rng(seed);
  rng.FillBytes(payload, sizeof(payload));

  paths_out->clear();
  paths_out->reserve(count);
  for (uint32_t i = 0; i < count; ++i) {
    std::wstring p =
        fstest::core::JoinPath(dir, FormatIndexedName(L"f", i, L".dat"));
    if (!CreateSmallFile(p, payload, sizeof(payload), error_out)) {
      return false;
    }
    paths_out->push_back(std::move(p));
  }
  return true;
}

// Shared warm/cold metadata corpus lifecycle and timed repetition loop for
// path-based metadata probes (GetFileAttributesW and Open+Stat+Close).
class MetadataCorpusWorkload : public Workload {
 public:
  MetadataCorpusWorkload(uint32_t corpus_size, bool cold, uint64_t seed_salt,
                         const wchar_t *cold_prefix)
      : corpus_size_(corpus_size),
        cold_(cold),
        seed_salt_(seed_salt),
        cold_prefix_(cold_prefix) {}

  std::string Category() const override { return "metadata"; }
  std::string PrimaryMetric() const override { return "ops_per_sec"; }
  bool HigherIsBetter() const override { return true; }
  bool ReportsBandwidth() const override { return false; }
  nlohmann::json Params() const override {
    return {{"file_count", corpus_size_}, {"cold", cold_}};
  }

  bool Setup(const WorkloadRunContext &ctx, std::string *error_out) override {
    if (corpus_size_ == 0U) {
      *error_out = "meta_corpus_size must be > 0";
      return false;
    }
    if (cold_) {
      return true;
    }
    const std::wstring dir = fstest::core::JoinPath(ctx.scratch_dir, L"warm");
    return PopulateFileBatch(dir, corpus_size_,
                             DeriveSeed(ctx.config.seed, seed_salt_), &paths_,
                             error_out);
  }

  bool PrepareRepetition(const WorkloadRunContext &ctx, uint32_t rep_index,
                         bool is_warmup, std::string *error_out) override {
    if (!cold_) {
      return true;
    }
    const std::wstring tag =
        std::wstring(cold_prefix_) + (is_warmup ? L"w" : L"m");
    batch_dir_ = fstest::core::JoinPath(
        ctx.scratch_dir, FormatIndexedName(tag.c_str(), rep_index, L""));
    if (!PopulateFileBatch(
            batch_dir_, corpus_size_,
            DeriveSeed(ctx.config.seed, seed_salt_ + 1ULL, rep_index), &paths_,
            error_out)) {
      return false;
    }
    if (ctx.config.cold_wait_ms > 0U) {
      ::Sleep(ctx.config.cold_wait_ms);
    }
    return true;
  }

  RepetitionOutcome RunRepetition(const WorkloadRunContext &ctx,
                                  uint32_t rep_index, bool is_warmup) override {
    (void)rep_index;
    (void)is_warmup;
    RepetitionOutcome out{};
    out.latencies_ns.reserve(std::min<size_t>(kMaxLatencySamplesPerRep,
                                              cold_ ? paths_.size() : 8192U));

    const uint64_t target_ns =
        static_cast<uint64_t>(ctx.config.target_rep_ms) * 1000000ULL;
    const uint64_t rep_start = ctx.clock.NowTicks();
    const size_t n = paths_.size();
    uint64_t ops = 0;

    auto keep_running = [&]() {
      if (cold_) {
        return ops < n;
      }
      return ops < n ||
             ctx.clock.TicksToNs(ctx.clock.NowTicks() - rep_start) < target_ns;
    };

    while (keep_running()) {
      const uint64_t op_start = ctx.clock.NowTicks();
      if (!ProbePath(paths_[static_cast<size_t>(ops % n)], &out)) {
        return out;
      }
      const uint64_t op_ns =
          ctx.clock.TicksToNs(ctx.clock.NowTicks() - op_start);
      RecordLatencySample(&out.latencies_ns, op_ns, ops);
      ++ops;
    }

    out.elapsed_ns = ctx.clock.TicksToNs(ctx.clock.NowTicks() - rep_start);
    out.ops = ops;
    return out;
  }

  void CleanupRepetition(const WorkloadRunContext &ctx, uint32_t rep_index,
                         bool is_warmup) override {
    (void)ctx;
    (void)rep_index;
    (void)is_warmup;
    if (cold_ && !batch_dir_.empty()) {
      fstest::core::ForceRemoveAll(batch_dir_);
      batch_dir_.clear();
      paths_.clear();
    }
  }

 protected:
  bool IsCold() const noexcept { return cold_; }
  virtual bool ProbePath(const std::wstring &path,
                         RepetitionOutcome *err_out) = 0;

 private:
  uint32_t corpus_size_;
  bool cold_;
  uint64_t seed_salt_;
  const wchar_t *cold_prefix_;
  std::wstring batch_dir_;
  std::vector<std::wstring> paths_;
};

class GetFileAttributesWorkload final : public MetadataCorpusWorkload {
 public:
  GetFileAttributesWorkload(uint32_t corpus_size, bool cold)
      : MetadataCorpusWorkload(corpus_size, cold, /*seed_salt=*/10ULL, L"c") {}

  std::string Id() const override {
    return IsCold() ? "meta.get_file_attributes.cold"
                    : "meta.get_file_attributes.warm";
  }

 protected:
  bool ProbePath(const std::wstring &path,
                 RepetitionOutcome *err_out) override {
    const DWORD attr = ::GetFileAttributesW(path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) {
      err_out->ok = false;
      err_out->win32_error = ::GetLastError();
      err_out->error_message =
          "GetFileAttributesW failed: " +
          fstest::core::FormatWin32Error(err_out->win32_error);
      return false;
    }
    return true;
  }
};

class OpenStatCloseWorkload final : public MetadataCorpusWorkload {
 public:
  OpenStatCloseWorkload(uint32_t corpus_size, bool cold)
      : MetadataCorpusWorkload(corpus_size, cold, /*seed_salt=*/12ULL, L"os") {}

  std::string Id() const override {
    return IsCold() ? "meta.open_stat_close.cold" : "meta.open_stat_close.warm";
  }

 protected:
  bool ProbePath(const std::wstring &path,
                 RepetitionOutcome *err_out) override {
    fstest::core::UniqueHandle h(::CreateFileW(
        path.c_str(), FILE_READ_ATTRIBUTES, fstest::core::kShareAll, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!h.valid()) {
      err_out->ok = false;
      err_out->win32_error = ::GetLastError();
      err_out->error_message =
          "CreateFileW(FILE_READ_ATTRIBUTES) failed: " +
          fstest::core::FormatWin32Error(err_out->win32_error);
      return false;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (::GetFileInformationByHandle(h.get(), &info) == FALSE) {
      err_out->ok = false;
      err_out->win32_error = ::GetLastError();
      err_out->error_message =
          "GetFileInformationByHandle failed: " +
          fstest::core::FormatWin32Error(err_out->win32_error);
      return false;
    }
    return true;
  }
};

class OpenHandleQueryInfoWorkload final : public Workload {
 public:
  std::string Id() const override { return "meta.open_handle_query_info"; }
  std::string Category() const override { return "metadata"; }
  std::string PrimaryMetric() const override { return "ops_per_sec"; }
  bool HigherIsBetter() const override { return true; }
  bool ReportsBandwidth() const override { return false; }
  nlohmann::json Params() const override {
    return {{"classes",
             {"FileBasicInformation", "FileStandardInformation",
              "FileNetworkOpenInformation"}}};
  }

  bool Setup(const WorkloadRunContext &ctx, std::string *error_out) override {
    const std::wstring path =
        fstest::core::JoinPath(ctx.scratch_dir, L"handle_stat.dat");
    uint8_t payload[64] = {};
    if (!CreateSmallFile(path, payload, sizeof(payload), error_out)) {
      return false;
    }
    handle_.reset(::CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                                fstest::core::kShareAll, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!handle_.valid()) {
      *error_out = "CreateFileW failed: " +
                   fstest::core::FormatWin32Error(::GetLastError());
      return false;
    }
    return true;
  }

  RepetitionOutcome RunRepetition(const WorkloadRunContext &ctx,
                                  uint32_t rep_index, bool is_warmup) override {
    (void)rep_index;
    (void)is_warmup;
    RepetitionOutcome out{};
    out.latencies_ns.reserve(std::min<size_t>(kMaxLatencySamplesPerRep, 8192U));

    const uint64_t target_ns =
        static_cast<uint64_t>(ctx.config.target_rep_ms) * 1000000ULL;
    const uint64_t rep_start = ctx.clock.NowTicks();
    uint64_t ops = 0;

    while (ops < 256U ||
           ctx.clock.TicksToNs(ctx.clock.NowTicks() - rep_start) < target_ns) {
      const uint64_t op_start = ctx.clock.NowTicks();
      NTSTATUS status = STATUS_SUCCESS;
      const uint64_t phase = ops % 3U;
      if (phase == 0U) {
        status =
            fstest::core::QueryFixedFileInfo<fstest::nt::FileBasicInfo>(
                handle_.get(), fstest::nt::FileInfoClass::FileBasicInformation)
                .status;
      } else if (phase == 1U) {
        status = fstest::core::QueryFixedFileInfo<fstest::nt::FileStandardInfo>(
                     handle_.get(),
                     fstest::nt::FileInfoClass::FileStandardInformation)
                     .status;
      } else {
        status =
            fstest::core::QueryFixedFileInfo<fstest::nt::FileNetworkOpenInfo>(
                handle_.get(),
                fstest::nt::FileInfoClass::FileNetworkOpenInformation)
                .status;
      }
      const uint64_t op_ns =
          ctx.clock.TicksToNs(ctx.clock.NowTicks() - op_start);
      if (!fstest::nt::NtSuccess(status)) {
        out.ok = false;
        out.ntstatus = static_cast<int32_t>(status);
        out.error_message = "NtQueryInformationFile failed: " +
                            fstest::core::FormatNtStatus(status);
        return out;
      }
      RecordLatencySample(&out.latencies_ns, op_ns, ops);
      ++ops;
    }

    out.elapsed_ns = ctx.clock.TicksToNs(ctx.clock.NowTicks() - rep_start);
    out.ops = ops;
    return out;
  }

  void Teardown(const WorkloadRunContext &ctx) override {
    (void)ctx;
    handle_.reset();
  }

 private:
  fstest::core::UniqueHandle handle_;
};

class NegativeLookupWorkload final : public Workload {
 public:
  explicit NegativeLookupWorkload(uint32_t corpus_size)
      : corpus_size_(corpus_size) {}

  std::string Id() const override { return "meta.negative_lookup"; }
  std::string Category() const override { return "metadata"; }
  std::string PrimaryMetric() const override { return "ops_per_sec"; }
  bool HigherIsBetter() const override { return true; }
  bool ReportsBandwidth() const override { return false; }
  nlohmann::json Params() const override {
    return {{"path_count", corpus_size_}};
  }

  bool Setup(const WorkloadRunContext &ctx, std::string *error_out) override {
    if (corpus_size_ == 0U) {
      *error_out = "meta_corpus_size must be > 0";
      return false;
    }
    const std::wstring dir = fstest::core::JoinPath(ctx.scratch_dir, L"neg");
    if (::CreateDirectoryW(dir.c_str(), nullptr) == FALSE &&
        ::GetLastError() != ERROR_ALREADY_EXISTS) {
      *error_out = "CreateDirectoryW failed: " +
                   fstest::core::FormatWin32Error(::GetLastError());
      return false;
    }
    paths_.clear();
    paths_.reserve(corpus_size_);
    for (uint32_t i = 0; i < corpus_size_; ++i) {
      paths_.push_back(fstest::core::JoinPath(
          dir, FormatIndexedName(L"missing", i, L".dat")));
    }
    return true;
  }

  RepetitionOutcome RunRepetition(const WorkloadRunContext &ctx,
                                  uint32_t rep_index, bool is_warmup) override {
    (void)rep_index;
    (void)is_warmup;
    RepetitionOutcome out{};
    out.latencies_ns.reserve(std::min<size_t>(kMaxLatencySamplesPerRep, 8192U));

    const uint64_t target_ns =
        static_cast<uint64_t>(ctx.config.target_rep_ms) * 1000000ULL;
    const uint64_t rep_start = ctx.clock.NowTicks();
    const size_t n = paths_.size();
    uint64_t ops = 0;

    while (ops < n ||
           ctx.clock.TicksToNs(ctx.clock.NowTicks() - rep_start) < target_ns) {
      const uint64_t op_start = ctx.clock.NowTicks();
      const DWORD attr =
          ::GetFileAttributesW(paths_[static_cast<size_t>(ops % n)].c_str());
      const DWORD err =
          (attr == INVALID_FILE_ATTRIBUTES) ? ::GetLastError() : ERROR_SUCCESS;
      const uint64_t op_ns =
          ctx.clock.TicksToNs(ctx.clock.NowTicks() - op_start);
      if (attr != INVALID_FILE_ATTRIBUTES || err != ERROR_FILE_NOT_FOUND) {
        out.ok = false;
        out.win32_error = err;
        out.error_message =
            "Expected ERROR_FILE_NOT_FOUND, got attr=" + std::to_string(attr) +
            " err=" + fstest::core::FormatWin32Error(err);
        return out;
      }
      RecordLatencySample(&out.latencies_ns, op_ns, ops);
      ++ops;
    }

    out.elapsed_ns = ctx.clock.TicksToNs(ctx.clock.NowTicks() - rep_start);
    out.ops = ops;
    return out;
  }

 private:
  uint32_t corpus_size_;
  std::vector<std::wstring> paths_;
};

}  // namespace

void RegisterMetadataWorkloads(const BenchConfig &config,
                               std::vector<std::unique_ptr<Workload>> *out) {
  out->push_back(std::make_unique<GetFileAttributesWorkload>(
      config.meta_corpus_size, /*cold=*/false));
  out->push_back(std::make_unique<GetFileAttributesWorkload>(
      config.meta_corpus_size, /*cold=*/true));
  out->push_back(std::make_unique<OpenStatCloseWorkload>(
      config.meta_corpus_size, /*cold=*/false));
  out->push_back(std::make_unique<OpenStatCloseWorkload>(
      config.meta_corpus_size, /*cold=*/true));
  out->push_back(std::make_unique<OpenHandleQueryInfoWorkload>());
  out->push_back(
      std::make_unique<NegativeLookupWorkload>(config.meta_corpus_size));
}

}  // namespace dokan_bench
