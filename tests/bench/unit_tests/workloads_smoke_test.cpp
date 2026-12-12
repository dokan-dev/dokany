// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Dokan Project Contributors

#include "cli_args.h"
#include "env_info.h"
#include "fstest/core/temp_dir.h"
#include "fstest/core/win_headers.h"
#include "json_report.h"
#include "process_metrics.h"
#include "workload.h"

#include <gtest/gtest.h>

#include <string>

namespace dokan_bench {
namespace {

TEST(WorkloadsSmokeTest, AllFiveCategoriesRunCleanlyOnHostTemp) {
  wchar_t temp_buf[MAX_PATH] = {};
  const DWORD len = ::GetTempPathW(MAX_PATH, temp_buf);
  ASSERT_GT(len, 0U);

  auto root_td = fstest::core::ScopedTempDir::Create(temp_buf, L"dbsmoke");
  ASSERT_TRUE(root_td.ok());

  BenchConfig config{};
  ApplyProfileDefaults(BenchProfile::kQuick, /*logical_cpus=*/4, &config);
  config.root_path = root_td.value->Path();
  config.label = "smoke_ntfs";
  config.warmup_reps = 0;
  config.measured_reps = 1;
  config.target_rep_ms = 20;
  config.io_file_mb = 4;
  config.micro_batch_size = 8;
  config.meta_corpus_size = 8;
  config.dir_sizes = {100};
  config.io_block_sizes = {4096, 65536};
  config.thread_counts = {1, 2};
  // Cover one representative workload from each of the 5 categories.
  config.filter_patterns = {
      "meta.get_file_attributes.warm",
      "meta.get_file_attributes.cold",
      "meta.open_stat_close.warm",
      "meta.open_handle_query_info",
      "meta.negative_lookup",
      "dir_enum.ttfe.100",
      "dir_enum.first_page.100",
      "dir_enum.full.100",
      "dir_enum.wildcard.100",
      "io.rand_read.buffered.4k",
      "io.seq_read.unbuffered.64k",
      "io.rand_write.buffered.4k",
      "micro.create_close",
      "micro.create_write4k_close",
      "micro.rename",
      "micro.delete",
      "micro.create_rename_delete",
      "mt.meta_stat_shared.t2",
      "mt.io_rand_read_unbuffered_64k.t2",
      "mt.create_delete_disjoint.t2",
      "mt.dir_enum_1k_shared.t2",
  };

  auto catalog = BuildWorkloadCatalog(config);
  ASSERT_EQ(catalog.size(), config.filter_patterns.size());

  const VolumeInfo vol = ProbeVolumeInfo(root_td.value->Path());
  const QpcClock clock;
  auto scratch =
      fstest::core::ScopedTempDir::Create(root_td.value->Path(), L"run");
  ASSERT_TRUE(scratch.ok());

  TargetProcessSampler sampler;
  ASSERT_TRUE(sampler.Attach(static_cast<uint32_t>(::GetCurrentProcessId())));

  BenchReport report{};
  report.run_id = "smoke";
  report.timestamp_utc = CurrentUtcIso8601();
  report.normalized_root_utf8 = "smoke";
  report.volume = vol;
  report.target_process_name = sampler.ProcessName();
  report.environment = ProbeEnvironmentInfo();
  EXPECT_FALSE(report.environment.cpu.brand.empty());
  EXPECT_NE(report.environment.cpu.brand, "unknown");
  EXPECT_GT(report.environment.cpu.logical_processors, 0U);
  EXPECT_GT(report.environment.cpu.physical_cores, 0U);
  report.config = config;

  for (auto &w : catalog) {
    WorkloadResult res = ExecuteWorkload(*w, config, vol, clock,
                                         scratch.value->Path(), &sampler);
    EXPECT_EQ(res.status, "ok") << w->Id() << ": " << res.error_message;
    EXPECT_EQ(res.repetitions.size(), 1U) << w->Id();
    EXPECT_GT(res.ops_per_sec.median, 0.0) << w->Id();
    EXPECT_TRUE(res.fs_process.has_value()) << w->Id();
    EXPECT_TRUE(res.client_process.has_value()) << w->Id();
    if (w->Id() == "io.rand_read.buffered.4k") {
      EXPECT_TRUE(res.params.at("cache_prewarmed").get<bool>());
    }
    report.benchmarks.push_back(std::move(res));
  }

  catalog.clear();
  const nlohmann::json serialized = SerializeBenchReport(report);
  EXPECT_EQ(serialized.at("schema_version").get<int>(), 1);
  EXPECT_EQ(serialized.at("benchmarks").size(), config.filter_patterns.size());

  std::string cleanup_err;
  EXPECT_TRUE(scratch.value->Cleanup(&cleanup_err)) << cleanup_err;
  EXPECT_TRUE(root_td.value->Cleanup(&cleanup_err)) << cleanup_err;
}

TEST(WorkloadsSmokeTest, AppendStridedLatencySamplesRespectsQuotaAndCap) {
  std::vector<uint64_t> src(100);
  for (size_t i = 0; i < src.size(); ++i) {
    src[i] = static_cast<uint64_t>(i * 10U);
  }

  // Budget smaller than src: ceiling stride = ceil(100 / 10) = 10 -> 10
  // samples.
  std::vector<uint64_t> dst;
  AppendStridedLatencySamples(src, /*budget=*/10U, /*max_total=*/100U, &dst);
  ASSERT_EQ(dst.size(), 10U);
  EXPECT_EQ(dst.front(), 0U);
  EXPECT_EQ(dst.back(), 900U);

  // Cap tighter than budget: stops cleanly at max_total without overflow.
  AppendStridedLatencySamples(src, /*budget=*/50U, /*max_total=*/13U, &dst);
  EXPECT_EQ(dst.size(), 13U);

  // Already at cap or zero budget / empty src: no-op.
  AppendStridedLatencySamples(src, /*budget=*/10U, /*max_total=*/13U, &dst);
  EXPECT_EQ(dst.size(), 13U);
  AppendStridedLatencySamples({}, /*budget=*/10U, /*max_total=*/100U, &dst);
  EXPECT_EQ(dst.size(), 13U);
}

TEST(WorkloadsSmokeTest, RecordLatencySampleUsesDeterministicReservoir) {
  std::vector<uint64_t> a;
  std::vector<uint64_t> b;
  SplitMix64 rng_a(0xCAFEBABEULL);
  SplitMix64 rng_b(0xCAFEBABEULL);
  const uint64_t total = kMaxLatencySamplesPerRep * 3ULL;
  for (uint64_t i = 0; i < total; ++i) {
    RecordLatencySample(&a, i, i, &rng_a);
    RecordLatencySample(&b, i, i, &rng_b);
  }
  ASSERT_EQ(a.size(), kMaxLatencySamplesPerRep);
  EXPECT_EQ(a, b);
  // Unlike a trailing ring buffer, early-third samples must survive at ~1/3.
  size_t early_count = 0;
  for (uint64_t v : a) {
    if (v < kMaxLatencySamplesPerRep) {
      ++early_count;
    }
  }
  EXPECT_GT(early_count, kMaxLatencySamplesPerRep / 4U);
  EXPECT_LT(early_count, kMaxLatencySamplesPerRep / 2U);
}

}  // namespace
}  // namespace dokan_bench
