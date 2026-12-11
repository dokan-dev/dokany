// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Dokan Project Contributors

#include "process_metrics.h"

#include "fstest/core/file_ops.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/status.h"
#include "fstest/core/win_headers.h"
#include "stats.h"

// PSAPI_VERSION 2 redirects GetProcessMemoryInfo to K32GetProcessMemoryInfo in
// KERNEL32.dll so the binary has zero dependency on psapi.dll.
#ifndef PSAPI_VERSION
#define PSAPI_VERSION 2
#endif
#include <psapi.h>

#include <algorithm>
#include <chrono>
#include <cstring>

namespace dokan_bench {
namespace {

using FnNtQuerySystemInformation =
    NTSTATUS(NTAPI *)(ULONG system_information_class, PVOID system_information,
                      ULONG system_information_length, PULONG return_length);

inline constexpr ULONG kSystemProcessInformation = 5UL;

struct SystemProcessInfo {
  ULONG next_entry_offset;
  ULONG number_of_threads;
  LARGE_INTEGER working_set_private_size;
  ULONG hard_fault_count;
  ULONG number_of_threads_high_watermark;
  ULONGLONG cycle_time;
  LARGE_INTEGER create_time;
  LARGE_INTEGER user_time;
  LARGE_INTEGER kernel_time;
  fstest::nt::UnicodeString image_name;
  LONG base_priority;
  HANDLE unique_process_id;
  HANDLE inherited_from_unique_process_id;
  ULONG handle_count;
  ULONG session_id;
  ULONG_PTR unique_process_key;
  SIZE_T peak_virtual_size;
  SIZE_T virtual_size;
  ULONG page_fault_count;
  SIZE_T peak_working_set_size;
  SIZE_T working_set_size;
  SIZE_T quota_peak_paged_pool_usage;
  SIZE_T quota_paged_pool_usage;
  SIZE_T quota_peak_non_paged_pool_usage;
  SIZE_T quota_non_paged_pool_usage;
  SIZE_T pagefile_usage;
  SIZE_T peak_pagefile_usage;
  SIZE_T private_page_count;
  LARGE_INTEGER read_operation_count;
  LARGE_INTEGER write_operation_count;
  LARGE_INTEGER other_operation_count;
  LARGE_INTEGER read_transfer_count;
  LARGE_INTEGER write_transfer_count;
  LARGE_INTEGER other_transfer_count;
};

struct SystemThreadInfo {
  LARGE_INTEGER kernel_time;
  LARGE_INTEGER user_time;
  LARGE_INTEGER create_time;
  ULONG wait_time;
  PVOID start_address;
  HANDLE unique_process;
  HANDLE unique_thread;
  LONG priority;
  LONG base_priority;
  ULONG context_switches;
  ULONG thread_state;
  ULONG wait_reason;
};

#if defined(_WIN64)
static_assert(sizeof(SystemProcessInfo) == 256U);
static_assert(sizeof(SystemThreadInfo) == 80U);
#elif defined(_M_IX86)
static_assert(sizeof(SystemProcessInfo) == 184U);
static_assert(sizeof(SystemThreadInfo) == 64U);
#endif

FnNtQuerySystemInformation ResolveNtQuerySystemInformation() noexcept {
  static FnNtQuerySystemInformation fn = []() noexcept {
    HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
    if (ntdll == nullptr) {
      return static_cast<FnNtQuerySystemInformation>(nullptr);
    }
    FARPROC proc = ::GetProcAddress(ntdll, "NtQuerySystemInformation");
    if (proc == nullptr) {
      return static_cast<FnNtQuerySystemInformation>(nullptr);
    }
    FnNtQuerySystemInformation resolved = nullptr;
    static_assert(sizeof(resolved) == sizeof(proc));
    std::memcpy(&resolved, &proc, sizeof(resolved));
    return resolved;
  }();
  return fn;
}

uint64_t SafeDiffU64(uint64_t end_val, uint64_t start_val) noexcept {
  return end_val >= start_val ? (end_val - start_val) : 0U;
}

bool QueryMemoryCounters(HANDLE process, uint64_t *rss_bytes,
                         uint64_t *private_bytes,
                         uint64_t *page_faults) noexcept {
  PROCESS_MEMORY_COUNTERS_EX pmc{};
  pmc.cb = sizeof(pmc);
  if (::GetProcessMemoryInfo(process,
                             reinterpret_cast<PPROCESS_MEMORY_COUNTERS>(&pmc),
                             sizeof(pmc)) == FALSE) {
    return false;
  }
  *rss_bytes = static_cast<uint64_t>(pmc.WorkingSetSize);
  *private_bytes = static_cast<uint64_t>(pmc.PrivateUsage);
  *page_faults = static_cast<uint64_t>(pmc.PageFaultCount);
  return true;
}

std::string QueryProcessLeafNameFromHandle(HANDLE proc) {
  if (proc == nullptr || proc == INVALID_HANDLE_VALUE) {
    return {};
  }
  std::wstring buf(MAX_PATH, L'\0');
  DWORD len = static_cast<DWORD>(buf.size());
  while (::QueryFullProcessImageNameW(proc, 0, buf.data(), &len) == FALSE) {
    if (::GetLastError() != ERROR_INSUFFICIENT_BUFFER || buf.size() >= 32768U) {
      return {};
    }
    buf.resize(buf.size() * 2U);
    len = static_cast<DWORD>(buf.size());
  }
  buf.resize(len);
  const size_t slash = buf.find_last_of(L"\\/");
  const std::wstring_view leaf =
      (slash == std::wstring::npos) ? std::wstring_view(buf)
                                    : std::wstring_view(buf).substr(slash + 1U);
  return fstest::core::WideToUtf8(leaf);
}

}  // namespace

std::string QueryProcessLeafName(uint32_t pid) {
  fstest::core::UniqueHandle proc(
      ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
  if (!proc.valid()) {
    return {};
  }
  return QueryProcessLeafNameFromHandle(proc.get());
}

std::optional<ContextSwitchSnapshot> QueryProcessContextSwitches(uint32_t pid) {
  const auto query_fn = ResolveNtQuerySystemInformation();
  if (query_fn == nullptr) {
    return std::nullopt;
  }

  std::vector<uint8_t> buffer(256U * 1024U);
  ULONG returned_len = 0;
  NTSTATUS status = STATUS_INFO_LENGTH_MISMATCH;
  for (int attempt = 0; attempt < 8; ++attempt) {
    status = query_fn(kSystemProcessInformation, buffer.data(),
                      static_cast<ULONG>(buffer.size()), &returned_len);
    if (status != STATUS_INFO_LENGTH_MISMATCH) {
      break;
    }
    const size_t next_size = std::max<size_t>(
        buffer.size() * 2U, static_cast<size_t>(returned_len) + 65536U);
    if (next_size > 64U * 1024U * 1024U) {
      return std::nullopt;
    }
    buffer.resize(next_size);
  }
  if (!fstest::nt::NtSuccess(status)) {
    return std::nullopt;
  }

  const size_t valid_bytes =
      std::min<size_t>(buffer.size(), static_cast<size_t>(returned_len));
  const auto target_handle =
      reinterpret_cast<HANDLE>(static_cast<uintptr_t>(pid));
  size_t offset = 0;
  while (offset <= valid_bytes &&
         valid_bytes - offset >= sizeof(SystemProcessInfo)) {
    const auto *proc =
        reinterpret_cast<const SystemProcessInfo *>(buffer.data() + offset);
    if (proc->unique_process_id == target_handle) {
      const size_t threads_offset = offset + sizeof(SystemProcessInfo);
      if (threads_offset > valid_bytes ||
          static_cast<size_t>(proc->number_of_threads) >
              (valid_bytes - threads_offset) / sizeof(SystemThreadInfo)) {
        return std::nullopt;
      }
      const auto *threads = reinterpret_cast<const SystemThreadInfo *>(
          buffer.data() + threads_offset);
      uint64_t total_switches = 0;
      for (ULONG i = 0; i < proc->number_of_threads; ++i) {
        if (threads[i].unique_process != target_handle) {
          return std::nullopt;
        }
        total_switches += static_cast<uint64_t>(threads[i].context_switches);
      }
      return ContextSwitchSnapshot{total_switches, proc->number_of_threads};
    }
    if (proc->next_entry_offset == 0U ||
        proc->next_entry_offset > valid_bytes - offset) {
      break;
    }
    offset += proc->next_entry_offset;
  }
  return std::nullopt;
}

AggregateProcessMetrics AggregateProcessSamples(
    std::span<const ProcessMetricsSample> samples) {
  AggregateProcessMetrics agg{};
  if (samples.empty()) {
    return agg;
  }

  std::vector<double> cpu_total;
  std::vector<double> cpu_user;
  std::vector<double> cpu_kernel;
  std::vector<double> cpu_us_per_op;
  std::vector<double> rss_steady;
  std::vector<double> rss_delta;
  std::vector<double> page_faults;
  std::vector<double> io_other;
  std::vector<double> ctx_switches;

  cpu_total.reserve(samples.size());
  cpu_user.reserve(samples.size());
  cpu_kernel.reserve(samples.size());
  cpu_us_per_op.reserve(samples.size());
  rss_steady.reserve(samples.size());
  rss_delta.reserve(samples.size());
  page_faults.reserve(samples.size());
  io_other.reserve(samples.size());

  for (const ProcessMetricsSample &s : samples) {
    cpu_total.push_back(s.cpu_total_ms);
    cpu_user.push_back(s.cpu_user_ms);
    cpu_kernel.push_back(s.cpu_kernel_ms);
    cpu_us_per_op.push_back(s.cpu_us_per_op);
    rss_steady.push_back(static_cast<double>(s.rss_steady_bytes));
    rss_delta.push_back(static_cast<double>(s.rss_delta_bytes));
    page_faults.push_back(static_cast<double>(s.page_faults_delta));
    io_other.push_back(static_cast<double>(s.io_other_ops_delta));
    agg.rss_peak_bytes_max = std::max(agg.rss_peak_bytes_max, s.rss_peak_bytes);
    agg.private_peak_bytes_max =
        std::max(agg.private_peak_bytes_max, s.private_peak_bytes);
    if (s.context_switches_delta.has_value()) {
      ctx_switches.push_back(static_cast<double>(*s.context_switches_delta));
    }
  }

  agg.cpu_total_ms_median = ComputeScalarStats(cpu_total).median;
  agg.cpu_user_ms_median = ComputeScalarStats(cpu_user).median;
  agg.cpu_kernel_ms_median = ComputeScalarStats(cpu_kernel).median;
  agg.cpu_us_per_op_median = ComputeScalarStats(cpu_us_per_op).median;
  agg.rss_steady_bytes_median =
      static_cast<uint64_t>(ComputeScalarStats(rss_steady).median);
  agg.rss_delta_bytes_median =
      static_cast<int64_t>(ComputeScalarStats(rss_delta).median);
  agg.page_faults_delta_median =
      static_cast<uint64_t>(ComputeScalarStats(page_faults).median);
  agg.io_other_ops_delta_median =
      static_cast<uint64_t>(ComputeScalarStats(io_other).median);
  if (!ctx_switches.empty()) {
    agg.context_switches_delta_median =
        static_cast<uint64_t>(ComputeScalarStats(ctx_switches).median);
  }
  return agg;
}

TargetProcessSampler::~TargetProcessSampler() { StopSamplingThread(); }

void TargetProcessSampler::StopSamplingThread() noexcept {
  {
    std::lock_guard<std::mutex> lock(stop_mutex_);
    running_ = false;
  }
  stop_cv_.notify_all();
  if (sampler_thread_.joinable()) {
    sampler_thread_.join();
  }
}

bool TargetProcessSampler::Attach(uint32_t pid, std::string *error_out) {
  StopSamplingThread();
  pid_ = 0;
  process_name_.clear();
  process_.reset(::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
  if (!process_.valid()) {
    if (error_out != nullptr) {
      *error_out = "OpenProcess(pid=" + std::to_string(pid) + ") failed: " +
                   fstest::core::FormatWin32Error(::GetLastError());
    }
    return false;
  }
  pid_ = pid;
  process_name_ = QueryProcessLeafNameFromHandle(process_.get());
  return true;
}

TargetProcessSampler::EndpointSnapshot TargetProcessSampler::CaptureEndpoint()
    const {
  EndpointSnapshot snap{};
  if (!process_.valid()) {
    return snap;
  }
  FILETIME creation{};
  FILETIME exit_time{};
  FILETIME kernel{};
  FILETIME user{};
  if (::GetProcessTimes(process_.get(), &creation, &exit_time, &kernel,
                        &user) != FALSE) {
    snap.kernel_100ns = fstest::core::FileTimeToU64(kernel);
    snap.user_100ns = fstest::core::FileTimeToU64(user);
  }

  QueryMemoryCounters(process_.get(), &snap.rss_bytes, &snap.private_bytes,
                      &snap.page_faults);

  IO_COUNTERS io{};
  if (::GetProcessIoCounters(process_.get(), &io) != FALSE) {
    snap.io_read_ops = static_cast<uint64_t>(io.ReadOperationCount);
    snap.io_write_ops = static_cast<uint64_t>(io.WriteOperationCount);
    snap.io_other_ops = static_cast<uint64_t>(io.OtherOperationCount);
  }

  snap.ctx_switches = QueryProcessContextSwitches(pid_);
  return snap;
}

void TargetProcessSampler::SamplerLoop() {
  std::unique_lock<std::mutex> lock(stop_mutex_);
  while (running_) {
    lock.unlock();
    uint64_t rss = 0;
    uint64_t priv = 0;
    uint64_t faults = 0;
    if (QueryMemoryCounters(process_.get(), &rss, &priv, &faults)) {
      rss_samples_.push_back(rss);
      rss_peak_ = std::max(rss_peak_, rss);
      private_peak_ = std::max(private_peak_, priv);
    }
    lock.lock();
    stop_cv_.wait_for(lock, std::chrono::milliseconds(25),
                      [this]() { return !running_; });
  }
}

void TargetProcessSampler::StartRepetition() {
  StopSamplingThread();
  if (!process_.valid()) {
    return;
  }
  rss_samples_.clear();
  rss_samples_.reserve(64);
  start_ = CaptureEndpoint();
  rss_peak_ = start_.rss_bytes;
  private_peak_ = start_.private_bytes;
  rss_samples_.push_back(start_.rss_bytes);

  {
    std::lock_guard<std::mutex> lock(stop_mutex_);
    running_ = true;
  }
  sampler_thread_ = std::thread([this]() { SamplerLoop(); });
}

ProcessMetricsSample TargetProcessSampler::StopRepetition(
    uint64_t ops_completed) {
  ProcessMetricsSample out{};
  StopSamplingThread();
  if (!process_.valid()) {
    return out;
  }

  const EndpointSnapshot end = CaptureEndpoint();
  rss_samples_.push_back(end.rss_bytes);
  rss_peak_ = std::max(rss_peak_, end.rss_bytes);
  private_peak_ = std::max(private_peak_, end.private_bytes);

  const uint64_t user_100ns = SafeDiffU64(end.user_100ns, start_.user_100ns);
  const uint64_t kernel_100ns =
      SafeDiffU64(end.kernel_100ns, start_.kernel_100ns);
  out.cpu_user_ms = static_cast<double>(user_100ns) / 10000.0;
  out.cpu_kernel_ms = static_cast<double>(kernel_100ns) / 10000.0;
  out.cpu_total_ms = out.cpu_user_ms + out.cpu_kernel_ms;
  if (ops_completed > 0U) {
    out.cpu_us_per_op =
        (out.cpu_total_ms * 1000.0) / static_cast<double>(ops_completed);
  }

  out.rss_start_bytes = start_.rss_bytes;
  out.rss_peak_bytes = rss_peak_;
  out.private_peak_bytes = private_peak_;
  out.rss_delta_bytes =
      static_cast<int64_t>(rss_peak_) - static_cast<int64_t>(start_.rss_bytes);

  std::sort(rss_samples_.begin(), rss_samples_.end());
  out.rss_steady_bytes =
      static_cast<uint64_t>(SortedPercentileR7U64(rss_samples_, 50.0));

  out.page_faults_delta = SafeDiffU64(end.page_faults, start_.page_faults);
  out.io_read_ops_delta = SafeDiffU64(end.io_read_ops, start_.io_read_ops);
  out.io_write_ops_delta = SafeDiffU64(end.io_write_ops, start_.io_write_ops);
  out.io_other_ops_delta = SafeDiffU64(end.io_other_ops, start_.io_other_ops);

  // Only emit context_switches_delta when thread count did not shrink and the
  // cumulative counter stayed monotonic (worker-pool contraction can lose
  // exited thread switch counts).
  if (start_.ctx_switches.has_value() && end.ctx_switches.has_value() &&
      end.ctx_switches->thread_count >= start_.ctx_switches->thread_count &&
      end.ctx_switches->total_switches >= start_.ctx_switches->total_switches) {
    out.context_switches_delta =
        end.ctx_switches->total_switches - start_.ctx_switches->total_switches;
  }

  return out;
}

}  // namespace dokan_bench
