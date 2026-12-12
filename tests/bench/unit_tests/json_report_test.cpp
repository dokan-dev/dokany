// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Dokan Project Contributors

#include "fstest/core/temp_dir.h"
#include "json_report.h"

#include <gtest/gtest.h>

#include <array>
#include <fstream>
#include <string>

namespace dokan_bench {
namespace {

BenchReport MakeSampleReport(bool with_process_metrics) {
  BenchReport report{};
  report.run_id = "20261211T190000Z-sample";
  report.timestamp_utc = "2026-12-11T19:00:00Z";
  report.normalized_root_utf8 = "M:\\";
  report.volume.filesystem_name = "MEMFS";
  report.volume.bytes_per_sector = 512;
  report.volume.allocation_unit_bytes = 4096;
  report.config.label = with_process_metrics ? "dokan3_memfs" : "ntfs";
  report.config.fs_impl = with_process_metrics ? "memfs" : "ntfs";
  report.config.profile = BenchProfile::kQuick;
  report.config.measured_reps = 5;
  report.config.warmup_reps = 1;
  report.config.io_file_mb = 5;  // Must serialize rounded up to 8 MiB.
  report.config.seed = kDefaultBenchSeed;
  if (with_process_metrics) {
    report.config.dokan_version = "3.0.0.1000";
    report.config.target_pid = 4120;
    report.target_process_name = "memfs.exe";
    report.config.mount_options = {"/l", "M", "/b"};
  }

  report.environment.os.major = 10;
  report.environment.os.build = 20348;
  report.environment.os.is_server = true;
  report.environment.os.host_arch = fstest::core::Arch::kX64;
  report.environment.os.process_arch = fstest::core::Arch::kX64;
  report.environment.cpu.brand = "Test CPU";
  report.environment.cpu.logical_processors = 8;
  report.environment.cpu.physical_cores = 4;
  report.environment.total_ram_bytes = 8ULL * 1024ULL * 1024ULL * 1024ULL;
  report.environment.driver_verifier.configured = true;
  report.environment.driver_verifier.verify_drivers = {"dokan3.sys"};
  report.environment.driver_verifier.verify_level_hex = "0x020209bb";
  report.environment.driver_verifier.runtime_active = false;
  report.environment.driver_verifier.runtime_driver_count = 0U;
  report.environment.driver_verifier.runtime_level_hex = "0x00000000";
  report.environment.driver_verifier.warnings = {"Verifier active"};

  WorkloadResult w{};
  w.id = "io.seq_read.unbuffered.1m";
  w.category = "data_io";
  w.status = "ok";
  w.primary_metric = "mb_per_sec";
  w.higher_is_better = true;
  w.reports_bandwidth = true;
  w.params = {{"block_size_bytes", 1048576}, {"buffered", false}};
  const std::array<double, 5> rates = {500.0, 510.0, 520.0, 530.0, 540.0};
  w.ops_per_sec = ComputeScalarStats(rates);
  w.mb_per_sec = ComputeScalarStats(rates);
  w.latency_ns.p50_median = 1900000.0;
  w.latency_ns.p99_median = 2400000.0;

  RepetitionRecord rep{};
  rep.rep_index = 0;
  rep.elapsed_ns = 100000000ULL;
  rep.ops = 50;
  rep.bytes = 50ULL * 1024ULL * 1024ULL;
  rep.ops_per_sec = 500.0;
  rep.mb_per_sec = 500.0;
  rep.latency_ns = {1500000.0, 1900000.0, 2200000.0,
                    2400000.0, 2500000.0, 1910000.0};
  rep.client_process.cpu_total_ms = 5.0;
  rep.client_process.cpu_cycles_delta = 500000U;
  rep.client_process.cpu_cycles_per_op = 10000.0;
  const std::array<ClientCpuSample, 1> client_arr = {rep.client_process};
  w.client_process = AggregateClientCpuSamples(client_arr);
  if (with_process_metrics) {
    ProcessMetricsSample ps{};
    ps.cpu_total_ms = 25.0;
    ps.cpu_cycles_delta = 1000000U;
    ps.cpu_cycles_per_op = 20000.0;
    ps.rss_peak_bytes = 64ULL * 1024ULL * 1024ULL;
    ps.io_read_ops_delta = 50;
    ps.io_read_ops_per_op = 1.0;
    ps.io_read_bytes_delta = 52428800;
    ps.io_read_bytes_per_op = 1048576.0;
    ps.io_other_ops_delta = 50;
    ps.io_other_ops_per_op = 1.0;
    rep.fs_process = ps;
    const std::array<ProcessMetricsSample, 1> proc_arr = {ps};
    w.fs_process = AggregateProcessSamples(proc_arr);
  }
  w.repetitions.push_back(rep);
  report.benchmarks.push_back(std::move(w));
  return report;
}

TEST(JsonReportTest, SchemaVersionOneFieldsAndNullHandling) {
  const nlohmann::json ntfs_j =
      SerializeBenchReport(MakeSampleReport(/*with_process_metrics=*/false));
  EXPECT_EQ(ntfs_j.at("schema_version").get<int>(), 1);
  EXPECT_EQ(ntfs_j.at("tool").at("name").get<std::string>(), "dokan_bench");
  EXPECT_TRUE(ntfs_j.at("target").at("target_pid").is_null());
  EXPECT_TRUE(ntfs_j.at("target").at("dokan_version").is_null());
  EXPECT_TRUE(
      ntfs_j.at("benchmarks")[0].at("summary").at("fs_process").is_null());
  EXPECT_TRUE(ntfs_j.at("benchmarks")[0]
                  .at("repetitions")[0]
                  .at("fs_process")
                  .is_null());
  EXPECT_EQ(ntfs_j.at("config").at("seed").get<std::string>(),
            "0x444f4b414e330001");
  EXPECT_EQ(ntfs_j.at("config").at("io_file_bytes").get<uint64_t>(),
            8ULL * 1024ULL * 1024ULL);
  EXPECT_EQ(ntfs_j.at("benchmarks")[0]
                .at("summary")
                .at("client_process")
                .at("cpu_cycles_per_op_median")
                .get<double>(),
            10000.0);
  EXPECT_FALSE(ntfs_j.at("environment")
                   .at("driver_verifier")
                   .at("runtime_active")
                   .get<bool>());
  EXPECT_TRUE(ntfs_j.at("environment")
                  .at("driver_verifier")
                  .at("configured")
                  .get<bool>());

  const nlohmann::json dokan_j =
      SerializeBenchReport(MakeSampleReport(/*with_process_metrics=*/true));
  EXPECT_EQ(dokan_j.at("target").at("target_pid").get<uint32_t>(), 4120U);
  EXPECT_EQ(dokan_j.at("target").at("target_process_name").get<std::string>(),
            "memfs.exe");
  const auto &fs_sum =
      dokan_j.at("benchmarks")[0].at("summary").at("fs_process");
  EXPECT_EQ(fs_sum.at("io_other_ops_delta_median").get<uint64_t>(), 50U);
  EXPECT_DOUBLE_EQ(fs_sum.at("io_other_ops_per_op_median").get<double>(), 1.0);
  EXPECT_EQ(fs_sum.at("io_read_ops_delta_median").get<uint64_t>(), 50U);
  EXPECT_DOUBLE_EQ(fs_sum.at("io_read_bytes_per_op_median").get<double>(),
                   1048576.0);
  EXPECT_DOUBLE_EQ(fs_sum.at("cpu_cycles_per_op_median").get<double>(),
                   20000.0);
  EXPECT_TRUE(fs_sum.at("context_switches_delta_median").is_null());
}

TEST(JsonReportTest, WriteAndRoundTripFile) {
  wchar_t temp_buf[MAX_PATH] = {};
  const DWORD len = ::GetTempPathW(MAX_PATH, temp_buf);
  ASSERT_GT(len, 0U);
  auto td = fstest::core::ScopedTempDir::Create(temp_buf, L"dbjson");
  ASSERT_TRUE(td.ok());

  const std::wstring out_path = td.value->ChildPath(L"report.json");
  std::string err;
  ASSERT_TRUE(WriteBenchReportFile(
      out_path, MakeSampleReport(/*with_process_metrics=*/true), &err))
      << err;

  nlohmann::json parsed;
  {
    std::ifstream ifs(out_path);
    ASSERT_TRUE(ifs.is_open());
    parsed = nlohmann::json::parse(ifs);
  }
  EXPECT_EQ(parsed.at("schema_version").get<int>(), 1);
  EXPECT_EQ(parsed.at("benchmarks").size(), 1U);
  EXPECT_TRUE(td.value->Cleanup());
}

}  // namespace
}  // namespace dokan_bench
