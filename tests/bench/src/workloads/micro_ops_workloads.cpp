// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Dokan Project Contributors

#include "workload.h"

#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/path.h"
#include "fstest/core/status.h"
#include "fstest/core/temp_dir.h"
#include "fstest/core/win_headers.h"
#include "prng.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace dokan_bench {
namespace {

std::wstring FormatBatchFile(const std::wstring &dir, const wchar_t *prefix,
                             uint32_t index) {
  wchar_t buf[64];
  std::swprintf(buf, sizeof(buf) / sizeof(buf[0]), L"%ls_%05u.tmp", prefix,
                index);
  return fstest::core::JoinPath(dir, buf);
}

std::wstring FormatRepSubdir(const std::wstring &root, const wchar_t *tag,
                             uint32_t rep_index, bool is_warmup) {
  wchar_t buf[64];
  std::swprintf(buf, sizeof(buf) / sizeof(buf[0]), L"%ls_%ls%u", tag,
                is_warmup ? L"w" : L"m", rep_index);
  return fstest::core::JoinPath(root, buf);
}

bool EnsureDirectory(const std::wstring &dir, std::string *error_out) {
  if (::CreateDirectoryW(dir.c_str(), nullptr) == FALSE &&
      ::GetLastError() != ERROR_ALREADY_EXISTS) {
    *error_out = "CreateDirectoryW failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  return true;
}

class CreateCloseWorkload final : public Workload {
 public:
  CreateCloseWorkload(uint32_t batch_size, uint32_t write_bytes)
      : batch_size_(batch_size), write_bytes_(write_bytes) {}

  std::string Id() const override {
    return write_bytes_ > 0U ? "micro.create_write4k_close"
                             : "micro.create_close";
  }
  std::string Category() const override { return "micro_ops"; }
  std::string PrimaryMetric() const override { return "ops_per_sec"; }
  bool HigherIsBetter() const override { return true; }
  bool ReportsBandwidth() const override { return false; }
  nlohmann::json Params() const override {
    return {{"batch_size", batch_size_}, {"write_bytes", write_bytes_}};
  }

  bool Setup(const WorkloadRunContext &ctx, std::string *error_out) override {
    (void)error_out;
    if (write_bytes_ > 0U) {
      payload_.resize(write_bytes_);
      SplitMix64 rng(DeriveSeed(ctx.config.seed, 40));
      rng.FillBytes(payload_.data(), payload_.size());
    }
    return true;
  }

  bool PrepareRepetition(const WorkloadRunContext &ctx, uint32_t rep_index,
                         bool is_warmup, std::string *error_out) override {
    rep_dir_ = FormatRepSubdir(ctx.scratch_dir, L"cc", rep_index, is_warmup);
    if (!EnsureDirectory(rep_dir_, error_out)) {
      return false;
    }
    dir_prefix_ = rep_dir_;
    if (!dir_prefix_.empty() && dir_prefix_.back() != L'\\') {
      dir_prefix_.push_back(L'\\');
    }
    return true;
  }

  RepetitionOutcome RunRepetition(const WorkloadRunContext &ctx,
                                  uint32_t rep_index, bool is_warmup) override {
    RepetitionOutcome out{};
    out.latencies_ns.reserve(std::min<size_t>(kMaxLatencySamplesPerRep, 4096U));
    SplitMix64 lat_rng(DeriveSeed(ctx.config.seed, 960ULL + write_bytes_,
                                  (is_warmup ? 0ULL : 100000ULL) + rep_index));

    const uint64_t target_ns =
        static_cast<uint64_t>(ctx.config.target_rep_ms) * 1000000ULL;
    const uint64_t max_ops =
        std::max<uint64_t>(batch_size_, write_bytes_ > 0U ? 8192ULL : 16384ULL);
    std::wstring path = dir_prefix_;
    const size_t prefix_len = path.size();
    path.reserve(prefix_len + 32U);
    wchar_t suffix[32];

    const uint64_t rep_start = ctx.clock.NowTicks();
    uint64_t ops = 0;
    while (ops < batch_size_ ||
           (ops < max_ops && ctx.clock.TicksToNs(ctx.clock.NowTicks() -
                                                 rep_start) < target_ns)) {
      const int written_chars =
          std::swprintf(suffix, sizeof(suffix) / sizeof(suffix[0]),
                        L"c_%06llu.tmp", static_cast<unsigned long long>(ops));
      if (written_chars <= 0) {
        out.ok = false;
        out.error_message = "Failed to format micro-op filename";
        return out;
      }
      path.resize(prefix_len);
      path.append(suffix, static_cast<size_t>(written_chars));

      const uint64_t op_start = ctx.clock.NowTicks();
      fstest::core::UniqueHandle h(
          ::CreateFileW(path.c_str(), GENERIC_WRITE, fstest::core::kShareAll,
                        nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
      if (!h.valid()) {
        out.ok = false;
        out.win32_error = ::GetLastError();
        out.error_message = "CreateFileW(CREATE_NEW) failed: " +
                            fstest::core::FormatWin32Error(out.win32_error);
        return out;
      }
      if (!payload_.empty()) {
        DWORD written = 0;
        const BOOL ok =
            ::WriteFile(h.get(), payload_.data(),
                        static_cast<DWORD>(payload_.size()), &written, nullptr);
        if (ok == FALSE || written != payload_.size()) {
          out.ok = false;
          out.win32_error =
              (ok == FALSE) ? ::GetLastError() : ERROR_WRITE_FAULT;
          out.error_message =
              "WriteFile(4k) failed (written=" + std::to_string(written) + "/" +
              std::to_string(payload_.size()) +
              "): " + fstest::core::FormatWin32Error(out.win32_error);
          return out;
        }
      }
      h.reset();
      const uint64_t op_ns =
          ctx.clock.TicksToNs(ctx.clock.NowTicks() - op_start);
      RecordLatencySample(&out.latencies_ns, op_ns, ops, &lat_rng);
      ++ops;
    }

    out.elapsed_ns = ctx.clock.TicksToNs(ctx.clock.NowTicks() - rep_start);
    out.ops = ops;
    out.bytes = ops * static_cast<uint64_t>(write_bytes_);
    return out;
  }

  void CleanupRepetition(const WorkloadRunContext &ctx, uint32_t rep_index,
                         bool is_warmup) override {
    (void)ctx;
    (void)rep_index;
    (void)is_warmup;
    if (!rep_dir_.empty()) {
      fstest::core::ForceRemoveAll(rep_dir_);
      rep_dir_.clear();
      dir_prefix_.clear();
    }
  }

 private:
  uint32_t batch_size_;
  uint32_t write_bytes_;
  std::vector<uint8_t> payload_;
  std::wstring rep_dir_;
  std::wstring dir_prefix_;
};

class RenameWorkload final : public Workload {
 public:
  explicit RenameWorkload(uint32_t batch_size) : batch_size_(batch_size) {}

  std::string Id() const override { return "micro.rename"; }
  std::string Category() const override { return "micro_ops"; }
  std::string PrimaryMetric() const override { return "ops_per_sec"; }
  bool HigherIsBetter() const override { return true; }
  bool ReportsBandwidth() const override { return false; }
  nlohmann::json Params() const override {
    return {{"batch_size", batch_size_}};
  }

  bool Setup(const WorkloadRunContext &ctx, std::string *error_out) override {
    const std::wstring dir = fstest::core::JoinPath(ctx.scratch_dir, L"ren");
    if (!EnsureDirectory(dir, error_out)) {
      return false;
    }
    names_a_.clear();
    names_b_.clear();
    names_a_.reserve(batch_size_);
    names_b_.reserve(batch_size_);
    for (uint32_t i = 0; i < batch_size_; ++i) {
      std::wstring a = FormatBatchFile(dir, L"a", i);
      std::wstring b = FormatBatchFile(dir, L"b", i);
      fstest::core::UniqueHandle h(
          ::CreateFileW(a.c_str(), GENERIC_WRITE, fstest::core::kShareAll,
                        nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
      if (!h.valid()) {
        *error_out = "CreateFileW(rename setup) failed: " +
                     fstest::core::FormatWin32Error(::GetLastError());
        return false;
      }
      names_a_.push_back(std::move(a));
      names_b_.push_back(std::move(b));
    }
    phase_a_to_b_ = true;
    return true;
  }

  RepetitionOutcome RunRepetition(const WorkloadRunContext &ctx,
                                  uint32_t rep_index, bool is_warmup) override {
    RepetitionOutcome out{};
    out.latencies_ns.reserve(std::min<size_t>(kMaxLatencySamplesPerRep, 4096U));
    SplitMix64 lat_rng(DeriveSeed(ctx.config.seed, 970ULL,
                                  (is_warmup ? 0ULL : 100000ULL) + rep_index));

    const uint64_t target_ns =
        static_cast<uint64_t>(ctx.config.target_rep_ms) * 1000000ULL;
    const uint64_t rep_start = ctx.clock.NowTicks();
    uint64_t ops = 0;

    // Run complete batch_size_ passes so phase_a_to_b_ stays valid across reps.
    while (ops < batch_size_ ||
           ctx.clock.TicksToNs(ctx.clock.NowTicks() - rep_start) < target_ns) {
      const auto &src_list = phase_a_to_b_ ? names_a_ : names_b_;
      const auto &dst_list = phase_a_to_b_ ? names_b_ : names_a_;
      for (size_t i = 0; i < src_list.size(); ++i) {
        const uint64_t op_start = ctx.clock.NowTicks();
        if (::MoveFileExW(src_list[i].c_str(), dst_list[i].c_str(), 0) ==
            FALSE) {
          out.ok = false;
          out.win32_error = ::GetLastError();
          out.error_message = "MoveFileExW failed: " +
                              fstest::core::FormatWin32Error(out.win32_error);
          return out;
        }
        const uint64_t op_ns =
            ctx.clock.TicksToNs(ctx.clock.NowTicks() - op_start);
        RecordLatencySample(&out.latencies_ns, op_ns, ops, &lat_rng);
        ++ops;
      }
      phase_a_to_b_ = !phase_a_to_b_;
    }

    out.elapsed_ns = ctx.clock.TicksToNs(ctx.clock.NowTicks() - rep_start);
    out.ops = ops;
    return out;
  }

 private:
  uint32_t batch_size_;
  bool phase_a_to_b_ = true;
  std::vector<std::wstring> names_a_;
  std::vector<std::wstring> names_b_;
};

class DeleteWorkload final : public Workload {
 public:
  explicit DeleteWorkload(uint32_t batch_size)
      : batch_size_(batch_size), target_count_(batch_size) {}

  std::string Id() const override { return "micro.delete"; }
  std::string Category() const override { return "micro_ops"; }
  std::string PrimaryMetric() const override { return "ops_per_sec"; }
  bool HigherIsBetter() const override { return true; }
  bool ReportsBandwidth() const override { return false; }
  nlohmann::json Params() const override {
    return {{"batch_size", batch_size_}};
  }

  bool Setup(const WorkloadRunContext &ctx, std::string *error_out) override {
    (void)ctx;
    (void)error_out;
    target_count_ = batch_size_;
    return true;
  }

  bool PrepareRepetition(const WorkloadRunContext &ctx, uint32_t rep_index,
                         bool is_warmup, std::string *error_out) override {
    rep_dir_ = FormatRepSubdir(ctx.scratch_dir, L"del", rep_index, is_warmup);
    if (!EnsureDirectory(rep_dir_, error_out)) {
      return false;
    }
    paths_.clear();
    paths_.reserve(target_count_);
    for (uint32_t i = 0; i < target_count_; ++i) {
      std::wstring p = FormatBatchFile(rep_dir_, L"d", i);
      fstest::core::UniqueHandle h(
          ::CreateFileW(p.c_str(), GENERIC_WRITE, fstest::core::kShareAll,
                        nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
      if (!h.valid()) {
        *error_out = "CreateFileW(delete setup) failed: " +
                     fstest::core::FormatWin32Error(::GetLastError());
        return false;
      }
      paths_.push_back(std::move(p));
    }
    return true;
  }

  RepetitionOutcome RunRepetition(const WorkloadRunContext &ctx,
                                  uint32_t rep_index, bool is_warmup) override {
    RepetitionOutcome out{};
    out.latencies_ns.reserve(
        std::min<size_t>(kMaxLatencySamplesPerRep, paths_.size()));
    SplitMix64 lat_rng(DeriveSeed(ctx.config.seed, 980ULL,
                                  (is_warmup ? 0ULL : 100000ULL) + rep_index));

    const uint64_t rep_start = ctx.clock.NowTicks();
    for (size_t i = 0; i < paths_.size(); ++i) {
      const uint64_t op_start = ctx.clock.NowTicks();
      if (::DeleteFileW(paths_[i].c_str()) == FALSE) {
        out.ok = false;
        out.win32_error = ::GetLastError();
        out.error_message = "DeleteFileW failed: " +
                            fstest::core::FormatWin32Error(out.win32_error);
        return out;
      }
      const uint64_t op_ns =
          ctx.clock.TicksToNs(ctx.clock.NowTicks() - op_start);
      RecordLatencySample(&out.latencies_ns, op_ns, i, &lat_rng);
    }

    out.elapsed_ns = ctx.clock.TicksToNs(ctx.clock.NowTicks() - rep_start);
    out.ops = paths_.size();
    if (is_warmup && out.elapsed_ns > 0U) {
      const double target_ns =
          static_cast<double>(ctx.config.target_rep_ms) * 1000000.0;
      const double max_count =
          static_cast<double>(std::max<uint32_t>(batch_size_, 8192U));
      const double scaled = std::ceil(static_cast<double>(paths_.size()) *
                                      (target_ns / out.elapsed_ns) * 1.10);
      const double clamped =
          std::clamp(scaled, static_cast<double>(batch_size_), max_count);
      target_count_ = static_cast<uint32_t>(clamped);
    }
    return out;
  }

  void CleanupRepetition(const WorkloadRunContext &ctx, uint32_t rep_index,
                         bool is_warmup) override {
    (void)ctx;
    (void)rep_index;
    (void)is_warmup;
    if (!rep_dir_.empty()) {
      fstest::core::ForceRemoveAll(rep_dir_);
      rep_dir_.clear();
      paths_.clear();
    }
  }

 private:
  uint32_t batch_size_;
  uint32_t target_count_;
  std::wstring rep_dir_;
  std::vector<std::wstring> paths_;
};

class CreateRenameDeleteWorkload final : public Workload {
 public:
  explicit CreateRenameDeleteWorkload(uint32_t batch_size)
      : batch_size_(batch_size) {}

  std::string Id() const override { return "micro.create_rename_delete"; }
  std::string Category() const override { return "micro_ops"; }
  std::string PrimaryMetric() const override { return "ops_per_sec"; }
  bool HigherIsBetter() const override { return true; }
  bool ReportsBandwidth() const override { return false; }
  nlohmann::json Params() const override {
    return {{"batch_size", batch_size_}};
  }

  bool PrepareRepetition(const WorkloadRunContext &ctx, uint32_t rep_index,
                         bool is_warmup, std::string *error_out) override {
    rep_dir_ = FormatRepSubdir(ctx.scratch_dir, L"crd", rep_index, is_warmup);
    if (!EnsureDirectory(rep_dir_, error_out)) {
      return false;
    }
    src_paths_.clear();
    dst_paths_.clear();
    src_paths_.reserve(batch_size_);
    dst_paths_.reserve(batch_size_);
    for (uint32_t i = 0; i < batch_size_; ++i) {
      src_paths_.push_back(FormatBatchFile(rep_dir_, L"s", i));
      dst_paths_.push_back(FormatBatchFile(rep_dir_, L"t", i));
    }
    return true;
  }

  RepetitionOutcome RunRepetition(const WorkloadRunContext &ctx,
                                  uint32_t rep_index, bool is_warmup) override {
    RepetitionOutcome out{};
    out.latencies_ns.reserve(std::min<size_t>(kMaxLatencySamplesPerRep, 4096U));
    SplitMix64 lat_rng(DeriveSeed(ctx.config.seed, 990ULL,
                                  (is_warmup ? 0ULL : 100000ULL) + rep_index));

    const uint64_t target_ns =
        static_cast<uint64_t>(ctx.config.target_rep_ms) * 1000000ULL;
    const size_t n = src_paths_.size();
    const uint64_t rep_start = ctx.clock.NowTicks();
    uint64_t ops = 0;
    while (ops < n ||
           ctx.clock.TicksToNs(ctx.clock.NowTicks() - rep_start) < target_ns) {
      const size_t i = static_cast<size_t>(ops % n);
      const uint64_t op_start = ctx.clock.NowTicks();
      fstest::core::UniqueHandle h(::CreateFileW(
          src_paths_[i].c_str(), GENERIC_WRITE, fstest::core::kShareAll,
          nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
      if (!h.valid()) {
        out.ok = false;
        out.win32_error = ::GetLastError();
        out.error_message = "CreateFileW(lifecycle) failed: " +
                            fstest::core::FormatWin32Error(out.win32_error);
        return out;
      }
      h.reset();
      if (::MoveFileExW(src_paths_[i].c_str(), dst_paths_[i].c_str(), 0) ==
          FALSE) {
        out.ok = false;
        out.win32_error = ::GetLastError();
        out.error_message = "MoveFileExW(lifecycle) failed: " +
                            fstest::core::FormatWin32Error(out.win32_error);
        return out;
      }
      if (::DeleteFileW(dst_paths_[i].c_str()) == FALSE) {
        out.ok = false;
        out.win32_error = ::GetLastError();
        out.error_message = "DeleteFileW(lifecycle) failed: " +
                            fstest::core::FormatWin32Error(out.win32_error);
        return out;
      }
      const uint64_t op_ns =
          ctx.clock.TicksToNs(ctx.clock.NowTicks() - op_start);
      RecordLatencySample(&out.latencies_ns, op_ns, ops, &lat_rng);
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
    if (!rep_dir_.empty()) {
      fstest::core::ForceRemoveAll(rep_dir_);
      rep_dir_.clear();
      src_paths_.clear();
      dst_paths_.clear();
    }
  }

 private:
  uint32_t batch_size_;
  std::wstring rep_dir_;
  std::vector<std::wstring> src_paths_;
  std::vector<std::wstring> dst_paths_;
};

}  // namespace

void RegisterMicroOpsWorkloads(const BenchConfig &config,
                               std::vector<std::unique_ptr<Workload>> *out) {
  out->push_back(std::make_unique<CreateCloseWorkload>(config.micro_batch_size,
                                                       /*write_bytes=*/0U));
  out->push_back(std::make_unique<CreateCloseWorkload>(config.micro_batch_size,
                                                       /*write_bytes=*/4096U));
  out->push_back(std::make_unique<RenameWorkload>(config.micro_batch_size));
  out->push_back(std::make_unique<DeleteWorkload>(config.micro_batch_size));
  out->push_back(
      std::make_unique<CreateRenameDeleteWorkload>(config.micro_batch_size));
}

}  // namespace dokan_bench
