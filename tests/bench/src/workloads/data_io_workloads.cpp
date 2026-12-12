// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Dokan Project Contributors

#include "workload.h"
#include "workload_io.h"

#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/path.h"
#include "fstest/core/status.h"
#include "fstest/core/win_headers.h"
#include "prng.h"

#include <algorithm>
#include <memory>
#include <string>

namespace dokan_bench {
namespace {

std::string FormatBlockTag(uint32_t bytes) {
  if (bytes >= (1024U * 1024U) && (bytes % (1024U * 1024U)) == 0U) {
    return std::to_string(bytes / (1024U * 1024U)) + "m";
  }
  if (bytes >= 1024U && (bytes % 1024U) == 0U) {
    return std::to_string(bytes / 1024U) + "k";
  }
  return std::to_string(bytes) + "b";
}

class DataIoWorkload final : public Workload {
 public:
  DataIoWorkload(bool is_write, bool is_random, bool buffered,
                 uint32_t block_size, uint64_t file_bytes,
                 std::shared_ptr<SharedIncompressibleFile> shared_read)
      : is_write_(is_write),
        is_random_(is_random),
        buffered_(buffered),
        block_size_(block_size),
        file_bytes_(file_bytes),
        shared_read_(std::move(shared_read)) {}

  std::string Id() const override {
    std::string id = "io.";
    id += is_random_ ? "rand_" : "seq_";
    id += is_write_ ? "write." : "read.";
    id += buffered_ ? "buffered." : "unbuffered.";
    id += FormatBlockTag(block_size_);
    return id;
  }

  std::string Category() const override { return "data_io"; }
  std::string PrimaryMetric() const override { return "mb_per_sec"; }
  bool HigherIsBetter() const override { return true; }
  bool ReportsBandwidth() const override { return true; }

  nlohmann::json Params() const override {
    nlohmann::json p = {
        {"pattern", is_random_ ? "random" : "sequential"},
        {"direction", is_write_ ? "write" : "read"},
        {"buffered", buffered_},
        {"block_size_bytes", block_size_},
        {"file_size_bytes", file_bytes_},
        {"threads", 1},
    };
    if (!is_write_) {
      p["cache_prewarmed"] = buffered_;
    }
    return p;
  }

  bool Setup(const WorkloadRunContext &ctx, std::string *error_out) override {
    if (block_size_ == 0U || file_bytes_ < block_size_) {
      *error_out =
          "Invalid DataIo geometry: block_size=" + std::to_string(block_size_) +
          " file_bytes=" + std::to_string(file_bytes_);
      return false;
    }
    const size_t align = std::max<size_t>(4096U, ctx.volume.bytes_per_sector);
    io_buf_ = AllocateAlignedBuffer(block_size_, align);
    if (!io_buf_) {
      *error_out = "Failed to allocate aligned I/O buffer";
      return false;
    }

    if (is_write_) {
      SplitMix64 rng(DeriveSeed(ctx.config.seed, 30, block_size_));
      rng.FillBytes(io_buf_.get(), block_size_);
      file_path_ = fstest::core::JoinPath(ctx.scratch_dir, L"write_target.bin");
      if (!PopulateIncompressibleFile(file_path_, file_bytes_,
                                      DeriveSeed(ctx.config.seed, 31),
                                      error_out)) {
        return false;
      }
    } else {
      if (!shared_read_->EnsureCreated(ctx.shared_scratch_dir, error_out)) {
        return false;
      }
      file_path_ = shared_read_->FilePath();
      if (buffered_ && !WarmFileIntoCache(file_path_, file_bytes_, error_out)) {
        return false;
      }
    }

    DWORD flags = FILE_ATTRIBUTE_NORMAL;
    if (!buffered_) {
      flags |= FILE_FLAG_NO_BUFFERING;
    }
    flags |= is_random_ ? FILE_FLAG_RANDOM_ACCESS : FILE_FLAG_SEQUENTIAL_SCAN;
    const DWORD access =
        is_write_ ? (GENERIC_READ | GENERIC_WRITE) : GENERIC_READ;
    handle_.reset(::CreateFileW(file_path_.c_str(), access,
                                fstest::core::kShareAll, nullptr, OPEN_EXISTING,
                                flags, nullptr));
    if (!handle_.valid()) {
      *error_out = "CreateFileW(data_io) failed: " +
                   fstest::core::FormatWin32Error(::GetLastError());
      return false;
    }
    return true;
  }

  RepetitionOutcome RunRepetition(const WorkloadRunContext &ctx,
                                  uint32_t rep_index, bool is_warmup) override {
    RepetitionOutcome out{};
    out.latencies_ns.reserve(std::min<size_t>(kMaxLatencySamplesPerRep, 4096U));

    const uint64_t num_blocks = file_bytes_ / block_size_;
    const uint64_t min_ops = std::clamp<uint64_t>(num_blocks, 4U, 32U);
    const uint64_t target_ns =
        static_cast<uint64_t>(ctx.config.target_rep_ms) * 1000000ULL;
    SplitMix64 rng(DeriveSeed(ctx.config.seed,
                              (is_warmup ? 100ULL : 200ULL) + block_size_,
                              rep_index));
    SplitMix64 lat_rng(DeriveSeed(ctx.config.seed, 950ULL + block_size_,
                                  (is_warmup ? 0ULL : 100000ULL) + rep_index));

    const uint64_t rep_start = ctx.clock.NowTicks();
    uint64_t ops = 0;
    uint64_t total_bytes = 0;

    while (ops < min_ops ||
           ctx.clock.TicksToNs(ctx.clock.NowTicks() - rep_start) < target_ns) {
      const uint64_t block_idx =
          is_random_ ? rng.NextBounded(num_blocks) : (ops % num_blocks);
      const uint64_t offset = block_idx * block_size_;

      OVERLAPPED ov{};
      ov.Offset = static_cast<DWORD>(offset & 0xFFFFFFFFULL);
      ov.OffsetHigh = static_cast<DWORD>(offset >> 32U);

      DWORD xfer = 0;
      const uint64_t op_start = ctx.clock.NowTicks();
      BOOL ok = FALSE;
      if (is_write_) {
        ok = ::WriteFile(handle_.get(), io_buf_.get(), block_size_, &xfer, &ov);
      } else {
        ok = ::ReadFile(handle_.get(), io_buf_.get(), block_size_, &xfer, &ov);
      }
      const uint64_t op_ns =
          ctx.clock.TicksToNs(ctx.clock.NowTicks() - op_start);
      if (ok == FALSE) {
        out.ok = false;
        out.win32_error = ::GetLastError();
        out.error_message = std::string(is_write_ ? "WriteFile" : "ReadFile") +
                            " failed (xfer=" + std::to_string(xfer) + "/" +
                            std::to_string(block_size_) + "): " +
                            fstest::core::FormatWin32Error(out.win32_error);
        return out;
      }
      if (xfer != block_size_) {
        out.ok = false;
        out.win32_error = is_write_ ? ERROR_WRITE_FAULT : ERROR_HANDLE_EOF;
        out.error_message = std::string(is_write_ ? "WriteFile" : "ReadFile") +
                            " short transfer (xfer=" + std::to_string(xfer) +
                            "/" + std::to_string(block_size_) + ")";
        return out;
      }
      RecordLatencySample(&out.latencies_ns, op_ns, ops, &lat_rng);
      ++ops;
      total_bytes += xfer;
    }

    out.elapsed_ns = ctx.clock.TicksToNs(ctx.clock.NowTicks() - rep_start);
    out.ops = ops;
    out.bytes = total_bytes;
    return out;
  }

  void CleanupRepetition(const WorkloadRunContext &ctx, uint32_t rep_index,
                         bool is_warmup) override {
    (void)ctx;
    (void)rep_index;
    (void)is_warmup;
    if (is_write_ && buffered_ && handle_.valid()) {
      ::FlushFileBuffers(handle_.get());
    }
  }

  void Teardown(const WorkloadRunContext &ctx) override {
    (void)ctx;
    handle_.reset();
    io_buf_.reset();
    shared_read_.reset();
  }

 private:
  bool is_write_;
  bool is_random_;
  bool buffered_;
  uint32_t block_size_;
  uint64_t file_bytes_;
  std::shared_ptr<SharedIncompressibleFile> shared_read_;
  std::wstring file_path_;
  AlignedBuffer io_buf_;
  fstest::core::UniqueHandle handle_;
};

}  // namespace

void RegisterDataIoWorkloads(const BenchConfig &config,
                             std::vector<std::unique_ptr<Workload>> *out) {
  const uint64_t file_bytes = AlignIoFileSizeBytes(config.io_file_mb);
  // Keep buffered and unbuffered read files separate so cache flags from one
  // phase never disturb the other.
  auto shared_buffered_read = std::make_shared<SharedIncompressibleFile>(
      file_bytes, DeriveSeed(config.seed, 20), L"iorb", L"read_buffered.bin");
  auto shared_unbuffered_read = std::make_shared<SharedIncompressibleFile>(
      file_bytes, DeriveSeed(config.seed, 21), L"ioru", L"read_unbuffered.bin");

  for (bool is_write : {false, true}) {
    for (bool is_random : {false, true}) {
      for (bool buffered : {true, false}) {
        std::shared_ptr<SharedIncompressibleFile> backing;
        if (!is_write) {
          backing = buffered ? shared_buffered_read : shared_unbuffered_read;
        }
        for (uint32_t block_size : config.io_block_sizes) {
          out->push_back(std::make_unique<DataIoWorkload>(
              is_write, is_random, buffered, block_size, file_bytes, backing));
        }
      }
    }
  }
}

}  // namespace dokan_bench
