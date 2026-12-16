/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2026 Dokan Project Contributors

  http://dokan-dev.github.io

This program is free software; you can redistribute it and/or modify it under
the terms of the GNU Lesser General Public License as published by the Free
Software Foundation; either version 3 of the License, or (at your option) any
later version.

This program is distributed in the hope that it will be useful, but WITHOUT ANY
WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
FOR A PARTICULAR PURPOSE. See the GNU Lesser General Public License for more
details.

You should have received a copy of the GNU Lesser General Public License along
with this program. If not, see <http://www.gnu.org/licenses/>.
*/

#include "harness/controllable_fs.h"
#include "harness/dokan_headers.h"
#include "harness/scoped_mount.h"
#include "harness/test_config.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/status.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace dokan_driver_test {
namespace {

using fstest::core::CreateWin32File;
using fstest::core::EqualsIgnoreCase;
using fstest::core::FormatNtStatus;
using fstest::core::FormatWin32Error;
using fstest::core::kShareAll;
using fstest::core::QueryFileNameInfo;
using fstest::core::ReadFileContents;
using fstest::core::WideToUtf8;

std::vector<uint8_t> ToBytes(std::string_view text) {
  return std::vector<uint8_t>(text.begin(), text.end());
}

std::wstring ToUpperAscii(std::wstring_view text) {
  std::wstring out(text);
  for (wchar_t &ch : out) {
    if (ch >= L'a' && ch <= L'z') {
      ch = static_cast<wchar_t>(ch - (L'a' - L'A'));
    }
  }
  return out;
}

// Keeps UNC names well below DOKAN_CONTROL::UNCName[64] and distinct per
// subcase to avoid MUP's prefix cache retaining prior mount entries.
std::wstring MakeUniqueUncServer(const wchar_t *tag) {
  static std::atomic<uint64_t> counter{0};
  const uint64_t seq = counter.fetch_add(1, std::memory_order_relaxed) + 1;
  return std::wstring(L"\\dk") + tag +
         std::to_wstring(::GetCurrentProcessId()) + L"_" + std::to_wstring(seq);
}

class PathRecorder {
 public:
  void Record(const std::wstring &path) {
    std::lock_guard<std::mutex> lock(mu_);
    paths_.push_back(path);
  }

  void Clear() {
    std::lock_guard<std::mutex> lock(mu_);
    paths_.clear();
  }

  std::vector<std::wstring> Snapshot() const {
    std::lock_guard<std::mutex> lock(mu_);
    return paths_;
  }

  std::string Format() const {
    const auto items = Snapshot();
    std::string out = "[";
    for (size_t i = 0; i < items.size(); ++i) {
      if (i > 0) {
        out += ", ";
      }
      out += WideToUtf8(items[i]);
    }
    out += "]";
    return out;
  }

  bool Contains(std::wstring_view target) const {
    const auto items = Snapshot();
    for (const auto &item : items) {
      if (item == target) {
        return true;
      }
    }
    return false;
  }

 private:
  mutable std::mutex mu_;
  std::vector<std::wstring> paths_;
};

void AttachCreateRecorder(const std::shared_ptr<ControllableFs> &fs,
                          const std::shared_ptr<PathRecorder> &recorder) {
  const DWORD self_pid = ::GetCurrentProcessId();
  fs->SetHook(
      FsOp::kCreate, [recorder, self_pid](const OpContext &ctx, NTSTATUS *) {
        if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid) {
          recorder->Record(ctx.normalized_path);
        }
        return false;
      });
}

bool MountNetworkShare(ScopedMount *mount,
                       const std::shared_ptr<ControllableFs> &fs,
                       const std::wstring &unc_name, DWORD timeout_ms,
                       std::string *error) {
  MountConfig cfg;
  cfg.kind = MountKind::kDriveLetter;
  cfg.extra_options = DOKAN_OPTION_NETWORK;
  cfg.unc_name = unc_name;
  return mount->Mount(fs, cfg, error) &&
         WaitForDispatchReady(fs, *mount, timeout_ms, error);
}

auto OpenDirectory(std::wstring_view path) {
  return CreateWin32File(path, FILE_READ_ATTRIBUTES, kShareAll, OPEN_EXISTING,
                         FILE_FLAG_BACKUP_SEMANTICS);
}

// Verifies MUP query-path matching and prefix stripping match UNC share names
// only at path component boundaries in both mount orders and across casing.
TEST(UncRoutingSuite, SharePrefixDoesNotStealLongerSiblingShare) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  for (bool mount_short_first : {true, false}) {
    SCOPED_TRACE(mount_short_first ? "short-then-long" : "long-then-short");
    const std::wstring srv =
        MakeUniqueUncServer(mount_short_first ? L"s" : L"l");
    const std::wstring short_unc = srv + L"\\docs";
    const std::wstring long_unc = srv + L"\\docs-2";

    auto fs_short = ControllableFs::Create(L"UncShort");
    auto fs_long = ControllableFs::Create(L"UncLong");
    fs_short->SeedFile(L"\\probe.txt", ToBytes("short"));
    fs_long->SeedFile(L"\\probe.txt", ToBytes("long"));

    auto rec_short = std::make_shared<PathRecorder>();
    auto rec_long = std::make_shared<PathRecorder>();

    ScopedMount m_short;
    ScopedMount m_long;
    std::string error;
    if (mount_short_first) {
      ASSERT_TRUE(
          MountNetworkShare(&m_short, fs_short, short_unc, timeout_ms, &error))
          << error;
      ASSERT_TRUE(
          MountNetworkShare(&m_long, fs_long, long_unc, timeout_ms, &error))
          << error;
    } else {
      ASSERT_TRUE(
          MountNetworkShare(&m_long, fs_long, long_unc, timeout_ms, &error))
          << error;
      ASSERT_TRUE(
          MountNetworkShare(&m_short, fs_short, short_unc, timeout_ms, &error))
          << error;
    }

    // Install after MountNetworkShare; WaitForDispatchReady resets
    // FsOp::kCreate.
    AttachCreateRecorder(fs_short, rec_short);
    AttachCreateRecorder(fs_long, rec_long);

    auto long_res = ReadFileContents(L"\\" + long_unc + L"\\probe.txt");
    ASSERT_TRUE(long_res.ok()) << "err=" << FormatWin32Error(long_res.error)
                               << " short_seen=" << rec_short->Format()
                               << " long_seen=" << rec_long->Format();
    EXPECT_EQ(*long_res.value, "long");
    EXPECT_FALSE(rec_short->Contains(L"\\-2\\PROBE.TXT"))
        << "short_seen=" << rec_short->Format();
    EXPECT_FALSE(rec_short->Contains(L"\\PROBE.TXT"))
        << "short_seen=" << rec_short->Format();

    auto short_res = ReadFileContents(L"\\" + short_unc + L"\\probe.txt");
    ASSERT_TRUE(short_res.ok()) << "err=" << FormatWin32Error(short_res.error);
    EXPECT_EQ(*short_res.value, "short");

    // Case-insensitive UNC lookup for both sibling shares.
    auto long_upper =
        ReadFileContents(L"\\" + ToUpperAscii(long_unc) + L"\\probe.txt");
    ASSERT_TRUE(long_upper.ok())
        << "err=" << FormatWin32Error(long_upper.error);
    EXPECT_EQ(*long_upper.value, "long");
    auto short_upper =
        ReadFileContents(L"\\" + ToUpperAscii(short_unc) + L"\\probe.txt");
    ASSERT_TRUE(short_upper.ok())
        << "err=" << FormatWin32Error(short_upper.error);
    EXPECT_EQ(*short_upper.value, "short");

    // Exact share roots resolve to "\" on each respective volume.
    rec_short->Clear();
    rec_long->Clear();
    auto long_root = OpenDirectory(L"\\" + long_unc);
    ASSERT_TRUE(long_root.ok()) << "err=" << FormatWin32Error(long_root.error);
    EXPECT_TRUE(rec_long->Contains(L"\\"))
        << "long_seen=" << rec_long->Format();
    EXPECT_FALSE(rec_short->Contains(L"\\-2"))
        << "short_seen=" << rec_short->Format();

    auto short_root = OpenDirectory(L"\\" + short_unc);
    ASSERT_TRUE(short_root.ok())
        << "err=" << FormatWin32Error(short_root.error);
    EXPECT_TRUE(rec_short->Contains(L"\\"))
        << "short_seen=" << rec_short->Format();

    long_root.value->reset();
    short_root.value->reset();
    ASSERT_TRUE(m_long.Unmount(timeout_ms, &error)) << error;
    ASSERT_TRUE(m_short.Unmount(timeout_ms, &error)) << error;
  }
}

// Verifies DokanStripUncPrefix (sys/network.c, called from sys/create.c) leaves
// a path intact when a drive-letter open only shares a non-boundary prefix with
// Dcb->UNCName, and strips it cleanly on a boundary (including
// trailing-backslash UNCName).
TEST(UncRoutingSuite, DirectDriveOpenRespectsUncPrefixBoundary) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const std::wstring srv = MakeUniqueUncServer(L"d");
  const std::wstring unc_name = srv + L"\\docs";
  const std::wstring rel_srv = srv.substr(1);

  auto fs = ControllableFs::Create(L"UncStrip");
  fs->SeedDirectory(srv);
  fs->SeedDirectory(srv + L"\\docs-2");
  fs->SeedFile(srv + L"\\docs-2\\probe.txt", ToBytes("direct-sibling"));
  fs->SeedFile(L"\\probe.txt", ToBytes("stripped-root"));

  auto rec = std::make_shared<PathRecorder>();
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(MountNetworkShare(&mount, fs, unc_name, timeout_ms, &error))
      << error;
  AttachCreateRecorder(fs, rec);

  auto sib_res = ReadFileContents(mount.Path(rel_srv + L"\\docs-2\\probe.txt"));
  ASSERT_TRUE(sib_res.ok())
      << "err=" << FormatWin32Error(sib_res.error) << " seen=" << rec->Format();
  EXPECT_EQ(*sib_res.value, "direct-sibling");
  EXPECT_TRUE(rec->Contains(ToUpperAscii(srv + L"\\docs-2\\probe.txt")))
      << "seen=" << rec->Format();
  EXPECT_FALSE(rec->Contains(L"\\-2\\PROBE.TXT")) << "seen=" << rec->Format();

  rec->Clear();
  auto root_res = ReadFileContents(mount.Path(rel_srv + L"\\docs\\probe.txt"));
  ASSERT_TRUE(root_res.ok()) << "err=" << FormatWin32Error(root_res.error)
                             << " seen=" << rec->Format();
  EXPECT_EQ(*root_res.value, "stripped-root");
  EXPECT_TRUE(rec->Contains(L"\\PROBE.TXT")) << "seen=" << rec->Format();

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;

  // Trailing-backslash UNCName still rejects non-boundary siblings and routes
  // a matching path to the volume root (exact leading-backslash preservation is
  // covered in tests/sys_core/path_rules_test.cpp because OpContext
  // normalizes).
  const std::wstring srv2 = MakeUniqueUncServer(L"t");
  const std::wstring unc_trailing = srv2 + L"\\docs\\";
  const std::wstring rel_srv2 = srv2.substr(1);
  auto fs2 = ControllableFs::Create(L"UncStripTrail");
  fs2->SeedDirectory(srv2);
  fs2->SeedDirectory(srv2 + L"\\docs-2");
  fs2->SeedFile(srv2 + L"\\docs-2\\probe.txt", ToBytes("trail-sibling"));
  fs2->SeedFile(L"\\probe.txt", ToBytes("trail-root"));
  auto rec2 = std::make_shared<PathRecorder>();

  ScopedMount mount2;
  ASSERT_TRUE(MountNetworkShare(&mount2, fs2, unc_trailing, timeout_ms, &error))
      << error;
  AttachCreateRecorder(fs2, rec2);

  auto trail_sib =
      ReadFileContents(mount2.Path(rel_srv2 + L"\\docs-2\\probe.txt"));
  ASSERT_TRUE(trail_sib.ok()) << "err=" << FormatWin32Error(trail_sib.error)
                              << " seen=" << rec2->Format();
  EXPECT_EQ(*trail_sib.value, "trail-sibling");
  EXPECT_TRUE(rec2->Contains(ToUpperAscii(srv2 + L"\\docs-2\\probe.txt")))
      << "seen=" << rec2->Format();

  rec2->Clear();
  auto trail_root =
      ReadFileContents(mount2.Path(rel_srv2 + L"\\docs\\probe.txt"));
  ASSERT_TRUE(trail_root.ok()) << "err=" << FormatWin32Error(trail_root.error)
                               << " seen=" << rec2->Format();
  EXPECT_EQ(*trail_root.value, "trail-root");
  EXPECT_TRUE(rec2->Contains(L"\\PROBE.TXT")) << "seen=" << rec2->Format();

  rec2->Clear();
  auto trail_unc_dir = OpenDirectory(L"\\" + srv2 + L"\\docs");
  ASSERT_TRUE(trail_unc_dir.ok())
      << "err=" << FormatWin32Error(trail_unc_dir.error)
      << " seen=" << rec2->Format();
  EXPECT_TRUE(rec2->Contains(L"\\")) << "seen=" << rec2->Format();
  trail_unc_dir.value->reset();

  // DokanAppendNetworkNamePrefix must also trim the trailing backslash so
  // FileNameInformation does not emit a doubled separator
  // (\srv\docs\\probe.txt).
  auto trail_unc_file =
      CreateWin32File(L"\\" + srv2 + L"\\docs\\probe.txt", FILE_READ_ATTRIBUTES,
                      kShareAll, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_TRUE(trail_unc_file.ok())
      << "err=" << FormatWin32Error(trail_unc_file.error);
  auto name_info = QueryFileNameInfo(trail_unc_file.value->get());
  ASSERT_TRUE(name_info.ok()) << FormatNtStatus(name_info.status);
  EXPECT_TRUE(EqualsIgnoreCase(*name_info.value, srv2 + L"\\docs\\probe.txt"))
      << "name_info=" << WideToUtf8(*name_info.value);
  trail_unc_file.value->reset();

  ASSERT_TRUE(mount2.Unmount(timeout_ms, &error)) << error;
}

// Verifies an unmounted longer sibling share or shorter share prefix is never
// routed into the mounted share.
TEST(UncRoutingSuite, UnmountedSiblingAndPrefixSharesNotClaimed) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const std::wstring srv = MakeUniqueUncServer(L"u");
  const std::wstring short_unc = srv + L"\\docs";

  auto fs = ControllableFs::Create(L"UncOnly");
  fs->SeedFile(L"\\probe.txt", ToBytes("only"));
  auto rec = std::make_shared<PathRecorder>();
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(MountNetworkShare(&mount, fs, short_unc, timeout_ms, &error))
      << error;
  AttachCreateRecorder(fs, rec);

  for (const std::wstring &bad_share : {srv + L"\\docs-2", srv + L"\\do"}) {
    rec->Clear();
    const auto start = std::chrono::steady_clock::now();
    const auto res = ReadFileContents(L"\\" + bad_share + L"\\probe.txt");
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start)
            .count();
    EXPECT_FALSE(res.ok()) << "share=" << WideToUtf8(bad_share)
                           << " data=" << (res.value ? *res.value : "");
    EXPECT_FALSE(rec->Contains(L"\\-2\\PROBE.TXT"))
        << "share=" << WideToUtf8(bad_share) << " seen=" << rec->Format()
        << " err=" << FormatWin32Error(res.error)
        << " elapsed_ms=" << elapsed_ms;
    EXPECT_FALSE(rec->Contains(L"\\PROBE.TXT"))
        << "share=" << WideToUtf8(bad_share) << " seen=" << rec->Format()
        << " err=" << FormatWin32Error(res.error)
        << " elapsed_ms=" << elapsed_ms;
    EXPECT_FALSE(rec->Contains(ToUpperAscii(bad_share + L"\\probe.txt")))
        << "share=" << WideToUtf8(bad_share) << " seen=" << rec->Format()
        << " err=" << FormatWin32Error(res.error)
        << " elapsed_ms=" << elapsed_ms;
  }

  // Strictly shorter share root (PathLengthBytes < UNCName->Length) must not
  // be claimed with an oversized LengthAccepted or routed to "\".
  rec->Clear();
  {
    auto short_dir = OpenDirectory(L"\\" + srv + L"\\do");
    EXPECT_FALSE(short_dir.ok());
    if (short_dir.ok()) {
      short_dir.value->reset();
    }
    EXPECT_FALSE(rec->Contains(ToUpperAscii(srv + L"\\do")))
        << "seen=" << rec->Format();
    EXPECT_FALSE(rec->Contains(L"\\")) << "seen=" << rec->Format();
  }

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;

  // All-backslash UNCName values must never wildcard-claim another share's MUP
  // query path.
  for (const wchar_t *bad_unc : {L"\\", L"\\\\"}) {
    SCOPED_TRACE(WideToUtf8(bad_unc));
    const std::wstring srv_ok = MakeUniqueUncServer(L"w");
    auto fs_bad = ControllableFs::Create(L"UncAllSlash");
    auto rec_bad = std::make_shared<PathRecorder>();
    ScopedMount m_bad;
    std::string bad_err;
    ASSERT_TRUE(
        MountNetworkShare(&m_bad, fs_bad, bad_unc, timeout_ms, &bad_err))
        << bad_err;
    AttachCreateRecorder(fs_bad, rec_bad);

    auto fs_ok = ControllableFs::Create(L"UncVictim");
    fs_ok->SeedFile(L"\\probe.txt", ToBytes("victim"));
    ScopedMount m_ok;
    ASSERT_TRUE(
        MountNetworkShare(&m_ok, fs_ok, srv_ok + L"\\docs", timeout_ms, &error))
        << error;
    auto victim_res = ReadFileContents(L"\\" + srv_ok + L"\\docs\\probe.txt");
    EXPECT_TRUE(victim_res.ok()) << "err=" << FormatWin32Error(victim_res.error)
                                 << " bad_seen=" << rec_bad->Format();
    if (victim_res.ok()) {
      EXPECT_EQ(*victim_res.value, "victim");
    }
    const std::wstring upper_srv = ToUpperAscii(srv_ok);
    for (const auto &seen : rec_bad->Snapshot()) {
      EXPECT_EQ(seen.find(upper_srv), std::wstring::npos)
          << "bad_seen=" << rec_bad->Format();
    }
    ASSERT_TRUE(m_ok.Unmount(timeout_ms, &error)) << error;
    ASSERT_TRUE(m_bad.Unmount(timeout_ms, &error)) << error;
  }
}

}  // namespace
}  // namespace dokan_driver_test
