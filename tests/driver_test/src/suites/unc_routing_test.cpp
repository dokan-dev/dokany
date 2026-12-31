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
#include "harness/dokan_loader.h"
#include "harness/gate.h"
#include "harness/mount_allocator.h"
#include "harness/raw_ioctl.h"
#include "harness/scoped_mount.h"
#include "harness/test_config.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/status.h"
#include "sys/public.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwctype>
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
using fstest::core::NtCreateFilePath;
using fstest::core::QueryFileNameInfo;
using fstest::core::ReadAllBytes;
using fstest::core::ReadFileContents;
using fstest::core::WideToUtf8;

// WDK ntifs.h IOCTL_REDIR_QUERY_PATH / IOCTL_REDIR_QUERY_PATH_EX (kernel-only).
constexpr DWORD kIoctlRedirQueryPath = CTL_CODE(
    FILE_DEVICE_NETWORK_FILE_SYSTEM, 99, METHOD_NEITHER, FILE_ANY_ACCESS);
constexpr DWORD kIoctlRedirQueryPathEx = CTL_CODE(
    FILE_DEVICE_NETWORK_FILE_SYSTEM, 100, METHOD_NEITHER, FILE_ANY_ACCESS);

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

// Keeps default UNC names short and distinct per subcase to avoid MUP's prefix
// cache retaining prior mount entries.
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

auto OpenDirectoryForRelative(std::wstring_view path) {
  return CreateWin32File(path, FILE_READ_ATTRIBUTES | FILE_TRAVERSE, kShareAll,
                         OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
}

struct MountPointInfoSnapshot {
  ULONG struct_size = 0;
  ULONG type = 0;
  ULONG session_id = 0;
  ULONG64 mount_options = 0;
  std::wstring mount_point;
  std::wstring unc_name;
  std::wstring device_name;
  PVOID reserved_ptr = nullptr;
};

bool FindMountPointInfoByDevice(std::wstring_view device_name,
                                MountPointInfoSnapshot *info_out,
                                bool unc_only = false) {
  const auto &api = GetDokanApi();
  if (!api.loaded()) {
    return false;
  }
  ULONG count = 0;
  const DOKAN_MOUNT_POINT_INFO *list =
      api.GetMountPointList(static_cast<BOOL>(unc_only), &count);
  if (list == nullptr) {
    return false;
  }
  bool found = false;
  const DOKAN_MOUNT_POINT_INFO *entry = list;
  for (ULONG i = 0; i < count && entry != nullptr;
       ++i, entry = DOKAN_NEXT_MOUNT_POINT_INFO(entry)) {
    if (EqualsIgnoreCase(entry->DeviceName, device_name)) {
      // Copy strings before releasing the single-allocation arena.
      info_out->struct_size = entry->StructSize;
      info_out->type = entry->Type;
      info_out->session_id = entry->SessionId;
      info_out->mount_options = entry->MountOptions;
      info_out->mount_point = entry->MountPoint;
      info_out->unc_name = entry->UNCName;
      info_out->device_name = entry->DeviceName;
      info_out->reserved_ptr = entry->ReservedPtr;
      found = true;
      break;
    }
  }
  api.ReleaseMountPointList(list);
  return found;
}

void ExpectRelativeReadMatches(HANDLE base_handle, std::wstring_view rel_path,
                               std::string_view expected_data,
                               std::wstring_view expected_backend_path,
                               std::wstring_view forbidden_backend_path,
                               std::wstring_view expected_name_info,
                               PathRecorder *rec) {
  rec->Clear();
  auto opened = NtCreateFilePath(
      rel_path, FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE, 0u,
      kShareAll, fstest::nt::kFileOpen,
      fstest::nt::kFileNonDirectoryFile |
          fstest::nt::kFileSynchronousIoNonalert,
      base_handle);
  ASSERT_EQ(opened.status, STATUS_SUCCESS)
      << "rel=" << WideToUtf8(rel_path)
      << " status=" << FormatNtStatus(opened.status)
      << " seen=" << rec->Format();
  ASSERT_TRUE(opened.value.has_value());

  auto data = ReadAllBytes(opened.value->get());
  ASSERT_TRUE(data.ok()) << "rel=" << WideToUtf8(rel_path)
                         << " err=" << FormatWin32Error(data.error);
  EXPECT_EQ(*data.value, expected_data) << "rel=" << WideToUtf8(rel_path);
  EXPECT_TRUE(rec->Contains(ToUpperAscii(expected_backend_path)))
      << "rel=" << WideToUtf8(rel_path) << " seen=" << rec->Format();
  EXPECT_FALSE(rec->Contains(ToUpperAscii(forbidden_backend_path)))
      << "rel=" << WideToUtf8(rel_path) << " seen=" << rec->Format();

  auto name_info = QueryFileNameInfo(opened.value->get());
  ASSERT_TRUE(name_info.ok()) << FormatNtStatus(name_info.status);
  EXPECT_TRUE(EqualsIgnoreCase(*name_info.value, expected_name_info))
      << "name_info=" << WideToUtf8(*name_info.value)
      << " expected=" << WideToUtf8(expected_name_info);
}

void ExpectUserModeQueryPathIoctlsRejected(HANDLE handle,
                                           std::wstring_view unc_name,
                                           DWORD timeout_ms) {
  constexpr ULONG kSentinel = 0xDEADBEEFu;
  // 64-bit FIELD_OFFSET(QUERY_PATH_REQUEST, FilePathName) is 16 and
  // sizeof(QUERY_PATH_REQUEST_EX) is 80.
  constexpr size_t kQueryPathOffset = 16u;
  const size_t unc_bytes = unc_name.size() * sizeof(wchar_t);
  std::vector<uint8_t> matching_req(kQueryPathOffset + unc_bytes, 0u);
  const ULONG unc_len_u32 = static_cast<ULONG>(unc_bytes);
  std::memcpy(matching_req.data(), &unc_len_u32, sizeof(unc_len_u32));
  if (unc_bytes > 0u) {
    std::memcpy(matching_req.data() + kQueryPathOffset, unc_name.data(),
                unc_bytes);
  }

  std::array<uint8_t, 18> short_req{};
  const ULONG short_len_u32 = static_cast<ULONG>(sizeof(wchar_t));
  const wchar_t slash = L'\\';
  std::memcpy(short_req.data(), &short_len_u32, sizeof(short_len_u32));
  std::memcpy(short_req.data() + kQueryPathOffset, &slash, sizeof(slash));

  std::array<uint8_t, 80> ex_req{};

  for (const DWORD code : {kIoctlRedirQueryPath, kIoctlRedirQueryPathEx}) {
    SCOPED_TRACE(code == kIoctlRedirQueryPath ? "IOCTL_REDIR_QUERY_PATH"
                                              : "IOCTL_REDIR_QUERY_PATH_EX");
    const FsctlOutcome empty_out = SendNtDeviceIoctlBounded(
        handle, code, nullptr, 0u, nullptr, 0u, timeout_ms);
    EXPECT_FALSE(empty_out.timed_out);
    EXPECT_EQ(empty_out.status, STATUS_INVALID_DEVICE_REQUEST)
        << FormatNtStatus(empty_out.status);
    EXPECT_EQ(empty_out.information, 0u);

    const void *in_buf = ex_req.data();
    ULONG in_size = static_cast<ULONG>(ex_req.size());
    if (code == kIoctlRedirQueryPath) {
      in_buf = matching_req.data();
      in_size = static_cast<ULONG>(matching_req.size());
    }
    ULONG accepted = kSentinel;
    const FsctlOutcome buf_out = SendNtDeviceIoctlBounded(
        handle, code, in_buf, in_size, &accepted,
        static_cast<ULONG>(sizeof(accepted)), timeout_ms);
    EXPECT_FALSE(buf_out.timed_out);
    EXPECT_EQ(buf_out.status, STATUS_INVALID_DEVICE_REQUEST)
        << FormatNtStatus(buf_out.status);
    EXPECT_EQ(buf_out.information, 0u);
    EXPECT_EQ(accepted, kSentinel);
  }

  ULONG short_accepted = kSentinel;
  const FsctlOutcome short_out = SendNtDeviceIoctlBounded(
      handle, kIoctlRedirQueryPath, short_req.data(),
      static_cast<ULONG>(short_req.size()), &short_accepted,
      static_cast<ULONG>(sizeof(short_accepted)), timeout_ms);
  EXPECT_FALSE(short_out.timed_out);
  EXPECT_EQ(short_out.status, STATUS_INVALID_DEVICE_REQUEST)
      << FormatNtStatus(short_out.status);
  EXPECT_EQ(short_out.information, 0u);
  EXPECT_EQ(short_accepted, kSentinel);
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

// Verifies FCB-relative opens on a network mount are not stripped a second time
// when the composed volume-relative path starts with Dcb->UNCName.
TEST(UncRoutingSuite, RelativeOpenMatchingUncPrefixIsNotDoubleStripped) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const std::wstring srv = MakeUniqueUncServer(L"r");
  const std::wstring unc_name = srv + L"\\sh";
  const std::wstring rel_srv = srv.substr(1);
  const std::wstring nested_backend = unc_name + L"\\foo.txt";
  const std::wstring nested_name_info = unc_name + nested_backend;

  auto fs = ControllableFs::Create(L"UncRelNoStrip");
  fs->SeedDirectory(srv);
  fs->SeedDirectory(unc_name);
  fs->SeedFile(nested_backend, ToBytes("nested-unc"));
  fs->SeedFile(L"\\foo.txt", ToBytes("root-unc"));

  auto rec = std::make_shared<PathRecorder>();
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(MountNetworkShare(&mount, fs, unc_name, timeout_ms, &error))
      << error;
  AttachCreateRecorder(fs, rec);

  // Absolute UNC open \\srv\sh\srv\sh\foo.txt strips the leading share prefix
  // once and reaches \srv\sh\foo.txt.
  rec->Clear();
  const std::wstring abs_nested_unc = L"\\" + unc_name + nested_backend;
  auto abs_res = ReadFileContents(abs_nested_unc);
  ASSERT_TRUE(abs_res.ok())
      << "err=" << FormatWin32Error(abs_res.error) << " seen=" << rec->Format();
  EXPECT_EQ(*abs_res.value, "nested-unc");
  EXPECT_TRUE(rec->Contains(ToUpperAscii(nested_backend)))
      << "seen=" << rec->Format();
  EXPECT_FALSE(rec->Contains(L"\\FOO.TXT")) << "seen=" << rec->Format();

  // Relative open of srv\sh\foo.txt from the UNC share root handle.
  auto unc_root = OpenDirectoryForRelative(L"\\" + unc_name);
  ASSERT_TRUE(unc_root.ok()) << "err=" << FormatWin32Error(unc_root.error);
  {
    SCOPED_TRACE("from_unc_root");
    ASSERT_NO_FATAL_FAILURE(ExpectRelativeReadMatches(
        unc_root.value->get(), rel_srv + L"\\sh\\foo.txt", "nested-unc",
        nested_backend, L"\\foo.txt", nested_name_info, rec.get()));
  }

  // Relative open of exact srv\sh directory from the UNC share root handle.
  rec->Clear();
  auto rel_dir = NtCreateFilePath(
      rel_srv + L"\\sh", FILE_READ_ATTRIBUTES | SYNCHRONIZE, 0u, kShareAll,
      fstest::nt::kFileOpen,
      fstest::nt::kFileDirectoryFile | fstest::nt::kFileOpenForBackupIntent |
          fstest::nt::kFileSynchronousIoNonalert,
      unc_root.value->get());
  ASSERT_EQ(rel_dir.status, STATUS_SUCCESS)
      << FormatNtStatus(rel_dir.status) << " seen=" << rec->Format();
  ASSERT_TRUE(rel_dir.value.has_value());
  EXPECT_TRUE(rec->Contains(ToUpperAscii(unc_name)))
      << "seen=" << rec->Format();
  auto rel_dir_name = QueryFileNameInfo(rel_dir.value->get());
  ASSERT_TRUE(rel_dir_name.ok()) << FormatNtStatus(rel_dir_name.status);
  EXPECT_TRUE(EqualsIgnoreCase(*rel_dir_name.value, unc_name + unc_name))
      << "name_info=" << WideToUtf8(*rel_dir_name.value);
  rel_dir.value.reset();
  unc_root.value.reset();

  // Relative open of srv\sh\foo.txt from the drive-letter root handle.
  auto drive_root = OpenDirectoryForRelative(mount.mount_point());
  ASSERT_TRUE(drive_root.ok()) << "err=" << FormatWin32Error(drive_root.error);
  {
    SCOPED_TRACE("from_drive_root");
    ASSERT_NO_FATAL_FAILURE(ExpectRelativeReadMatches(
        drive_root.value->get(), rel_srv + L"\\sh\\foo.txt", "nested-unc",
        nested_backend, L"\\foo.txt", nested_name_info, rec.get()));
  }
  drive_root.value.reset();

  // Relative open of sh\foo.txt from \srv and foo.txt from \srv\sh (where the
  // composed name matches Dcb->UNCName across the base/leaf boundary).
  auto srv_dir = OpenDirectoryForRelative(L"\\" + unc_name + srv);
  ASSERT_TRUE(srv_dir.ok()) << "err=" << FormatWin32Error(srv_dir.error);
  {
    SCOPED_TRACE("from_srv_subdir");
    ASSERT_NO_FATAL_FAILURE(ExpectRelativeReadMatches(
        srv_dir.value->get(), L"sh\\foo.txt", "nested-unc", nested_backend,
        L"\\foo.txt", nested_name_info, rec.get()));
  }
  srv_dir.value.reset();

  auto sh_dir = OpenDirectoryForRelative(L"\\" + unc_name + unc_name);
  ASSERT_TRUE(sh_dir.ok()) << "err=" << FormatWin32Error(sh_dir.error);
  {
    SCOPED_TRACE("from_sh_subdir");
    ASSERT_NO_FATAL_FAILURE(ExpectRelativeReadMatches(
        sh_dir.value->get(), L"foo.txt", "nested-unc", nested_backend,
        L"\\foo.txt", nested_name_info, rec.get()));
  }
  sh_dir.value.reset();

  // Empty-name reopen of \srv\sh\foo.txt must stay on \srv\sh\foo.txt.
  auto file_h = CreateWin32File(abs_nested_unc, FILE_READ_ATTRIBUTES, kShareAll,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_TRUE(file_h.ok()) << "err=" << FormatWin32Error(file_h.error);
  {
    SCOPED_TRACE("empty_name_reopen");
    ASSERT_NO_FATAL_FAILURE(ExpectRelativeReadMatches(
        file_h.value->get(), L"", "nested-unc", nested_backend, L"\\foo.txt",
        nested_name_info, rec.get()));
  }
  file_h.value.reset();

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

void ExpectCreateFileSystemRejectsUncCase(MountKind kind, ULONG64 options,
                                          const std::wstring &unc_name,
                                          DWORD timeout_ms) {
  MountSlot slot;
  std::string error;
  if (kind == MountKind::kDriveLetter) {
    ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  } else {
    ASSERT_TRUE(MountSlot::ReserveJunctionDir(&slot, &error)) << error;
  }
  SlotAbandonGuard slot_guard(&slot);

  struct PinnedState {
    std::shared_ptr<ControllableFs> fs;
    DOKAN_OPERATIONS ops{};
    DOKAN_OPTIONS opts{};
    std::wstring mp;
    std::wstring unc;
  };
  auto state = std::make_unique<PinnedState>();
  state->fs = ControllableFs::Create(L"RejectUnusedUnc");
  state->ops = state->fs->BuildOperations();
  state->mp = slot.mount_point();
  state->unc = unc_name;
  state->opts.StructSize = sizeof(state->opts);
  state->opts.Version = DOKAN_VERSION;
  state->opts.Options = options;
  state->opts.GlobalContext =
      static_cast<ULONG64>(reinterpret_cast<uintptr_t>(&state->fs));
  state->opts.MountPoint = state->mp.c_str();
  state->opts.UNCName = state->unc.c_str();
  state->opts.AllocationUnitSize = 4096;
  state->opts.SectorSize = 512;

  const auto &api = GetDokanApi();
  DOKAN_HANDLE handle = nullptr;
  ::SetLastError(ERROR_SUCCESS);
  const int rc = api.CreateFileSystem(&state->opts, &state->ops, &handle);
  const DWORD last_err = ::GetLastError();
  if (rc == DOKAN_SUCCESS && handle != nullptr) {
    const bool removed = api.RemoveMountPoint(state->mp.c_str()) != FALSE;
    const DWORD wait_ms = removed ? timeout_ms : 0u;
    if (api.WaitForFileSystemClosed(handle, wait_ms) == WAIT_OBJECT_0) {
      api.CloseHandle(handle);
    } else {
      MarkMountAbandoned();
      static_cast<void>(state.release());
    }
    FAIL() << "DokanCreateFileSystem unexpectedly succeeded";
  }
  EXPECT_EQ(rc, DOKAN_MOUNT_POINT_ERROR);
  EXPECT_EQ(handle, nullptr);
  EXPECT_EQ(state->opts.Options, options);
  EXPECT_EQ(last_err, static_cast<DWORD>(ERROR_INVALID_PARAMETER));
  if (WaitUntilMountAbsent(slot.mount_point(), timeout_ms)) {
    slot_guard.Disarm();
  }
}

// Verifies DokanCreateFileSystem rejects non-network disk and directory mounts
// carrying a non-empty UNCName as well as directory mounts requesting
// DOKAN_OPTION_NETWORK (without mutating caller Options), and that valid local
// disk and directory mounts never strip UNC-shaped create paths and reject
// user-mode IOCTL_REDIR_QUERY_PATH(_EX).
TEST(UncRoutingSuite, LocalAndDirectoryMountRejectsUncNameAndDoesNotStrip) {
  struct RejectCase {
    const char *label;
    MountKind kind;
    ULONG64 options;
  };
  constexpr RejectCase kRejectCases[] = {
      {"disk_drive_with_unc", MountKind::kDriveLetter, 0u},
      {"junction_dir_with_unc", MountKind::kJunction, 0u},
      {"junction_dir_network_with_unc", MountKind::kJunction,
       DOKAN_OPTION_NETWORK},
  };

  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  for (const RejectCase &tc : kRejectCases) {
    SCOPED_TRACE(tc.label);
    const std::wstring unc_name = MakeUniqueUncServer(L"r") + L"\\sh";
    ASSERT_NO_FATAL_FAILURE(ExpectCreateFileSystemRejectsUncCase(
        tc.kind, tc.options, unc_name, timeout_ms));
  }

  struct MountCase {
    const char *label;
    MountKind kind;
  };
  constexpr MountCase kCases[] = {
      {"disk_drive", MountKind::kDriveLetter},
      {"junction_dir", MountKind::kJunction},
  };

  for (const MountCase &tc : kCases) {
    SCOPED_TRACE(tc.label);
    const std::wstring srv = MakeUniqueUncServer(L"n");
    const std::wstring unc_name = srv + L"\\sh";
    const std::wstring rel_srv = srv.substr(1);
    const std::wstring nested_backend = unc_name + L"\\foo.txt";

    auto fs = ControllableFs::Create(L"LocalNoUnc");
    fs->SeedDirectory(srv);
    fs->SeedDirectory(unc_name);
    fs->SeedFile(nested_backend, ToBytes("nested-local"));
    fs->SeedFile(L"\\foo.txt", ToBytes("root-local"));

    MountConfig cfg;
    cfg.kind = tc.kind;

    ScopedMount mount;
    std::string error;
    ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
    ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

    std::wstring device_name;
    ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &device_name, &error))
        << error;
    MountPointInfoSnapshot info{};
    ASSERT_TRUE(FindMountPointInfoByDevice(device_name, &info))
        << "device=" << WideToUtf8(device_name);
    EXPECT_EQ(info.struct_size,
              static_cast<ULONG>(sizeof(DOKAN_MOUNT_POINT_INFO)));
    EXPECT_EQ(info.reserved_ptr, nullptr);
    EXPECT_EQ(info.type, static_cast<ULONG>(DOKAN_DISK_FILE_SYSTEM));
    EXPECT_TRUE(info.unc_name.empty())
        << "stored_unc=" << WideToUtf8(info.unc_name);

    auto rec = std::make_shared<PathRecorder>();
    AttachCreateRecorder(fs, rec);

    auto file_res = ReadFileContents(mount.Path(rel_srv + L"\\sh\\foo.txt"));
    ASSERT_TRUE(file_res.ok()) << "err=" << FormatWin32Error(file_res.error)
                               << " seen=" << rec->Format();
    EXPECT_EQ(*file_res.value, "nested-local");
    EXPECT_TRUE(rec->Contains(ToUpperAscii(nested_backend)))
        << "seen=" << rec->Format();
    EXPECT_FALSE(rec->Contains(L"\\FOO.TXT")) << "seen=" << rec->Format();

    rec->Clear();
    auto dir_res = OpenDirectory(mount.Path(rel_srv + L"\\sh"));
    ASSERT_TRUE(dir_res.ok()) << "err=" << FormatWin32Error(dir_res.error)
                              << " seen=" << rec->Format();
    EXPECT_TRUE(rec->Contains(ToUpperAscii(unc_name)))
        << "seen=" << rec->Format();
    auto dir_name = QueryFileNameInfo(dir_res.value->get());
    ASSERT_TRUE(dir_name.ok()) << FormatNtStatus(dir_name.status);
    EXPECT_TRUE(EqualsIgnoreCase(*dir_name.value, unc_name))
        << "name_info=" << WideToUtf8(*dir_name.value);
    dir_res.value.reset();

    const std::wstring device_nt = KernelDeviceToNtPath(device_name);
    auto disk_dev = OpenNtObject(device_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                 kShareAll, 0u);
    ASSERT_TRUE(disk_dev.ok()) << FormatNtStatus(disk_dev.status);
    ExpectUserModeQueryPathIoctlsRejected(disk_dev.value->get(), unc_name,
                                          timeout_ms);
    disk_dev.value.reset();

    auto vol_dev = OpenNtObject(
        device_nt, FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        kShareAll, 0u);
    ASSERT_TRUE(vol_dev.ok()) << FormatNtStatus(vol_dev.status);
    ExpectUserModeQueryPathIoctlsRejected(vol_dev.value->get(), unc_name,
                                          timeout_ms);
    vol_dev.value.reset();

    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  }
}

// Verifies rooted relative opens against an FO_DIRECT_DEVICE_OPEN handle on a
// network mount (where DokanResolveRelatedCreateFileName leaves RelatedFileName
// NULL) still strip Dcb->UNCName once on a component boundary, and that
// user-mode IOCTL_REDIR_QUERY_PATH(_EX) remains rejected.
TEST(UncRoutingSuite, DirectDeviceRelativeUncOpenStillStrips) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const std::wstring srv = MakeUniqueUncServer(L"p");
  const std::wstring unc_name = srv + L"\\sh";
  const std::wstring nested_backend = unc_name + L"\\foo.txt";
  const std::wstring sibling_backend = srv + L"\\sh-2\\foo.txt";

  auto fs = ControllableFs::Create(L"UncDirectRel");
  fs->SeedDirectory(srv);
  fs->SeedDirectory(unc_name);
  fs->SeedDirectory(srv + L"\\sh-2");
  fs->SeedFile(nested_backend, ToBytes("nested-unc"));
  fs->SeedFile(sibling_backend, ToBytes("sibling-unc"));
  fs->SeedFile(L"\\foo.txt", ToBytes("stripped-root"));

  auto rec = std::make_shared<PathRecorder>();
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(MountNetworkShare(&mount, fs, unc_name, timeout_ms, &error))
      << error;
  AttachCreateRecorder(fs, rec);

  std::wstring device_name;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &device_name, &error))
      << error;
  const std::wstring device_nt = KernelDeviceToNtPath(device_name);

  // Metadata-only bare open sets FO_DIRECT_DEVICE_OPEN (omit
  // FILE_DIRECTORY_FILE because the named network device is volDeviceObject and
  // passes through DokanCoreValidateVolumeOpen).
  auto dev_direct = OpenNtObject(device_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                 kShareAll, 0u);
  ASSERT_TRUE(dev_direct.ok()) << FormatNtStatus(dev_direct.status);

  // Data-access bare open does not carry FO_DIRECT_DEVICE_OPEN and must reject
  // rooted relative opens with STATUS_INVALID_PARAMETER.
  auto dev_data = OpenNtObject(
      device_nt, FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
      0u);
  ASSERT_TRUE(dev_data.ok()) << FormatNtStatus(dev_data.status);
  auto non_direct_rel = NtCreateFilePath(
      nested_backend, FILE_READ_ATTRIBUTES | SYNCHRONIZE, 0u, kShareAll,
      fstest::nt::kFileOpen, 0u, dev_data.value->get());
  EXPECT_EQ(non_direct_rel.status, STATUS_INVALID_PARAMETER)
      << FormatNtStatus(non_direct_rel.status);
  non_direct_rel.value.reset();

  {
    SCOPED_TRACE("direct_rel_strip_to_root_file");
    ASSERT_NO_FATAL_FAILURE(ExpectRelativeReadMatches(
        dev_direct.value->get(), nested_backend, "stripped-root", L"\\foo.txt",
        nested_backend, nested_backend, rec.get()));
  }
  {
    SCOPED_TRACE("direct_rel_strip_once_nested");
    ASSERT_NO_FATAL_FAILURE(ExpectRelativeReadMatches(
        dev_direct.value->get(), unc_name + nested_backend, "nested-unc",
        nested_backend, L"\\foo.txt", unc_name + nested_backend, rec.get()));
  }
  {
    SCOPED_TRACE("direct_rel_sibling_boundary");
    ASSERT_NO_FATAL_FAILURE(ExpectRelativeReadMatches(
        dev_direct.value->get(), sibling_backend, "sibling-unc",
        sibling_backend, L"\\-2\\foo.txt", unc_name + sibling_backend,
        rec.get()));
  }

  rec->Clear();
  auto root_rel = NtCreateFilePath(unc_name, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                   0u, kShareAll, fstest::nt::kFileOpen,
                                   fstest::nt::kFileDirectoryFile |
                                       fstest::nt::kFileOpenForBackupIntent |
                                       fstest::nt::kFileSynchronousIoNonalert,
                                   dev_direct.value->get());
  ASSERT_EQ(root_rel.status, STATUS_SUCCESS)
      << FormatNtStatus(root_rel.status) << " seen=" << rec->Format();
  ASSERT_TRUE(root_rel.value.has_value());
  EXPECT_TRUE(rec->Contains(L"\\")) << "seen=" << rec->Format();
  EXPECT_FALSE(rec->Contains(ToUpperAscii(unc_name)))
      << "seen=" << rec->Format();
  auto root_name = QueryFileNameInfo(root_rel.value->get());
  ASSERT_TRUE(root_name.ok()) << FormatNtStatus(root_name.status);
  EXPECT_TRUE(EqualsIgnoreCase(*root_name.value, unc_name + L"\\"))
      << "name_info=" << WideToUtf8(*root_name.value);
  root_rel.value.reset();

  {
    SCOPED_TRACE("ioctl_on_dev_direct");
    ExpectUserModeQueryPathIoctlsRejected(dev_direct.value->get(), unc_name,
                                          timeout_ms);
  }
  {
    SCOPED_TRACE("ioctl_on_dev_data");
    ExpectUserModeQueryPathIoctlsRejected(dev_data.value->get(), unc_name,
                                          timeout_ms);
  }

  dev_data.value.reset();
  dev_direct.value.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

constexpr UCHAR kIrpMjCreate = 0x00;
constexpr UCHAR kIrpMjClose = 0x02;
constexpr UCHAR kIrpMjCleanup = 0x12;
constexpr uint8_t kWirePoisonByte = 0xCCu;

std::wstring ExtractDriverInfoDeviceName(const EVENT_DRIVER_INFO &info) {
  size_t len = 0u;
  while (len < std::size(info.DeviceName) && info.DeviceName[len] != L'\0') {
    ++len;
  }
  return std::wstring(info.DeviceName, len);
}

bool FindRawMountByDeviceName(HANDLE global, const std::wstring &expected_dev,
                              DWORD timeout_ms, bool *found_out,
                              RawMountPointEntry *out) {
  return FindDecodedMountPointRaw(
      global, timeout_ms,
      [&expected_dev](const RawMountPointEntry &entry) {
        return entry.device_name == expected_dev;
      },
      found_out, out);
}

bool WaitUntilRawDeviceAbsent(HANDLE global, const std::wstring &expected_dev,
                              DWORD timeout_ms) {
  return WaitUntilRawMountAbsent(
      global, timeout_ms, [&expected_dev](const RawMountPointEntry &entry) {
        return entry.device_name == expected_dev;
      });
}

struct RawNetworkMountGuard {
  HANDLE global = nullptr;
  std::wstring device_nt;
  std::wstring mount_point;
  DWORD timeout_ms = 0;
  bool released = false;

  void ReleaseNow() {
    if (released) {
      return;
    }
    released = true;
    if (!device_nt.empty()) {
      auto dev = OpenNtObject(device_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                              kShareAll, 0u);
      if (dev.ok()) {
        static_cast<void>(SendFsctlBounded(dev.value->get(),
                                           FSCTL_EVENT_RELEASE, nullptr, 0,
                                           nullptr, 0, timeout_ms));
      }
    }
    if (!WaitUntilRawDeviceAbsent(global, device_nt, timeout_ms) &&
        !mount_point.empty()) {
      static_cast<void>(ReleaseMountByNameRaw(global, mount_point, timeout_ms));
      static_cast<void>(
          WaitUntilRawDeviceAbsent(global, device_nt, timeout_ms));
    }
  }

  ~RawNetworkMountGuard() { ReleaseNow(); }
};

bool DecodeCreateFileName(const uint8_t *frame, const EVENT_CONTEXT &ev,
                          std::wstring *name_out) {
  name_out->clear();
  const ULONG len = ev.Operation.Create.FileNameLength;
  const ULONG off = ev.Operation.Create.FileNameOffset;
  if (len == 0u) {
    return off == 0u;
  }
  if ((len % sizeof(WCHAR)) != 0u || off < ev.HeaderSize || off > ev.Length ||
      len > ev.Length - off) {
    return false;
  }
  name_out->assign(len / sizeof(WCHAR), L'\0');
  std::memcpy(name_out->data(), frame + off, len);
  return true;
}

void ReplyToRawUncEvent(HANDLE dev, const uint8_t *frame,
                        const EVENT_CONTEXT &ev, DWORD timeout_ms,
                        PathRecorder *recorder) {
  if (ev.SerialNumber == 0u || ev.MajorFunction == kIrpMjClose ||
      ev.MajorFunction == DOKAN_IRP_ORPHAN_CREATE) {
    return;
  }
  EVENT_INFORMATION reply{};
  reply.Length = sizeof(reply);
  reply.SerialNumber = ev.SerialNumber;
  reply.Flags = DOKAN_EVENT_INFO_NO_PULL;

  if (ev.MajorFunction == kIrpMjCreate) {
    std::wstring file_name;
    const bool decoded = DecodeCreateFileName(frame, ev, &file_name);
    if (decoded) {
      recorder->Record(file_name);
    }
    reply.Flags |= DOKAN_EVENT_INFO_CREATE_REPLY;
    if (decoded && (file_name.empty() || file_name == L"\\")) {
      reply.Status = STATUS_SUCCESS;
      reply.Context = 1u;
      reply.Operation.Create.Information =
          static_cast<ULONG>(fstest::nt::kFileOpened);
      reply.Operation.Create.Flags = DOKAN_CREATE_REPLY_DIRECTORY;
      std::vector<uint8_t> orphan_buf(DOKAN_EVENT_CONTEXT_V3_0_SIZE, 0u);
      static_cast<void>(
          SendFsctlBounded(dev, FSCTL_EVENT_PROCESS_N_PULL, &reply,
                           static_cast<ULONG>(sizeof(reply)), orphan_buf.data(),
                           static_cast<ULONG>(orphan_buf.size()), timeout_ms));
      return;
    }
    reply.Status = STATUS_OBJECT_NAME_NOT_FOUND;
    reply.Context = 0u;
    static_cast<void>(SendFsctlBounded(dev, FSCTL_EVENT_PROCESS_N_PULL, &reply,
                                       static_cast<ULONG>(sizeof(reply)),
                                       nullptr, 0u, timeout_ms));
    return;
  }

  reply.Status = (ev.MajorFunction == kIrpMjCleanup) ? STATUS_SUCCESS
                                                     : STATUS_NOT_IMPLEMENTED;
  static_cast<void>(SendFsctlBounded(dev, FSCTL_EVENT_PROCESS_N_PULL, &reply,
                                     static_cast<ULONG>(sizeof(reply)), nullptr,
                                     0u, timeout_ms));
}

void PumpRawUncEventsUntilDone(HANDLE dev, const std::atomic<bool> *done,
                               DWORD timeout_ms, PathRecorder *recorder) {
  std::vector<uint8_t> out_buf(EVENT_CONTEXT_MAX_SIZE, 0u);
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  while (!done->load(std::memory_order_acquire) &&
         ::GetTickCount64() < deadline) {
    EVENT_INFORMATION pull{};
    pull.Length = sizeof(pull);
    pull.SerialNumber = 0u;
    pull.PullEventTimeoutMs = 100u;
    const FsctlOutcome res =
        SendFsctlBounded(dev, FSCTL_EVENT_PROCESS_N_PULL, &pull,
                         static_cast<ULONG>(sizeof(pull)), out_buf.data(),
                         static_cast<ULONG>(out_buf.size()), timeout_ms);
    if (res.timed_out) {
      break;
    }
    if (res.status == STATUS_TIMEOUT ||
        (res.status == STATUS_SUCCESS && res.information == 0u)) {
      continue;
    }
    if (res.status != STATUS_SUCCESS || res.information > out_buf.size()) {
      break;
    }
    size_t off = 0u;
    while (res.information - off >= DOKAN_EVENT_CONTEXT_V3_0_SIZE) {
      EVENT_CONTEXT ev{};
      std::memcpy(&ev, out_buf.data() + off, DOKAN_EVENT_CONTEXT_V3_0_SIZE);
      if (ev.HeaderSize < DOKAN_EVENT_CONTEXT_V3_0_SIZE ||
          ev.HeaderSize > ev.Length || ev.Length > res.information - off) {
        break;
      }
      ReplyToRawUncEvent(dev, out_buf.data() + off, ev, timeout_ms, recorder);
      off += ev.Length;
    }
  }
}

struct UncProbeState {
  std::wstring path;
  std::atomic<bool> done{false};
  std::atomic<bool> opened{false};
  std::atomic<DWORD> win32_error{ERROR_SUCCESS};
};

// Verifies raw FSCTL_EVENT_START and FSCTL_EVENT_MOUNTPOINT_LIST support
// UNCName values beyond the legacy 64-WCHAR DOKAN_CONTROL cap up to 32766
// WCHARs (65532 bytes), route and strip a 120-WCHAR UNC prefix through MUP, and
// reject 32767-WCHAR UNCName with STATUS_NAME_TOO_LONG.
TEST(UncRoutingSuite, RawLongUncNameRoundTripsAndRoutesThroughMup) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto global = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
  ASSERT_TRUE(global.ok()) << FormatWin32Error(global.error);

  auto expected_drive_mp = [](const MountSlot &slot) {
    return std::wstring(L"\\DosDevices\\") +
           static_cast<wchar_t>(std::towupper(slot.mount_point()[0])) + L":";
  };

  // Subcase 1: 120-WCHAR UNCName (server <= 63, share <= 80) round-trips and
  // routes through MUP with its full prefix stripped before IRP_MJ_CREATE.
  {
    SCOPED_TRACE("unc_120_mup_routing");
    MountSlot slot;
    std::string error;
    ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
    SlotAbandonGuard slot_guard(&slot);

    const std::wstring srv_base = MakeUniqueUncServer(L"k");
    ASSERT_LT(srv_base.size(), 40u);
    const std::wstring srv =
        srv_base + std::wstring(50u - srv_base.size(), L'v');
    const std::wstring long_unc =
        srv + L"\\" + std::wstring(120u - srv.size() - 4u, L's') + L"END";
    ASSERT_EQ(long_unc.size(), 120u);

    RawEventStartParams params;
    params.device_type = DOKAN_NETWORK_FILE_SYSTEM;
    params.flags = DOKAN_EVENT_CURRENT_SESSION;
    params.mount_point = slot.mount_point();
    params.unc_name = long_unc;
    const std::vector<uint8_t> packed = PackEventStart(params);
    EVENT_DRIVER_INFO info{};
    const FsctlOutcome start_out = SendFsctlBounded(
        global.value->get(), FSCTL_EVENT_START, packed.data(),
        static_cast<ULONG>(packed.size()), &info, sizeof(info), timeout_ms);
    ASSERT_FALSE(start_out.timed_out);
    ASSERT_EQ(start_out.status, STATUS_SUCCESS)
        << FormatNtStatus(start_out.status);
    ASSERT_EQ(info.Status, static_cast<ULONG>(DOKAN_MOUNTED))
        << "detail=" << FormatNtStatus(info.DetailStatus);
    const std::wstring device_nt =
        KernelDeviceToNtPath(ExtractDriverInfoDeviceName(info));

    // Declare worker before mount_guard so early ASSERT returns release the
    // mount and unblock any in-flight UNC open before ~ScopedWorker joins.
    ScopedWorker worker(timeout_ms);
    RawNetworkMountGuard mount_guard{global.value->get(), device_nt,
                                     slot.mount_point(), timeout_ms, false};
    ASSERT_EQ(info.Flags & DOKAN_DRIVER_INFO_UNC_REGISTER_FAILED, 0u);

    bool found = false;
    RawMountPointEntry decoded;
    ASSERT_TRUE(FindRawMountByDeviceName(global.value->get(), device_nt,
                                         timeout_ms, &found, &decoded));
    ASSERT_TRUE(found);
    EXPECT_EQ(decoded.struct_size, DOKAN_EVENT_MOUNT_POINT_INFO_V3_0_SIZE);
    EXPECT_EQ(decoded.type, DOKAN_NETWORK_FILE_SYSTEM);
    EXPECT_EQ(decoded.unc_name_length,
              static_cast<ULONG>(long_unc.size() * sizeof(WCHAR)));
    EXPECT_EQ(decoded.mount_point, expected_drive_mp(slot));
    EXPECT_EQ(decoded.unc_name, long_unc);
    EXPECT_EQ(decoded.device_name, device_nt);

    auto dev = OpenNtObject(device_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                            kShareAll, 0u);
    ASSERT_TRUE(dev.ok()) << FormatNtStatus(dev.status);
    ExpectUserModeQueryPathIoctlsRejected(dev.value->get(), long_unc,
                                          timeout_ms);

    EVENT_INFORMATION probe{};
    probe.Length = sizeof(probe);
    probe.SerialNumber = 0u;
    probe.Flags = DOKAN_EVENT_INFO_NONBLOCKING;
    const FsctlOutcome armed = SendFsctlBounded(
        dev.value->get(), FSCTL_EVENT_PROCESS_N_PULL, &probe,
        static_cast<ULONG>(sizeof(probe)), nullptr, 0u, timeout_ms);
    ASSERT_FALSE(armed.timed_out);
    ASSERT_EQ(armed.status, STATUS_SUCCESS) << FormatNtStatus(armed.status);

    auto state = std::make_shared<UncProbeState>();
    state->path = L"\\" + long_unc + L"\\probe.txt";
    ASSERT_TRUE(worker.Start([state]() {
      {
        auto res = CreateWin32File(state->path, FILE_READ_ATTRIBUTES, kShareAll,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
        state->opened.store(res.ok(), std::memory_order_relaxed);
        state->win32_error.store(res.ok() ? ERROR_SUCCESS : res.error,
                                 std::memory_order_relaxed);
      }
      state->done.store(true, std::memory_order_release);
    })) << FormatWin32Error(worker.last_error());

    PathRecorder recorder;
    PumpRawUncEventsUntilDone(dev.value->get(), &state->done, timeout_ms,
                              &recorder);
    const bool finished_before_release =
        state->done.load(std::memory_order_acquire);
    dev.value.reset();
    if (!finished_before_release) {
      mount_guard.ReleaseNow();
    }
    EXPECT_TRUE(worker.Join(timeout_ms));
    mount_guard.ReleaseNow();
    ASSERT_TRUE(
        WaitUntilRawDeviceAbsent(global.value->get(), device_nt, timeout_ms));
    ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
    slot_guard.Disarm();

    EXPECT_TRUE(finished_before_release) << "seen=" << recorder.Format();
    EXPECT_FALSE(state->opened.load(std::memory_order_relaxed));
    EXPECT_EQ(state->win32_error.load(std::memory_order_relaxed),
              static_cast<DWORD>(ERROR_FILE_NOT_FOUND))
        << FormatWin32Error(state->win32_error.load(std::memory_order_relaxed))
        << " seen=" << recorder.Format();
    bool saw_probe = false;
    for (const std::wstring &seen : recorder.Snapshot()) {
      if (EqualsIgnoreCase(seen, L"\\probe.txt")) {
        saw_probe = true;
        break;
      }
    }
    EXPECT_TRUE(saw_probe) << "seen=" << recorder.Format();
  }

  // Subcase 2: exact maximum 32766-WCHAR UNCName (65532 bytes) round-trips
  // without truncation and overflows 16 KiB / 64 KiB list buffers.
  {
    SCOPED_TRACE("unc_32766_max_round_trip");
    MountSlot slot;
    std::string error;
    ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
    SlotAbandonGuard slot_guard(&slot);

    const std::wstring srv = MakeUniqueUncServer(L"m");
    const std::wstring max_unc =
        srv + L"\\" + std::wstring(32766u - srv.size() - 4u, L'u') + L"END";
    ASSERT_EQ(max_unc.size(), 32766u);

    RawEventStartParams params;
    params.device_type = DOKAN_NETWORK_FILE_SYSTEM;
    params.flags = DOKAN_EVENT_CURRENT_SESSION;
    params.mount_point = slot.mount_point();
    params.unc_name = max_unc;
    const std::vector<uint8_t> packed = PackEventStart(params);
    EVENT_DRIVER_INFO info{};
    const FsctlOutcome start_out = SendFsctlBounded(
        global.value->get(), FSCTL_EVENT_START, packed.data(),
        static_cast<ULONG>(packed.size()), &info, sizeof(info), timeout_ms);
    ASSERT_FALSE(start_out.timed_out);
    ASSERT_EQ(start_out.status, STATUS_SUCCESS)
        << FormatNtStatus(start_out.status);
    ASSERT_EQ(info.Status, static_cast<ULONG>(DOKAN_MOUNTED))
        << "detail=" << FormatNtStatus(info.DetailStatus);
    const std::wstring device_nt =
        KernelDeviceToNtPath(ExtractDriverInfoDeviceName(info));
    RawNetworkMountGuard mount_guard{global.value->get(), device_nt,
                                     slot.mount_point(), timeout_ms, false};
    EXPECT_EQ(info.Flags & DOKAN_DRIVER_INFO_UNC_REGISTER_FAILED, 0u);

    for (const ULONG small_cap : {ULONG{16u * 1024u}, ULONG{64u * 1024u}}) {
      std::vector<uint8_t> small_buf(small_cap, kWirePoisonByte);
      const FsctlOutcome overflow_out =
          SendFsctlBounded(global.value->get(), FSCTL_EVENT_MOUNTPOINT_LIST,
                           nullptr, 0, small_buf.data(), small_cap, timeout_ms);
      EXPECT_FALSE(overflow_out.timed_out);
      EXPECT_EQ(overflow_out.status, STATUS_BUFFER_OVERFLOW)
          << "cap=" << small_cap << " " << FormatNtStatus(overflow_out.status);
      EXPECT_LE(overflow_out.information, small_cap);
      if (overflow_out.information <= small_cap) {
        EXPECT_TRUE(std::all_of(
            small_buf.begin() +
                static_cast<std::ptrdiff_t>(overflow_out.information),
            small_buf.end(), [](uint8_t b) { return b == kWirePoisonByte; }));
      }
    }

    bool found = false;
    RawMountPointEntry decoded;
    ASSERT_TRUE(FindRawMountByDeviceName(global.value->get(), device_nt,
                                         timeout_ms, &found, &decoded));
    ASSERT_TRUE(found);
    EXPECT_EQ(decoded.struct_size, DOKAN_EVENT_MOUNT_POINT_INFO_V3_0_SIZE);
    EXPECT_EQ(decoded.type, DOKAN_NETWORK_FILE_SYSTEM);
    EXPECT_EQ(decoded.unc_name_length, 65532u);
    EXPECT_EQ(decoded.mount_point, expected_drive_mp(slot));
    EXPECT_EQ(decoded.unc_name, max_unc);
    EXPECT_EQ(decoded.device_name, device_nt);

    // Also verify DokanGetMountPointList grows past 16 KiB / 64 KiB on
    // ERROR_MORE_DATA and returns the full 32766-WCHAR UNCName and stripped
    // drive-letter MountPoint for both uncOnly=FALSE and uncOnly=TRUE.
    const std::wstring expected_sdk_mp =
        std::wstring(
            1u, static_cast<wchar_t>(std::towupper(slot.mount_point()[0]))) +
        L":\\";
    for (const bool unc_only : {false, true}) {
      SCOPED_TRACE(unc_only ? "sdk_unc_only" : "sdk_all");
      MountPointInfoSnapshot sdk_info{};
      ASSERT_TRUE(FindMountPointInfoByDevice(device_nt, &sdk_info, unc_only));
      EXPECT_EQ(sdk_info.struct_size,
                static_cast<ULONG>(sizeof(DOKAN_MOUNT_POINT_INFO)));
      EXPECT_EQ(sdk_info.reserved_ptr, nullptr);
      EXPECT_EQ(sdk_info.type, static_cast<ULONG>(DOKAN_NETWORK_FILE_SYSTEM));
      EXPECT_EQ(sdk_info.mount_point, expected_sdk_mp);
      EXPECT_EQ(sdk_info.unc_name, max_unc);
      EXPECT_EQ(sdk_info.mount_options,
                DOKAN_OPTION_NETWORK | DOKAN_OPTION_CURRENT_SESSION);
    }

    mount_guard.ReleaseNow();
    ASSERT_TRUE(
        WaitUntilRawDeviceAbsent(global.value->get(), device_nt, timeout_ms));
    ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
    slot_guard.Disarm();
  }

  // Subcase 3: 32767-WCHAR UNCName exceeds USHORT NUL-terminated storage and
  // fails with DOKAN_START_FAILED + STATUS_NAME_TOO_LONG.
  {
    SCOPED_TRACE("unc_32767_rejected");
    MountSlot slot;
    std::string error;
    ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
    SlotAbandonGuard slot_guard(&slot);

    const std::wstring srv = MakeUniqueUncServer(L"x");
    const std::wstring over_unc =
        srv + L"\\" + std::wstring(32767u - srv.size() - 4u, L'u') + L"END";
    ASSERT_EQ(over_unc.size(), 32767u);

    RawEventStartParams params;
    params.device_type = DOKAN_NETWORK_FILE_SYSTEM;
    params.flags = DOKAN_EVENT_CURRENT_SESSION;
    params.mount_point = slot.mount_point();
    params.unc_name = over_unc;
    const std::vector<uint8_t> packed = PackEventStart(params);
    EVENT_DRIVER_INFO info{};
    const FsctlOutcome start_out = SendFsctlBounded(
        global.value->get(), FSCTL_EVENT_START, packed.data(),
        static_cast<ULONG>(packed.size()), &info, sizeof(info), timeout_ms);
    if (start_out.ok() &&
        start_out.information >= DOKAN_EVENT_DRIVER_INFO_V3_0_SIZE &&
        info.Status == static_cast<ULONG>(DOKAN_MOUNTED)) {
      RawNetworkMountGuard cleanup{
          global.value->get(),
          KernelDeviceToNtPath(ExtractDriverInfoDeviceName(info)),
          slot.mount_point(), timeout_ms, false};
      cleanup.ReleaseNow();
    }
    ASSERT_FALSE(start_out.timed_out);
    ASSERT_EQ(start_out.status, STATUS_SUCCESS)
        << FormatNtStatus(start_out.status);
    ASSERT_EQ(start_out.information, DOKAN_EVENT_DRIVER_INFO_V3_0_SIZE);
    EXPECT_EQ(info.Status, static_cast<ULONG>(DOKAN_START_FAILED));
    EXPECT_EQ(info.DetailStatus, STATUS_NAME_TOO_LONG)
        << FormatNtStatus(info.DetailStatus);
    ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
    slot_guard.Disarm();
  }
}

// Verifies DokanCreateFileSystem, DokanGetMountPointList, and DokanNotifyUpdate
// support a > 64-WCHAR UNCName end to end without truncation or fixed-buffer
// limits on DOKAN_INSTANCE.UNCName.
TEST(UncRoutingSuite, SdkLongUncNameMountsListsAndNotifies) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const std::wstring srv_base = MakeUniqueUncServer(L"u");
  ASSERT_LT(srv_base.size(), 40u);
  const std::wstring srv = srv_base + std::wstring(50u - srv_base.size(), L'v');
  const std::wstring long_unc =
      srv + L"\\" + std::wstring(120u - srv.size() - 4u, L's') + L"END";
  ASSERT_EQ(long_unc.size(), 120u);

  auto fs = ControllableFs::Create(L"SdkLongUnc");
  fs->SeedFile(L"\\hello.txt", ToBytes("long-unc-ok"));

  MountConfig cfg;
  cfg.kind = MountKind::kDriveLetter;
  cfg.unc_name = long_unc;
  cfg.single_thread = true;
  cfg.extra_options = DOKAN_OPTION_NETWORK | DOKAN_OPTION_CURRENT_SESSION |
                      DOKAN_OPTION_ENABLE_UNMOUNT_NETWORK_DRIVE;

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  std::wstring device_name;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &device_name, &error))
      << error;
  const std::wstring expected_mp =
      std::wstring(
          1u, static_cast<wchar_t>(std::towupper(mount.mount_point()[0]))) +
      L":\\";
  for (const bool unc_only : {false, true}) {
    SCOPED_TRACE(unc_only ? "unc_only" : "all");
    MountPointInfoSnapshot info{};
    ASSERT_TRUE(FindMountPointInfoByDevice(device_name, &info, unc_only));
    EXPECT_EQ(info.struct_size,
              static_cast<ULONG>(sizeof(DOKAN_MOUNT_POINT_INFO)));
    EXPECT_EQ(info.reserved_ptr, nullptr);
    EXPECT_EQ(info.type, static_cast<ULONG>(DOKAN_NETWORK_FILE_SYSTEM));
    EXPECT_EQ(info.mount_point, expected_mp);
    EXPECT_EQ(info.unc_name, long_unc);
    EXPECT_EQ(info.mount_options,
              DOKAN_OPTION_NETWORK | DOKAN_OPTION_CURRENT_SESSION |
                  DOKAN_OPTION_ENABLE_UNMOUNT_NETWORK_DRIVE);
  }

  const std::wstring unc_file = L"\\" + long_unc + L"\\hello.txt";
  auto read_res = ReadFileContents(unc_file);
  ASSERT_TRUE(read_res.ok()) << FormatWin32Error(read_res.error);
  EXPECT_EQ(*read_res.value, "long-unc-ok");

  const auto &api = GetDokanApi();
  const std::wstring ext_unc_file = L"\\\\?\\UNC" + long_unc + L"\\hello.txt";
  const std::wstring other_unc_file = L"\\" + long_unc + L"2\\hello.txt";
  EXPECT_NE(api.NotifyUpdate(mount.dokan_handle(), unc_file.c_str()), FALSE);
  EXPECT_NE(api.NotifyUpdate(mount.dokan_handle(), ext_unc_file.c_str()),
            FALSE);
  EXPECT_NE(
      api.NotifyUpdate(mount.dokan_handle(), mount.Path(L"hello.txt").c_str()),
      FALSE);
  EXPECT_EQ(api.NotifyUpdate(mount.dokan_handle(), other_unc_file.c_str()),
            FALSE);

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

}  // namespace
}  // namespace dokan_driver_test
