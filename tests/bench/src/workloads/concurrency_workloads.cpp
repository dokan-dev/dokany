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
#include "prng.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace dokan_bench {
namespace {

struct ThreadWorkerResult {
  bool ok = true;
  uint64_t ops = 0;
  uint64_t bytes = 0;
  uint32_t win32_error = 0;
  int32_t ntstatus = 0;
  std::string error_message;
  std::vector<uint64_t> latencies_ns;
};

void MergeWorkerResults(std::vector<ThreadWorkerResult> &workers,
                        uint64_t elapsed_ns, RepetitionOutcome *out) {
  out->elapsed_ns = elapsed_ns;
  if (workers.empty()) {
    return;
  }
  const size_t per_thread_cap =
      std::max<size_t>(1U, kMaxLatencySamplesPerRep / workers.size());
  for (ThreadWorkerResult &w : workers) {
    if (!w.ok) {
      out->ok = false;
      out->win32_error = w.win32_error;
      out->ntstatus = w.ntstatus;
      out->error_message = std::move(w.error_message);
      return;
    }
    out->ops += w.ops;
    out->bytes += w.bytes;
    AppendStridedLatencySamples(w.latencies_ns, per_thread_cap,
                                kMaxLatencySamplesPerRep, &out->latencies_ns);
  }
}

// Lightweight barrier backed by std::mutex + std::condition_variable
// (KERNEL32.dll SRWLock/ConditionVariable only, avoiding MSVC <barrier>'s
// import of api-ms-win-core-synch-l1-2-0.dll so Server 2016 base-OS import
// allowlist checks pass cleanly).
class ThreadBarrier {
 public:
  explicit ThreadBarrier(uint32_t expected) noexcept : expected_(expected) {}

  template <typename OnCompleteFn>
  void ArriveAndWait(OnCompleteFn &&on_complete) {
    std::unique_lock<std::mutex> lock(mutex_);
    const uint64_t gen = generation_;
    if (++arrived_ == expected_) {
      on_complete();
      arrived_ = 0;
      ++generation_;
      lock.unlock();
      cv_.notify_all();
      return;
    }
    cv_.wait(lock, [&]() { return generation_ != gen; });
  }

 private:
  uint32_t expected_;
  uint32_t arrived_ = 0;
  uint64_t generation_ = 0;
  std::mutex mutex_;
  std::condition_variable cv_;
};

// Runs `worker_fn(tid, start_ticks, target_ns, &abort_flag, &worker_result)`
// across `threads` threads synchronized by ThreadBarrier.
template <typename WorkerFn>
RepetitionOutcome RunConcurrentWindow(const WorkloadRunContext &ctx,
                                      uint32_t threads, WorkerFn &&worker_fn) {
  RepetitionOutcome out{};
  if (threads == 0U) {
    out.ok = false;
    out.error_message = "Concurrent workload requires threads > 0";
    return out;
  }

  std::vector<ThreadWorkerResult> results(threads);
  std::atomic<bool> abort_flag{false};

  uint64_t start_ticks = 0;
  uint64_t end_ticks = 0;
  ThreadBarrier start_barrier(threads);
  ThreadBarrier end_barrier(threads);

  const uint64_t target_ns =
      static_cast<uint64_t>(ctx.config.target_rep_ms) * 1000000ULL;

  std::vector<std::thread> pool;
  pool.reserve(threads);
  for (uint32_t tid = 0; tid < threads; ++tid) {
    pool.emplace_back([&, tid]() {
      results[tid].latencies_ns.reserve(
          std::min<size_t>(kMaxLatencySamplesPerRep / threads + 64U, 4096U));
      start_barrier.ArriveAndWait(
          [&]() noexcept { start_ticks = ctx.clock.NowTicks(); });
      worker_fn(tid, start_ticks, target_ns, &abort_flag, &results[tid]);
      end_barrier.ArriveAndWait(
          [&]() noexcept { end_ticks = ctx.clock.NowTicks(); });
    });
  }
  for (std::thread &t : pool) {
    t.join();
  }

  const uint64_t elapsed_ns = end_ticks >= start_ticks
                                  ? ctx.clock.TicksToNs(end_ticks - start_ticks)
                                  : 1ULL;
  MergeWorkerResults(results, elapsed_ns, &out);
  return out;
}

class SharedMtMetaCorpus {
 public:
  explicit SharedMtMetaCorpus(uint32_t file_count) : file_count_(file_count) {}

  bool EnsureCreated(std::wstring_view shared_scratch_dir,
                     std::string *error_out) {
    if (ready_) {
      return true;
    }
    if (file_count_ == 0U) {
      *error_out = "SharedMtMetaCorpus requires file_count > 0";
      return false;
    }
    auto td = fstest::core::ScopedTempDir::Create(shared_scratch_dir, L"mtm");
    if (!td.ok()) {
      *error_out = "ScopedTempDir::Create failed: " +
                   fstest::core::FormatWin32Error(td.error);
      return false;
    }
    paths_.reserve(file_count_);
    wchar_t name[64];
    for (uint32_t i = 0; i < file_count_; ++i) {
      std::swprintf(name, sizeof(name) / sizeof(name[0]), L"m_%05u.dat", i);
      std::wstring p = fstest::core::JoinPath(td.value->Path(), name);
      fstest::core::UniqueHandle h(
          ::CreateFileW(p.c_str(), GENERIC_WRITE, fstest::core::kShareAll,
                        nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
      if (!h.valid()) {
        *error_out = "CreateFileW(mt meta setup) failed: " +
                     fstest::core::FormatWin32Error(::GetLastError());
        td.value->Cleanup();
        return false;
      }
      paths_.push_back(std::move(p));
    }
    temp_dir_ = std::move(*td.value);
    ready_ = true;
    return true;
  }

  const std::vector<std::wstring> &Paths() const noexcept { return paths_; }

 private:
  uint32_t file_count_;
  bool ready_ = false;
  fstest::core::ScopedTempDir temp_dir_;
  std::vector<std::wstring> paths_;
};

class SharedMtDir1k {
 public:
  explicit SharedMtDir1k(uint32_t entries) : entries_(entries) {}

  bool EnsureCreated(std::wstring_view shared_scratch_dir,
                     std::string *error_out) {
    if (ready_) {
      return true;
    }
    auto td = fstest::core::ScopedTempDir::Create(shared_scratch_dir, L"mtd");
    if (!td.ok()) {
      *error_out = "ScopedTempDir::Create failed: " +
                   fstest::core::FormatWin32Error(td.error);
      return false;
    }
    wchar_t name[64];
    for (uint32_t i = 0; i < entries_; ++i) {
      std::swprintf(name, sizeof(name) / sizeof(name[0]), L"e_%05u.bin", i);
      const std::wstring p = fstest::core::JoinPath(td.value->Path(), name);
      fstest::core::UniqueHandle h(
          ::CreateFileW(p.c_str(), GENERIC_WRITE, fstest::core::kShareAll,
                        nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
      if (!h.valid()) {
        *error_out = "CreateFileW(mt dir setup) failed: " +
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
  uint32_t Entries() const noexcept { return entries_; }

 private:
  uint32_t entries_;
  bool ready_ = false;
  fstest::core::ScopedTempDir temp_dir_;
};

class MtMetaStatWorkload final : public Workload {
 public:
  MtMetaStatWorkload(uint32_t threads,
                     std::shared_ptr<SharedMtMetaCorpus> corpus)
      : threads_(threads), corpus_(std::move(corpus)) {}

  std::string Id() const override {
    return "mt.meta_stat_shared.t" + std::to_string(threads_);
  }
  std::string Category() const override { return "concurrency"; }
  std::string PrimaryMetric() const override { return "ops_per_sec"; }
  bool HigherIsBetter() const override { return true; }
  bool ReportsBandwidth() const override { return false; }
  nlohmann::json Params() const override {
    return {{"threads", threads_}, {"workload", "meta_stat_shared"}};
  }

  bool Setup(const WorkloadRunContext &ctx, std::string *error_out) override {
    if (threads_ == 0U) {
      *error_out = "threads must be > 0";
      return false;
    }
    return corpus_->EnsureCreated(ctx.shared_scratch_dir, error_out);
  }

  RepetitionOutcome RunRepetition(const WorkloadRunContext &ctx,
                                  uint32_t rep_index, bool is_warmup) override {
    (void)rep_index;
    (void)is_warmup;
    const auto &paths = corpus_->Paths();
    const size_t n = paths.size();
    return RunConcurrentWindow(
        ctx, threads_,
        [&](uint32_t tid, uint64_t start_ticks, uint64_t target_ns,
            std::atomic<bool> *abort_flag, ThreadWorkerResult *res) {
          size_t idx = (tid * 31U) % n;
          while (!abort_flag->load(std::memory_order_relaxed)) {
            const uint64_t op_start = ctx.clock.NowTicks();
            const DWORD attr = ::GetFileAttributesW(paths[idx].c_str());
            const uint64_t op_ns =
                ctx.clock.TicksToNs(ctx.clock.NowTicks() - op_start);
            if (attr == INVALID_FILE_ATTRIBUTES) {
              res->ok = false;
              res->win32_error = ::GetLastError();
              res->error_message =
                  "GetFileAttributesW(mt) failed: " +
                  fstest::core::FormatWin32Error(res->win32_error);
              abort_flag->store(true, std::memory_order_relaxed);
              return;
            }
            RecordLatencySample(&res->latencies_ns, op_ns, res->ops);
            ++res->ops;
            idx = (idx + 1U) % n;
            if (res->ops >= 64U &&
                ctx.clock.TicksToNs(ctx.clock.NowTicks() - start_ticks) >=
                    target_ns) {
              break;
            }
          }
        });
  }

  void Teardown(const WorkloadRunContext &ctx) override {
    (void)ctx;
    corpus_.reset();
  }

 private:
  uint32_t threads_;
  std::shared_ptr<SharedMtMetaCorpus> corpus_;
};

class MtUnbufferedReadWorkload final : public Workload {
 public:
  MtUnbufferedReadWorkload(uint32_t threads, uint32_t block_size, bool random,
                           std::shared_ptr<SharedIncompressibleFile> file)
      : threads_(threads),
        block_size_(block_size),
        random_(random),
        file_bytes_(file->FileBytes()),
        file_(std::move(file)) {}

  std::string Id() const override {
    if (random_) {
      return "mt.io_rand_read_unbuffered_64k.t" + std::to_string(threads_);
    }
    return "mt.io_seq_read_unbuffered_1m.t" + std::to_string(threads_);
  }
  std::string Category() const override { return "concurrency"; }
  std::string PrimaryMetric() const override { return "mb_per_sec"; }
  bool HigherIsBetter() const override { return true; }
  bool ReportsBandwidth() const override { return true; }
  nlohmann::json Params() const override {
    return {
        {"threads", threads_},
        {"block_size_bytes", block_size_},
        {"file_size_bytes", file_bytes_},
        {"pattern", random_ ? "random" : "sequential"},
        {"buffered", false},
    };
  }

  bool Setup(const WorkloadRunContext &ctx, std::string *error_out) override {
    if (threads_ == 0U || block_size_ == 0U ||
        file_->FileBytes() < block_size_) {
      *error_out = "Invalid MtUnbufferedRead geometry";
      return false;
    }
    if (!file_->EnsureCreated(ctx.shared_scratch_dir, error_out)) {
      return false;
    }
    handles_.clear();
    handles_.reserve(threads_);
    buffers_.clear();
    buffers_.reserve(threads_);
    const size_t align = std::max<size_t>(4096U, ctx.volume.bytes_per_sector);
    const DWORD flags =
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING |
        (random_ ? FILE_FLAG_RANDOM_ACCESS : FILE_FLAG_SEQUENTIAL_SCAN);
    for (uint32_t t = 0; t < threads_; ++t) {
      fstest::core::UniqueHandle h(::CreateFileW(
          file_->FilePath().c_str(), GENERIC_READ, fstest::core::kShareAll,
          nullptr, OPEN_EXISTING, flags, nullptr));
      if (!h.valid()) {
        *error_out = "CreateFileW(mt read) failed: " +
                     fstest::core::FormatWin32Error(::GetLastError());
        return false;
      }
      AlignedBuffer b = AllocateAlignedBuffer(block_size_, align);
      if (!b) {
        *error_out = "Aligned allocation failed";
        return false;
      }
      handles_.push_back(std::move(h));
      buffers_.push_back(std::move(b));
    }
    return true;
  }

  RepetitionOutcome RunRepetition(const WorkloadRunContext &ctx,
                                  uint32_t rep_index, bool is_warmup) override {
    const uint64_t num_blocks = file_->FileBytes() / block_size_;
    const uint64_t seed_base =
        DeriveSeed(ctx.config.seed, is_warmup ? 500ULL : 600ULL, rep_index);
    return RunConcurrentWindow(
        ctx, threads_,
        [&](uint32_t tid, uint64_t start_ticks, uint64_t target_ns,
            std::atomic<bool> *abort_flag, ThreadWorkerResult *res) {
          SplitMix64 rng(DeriveSeed(seed_base, tid, block_size_));
          HANDLE h = handles_[tid].get();
          uint8_t *buf = buffers_[tid].get();
          while (!abort_flag->load(std::memory_order_relaxed)) {
            const uint64_t bidx = random_
                                      ? rng.NextBounded(num_blocks)
                                      : ((res->ops + tid * 7U) % num_blocks);
            const uint64_t offset = bidx * block_size_;
            OVERLAPPED ov{};
            ov.Offset = static_cast<DWORD>(offset & 0xFFFFFFFFULL);
            ov.OffsetHigh = static_cast<DWORD>(offset >> 32U);
            DWORD xfer = 0;
            const uint64_t op_start = ctx.clock.NowTicks();
            const BOOL ok = ::ReadFile(h, buf, block_size_, &xfer, &ov);
            const uint64_t op_ns =
                ctx.clock.TicksToNs(ctx.clock.NowTicks() - op_start);
            if (ok == FALSE || xfer != block_size_) {
              res->ok = false;
              res->win32_error =
                  (ok == FALSE) ? ::GetLastError() : ERROR_HANDLE_EOF;
              res->error_message =
                  "ReadFile(mt) failed (xfer=" + std::to_string(xfer) + "/" +
                  std::to_string(block_size_) +
                  "): " + fstest::core::FormatWin32Error(res->win32_error);
              abort_flag->store(true, std::memory_order_relaxed);
              return;
            }
            RecordLatencySample(&res->latencies_ns, op_ns, res->ops);
            ++res->ops;
            res->bytes += xfer;
            if (res->ops >= 4U &&
                ctx.clock.TicksToNs(ctx.clock.NowTicks() - start_ticks) >=
                    target_ns) {
              break;
            }
          }
        });
  }

  void Teardown(const WorkloadRunContext &ctx) override {
    (void)ctx;
    handles_.clear();
    buffers_.clear();
    file_.reset();
  }

 private:
  uint32_t threads_;
  uint32_t block_size_;
  bool random_;
  uint64_t file_bytes_;
  std::shared_ptr<SharedIncompressibleFile> file_;
  std::vector<fstest::core::UniqueHandle> handles_;
  std::vector<AlignedBuffer> buffers_;
};

class MtCreateDeleteDisjointWorkload final : public Workload {
 public:
  explicit MtCreateDeleteDisjointWorkload(uint32_t threads)
      : threads_(threads) {}

  std::string Id() const override {
    return "mt.create_delete_disjoint.t" + std::to_string(threads_);
  }
  std::string Category() const override { return "concurrency"; }
  std::string PrimaryMetric() const override { return "ops_per_sec"; }
  bool HigherIsBetter() const override { return true; }
  bool ReportsBandwidth() const override { return false; }
  nlohmann::json Params() const override {
    return {{"threads", threads_}, {"workload", "create_delete_disjoint"}};
  }

  bool Setup(const WorkloadRunContext &ctx, std::string *error_out) override {
    if (threads_ == 0U) {
      *error_out = "threads must be > 0";
      return false;
    }
    thread_dirs_.clear();
    thread_dirs_.reserve(threads_);
    for (uint32_t t = 0; t < threads_; ++t) {
      std::wstring dir =
          fstest::core::JoinPath(ctx.scratch_dir, L"t_" + std::to_wstring(t));
      if (::CreateDirectoryW(dir.c_str(), nullptr) == FALSE &&
          ::GetLastError() != ERROR_ALREADY_EXISTS) {
        *error_out = "CreateDirectoryW(mt create/del) failed: " +
                     fstest::core::FormatWin32Error(::GetLastError());
        return false;
      }
      thread_dirs_.push_back(std::move(dir));
    }
    return true;
  }

  RepetitionOutcome RunRepetition(const WorkloadRunContext &ctx,
                                  uint32_t rep_index, bool is_warmup) override {
    const uint32_t rep_salt = (is_warmup ? 10000U : 20000U) + rep_index;
    return RunConcurrentWindow(
        ctx, threads_,
        [&](uint32_t tid, uint64_t start_ticks, uint64_t target_ns,
            std::atomic<bool> *abort_flag, ThreadWorkerResult *res) {
          wchar_t name[64];
          while (!abort_flag->load(std::memory_order_relaxed)) {
            std::swprintf(name, sizeof(name) / sizeof(name[0]),
                          L"f_%u_%llu.tmp", rep_salt,
                          static_cast<unsigned long long>(res->ops));
            const std::wstring p =
                fstest::core::JoinPath(thread_dirs_[tid], name);
            const uint64_t op_start = ctx.clock.NowTicks();
            fstest::core::UniqueHandle h(::CreateFileW(
                p.c_str(), GENERIC_WRITE, fstest::core::kShareAll, nullptr,
                CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
            if (!h.valid()) {
              res->ok = false;
              res->win32_error = ::GetLastError();
              res->error_message =
                  "CreateFileW(mt) failed: " +
                  fstest::core::FormatWin32Error(res->win32_error);
              abort_flag->store(true, std::memory_order_relaxed);
              return;
            }
            h.reset();
            if (::DeleteFileW(p.c_str()) == FALSE) {
              res->ok = false;
              res->win32_error = ::GetLastError();
              res->error_message =
                  "DeleteFileW(mt) failed: " +
                  fstest::core::FormatWin32Error(res->win32_error);
              abort_flag->store(true, std::memory_order_relaxed);
              return;
            }
            const uint64_t op_ns =
                ctx.clock.TicksToNs(ctx.clock.NowTicks() - op_start);
            RecordLatencySample(&res->latencies_ns, op_ns, res->ops);
            ++res->ops;
            if (res->ops >= 16U &&
                ctx.clock.TicksToNs(ctx.clock.NowTicks() - start_ticks) >=
                    target_ns) {
              break;
            }
          }
        });
  }

 private:
  uint32_t threads_;
  std::vector<std::wstring> thread_dirs_;
};

class MtDirEnumSharedWorkload final : public Workload {
 public:
  MtDirEnumSharedWorkload(uint32_t threads,
                          std::shared_ptr<SharedMtDir1k> dir_corpus)
      : threads_(threads),
        entry_count_(dir_corpus->Entries()),
        dir_corpus_(std::move(dir_corpus)) {}

  std::string Id() const override {
    return "mt.dir_enum_1k_shared.t" + std::to_string(threads_);
  }
  std::string Category() const override { return "concurrency"; }
  std::string PrimaryMetric() const override { return "ops_per_sec"; }
  bool HigherIsBetter() const override { return true; }
  bool ReportsBandwidth() const override { return false; }
  nlohmann::json Params() const override {
    return {
        {"threads", threads_},
        {"entries", entry_count_},
        {"ops_unit", "scans"},
    };
  }

  bool Setup(const WorkloadRunContext &ctx, std::string *error_out) override {
    if (threads_ == 0U) {
      *error_out = "threads must be > 0";
      return false;
    }
    if (fstest::core::Ntdll().NtQueryDirectoryFile == nullptr) {
      *error_out = "ntdll!NtQueryDirectoryFile is unavailable";
      return false;
    }
    return dir_corpus_->EnsureCreated(ctx.shared_scratch_dir, error_out);
  }

  RepetitionOutcome RunRepetition(const WorkloadRunContext &ctx,
                                  uint32_t rep_index, bool is_warmup) override {
    (void)rep_index;
    (void)is_warmup;
    const std::wstring dir_path = dir_corpus_->Path();
    return RunConcurrentWindow(
        ctx, threads_,
        [&](uint32_t tid, uint64_t start_ticks, uint64_t target_ns,
            std::atomic<bool> *abort_flag, ThreadWorkerResult *res) {
          (void)tid;
          std::vector<uint64_t> buf(8192U, 0U);
          auto *raw = reinterpret_cast<uint8_t *>(buf.data());
          const ULONG buf_len =
              static_cast<ULONG>(buf.size() * sizeof(uint64_t));
          while (!abort_flag->load(std::memory_order_relaxed)) {
            const uint64_t op_start = ctx.clock.NowTicks();
            if (!ScanDirectoryOnce(dir_path, raw, buf_len, res)) {
              abort_flag->store(true, std::memory_order_relaxed);
              return;
            }
            const uint64_t op_ns =
                ctx.clock.TicksToNs(ctx.clock.NowTicks() - op_start);
            RecordLatencySample(&res->latencies_ns, op_ns, res->ops);
            ++res->ops;
            if (res->ops >= 2U &&
                ctx.clock.TicksToNs(ctx.clock.NowTicks() - start_ticks) >=
                    target_ns) {
              break;
            }
          }
        });
  }

  void Teardown(const WorkloadRunContext &ctx) override {
    (void)ctx;
    dir_corpus_.reset();
  }

 private:
  bool ScanDirectoryOnce(const std::wstring &dir_path, uint8_t *raw,
                         ULONG buf_len, ThreadWorkerResult *res) const {
    const auto &ntdll = fstest::core::Ntdll();
    fstest::core::UniqueHandle dh(
        ::CreateFileW(dir_path.c_str(), FILE_LIST_DIRECTORY | SYNCHRONIZE,
                      fstest::core::kShareAll, nullptr, OPEN_EXISTING,
                      FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (!dh.valid()) {
      res->ok = false;
      res->win32_error = ::GetLastError();
      res->error_message = "CreateFileW(mt dir) failed: " +
                           fstest::core::FormatWin32Error(res->win32_error);
      return false;
    }

    uint32_t scanned = 0;
    BOOLEAN restart = TRUE;
    for (;;) {
      fstest::nt::IoStatusBlock iosb{};
      const NTSTATUS st = ntdll.NtQueryDirectoryFile(
          dh.get(), nullptr, nullptr, nullptr, &iosb, raw, buf_len,
          fstest::nt::FileInfoClass::FileBothDirectoryInformation, FALSE,
          nullptr, restart);
      restart = FALSE;
      if (st == STATUS_NO_MORE_FILES) {
        break;
      }
      if (!fstest::nt::NtSuccess(st)) {
        res->ok = false;
        res->ntstatus = static_cast<int32_t>(st);
        res->error_message = "NtQueryDirectoryFile(mt) failed: " +
                             fstest::core::FormatNtStatus(st);
        return false;
      }
      if (iosb.information == 0U || iosb.information > buf_len) {
        res->ok = false;
        res->ntstatus = static_cast<int32_t>(st);
        res->error_message =
            "NtQueryDirectoryFile(mt) returned invalid byte count (info=" +
            std::to_string(static_cast<uint64_t>(iosb.information)) +
            ", buf_len=" + std::to_string(buf_len) + ")";
        return false;
      }
      scanned +=
          CountNonDotDirEntries(raw, static_cast<size_t>(iosb.information));
    }
    dh.reset();
    if (scanned != entry_count_) {
      res->ok = false;
      res->error_message =
          "Concurrent directory scan count mismatch: expected " +
          std::to_string(entry_count_) + ", observed " +
          std::to_string(scanned);
      return false;
    }
    return true;
  }

  uint32_t threads_;
  uint32_t entry_count_;
  std::shared_ptr<SharedMtDir1k> dir_corpus_;
};

}  // namespace

void RegisterConcurrencyWorkloads(const BenchConfig &config,
                                  std::vector<std::unique_ptr<Workload>> *out) {
  auto meta_corpus =
      std::make_shared<SharedMtMetaCorpus>(config.meta_corpus_size);
  constexpr uint64_t kAlignBytes = 4ULL * 1024ULL * 1024ULL;
  const uint64_t raw_io_bytes =
      static_cast<uint64_t>(config.io_file_mb) * 1024ULL * 1024ULL;
  const uint64_t io_bytes =
      ((raw_io_bytes + kAlignBytes - 1ULL) / kAlignBytes) * kAlignBytes;
  auto read_file = std::make_shared<SharedIncompressibleFile>(
      io_bytes, DeriveSeed(config.seed, 70), L"mti", L"mt_read.bin");
  const uint32_t dir_entries =
      config.dir_sizes.empty()
          ? 1000U
          : std::min<uint32_t>(config.dir_sizes.front(), 1000U);
  auto dir_corpus = std::make_shared<SharedMtDir1k>(dir_entries);

  for (uint32_t t : config.thread_counts) {
    out->push_back(std::make_unique<MtMetaStatWorkload>(t, meta_corpus));
  }
  for (uint32_t t : config.thread_counts) {
    out->push_back(std::make_unique<MtUnbufferedReadWorkload>(
        t, 65536U, /*random=*/true, read_file));
  }
  for (uint32_t t : config.thread_counts) {
    out->push_back(std::make_unique<MtUnbufferedReadWorkload>(
        t, 1048576U, /*random=*/false, read_file));
  }
  for (uint32_t t : config.thread_counts) {
    out->push_back(std::make_unique<MtCreateDeleteDisjointWorkload>(t));
  }
  for (uint32_t t : config.thread_counts) {
    out->push_back(std::make_unique<MtDirEnumSharedWorkload>(t, dir_corpus));
  }
}

}  // namespace dokan_bench
