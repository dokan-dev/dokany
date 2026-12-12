// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Dokan Project Contributors

#include "cli_args.h"

#include <gtest/gtest.h>

#include <vector>

namespace dokan_bench {
namespace {

CliParseResult RunParse(std::initializer_list<const wchar_t *> args,
                        uint32_t logical_cpus = 8) {
  std::vector<const wchar_t *> argv;
  argv.push_back(L"dokan_bench.exe");
  for (const wchar_t *arg : args) {
    argv.push_back(arg);
  }
  return ParseCliArgs(static_cast<int>(argv.size()), argv.data(), logical_cpus);
}

TEST(CliArgsTest, RequiresRootUnlessListOrHelp) {
  const CliParseResult missing = RunParse({});
  EXPECT_FALSE(missing.ok);

  const CliParseResult list_res = RunParse({L"--list"});
  EXPECT_TRUE(list_res.ok);
  EXPECT_TRUE(list_res.config.list_only);

  const CliParseResult help_res = RunParse({L"--help"});
  EXPECT_TRUE(help_res.ok);
  EXPECT_TRUE(help_res.config.show_help);

  const CliParseResult chk_res = RunParse({L"--check-verifier"});
  EXPECT_TRUE(chk_res.ok);
  EXPECT_TRUE(chk_res.config.check_verifier);
}

TEST(CliArgsTest, QuickProfileUsesFiveMeasuredReps) {
  const CliParseResult res = RunParse({L"--root=M:\\", L"--profile=quick"}, 12);
  ASSERT_TRUE(res.ok) << res.error;
  EXPECT_EQ(res.config.profile, BenchProfile::kQuick);
  EXPECT_EQ(res.config.warmup_reps, 1U);
  EXPECT_EQ(res.config.measured_reps, 5U);
  EXPECT_EQ(res.config.io_file_mb, 16U);
  EXPECT_EQ(res.config.dir_sizes, (std::vector<uint32_t>{1000U}));
  EXPECT_EQ(res.config.thread_counts, (std::vector<uint32_t>{1U, 4U}));
}

TEST(CliArgsTest, ExplicitOverridesWinRegardlessOfProfileOrder) {
  const CliParseResult res = RunParse(
      {L"--reps=9", L"--profile=quick", L"--root=C:\\tmp", L"--warmup-reps=0",
       L"--threads=1,4,auto", L"--seed=0x1234abcd", L"--label=v3_memfs",
       L"--fs-impl=memfs", L"--dokan-version=3.0.0.1000", L"--mount-opt=/l",
       L"--mount-opt=M", L"--target-pid=4242", L"--fail-on-verifier",
       L"--filter=meta.*,io.seq_read.*"},
      24);
  ASSERT_TRUE(res.ok) << res.error;
  EXPECT_EQ(res.config.measured_reps, 9U);
  EXPECT_EQ(res.config.warmup_reps, 0U);
  // Auto caps at 16 when logical_cpus == 24.
  EXPECT_EQ(res.config.thread_counts, (std::vector<uint32_t>{1U, 4U, 16U}));
  EXPECT_EQ(res.config.seed, 0x1234ABCDULL);
  EXPECT_EQ(res.config.label, "v3_memfs");
  EXPECT_EQ(res.config.fs_impl, "memfs");
  EXPECT_EQ(res.config.dokan_version, "3.0.0.1000");
  EXPECT_EQ(res.config.mount_options, (std::vector<std::string>{"/l", "M"}));
  ASSERT_TRUE(res.config.target_pid.has_value());
  EXPECT_EQ(*res.config.target_pid, 4242U);
  EXPECT_TRUE(res.config.fail_on_verifier);
  EXPECT_EQ(res.config.filter_patterns.size(), 2U);
}

TEST(CliArgsTest, RejectsInvalidFlagsAndValues) {
  EXPECT_FALSE(RunParse({L"--root=M:\\", L"--unknown=1"}).ok);
  EXPECT_FALSE(RunParse({L"--root=M:\\", L"--profile=turbo"}).ok);
  EXPECT_FALSE(RunParse({L"--root=M:\\", L"--reps=0"}).ok);
  EXPECT_FALSE(RunParse({L"--root=M:\\", L"--threads=0"}).ok);
  EXPECT_FALSE(RunParse({L"--root=M:\\", L"--target-pid=0"}).ok);
  EXPECT_FALSE(RunParse({L"--root=M:\\", L"--seed=not_a_number"}).ok);
  EXPECT_FALSE(RunParse({L"--root=M:\\", L"--label="}).ok);
  EXPECT_FALSE(RunParse({L"--root=M:\\", L"--json-out="}).ok);
  EXPECT_FALSE(RunParse({L"--list", L"--root="}).ok);
  EXPECT_FALSE(RunParse({L"--root=M:\\", L"--threads=1,,4"}).ok);
  EXPECT_FALSE(RunParse({L"--root=M:\\", L"--list=1"}).ok);
  EXPECT_FALSE(RunParse({L"--root=M:\\", L"--check-verifier=1"}).ok);
  EXPECT_FALSE(RunParse({L"bare_arg"}).ok);
}

TEST(CliArgsTest, GlobMatching) {
  EXPECT_TRUE(MatchGlob("meta.*", "meta.get_file_attributes.warm"));
  EXPECT_FALSE(MatchGlob("meta.*", "io.seq_read.buffered.4k"));
  EXPECT_TRUE(MatchGlob("io.*.unbuffered.?m", "io.seq_read.unbuffered.1m"));
  EXPECT_FALSE(MatchGlob("io.*.unbuffered.?m", "io.seq_read.unbuffered.64k"));
  EXPECT_TRUE(MatchesFilter("anything", {}));
  EXPECT_TRUE(MatchesFilter("dir_enum.full.10k", {"meta.*", "*full*"}));
  EXPECT_FALSE(MatchesFilter("dir_enum.full.10k", {"meta.*", "micro.*"}));
}

}  // namespace
}  // namespace dokan_bench
