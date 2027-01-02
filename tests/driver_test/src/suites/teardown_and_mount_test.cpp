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

#include "harness/async_io.h"
#include "harness/controllable_fs.h"
#include "harness/dokan_headers.h"
#include "harness/dokan_loader.h"
#include "harness/gate.h"
#include "harness/mount_allocator.h"
#include "harness/notify_helpers.h"
#include "harness/nt_object_directory.h"
#include "harness/raw_ioctl.h"
#include "harness/scoped_mount.h"
#include "harness/subprocess_helpers.h"
#include "harness/test_config.h"
#include "harness/token_helpers.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/ntdll.h"
#include "fstest/core/os_info.h"
#include "fstest/core/path.h"
#include "fstest/core/status.h"
#include "sys/public.h"

#include <winioctl.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dokan_driver_test {
namespace {

using fstest::core::kShareAll;
constexpr DWORD kBlockSize = 4096;

bool VerifyVolumeCrudRoundTrip(const ScopedMount &mount, const wchar_t *name,
                               const std::string &payload,
                               std::string *error_out) {
  error_out->clear();
  const std::wstring path = mount.Path(name);
  fstest::core::UniqueHandle w(::CreateFileW(path.c_str(), GENERIC_WRITE,
                                             kShareAll, nullptr, CREATE_ALWAYS,
                                             FILE_ATTRIBUTE_NORMAL, nullptr));
  if (!w.valid()) {
    *error_out = "CreateFileW(write) failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  DWORD written = 0;
  if (::WriteFile(w.get(), payload.data(), static_cast<DWORD>(payload.size()),
                  &written, nullptr) == FALSE) {
    *error_out =
        "WriteFile failed: " + fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  if (written != payload.size()) {
    *error_out = "WriteFile short write: wrote " + std::to_string(written) +
                 " of " + std::to_string(payload.size());
    return false;
  }
  w.reset();

  fstest::core::UniqueHandle r(::CreateFileW(path.c_str(), GENERIC_READ,
                                             kShareAll, nullptr, OPEN_EXISTING,
                                             FILE_ATTRIBUTE_NORMAL, nullptr));
  if (!r.valid()) {
    *error_out = "CreateFileW(read) failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  std::string actual(payload.size() + 1, '\0');
  DWORD read_bytes = 0;
  if (::ReadFile(r.get(), actual.data(), static_cast<DWORD>(actual.size()),
                 &read_bytes, nullptr) == FALSE) {
    *error_out =
        "ReadFile failed: " + fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  if (read_bytes != payload.size() ||
      std::string_view(actual.data(), read_bytes) != payload) {
    *error_out = "ReadFile payload mismatch (read " +
                 std::to_string(read_bytes) + " of " +
                 std::to_string(payload.size()) + " bytes)";
    return false;
  }
  r.reset();

  if (::DeleteFileW(path.c_str()) == FALSE) {
    *error_out = "DeleteFileW failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  ::SetLastError(ERROR_SUCCESS);
  const DWORD attrs = ::GetFileAttributesW(path.c_str());
  const DWORD attr_err = ::GetLastError();
  if (attrs != INVALID_FILE_ATTRIBUTES ||
      attr_err != static_cast<DWORD>(ERROR_FILE_NOT_FOUND)) {
    *error_out = "Post-delete GetFileAttributesW returned attrs=" +
                 std::to_string(attrs) + " (" +
                 fstest::core::FormatWin32Error(attr_err) + ")";
    return false;
  }
  return true;
}

bool ParsePositiveDword(std::wstring_view raw, DWORD *out) noexcept {
  if (raw.empty() || out == nullptr) {
    return false;
  }
  uint64_t val = 0;
  for (const wchar_t ch : raw) {
    if (ch < L'0' || ch > L'9') {
      return false;
    }
    val = val * 10u + static_cast<uint64_t>(ch - L'0');
    if (val > 0xFFFFFFFFull) {
      return false;
    }
  }
  if (val == 0u) {
    return false;
  }
  *out = static_cast<DWORD>(val);
  return true;
}

int RunCrashMountHelper(const std::vector<std::wstring> &args) {
  std::wstring dll_path;
  std::wstring mount_point;
  std::wstring ready_name;
  std::wstring arm_name;
  std::wstring entered_name;
  std::wstring caller_pid_raw;
  DWORD caller_pid = 0;
  if (!GetHelperArgValue(args, L"mount-point", &mount_point) ||
      !GetHelperArgValue(args, L"ready-event", &ready_name) ||
      !GetHelperArgValue(args, L"arm-event", &arm_name) ||
      !GetHelperArgValue(args, L"entered-event", &entered_name) ||
      !GetHelperArgValue(args, L"caller-pid", &caller_pid_raw) ||
      !ParsePositiveDword(caller_pid_raw, &caller_pid)) {
    return 10;
  }
  GetHelperArgValue(args, L"dokan-dll", &dll_path);

  constexpr DWORD kHelperTimeoutMs = 15000;
  constexpr DWORD kHelperParkMs = 60000;
  fstest::core::UniqueHandle ready(::OpenEventW(
      EVENT_MODIFY_STATE, /*bInheritHandle=*/FALSE, ready_name.c_str()));
  auto arm = std::make_shared<fstest::core::UniqueHandle>(
      ::OpenEventW(SYNCHRONIZE, /*bInheritHandle=*/FALSE, arm_name.c_str()));
  auto entered = std::make_shared<fstest::core::UniqueHandle>(::OpenEventW(
      EVENT_MODIFY_STATE, /*bInheritHandle=*/FALSE, entered_name.c_str()));
  if (!ready.valid() || !arm->valid() || !entered->valid()) {
    return 11;
  }

  DokanRuntime runtime;
  std::string error;
  if (!runtime.Initialize(dll_path, &error)) {
    std::fprintf(stderr, "[crash-mount] %s\n", error.c_str());
    return 12;
  }
  SetDokanApi(&runtime.api());

  auto fs = ControllableFs::Create(L"CrashMount");
  // Keep non-buffered read and write targets separate so they do not serialize
  // on the same FCB resource inside dokan3.sys.
  fs->SeedFile(L"\\blocked_read.bin",
               std::vector<uint8_t>(kBlockSize * 2, 0x42u));
  fs->SeedFile(L"\\blocked_write.bin",
               std::vector<uint8_t>(kBlockSize * 2, 0x43u));

  ScopedMount mount;
  MountConfig cfg;
  cfg.explicit_mount_point = mount_point;
  if (!mount.Mount(fs, cfg, &error)) {
    std::fprintf(stderr, "[crash-mount] mount failed: %s\n", error.c_str());
    SetDokanApi(nullptr);
    return 13;
  }
  if (!WaitForDispatchReady(fs, mount, kHelperTimeoutMs, &error)) {
    std::fprintf(stderr, "[crash-mount] %s\n", error.c_str());
    mount.Unmount(kHelperTimeoutMs, &error);
    SetDokanApi(nullptr);
    return 14;
  }

  auto gate = CallbackGate::Create(/*safety_timeout_ms=*/kHelperParkMs);
  if (!gate->valid()) {
    mount.Unmount(kHelperTimeoutMs, &error);
    SetDokanApi(nullptr);
    return 15;
  }
  fs->TrackGate(gate);

  auto is_armed_caller_direct_io = [arm, caller_pid](const OpContext &ctx) {
    return ctx.file_info != nullptr && ctx.file_info->ProcessId == caller_pid &&
           ctx.file_info->PagingIo == FALSE &&
           ctx.file_info->Nocache != FALSE &&
           ::WaitForSingleObject(arm->get(), 0) == WAIT_OBJECT_0;
  };
  auto read_seen = std::make_shared<std::atomic<bool>>(false);
  auto write_seen = std::make_shared<std::atomic<bool>>(false);
  auto distinct_seen = std::make_shared<std::atomic<int>>(0);
  fs->SetHook(FsOp::kRead, [gate, read_seen, distinct_seen, entered,
                            is_armed_caller_direct_io](const OpContext &ctx,
                                                       NTSTATUS *) {
    if (ctx.normalized_path == L"\\BLOCKED_READ.BIN" &&
        is_armed_caller_direct_io(ctx)) {
      if (!read_seen->exchange(true, std::memory_order_acq_rel) &&
          distinct_seen->fetch_add(1, std::memory_order_acq_rel) + 1 == 2) {
        ::SetEvent(entered->get());
      }
      gate->Enter();
    }
    return false;
  });
  fs->SetHook(FsOp::kWrite, [gate, write_seen, distinct_seen, entered,
                             is_armed_caller_direct_io](const OpContext &ctx,
                                                        NTSTATUS *) {
    if (ctx.normalized_path == L"\\BLOCKED_WRITE.BIN" &&
        is_armed_caller_direct_io(ctx)) {
      if (!write_seen->exchange(true, std::memory_order_acq_rel) &&
          distinct_seen->fetch_add(1, std::memory_order_acq_rel) + 1 == 2) {
        ::SetEvent(entered->get());
      }
      gate->Enter();
    }
    return false;
  });
  ::SetEvent(ready.get());

  // Park until parent kills this process with TerminateProcess.
  fstest::core::UniqueHandle idle(::CreateEventW(
      nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE, nullptr));
  if (idle.valid()) {
    ::WaitForSingleObject(idle.get(), kHelperParkMs);
  }
  gate->ReleaseAll();
  mount.Unmount(kHelperTimeoutMs, &error);
  SetDokanApi(nullptr);
  return 0;
}

const ScopedHelperRegistration kRegisterCrashMount(L"crash-mount",
                                                   &RunCrashMountHelper);

std::wstring ToGlobalRootPath(std::wstring_view kernel_device_name) {
  return L"\\\\?\\GLOBALROOT" + KernelDeviceToNtPath(kernel_device_name);
}

int RunIdlePullMountHelper(const std::vector<std::wstring> &args) {
  std::wstring mount_point;
  std::wstring ready_name;
  if (!GetHelperArgValue(args, L"mount-point", &mount_point) ||
      !GetHelperArgValue(args, L"ready-event", &ready_name)) {
    return 10;
  }

  constexpr DWORD kHelperTimeoutMs = 15000;
  fstest::core::UniqueHandle ready(::OpenEventW(
      EVENT_MODIFY_STATE, /*bInheritHandle=*/FALSE, ready_name.c_str()));
  if (!ready.valid()) {
    return 11;
  }

  RawDriverSession session;
  std::string error;
  if (!session.Start(mount_point, /*event_flags=*/0, /*gc_interval_ms=*/2000,
                     kHelperTimeoutMs, &error)) {
    std::fprintf(stderr, "[idle-pull-mount] start failed: %s\n", error.c_str());
    return 12;
  }

  const std::wstring disk_nt = KernelDeviceToNtPath(session.info().device_name);
  auto keepalive =
      OpenNtObject(disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll, 0);
  if (!keepalive.ok()) {
    return 13;
  }
  const FsctlOutcome activate =
      SendFsctlBounded(keepalive.value->get(), FSCTL_ACTIVATE_KEEPALIVE,
                       nullptr, 0, nullptr, 0, kHelperTimeoutMs);
  if (!activate.ok()) {
    return 14;
  }

  const std::wstring disk_win32 = ToGlobalRootPath(session.info().device_name);
  fstest::core::UniqueHandle sync_pull(
      ::CreateFileW(disk_win32.c_str(), /*dwDesiredAccess=*/0,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                    /*dwFlagsAndAttributes=*/0, nullptr));
  if (!sync_pull.valid()) {
    return 15;
  }

  EVENT_INFORMATION probe{};
  probe.Length = sizeof(probe);
  probe.Flags = DOKAN_EVENT_INFO_NONBLOCKING;
  DWORD bytes = 0;
  if (!::DeviceIoControl(sync_pull.get(), FSCTL_EVENT_PROCESS_N_PULL, &probe,
                         sizeof(probe), nullptr, 0, &bytes, nullptr)) {
    return 16;
  }

  ::SetEvent(ready.get());

  // Block indefinitely on a synchronous handle with PullEventTimeoutMs = 0
  // until the parent terminates this process; keepalive closure handles
  // unmount.
  EVENT_INFORMATION pull_in{};
  pull_in.Length = sizeof(pull_in);
  pull_in.PullEventTimeoutMs = 0;
  std::vector<uint8_t> out(EVENT_CONTEXT_MAX_SIZE, 0);
  while (::DeviceIoControl(sync_pull.get(), FSCTL_EVENT_PROCESS_N_PULL,
                           &pull_in, sizeof(pull_in), out.data(),
                           static_cast<DWORD>(out.size()), &bytes, nullptr)) {
  }
  return 0;
}

const ScopedHelperRegistration kRegisterIdlePullMount(L"idle-pull-mount",
                                                      &RunIdlePullMountHelper);

struct GatedOpResult {
  std::atomic<bool> parked{false};
  std::atomic<bool> alloc_failed{false};
  std::atomic<bool> succeeded{false};
  std::atomic<DWORD> err{ERROR_SUCCESS};
  std::atomic<DWORD> xfer{kBlockSize};
};

void ExecuteGatedUnmountOp(FsOp op, const std::wstring &create_p,
                           const std::wstring &find_p,
                           const std::shared_ptr<fstest::core::UniqueHandle> &h,
                           const std::shared_ptr<GatedOpResult> &res) {
  ::SetLastError(ERROR_SUCCESS);
  if (op == FsOp::kCreate) {
    fstest::core::UniqueHandle opened(
        ::CreateFileW(create_p.c_str(), GENERIC_READ, kShareAll, nullptr,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    res->xfer.store(0u, std::memory_order_release);
    res->succeeded.store(opened.valid(), std::memory_order_release);
    res->err.store(opened.valid() ? ERROR_SUCCESS : ::GetLastError(),
                   std::memory_order_release);
  } else if (op == FsOp::kRead || op == FsOp::kWrite) {
    VirtualBuffer buf(kBlockSize);
    if (buf.ptr == nullptr) {
      res->alloc_failed.store(true, std::memory_order_release);
      res->err.store(::GetLastError(), std::memory_order_release);
      return;
    }
    DWORD xfer = kBlockSize;
    BOOL ok = FALSE;
    if (op == FsOp::kRead) {
      ok = ::ReadFile(h->get(), buf.ptr, kBlockSize, &xfer, nullptr);
    } else {
      std::memset(buf.ptr, 0x44u, kBlockSize);
      ok = ::WriteFile(h->get(), buf.ptr, kBlockSize, &xfer, nullptr);
    }
    res->xfer.store(xfer, std::memory_order_release);
    res->succeeded.store(ok != FALSE, std::memory_order_release);
    res->err.store(ok != FALSE ? ERROR_SUCCESS : ::GetLastError(),
                   std::memory_order_release);
  } else if (op == FsOp::kCleanup) {
    const HANDLE raw = h->release();
    const BOOL ok = ::CloseHandle(raw);
    res->xfer.store(0u, std::memory_order_release);
    res->succeeded.store(ok != FALSE, std::memory_order_release);
    res->err.store(ok != FALSE ? ERROR_SUCCESS : ::GetLastError(),
                   std::memory_order_release);
  } else if (op == FsOp::kFindFiles) {
    WIN32_FIND_DATAW fd{};
    HANDLE fh = ::FindFirstFileW(find_p.c_str(), &fd);
    const bool ok = (fh != INVALID_HANDLE_VALUE);
    const DWORD err = ok ? ERROR_SUCCESS : ::GetLastError();
    if (ok) {
      ::FindClose(fh);
    }
    res->xfer.store(0u, std::memory_order_release);
    res->succeeded.store(ok, std::memory_order_release);
    res->err.store(err, std::memory_order_release);
  }
}

void AssertGatedUnmountOutcome(const char *label, FsOp op,
                               const GatedOpResult &res) {
  SCOPED_TRACE(label);
  EXPECT_FALSE(res.alloc_failed.load(std::memory_order_acquire));
  const bool ok = res.succeeded.load(std::memory_order_acquire);
  const DWORD err = res.err.load(std::memory_order_acquire);
  if (op == FsOp::kCleanup) {
    EXPECT_TRUE(ok) << fstest::core::FormatWin32Error(err);
    return;
  }
  EXPECT_FALSE(ok) << label << " unexpectedly succeeded during unmount";
  EXPECT_EQ(res.xfer.load(std::memory_order_acquire), 0u);
  if (res.parked.load(std::memory_order_acquire)) {
    EXPECT_EQ(err, static_cast<DWORD>(ERROR_OPERATION_ABORTED))
        << fstest::core::FormatWin32Error(err);
    return;
  }
  // Unparked requests may race unmount at three points:
  // - queued before teardown: STATUS_CANCELLED (ERROR_OPERATION_ABORTED).
  // - rejected after IsUnmountPending flips (sys/dispatch.c, sys/create.c):
  //   STATUS_NO_SUCH_DEVICE (mapped via RtlNtStatusToDosError:
  //   ERROR_FILE_NOT_FOUND on Server 2016/2019, ERROR_NO_SUCH_DEVICE on newer
  //   builds), or ERROR_PATH_NOT_FOUND for path-based opens once the mount
  //   symlink is removed.
  // - rejected after VPB_MOUNTED is cleared and VPB_REMOVE_PENDING is set:
  //   IopCheckVpbMounted / IopMountVolume may return
  //   STATUS_DEVICE_DOES_NOT_EXIST (ERROR_DEV_NOT_EXIST) for non-relative path
  //   opens.
  // - between DokanDispatchRequest's IsUnmountPending check and DokanCheckCCB
  //   (sys/dokan.c): STATUS_INVALID_DEVICE_REQUEST (ERROR_INVALID_FUNCTION) for
  //   Read (sys/read.c) and STATUS_INVALID_PARAMETER (ERROR_INVALID_PARAMETER)
  //   for Write (sys/write.c) and QueryDirectory (sys/directory.c).
  const auto &ntdll = fstest::core::Ntdll();
  const DWORD no_such_device_err =
      (ntdll.RtlNtStatusToDosError != nullptr)
          ? static_cast<DWORD>(
                ntdll.RtlNtStatusToDosError(STATUS_NO_SUCH_DEVICE))
          : static_cast<DWORD>(ERROR_NO_SUCH_DEVICE);
  const bool is_path_op = (op == FsOp::kCreate || op == FsOp::kFindFiles);
  const bool allowed =
      err == static_cast<DWORD>(ERROR_OPERATION_ABORTED) ||
      err == no_such_device_err ||
      err == static_cast<DWORD>(ERROR_NO_SUCH_DEVICE) ||
      (is_path_op && (err == static_cast<DWORD>(ERROR_PATH_NOT_FOUND) ||
                      err == static_cast<DWORD>(ERROR_DEV_NOT_EXIST))) ||
      (op == FsOp::kRead &&
       err == static_cast<DWORD>(ERROR_INVALID_FUNCTION)) ||
      ((op == FsOp::kWrite || op == FsOp::kFindFiles) &&
       err == static_cast<DWORD>(ERROR_INVALID_PARAMETER));
  EXPECT_TRUE(allowed) << fstest::core::FormatWin32Error(err);
}

struct OpWorkerBundle {
  const char *name = "";
  FsOp op = FsOp::kCreate;
  std::shared_ptr<GatedOpResult> result;
  std::shared_ptr<fstest::core::UniqueHandle> done;
  ScopedWorker worker;

  OpWorkerBundle(const char *label, FsOp target_op, DWORD timeout_ms)
      : name(label),
        op(target_op),
        result(std::make_shared<GatedOpResult>()),
        done(std::make_shared<fstest::core::UniqueHandle>(
            ::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                           /*bInitialState=*/FALSE, nullptr))),
        worker(timeout_ms) {}
};

void RunSingleOpGatedUnmount(const char *label, FsOp op, DWORD timeout_ms) {
  SCOPED_TRACE(label);
  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\file.bin", std::vector<uint8_t>(kBlockSize, 0x33u));
  fs->SeedFile(L"\\close_me.bin", {'c'});
  fs->SeedDirectory(L"\\dir");
  fs->SeedFile(L"\\dir\\item.txt", {'i'});

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  auto file_h = std::make_shared<fstest::core::UniqueHandle>();
  if (op == FsOp::kRead || op == FsOp::kWrite) {
    const std::wstring p = mount.Path(L"file.bin");
    file_h->reset(::CreateFileW(p.c_str(), GENERIC_READ | GENERIC_WRITE,
                                kShareAll, nullptr, OPEN_EXISTING,
                                FILE_FLAG_NO_BUFFERING, nullptr));
    ASSERT_TRUE(file_h->valid())
        << fstest::core::FormatWin32Error(::GetLastError());
  } else if (op == FsOp::kCleanup) {
    const std::wstring p = mount.Path(L"close_me.bin");
    file_h->reset(::CreateFileW(p.c_str(), GENERIC_READ, kShareAll, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(file_h->valid())
        << fstest::core::FormatWin32Error(::GetLastError());
  }

  OpWorkerBundle bundle(label, op, timeout_ms);
  const auto op_result = bundle.result;
  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);
  fs->SetHook(op, [gate, op, op_result](const OpContext &ctx, NTSTATUS *) {
    const bool match =
        (op == FsOp::kCreate && ctx.normalized_path == L"\\GATED_OPEN.BIN") ||
        ((op == FsOp::kRead || op == FsOp::kWrite) &&
         ctx.normalized_path == L"\\FILE.BIN") ||
        (op == FsOp::kCleanup && ctx.normalized_path == L"\\CLOSE_ME.BIN") ||
        (op == FsOp::kFindFiles && ctx.normalized_path == L"\\DIR");
    if (match) {
      op_result->parked.store(true, std::memory_order_release);
      gate->Enter();
    }
    return false;
  });

  const std::wstring mount_path = mount.mount_point();
  const std::wstring create_p = mount.Path(L"gated_open.bin");
  const std::wstring find_p = mount.Path(L"dir\\*");

  GateReleaseGuard gate_guard{gate};
  ASSERT_TRUE(bundle.done->valid());
  const auto done_ev = bundle.done;
  ASSERT_TRUE(
      bundle.worker.Start([op, create_p, find_p, file_h, op_result, done_ev] {
        ExecuteGatedUnmountOp(op, create_p, find_p, file_h, op_result);
        ::SetEvent(done_ev->get());
      }));
  // Drop main thread's reference once Start succeeds so Cleanup runs on the
  // worker thread (and Read/Write handles remain alive if a worker detaches).
  file_h.reset();

  ASSERT_TRUE(gate->WaitForEntries(1, timeout_ms));
  EXPECT_NE(GetDokanApi().RemoveMountPoint(mount_path.c_str()), FALSE);
  const DWORD wait_rc = ::WaitForSingleObject(bundle.done->get(), timeout_ms);
  const int active_before_release = gate->ActiveCount();

  gate->ReleaseAll();
  EXPECT_TRUE(gate->WaitForDrain(timeout_ms));
  EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
  EXPECT_EQ(active_before_release, 1);
  EXPECT_EQ(wait_rc, WAIT_OBJECT_0)
      << label << " caller stayed blocked after DokanRemoveMountPoint";
  EXPECT_TRUE(bundle.worker.Join(timeout_ms));
  if (wait_rc == WAIT_OBJECT_0) {
    AssertGatedUnmountOutcome(label, op, *bundle.result);
  }
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  EXPECT_EQ(fs->MountedCount(), 1);
  EXPECT_EQ(fs->UnmountedCount(), 1);
}

TEST(TeardownAndMountSuite,
     UnmountUnblocksAllGatedOperationsAndReadDirectoryChanges) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create();
  // Separate files for non-buffered read and write prevent Fcb->Resource
  // serialization when 5+ pull threads allow all callbacks to park at once.
  fs->SeedFile(L"\\read_file.bin", std::vector<uint8_t>(kBlockSize * 2, 0x1Au));
  fs->SeedFile(L"\\write_file.bin",
               std::vector<uint8_t>(kBlockSize * 2, 0x1Bu));
  fs->SeedFile(L"\\close_me.bin", {'z'});
  fs->SeedDirectory(L"\\dir");
  fs->SeedFile(L"\\dir\\child.txt", {'c'});
  fs->SeedDirectory(L"\\watch_dir");

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring read_p = mount.Path(L"read_file.bin");
  const std::wstring write_p = mount.Path(L"write_file.bin");
  auto read_h = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateFileW(read_p.c_str(), GENERIC_READ, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_FLAG_NO_BUFFERING, nullptr));
  ASSERT_TRUE(read_h->valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  auto write_h = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateFileW(write_p.c_str(), GENERIC_WRITE, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_FLAG_NO_BUFFERING, nullptr));
  ASSERT_TRUE(write_h->valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  const std::wstring close_p = mount.Path(L"close_me.bin");
  auto close_h = std::make_shared<fstest::core::UniqueHandle>(
      ::CreateFileW(close_p.c_str(), GENERIC_READ, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(close_h->valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  const std::wstring watch_p = mount.Path(L"watch_dir");
  fstest::core::UniqueHandle watch_h(::CreateFileW(
      watch_p.c_str(), FILE_LIST_DIRECTORY, kShareAll, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(watch_h.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  AsyncRequestGuard watch_guard{watch_h.get(),
                                std::make_unique<AsyncRequest>(kBlockSize)};
  ASSERT_TRUE(watch_guard.req->valid());
  ASSERT_NE(
      ::ReadDirectoryChangesW(
          watch_h.get(), watch_guard.req->buf.ptr, watch_guard.req->size(),
          /*bWatchSubtree=*/FALSE,
          FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE, nullptr,
          &watch_guard.req->ov, nullptr),
      FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  watch_guard.req->pending = true;

  auto gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
  ASSERT_TRUE(gate->valid());
  fs->TrackGate(gate);

  std::vector<std::unique_ptr<OpWorkerBundle>> workers;
  GateReleaseGuard gate_guard{gate};
  const std::wstring create_p = mount.Path(L"gated_open.bin");
  const std::wstring find_p = mount.Path(L"dir\\*");
  auto launch = [&](const char *label, FsOp op, std::wstring key,
                    std::shared_ptr<fstest::core::UniqueHandle> handle) {
    auto b = std::make_unique<OpWorkerBundle>(label, op, timeout_ms);
    ASSERT_TRUE(b->done->valid());
    const auto op_result = b->result;
    fs->SetHook(op, [gate, key = std::move(key), op_result](
                        const OpContext &ctx, NTSTATUS *) {
      if (ctx.normalized_path == key) {
        op_result->parked.store(true, std::memory_order_release);
        gate->Enter();
      }
      return false;
    });
    const auto done_ev = b->done;
    ASSERT_TRUE(b->worker.Start(
        [op, create_p, find_p, handle = std::move(handle), op_result, done_ev] {
          ExecuteGatedUnmountOp(op, create_p, find_p, handle, op_result);
          ::SetEvent(done_ev->get());
        }));
    workers.push_back(std::move(b));
  };

  launch("Create", FsOp::kCreate, L"\\GATED_OPEN.BIN", nullptr);
  launch("Read", FsOp::kRead, L"\\READ_FILE.BIN", std::move(read_h));
  launch("Write", FsOp::kWrite, L"\\WRITE_FILE.BIN", std::move(write_h));
  launch("Cleanup", FsOp::kCleanup, L"\\CLOSE_ME.BIN", std::move(close_h));
  launch("FindFiles", FsOp::kFindFiles, L"\\DIR", nullptr);
  ASSERT_EQ(workers.size(), 5u);

  const int pull_threads = ComputePullThreadCount();
  const int expected_parked = std::min(5, pull_threads);
  ASSERT_TRUE(gate->WaitForEntries(expected_parked, timeout_ms))
      << "Expected " << expected_parked << " parked callbacks, observed "
      << gate->EnteredCount();

  const std::wstring mount_point = mount.mount_point();
  EXPECT_NE(GetDokanApi().RemoveMountPoint(mount_point.c_str()), FALSE);

  // Verify every caller and ReadDirectoryChangesW unblock under one shared
  // deadline while callbacks remain parked inside the gate.
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  auto remaining_ms = [deadline]() -> DWORD {
    const ULONGLONG now = ::GetTickCount64();
    return (now >= deadline) ? 0u : static_cast<DWORD>(deadline - now);
  };
  std::vector<std::string> stuck;
  std::vector<bool> worker_done(workers.size(), false);
  for (size_t i = 0; i < workers.size(); ++i) {
    if (::WaitForSingleObject(workers[i]->done->get(), remaining_ms()) ==
        WAIT_OBJECT_0) {
      worker_done[i] = true;
    } else {
      stuck.emplace_back(workers[i]->name);
    }
  }
  const DWORD watch_rc =
      ::WaitForSingleObject(watch_guard.req->event.get(), remaining_ms());
  BOOL watch_ok = FALSE;
  DWORD watch_bytes = kBlockSize;
  DWORD watch_err = ERROR_SUCCESS;
  NTSTATUS watch_internal = STATUS_UNSUCCESSFUL;
  if (watch_rc == WAIT_OBJECT_0) {
    watch_guard.req->pending = false;
    ::SetLastError(ERROR_SUCCESS);
    watch_ok = ::GetOverlappedResult(watch_h.get(), &watch_guard.req->ov,
                                     &watch_bytes, /*bWait=*/FALSE);
    watch_err = (watch_ok != FALSE) ? ERROR_SUCCESS : ::GetLastError();
    watch_internal = static_cast<NTSTATUS>(watch_guard.req->ov.Internal);
  }
  const int active_before_release = gate->ActiveCount();

  gate->ReleaseAll();
  EXPECT_TRUE(gate->WaitForDrain(timeout_ms));
  EXPECT_EQ(gate->SafetyTimeoutCount(), 0);
  EXPECT_GE(active_before_release, expected_parked);
  for (size_t i = 0; i < workers.size(); ++i) {
    EXPECT_TRUE(workers[i]->worker.Join(timeout_ms)) << workers[i]->name;
    if (worker_done[i]) {
      AssertGatedUnmountOutcome(workers[i]->name, workers[i]->op,
                                *workers[i]->result);
    }
  }
  watch_guard.CancelAndDrain();
  watch_h.reset();

  EXPECT_TRUE(stuck.empty())
      << "Callers remained blocked during unmount (count=" << stuck.size()
      << ", first=" << (stuck.empty() ? "" : stuck.front().c_str()) << ")";
  EXPECT_EQ(watch_rc, WAIT_OBJECT_0)
      << "ReadDirectoryChangesW did not complete during unmount";
  if (watch_rc == WAIT_OBJECT_0) {
    EXPECT_NE(watch_ok, FALSE) << fstest::core::FormatWin32Error(watch_err);
    EXPECT_EQ(watch_bytes, 0u);
    EXPECT_EQ(watch_internal, STATUS_NOTIFY_CLEANUP)
        << fstest::core::FormatNtStatus(watch_internal);
  }

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  EXPECT_EQ(fs->MountedCount(), 1);
  EXPECT_EQ(fs->UnmountedCount(), 1);
  EXPECT_TRUE(WaitUntilMountAbsent(mount_point, timeout_ms));

  // On hosts with fewer than 5 pull threads, also guarantee each individual
  // callback kind was parked inside user mode at RemoveMountPoint time.
  if (pull_threads < 5) {
    ASSERT_NO_FATAL_FAILURE(
        RunSingleOpGatedUnmount("Create", FsOp::kCreate, timeout_ms));
    ASSERT_NO_FATAL_FAILURE(
        RunSingleOpGatedUnmount("Read", FsOp::kRead, timeout_ms));
    ASSERT_NO_FATAL_FAILURE(
        RunSingleOpGatedUnmount("Write", FsOp::kWrite, timeout_ms));
    ASSERT_NO_FATAL_FAILURE(
        RunSingleOpGatedUnmount("Cleanup", FsOp::kCleanup, timeout_ms));
    ASSERT_NO_FATAL_FAILURE(
        RunSingleOpGatedUnmount("FindFiles", FsOp::kFindFiles, timeout_ms));
  }
}

void RunCrashMountCase(const char *label, bool use_junction) {
  SCOPED_TRACE(label);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  const bool reserved = use_junction
                            ? MountSlot::ReserveJunctionDir(&slot, &error)
                            : MountSlot::ReserveDriveLetter(&slot, &error);
  ASSERT_TRUE(reserved) << error;
  SlotAbandonGuard slot_guard(&slot);

  const std::wstring ready_name = MakeUniqueKernelObjectName(L"crash_ready");
  const std::wstring arm_name = MakeUniqueKernelObjectName(L"crash_arm");
  const std::wstring entered_name = MakeUniqueKernelObjectName(L"crash_enter");
  fstest::core::UniqueHandle ready(
      ::CreateEventW(nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE,
                     ready_name.c_str()));
  fstest::core::UniqueHandle arm(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                                /*bInitialState=*/FALSE,
                                                arm_name.c_str()));
  fstest::core::UniqueHandle entered(
      ::CreateEventW(nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE,
                     entered_name.c_str()));
  ASSERT_TRUE(ready.valid() && arm.valid() && entered.valid());

  // Declared before child so early ASSERT unwinds terminate the helper
  // process before ~ScopedWorker waits for reader and writer to exit.
  ScopedWorker reader(timeout_ms);
  ScopedWorker writer(timeout_ms);
  ChildHelperProcess child;
  ASSERT_TRUE(child.Launch(
      L"crash-mount",
      {L"--dokan-dll=" + GetDokanApi().loaded_path,
       L"--mount-point=" + slot.mount_point(), L"--ready-event=" + ready_name,
       L"--arm-event=" + arm_name, L"--entered-event=" + entered_name,
       L"--caller-pid=" + std::to_wstring(::GetCurrentProcessId())},
      &error))
      << error;
  ASSERT_EQ(::WaitForSingleObject(ready.get(), timeout_ms), WAIT_OBJECT_0)
      << "crash-mount helper did not signal ready";

  std::wstring mount_prefix = slot.mount_point();
  if (!mount_prefix.ends_with(L'\\')) {
    mount_prefix.push_back(L'\\');
  }

  struct IoState {
    fstest::core::UniqueHandle handle;
    DWORD open_err = ERROR_SUCCESS;
    bool write = false;
    std::atomic<bool> alloc_failed{false};
    std::atomic<bool> seek_failed{false};
    std::atomic<bool> succeeded{true};
    std::atomic<DWORD> err{ERROR_SUCCESS};
    std::atomic<DWORD> xfer{kBlockSize};
    fstest::core::UniqueHandle done;
  };
  auto make_state = [&](bool write) {
    auto s = std::make_shared<IoState>();
    const std::wstring path =
        mount_prefix + (write ? L"blocked_write.bin" : L"blocked_read.bin");
    s->write = write;
    // Open both handles before arming the helper's read/write gates so any
    // post-create minifilter scan cannot trip the gate ahead of ReadFile.
    ::SetLastError(ERROR_SUCCESS);
    s->handle.reset(::CreateFileW(
        path.c_str(), write ? GENERIC_WRITE : GENERIC_READ, kShareAll, nullptr,
        OPEN_EXISTING, FILE_FLAG_NO_BUFFERING, nullptr));
    if (!s->handle.valid()) {
      s->open_err = ::GetLastError();
    }
    s->done.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                 /*bInitialState=*/FALSE, nullptr));
    return s;
  };
  auto rd_st = make_state(/*write=*/false);
  auto wr_st = make_state(/*write=*/true);
  ASSERT_TRUE(rd_st->handle.valid())
      << fstest::core::FormatWin32Error(rd_st->open_err);
  ASSERT_TRUE(wr_st->handle.valid())
      << fstest::core::FormatWin32Error(wr_st->open_err);
  ASSERT_TRUE(rd_st->done.valid() && wr_st->done.valid());
  ASSERT_NE(::SetEvent(arm.get()), FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());

  auto io_proc = [](std::shared_ptr<IoState> st) {
    ::SetLastError(ERROR_SUCCESS);
    VirtualBuffer buf(kBlockSize);
    if (buf.ptr == nullptr) {
      st->alloc_failed.store(true, std::memory_order_release);
      st->succeeded.store(false, std::memory_order_release);
      st->err.store(::GetLastError(), std::memory_order_release);
      ::SetEvent(st->done.get());
      return;
    }
    DWORD xfer = kBlockSize;
    BOOL ok = FALSE;
    if (st->write) {
      LARGE_INTEGER pos{};
      pos.QuadPart = kBlockSize;
      ::SetLastError(ERROR_SUCCESS);
      if (::SetFilePointerEx(st->handle.get(), pos, nullptr, FILE_BEGIN) ==
          FALSE) {
        st->seek_failed.store(true, std::memory_order_release);
        st->succeeded.store(false, std::memory_order_release);
        st->err.store(::GetLastError(), std::memory_order_release);
        ::SetEvent(st->done.get());
        return;
      }
      std::memset(buf.ptr, 0x55u, kBlockSize);
      ::SetLastError(ERROR_SUCCESS);
      ok = ::WriteFile(st->handle.get(), buf.ptr, kBlockSize, &xfer, nullptr);
    } else {
      ::SetLastError(ERROR_SUCCESS);
      ok = ::ReadFile(st->handle.get(), buf.ptr, kBlockSize, &xfer, nullptr);
    }
    st->xfer.store(xfer, std::memory_order_release);
    st->succeeded.store(ok != FALSE, std::memory_order_release);
    st->err.store(ok != FALSE ? ERROR_SUCCESS : ::GetLastError(),
                  std::memory_order_release);
    st->handle.reset();
    ::SetEvent(st->done.get());
  };

  ASSERT_TRUE(reader.Start([rd_st, io_proc] { io_proc(rd_st); }));
  ASSERT_TRUE(writer.Start([wr_st, io_proc] { io_proc(wr_st); }));

  const HANDLE wait_handles[3] = {entered.get(), rd_st->done.get(),
                                  wr_st->done.get()};
  const DWORD enter_rc =
      ::WaitForMultipleObjects(3, wait_handles, /*bWaitAll=*/FALSE, timeout_ms);
  ASSERT_EQ(enter_rc, WAIT_OBJECT_0)
      << "Reader/writer did not both park inside crash-mount helper (rc="
      << enter_rc << ", read_err="
      << fstest::core::FormatWin32Error(
             rd_st->err.load(std::memory_order_acquire))
      << ", write_err="
      << fstest::core::FormatWin32Error(
             wr_st->err.load(std::memory_order_acquire))
      << ")";
  ASSERT_TRUE(child.Terminate(0xBADu, timeout_ms));

  EXPECT_EQ(::WaitForSingleObject(rd_st->done.get(), timeout_ms), WAIT_OBJECT_0)
      << "Reader remained blocked after TerminateProcess";
  EXPECT_EQ(::WaitForSingleObject(wr_st->done.get(), timeout_ms), WAIT_OBJECT_0)
      << "Writer remained blocked after TerminateProcess";
  ASSERT_TRUE(reader.Join(timeout_ms));
  ASSERT_TRUE(writer.Join(timeout_ms));
  auto check_aborted = [](const char *op_name, const IoState &st) {
    SCOPED_TRACE(op_name);
    EXPECT_FALSE(st.alloc_failed.load(std::memory_order_acquire));
    EXPECT_FALSE(st.seek_failed.load(std::memory_order_acquire));
    EXPECT_FALSE(st.succeeded.load(std::memory_order_acquire));
    EXPECT_EQ(st.xfer.load(std::memory_order_acquire), 0u);
    const DWORD err = st.err.load(std::memory_order_acquire);
    EXPECT_EQ(err, static_cast<DWORD>(ERROR_OPERATION_ABORTED))
        << fstest::core::FormatWin32Error(err);
  };
  check_aborted("reader", *rd_st);
  check_aborted("writer", *wr_st);

  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms))
      << "Mount remained registered after helper TerminateProcess";

  // Verify the exact same drive letter or junction path can be remounted.
  auto fresh_fs = ControllableFs::Create(L"Remounted");
  ScopedMount remount;
  MountConfig remount_cfg;
  remount_cfg.kind =
      use_junction ? MountKind::kJunction : MountKind::kDriveLetter;
  remount_cfg.explicit_mount_point = slot.mount_point();
  ASSERT_TRUE(remount.Mount(fresh_fs, remount_cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fresh_fs, remount, timeout_ms, &error))
      << error;
  EXPECT_TRUE(
      VerifyVolumeCrudRoundTrip(remount, L"remount_ok.txt", "alive", &error))
      << error;
  ASSERT_TRUE(remount.Unmount(timeout_ms, &error)) << error;
  slot_guard.Disarm();
}

TEST(TeardownAndMountSuite, ChildProcessCrashReleasesCallersAndAllowsRemount) {
  ASSERT_NO_FATAL_FAILURE(
      RunCrashMountCase("drive_letter", /*use_junction=*/false));
  ASSERT_NO_FATAL_FAILURE(RunCrashMountCase("junction", /*use_junction=*/true));
}

void RunParallelMountChurn() {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const int num_workers = GetTestConfig().churn_mounts;
  const int num_rounds = GetTestConfig().churn_rounds;

  struct Shared {
    explicit Shared(int n) : barrier(n) {}
    SyncBarrier barrier;
    SRWLOCK err_lock = SRWLOCK_INIT;
    std::vector<std::string> errors;

    void AddError(std::string msg) {
      ::AcquireSRWLockExclusive(&err_lock);
      errors.push_back(std::move(msg));
      ::ReleaseSRWLockExclusive(&err_lock);
    }
  };
  auto shared = std::make_shared<Shared>(num_workers);

  std::vector<ScopedWorker> workers;
  // Declared after workers so an early ASSERT aborts barrier waiters before
  // ~ScopedWorker joins them.
  BarrierAbortGuard abort_guard{
      std::shared_ptr<SyncBarrier>(shared, &shared->barrier)};
  const DWORD churn_budget_ms = static_cast<DWORD>(
      std::min<uint64_t>(static_cast<uint64_t>(timeout_ms) *
                             static_cast<uint64_t>(std::max(4, num_rounds + 1)),
                         static_cast<uint64_t>(INFINITE - 1)));
  workers.reserve(static_cast<size_t>(num_workers));
  for (int w = 0; w < num_workers; ++w) {
    workers.emplace_back(churn_budget_ms);
    ASSERT_TRUE(workers.back().Start([shared, w, num_rounds, timeout_ms] {
      constexpr MountKind kKinds[3] = {
          MountKind::kDriveLetter,
          MountKind::kJunction,
          MountKind::kMountManagerDrive,
      };
      for (int r = 0; r < num_rounds; ++r) {
        if (!shared->barrier.ArriveAndWait()) {
          return;
        }
        auto fs = ControllableFs::Create(L"ChurnVol");
        ScopedMount mount;
        MountConfig cfg;
        cfg.kind = kKinds[(w + r) % 3];
        std::string err;
        if (!mount.Mount(fs, cfg, &err)) {
          shared->AddError("w=" + std::to_string(w) +
                           " r=" + std::to_string(r) + " mount: " + err);
          continue;
        }
        if (!WaitForDispatchReady(fs, mount, timeout_ms, &err)) {
          shared->AddError("w=" + std::to_string(w) +
                           " r=" + std::to_string(r) + " ready: " + err);
        } else {
          std::wstring device_name;
          if (!FindActiveMountPoint(mount.mount_point(), &device_name, &err)) {
            shared->AddError("w=" + std::to_string(w) +
                             " r=" + std::to_string(r) +
                             " missing from mount list: " + err);
          } else {
            if (!VerifyVolumeCrudRoundTrip(mount, L"churn.txt", "round_payload",
                                           &err)) {
              shared->AddError("w=" + std::to_string(w) +
                               " r=" + std::to_string(r) + " crud: " + err);
            }
            VolumeMetricsSnapshot metrics{};
            if (!QueryVolumeMetricsRaw(device_name, &metrics, timeout_ms,
                                       &err)) {
              shared->AddError("w=" + std::to_string(w) +
                               " r=" + std::to_string(r) + " metrics: " + err);
            } else if (metrics.fcb_allocations == 0u ||
                       metrics.fcb_deletions > metrics.fcb_allocations) {
              shared->AddError("w=" + std::to_string(w) +
                               " r=" + std::to_string(r) +
                               " unexpected metrics: alloc=" +
                               std::to_string(metrics.fcb_allocations) +
                               " del=" + std::to_string(metrics.fcb_deletions));
            }
          }
        }
        if (!mount.Unmount(timeout_ms, &err)) {
          shared->AddError("w=" + std::to_string(w) +
                           " r=" + std::to_string(r) + " unmount: " + err);
        }
      }
    }));
  }

  for (int w = 0; w < num_workers; ++w) {
    ASSERT_TRUE(workers[static_cast<size_t>(w)].Join(churn_budget_ms))
        << "Churn worker " << w << " timed out";
  }

  std::string combined;
  for (const auto &e : shared->errors) {
    if (!combined.empty()) {
      combined += "\n  ";
    }
    combined += e;
  }
  EXPECT_TRUE(shared->errors.empty()) << "Churn failures:\n  " << combined;
}

TEST(TeardownAndMountSuite,
     ParallelMultiMountChurnDriveJunctionAndMountManager) {
  RunParallelMountChurn();
}

// Mirror of WDK km/mountmgr.h IOCTL_MOUNTMGR_{QUERY,SET}_AUTO_MOUNT for
// user-mode verification without pulling kernel-only headers into driver_test.
constexpr DWORD kMountMgrControlType = 0x0000006Du;
constexpr DWORD kIoctlMountMgrQueryAutoMount =
    CTL_CODE(kMountMgrControlType, 15, METHOD_BUFFERED, FILE_ANY_ACCESS);
constexpr DWORD kIoctlMountMgrSetAutoMount =
    CTL_CODE(kMountMgrControlType, 16, METHOD_BUFFERED,
             FILE_READ_ACCESS | FILE_WRITE_ACCESS);

bool QueryMountMgrAutoMount(HANDLE mgr_handle, bool *enabled_out,
                            std::string *error_out) {
  // MOUNTMGR_QUERY_AUTO_MOUNT wraps MOUNTMGR_AUTO_MOUNT_STATE (4-byte enum).
  DWORD state = 0;
  static_assert(sizeof(state) == 4u, "MOUNTMGR_AUTO_MOUNT_STATE is 4 bytes");
  DWORD bytes_returned = 0;
  if (::DeviceIoControl(mgr_handle, kIoctlMountMgrQueryAutoMount, nullptr, 0,
                        &state, static_cast<DWORD>(sizeof(state)),
                        &bytes_returned, nullptr) == FALSE) {
    *error_out = "IOCTL_MOUNTMGR_QUERY_AUTO_MOUNT failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  if (bytes_returned != sizeof(state)) {
    *error_out = "IOCTL_MOUNTMGR_QUERY_AUTO_MOUNT returned " +
                 std::to_string(bytes_returned) + " bytes, expected 4";
    return false;
  }
  *enabled_out = (state != 0u);
  return true;
}

bool SetMountMgrAutoMount(HANDLE mgr_handle, bool enabled,
                          std::string *error_out) {
  // MOUNTMGR_SET_AUTO_MOUNT wraps MOUNTMGR_AUTO_MOUNT_STATE (4-byte enum).
  DWORD state = enabled ? 1u : 0u;
  static_assert(sizeof(state) == 4u, "MOUNTMGR_AUTO_MOUNT_STATE is 4 bytes");
  DWORD bytes_returned = 0;
  if (::DeviceIoControl(mgr_handle, kIoctlMountMgrSetAutoMount, &state,
                        static_cast<DWORD>(sizeof(state)), nullptr, 0,
                        &bytes_returned, nullptr) == FALSE) {
    *error_out = "IOCTL_MOUNTMGR_SET_AUTO_MOUNT failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  return true;
}

void ExpectMountMgrAutoMount(HANDLE mgr_handle, bool expected,
                             const char *stage) {
  bool observed = !expected;
  std::string error;
  ASSERT_TRUE(QueryMountMgrAutoMount(mgr_handle, &observed, &error))
      << stage << ": " << error;
  ASSERT_EQ(observed, expected) << "AutoMount changed at stage: " << stage;
}

struct AutoMountRestoreGuard {
  HANDLE handle = nullptr;
  bool initial_state = true;
  bool restored = false;

  AutoMountRestoreGuard(HANDLE mgr_handle, bool state) noexcept
      : handle(mgr_handle), initial_state(state) {}
  AutoMountRestoreGuard(const AutoMountRestoreGuard &) = delete;
  AutoMountRestoreGuard &operator=(const AutoMountRestoreGuard &) = delete;

  ~AutoMountRestoreGuard() {
    if (!restored) {
      std::string restore_err;
      if (!SetMountMgrAutoMount(handle, initial_state, &restore_err)) {
        ADD_FAILURE() << "AutoMount restore in guard failed: " << restore_err;
      }
    }
  }
};

std::wstring ExtractDriverInfoDeviceName(const EVENT_DRIVER_INFO &info) {
  const size_t max_chars = std::size(info.DeviceName);
  size_t len = 0;
  while (len < max_chars && info.DeviceName[len] != L'\0') {
    ++len;
  }
  return std::wstring(info.DeviceName, len);
}

// Releases a raw FSCTL_EVENT_START mount strictly by its kernel DeviceName so
// unwinding an older mount never releases a newer replacement sharing the same
// mount point.
struct ScopedRawDeviceRelease {
  std::wstring device_name;
  std::wstring mount_point;
  DWORD timeout_ms = 0;
  bool active = false;

  explicit ScopedRawDeviceRelease(DWORD release_timeout_ms) noexcept
      : timeout_ms(release_timeout_ms) {}
  ScopedRawDeviceRelease(const ScopedRawDeviceRelease &) = delete;
  ScopedRawDeviceRelease &operator=(const ScopedRawDeviceRelease &) = delete;

  void Arm(const EVENT_DRIVER_INFO &info, std::wstring mp) {
    device_name = ExtractDriverInfoDeviceName(info);
    mount_point = std::move(mp);
    active = !device_name.empty();
  }

  void Disarm() noexcept { active = false; }

  bool ReleaseNow(std::string *error_out = nullptr) {
    if (!active) {
      return true;
    }
    active = false;
    const std::wstring nt_path = KernelDeviceToNtPath(device_name);
    auto disk = OpenNtObject(nt_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
    if (!disk.ok()) {
      if (error_out != nullptr) {
        *error_out = "OpenNtObject(" + fstest::core::WideToUtf8(nt_path) +
                     ") failed: " + fstest::core::FormatNtStatus(disk.status);
      }
      return false;
    }
    const FsctlOutcome rel =
        SendFsctlBounded(disk.value->get(), FSCTL_EVENT_RELEASE, nullptr, 0,
                         nullptr, 0, timeout_ms);
    if (!rel.succeeded_strict()) {
      if (error_out != nullptr) {
        *error_out = "FSCTL_EVENT_RELEASE failed: " +
                     fstest::core::FormatNtStatus(rel.status);
      }
      return false;
    }
    return true;
  }

  ~ScopedRawDeviceRelease() {
    if (!active) {
      return;
    }
    if (ReleaseNow() && !mount_point.empty()) {
      static_cast<void>(WaitUntilMountAbsent(mount_point, timeout_ms));
    }
  }
};

bool WaitUntilMountAbsentOrMarkAbandoned(const std::wstring &mount_point,
                                         DWORD timeout_ms) {
  if (WaitUntilMountAbsent(mount_point, timeout_ms)) {
    return true;
  }
  RecordFatalTeardownFailure();
  MarkMountAbandoned();
  return false;
}

FsctlOutcome SendRawMountManagerStart(HANDLE global_handle,
                                      std::wstring_view mount_point,
                                      EVENT_DRIVER_INFO *info_out,
                                      DWORD timeout_ms) {
  RawEventStartParams params;
  params.mount_point = std::wstring(mount_point);
  params.flags = DOKAN_EVENT_MOUNT_MANAGER;
  const std::vector<uint8_t> start_buf = PackEventStart(params);
  *info_out = EVENT_DRIVER_INFO{};
  return SendFsctlBounded(global_handle, FSCTL_EVENT_START, start_buf.data(),
                          static_cast<ULONG>(start_buf.size()), info_out,
                          static_cast<ULONG>(sizeof(*info_out)), timeout_ms);
}

void VerifyFailedAndDuplicateDirMountPreserveAutoMount(HANDLE mgr_handle,
                                                       HANDLE global_handle,
                                                       bool desired_state,
                                                       DWORD timeout_ms) {
  MountSlot dir_slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveJunctionDir(&dir_slot, &error)) << error;
  SlotAbandonGuard dir_guard(&dir_slot);

  // 1. Failed directory mount: a missing subdirectory passes mount-point
  // normalization and enters DokanPublishMountManagerVolume (query/toggle/
  // restore AutoMount + arrival), then fails SetDirectoryReparsePoint and
  // unwinds via DokanEventRelease.
  const std::wstring missing_mp = dir_slot.mount_point() + L"\\missing";
  EVENT_DRIVER_INFO failed_info{};
  const FsctlOutcome failed_out = SendRawMountManagerStart(
      global_handle, missing_mp, &failed_info, timeout_ms);
  if (failed_out.ok() &&
      failed_info.Status == static_cast<ULONG>(DOKAN_MOUNTED)) {
    ScopedRawDeviceRelease unexpected(timeout_ms);
    unexpected.Arm(failed_info, missing_mp);
    EXPECT_TRUE(unexpected.ReleaseNow(&error)) << error;
    EXPECT_TRUE(WaitUntilMountAbsentOrMarkAbandoned(missing_mp, timeout_ms));
  }
  ASSERT_FALSE(failed_out.timed_out);
  ASSERT_EQ(failed_out.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(failed_out.status);
  ASSERT_EQ(failed_out.information, sizeof(failed_info));
  EXPECT_EQ(failed_info.Status, static_cast<ULONG>(DOKAN_START_FAILED));
  EXPECT_NE(failed_info.Flags & DOKAN_DRIVER_INFO_SET_REPARSE_POINT_FAILED, 0u);
  EXPECT_NE(failed_info.Flags & DOKAN_DRIVER_INFO_NO_MOUNT_POINT_ASSIGNED, 0u);
  ASSERT_TRUE(WaitUntilMountAbsentOrMarkAbandoned(missing_mp, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(
      ExpectMountMgrAutoMount(mgr_handle, desired_state, "after_failed_dir"));

  // 2. Duplicate directory mount (same-owner replacement) and unmount:
  // exercises MaybeUnmountOldDrive teardown plus a second Mount Manager
  // directory publish/notify cycle on the same path.
  ScopedRawDeviceRelease first_release(timeout_ms);
  EVENT_DRIVER_INFO first_info{};
  const FsctlOutcome first_out = SendRawMountManagerStart(
      global_handle, dir_slot.mount_point(), &first_info, timeout_ms);
  if (first_out.ok() &&
      first_info.Status == static_cast<ULONG>(DOKAN_MOUNTED)) {
    first_release.Arm(first_info, dir_slot.mount_point());
  }
  ASSERT_FALSE(first_out.timed_out);
  ASSERT_EQ(first_out.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(first_out.status);
  ASSERT_EQ(first_out.information, sizeof(first_info));
  ASSERT_EQ(first_info.Status, static_cast<ULONG>(DOKAN_MOUNTED));
  ASSERT_TRUE(first_release.active);
  ASSERT_NO_FATAL_FAILURE(
      ExpectMountMgrAutoMount(mgr_handle, desired_state, "after_first_dir"));

  ScopedRawDeviceRelease second_release(timeout_ms);
  EVENT_DRIVER_INFO second_info{};
  const FsctlOutcome second_out = SendRawMountManagerStart(
      global_handle, dir_slot.mount_point(), &second_info, timeout_ms);
  if (second_out.ok() &&
      (second_info.Flags & DOKAN_DRIVER_INFO_OLD_DRIVE_UNMOUNTED) != 0u) {
    first_release.Disarm();
  }
  if (second_out.ok() &&
      second_info.Status == static_cast<ULONG>(DOKAN_MOUNTED)) {
    second_release.Arm(second_info, dir_slot.mount_point());
  }
  ASSERT_FALSE(second_out.timed_out);
  ASSERT_EQ(second_out.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(second_out.status);
  ASSERT_EQ(second_out.information, sizeof(second_info));
  ASSERT_EQ(second_info.Status, static_cast<ULONG>(DOKAN_MOUNTED));
  EXPECT_NE(second_info.Flags & DOKAN_DRIVER_INFO_OLD_DRIVE_UNMOUNTED, 0u);
  ASSERT_TRUE(second_release.active);
  EXPECT_NE(second_release.device_name, first_release.device_name);
  ASSERT_NO_FATAL_FAILURE(ExpectMountMgrAutoMount(mgr_handle, desired_state,
                                                  "after_duplicate_dir"));

  ASSERT_TRUE(second_release.ReleaseNow(&error)) << error;
  ASSERT_TRUE(WaitUntilMountAbsent(dir_slot.mount_point(), timeout_ms));
  const DWORD post_attrs = ::GetFileAttributesW(dir_slot.mount_point().c_str());
  ASSERT_NE(post_attrs, INVALID_FILE_ATTRIBUTES);
  EXPECT_EQ(post_attrs & FILE_ATTRIBUTE_REPARSE_POINT, 0u);
  ASSERT_NO_FATAL_FAILURE(
      ExpectMountMgrAutoMount(mgr_handle, desired_state, "after_dir_unmount"));
  dir_guard.Disarm();
}

void VerifyForcedDriveMountWithAutoMountDisabled(HANDLE mgr_handle,
                                                 HANDLE global_handle,
                                                 DWORD timeout_ms) {
  // With AutoMount disabled, volume arrival does not auto-assign a drive
  // letter, so EnsureDriveLetterMountPoint exercises DokanSendVolumeCreatePoint
  // (IOCTL_MOUNTMGR_CREATE_POINT).
  MountSlot drive_slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&drive_slot, &error)) << error;
  SlotAbandonGuard drive_guard(&drive_slot);

  ScopedRawDeviceRelease drive_release(timeout_ms);
  EVENT_DRIVER_INFO drive_info{};
  const FsctlOutcome drive_out = SendRawMountManagerStart(
      global_handle, drive_slot.mount_point(), &drive_info, timeout_ms);
  std::wstring actual_mp = drive_slot.mount_point();
  if (drive_out.ok() && drive_info.ActualDriveLetter >= L'A' &&
      drive_info.ActualDriveLetter <= L'Z') {
    actual_mp = std::wstring(1, drive_info.ActualDriveLetter) + L":\\";
  }
  if (drive_out.ok() &&
      drive_info.Status == static_cast<ULONG>(DOKAN_MOUNTED)) {
    drive_release.Arm(drive_info, actual_mp);
  }
  ASSERT_FALSE(drive_out.timed_out);
  ASSERT_EQ(drive_out.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(drive_out.status);
  ASSERT_EQ(drive_out.information, sizeof(drive_info));
  ASSERT_EQ(drive_info.Status, static_cast<ULONG>(DOKAN_MOUNTED));
  EXPECT_NE(drive_info.Flags & DOKAN_DRIVER_INFO_MOUNT_FORCED, 0u);
  EXPECT_EQ(drive_info.ActualDriveLetter, drive_slot.drive_letter());
  ASSERT_TRUE(drive_release.active);
  ASSERT_NO_FATAL_FAILURE(
      ExpectMountMgrAutoMount(mgr_handle, false, "after_forced_drive_mount"));

  const bool released = drive_release.ReleaseNow(&error);
  const bool actual_absent =
      (actual_mp == drive_slot.mount_point()) ||
      WaitUntilMountAbsentOrMarkAbandoned(actual_mp, timeout_ms);
  ASSERT_TRUE(released) << error;
  ASSERT_TRUE(actual_absent);
  ASSERT_TRUE(WaitUntilMountAbsent(drive_slot.mount_point(), timeout_ms));
  ASSERT_NO_FATAL_FAILURE(
      ExpectMountMgrAutoMount(mgr_handle, false, "after_forced_drive_unmount"));
  drive_guard.Disarm();
}

TEST(TeardownAndMountSuite,
     MountManagerFailedAndDuplicateMountsPreserveAutoMount) {
  // Temporarily toggles machine-wide Mount Manager AutoMount (restored on
  // normal and assertion-failure exits via AutoMountRestoreGuard; disposable VM
  // recommended) to verify failed, duplicate, and forced Mount Manager
  // mount/unmount paths leave AutoMount unchanged.
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  fstest::core::UniqueHandle mgr_handle(
      ::CreateFileW(L"\\\\.\\MountPointManager", GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(mgr_handle.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  bool initial_auto_mount = true;
  std::string error;
  ASSERT_TRUE(
      QueryMountMgrAutoMount(mgr_handle.get(), &initial_auto_mount, &error))
      << error;
  AutoMountRestoreGuard restore_guard(mgr_handle.get(), initial_auto_mount);

  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

  for (const bool desired_state : {false, true}) {
    SCOPED_TRACE(desired_state ? "auto_mount=true" : "auto_mount=false");
    ASSERT_TRUE(SetMountMgrAutoMount(mgr_handle.get(), desired_state, &error))
        << error;
    ASSERT_NO_FATAL_FAILURE(
        ExpectMountMgrAutoMount(mgr_handle.get(), desired_state, "initial"));
    ASSERT_NO_FATAL_FAILURE(VerifyFailedAndDuplicateDirMountPreserveAutoMount(
        mgr_handle.get(), global.value->get(), desired_state, timeout_ms));
    if (!desired_state) {
      ASSERT_NO_FATAL_FAILURE(VerifyForcedDriveMountWithAutoMountDisabled(
          mgr_handle.get(), global.value->get(), timeout_ms));
    }
  }

  ASSERT_TRUE(
      SetMountMgrAutoMount(mgr_handle.get(), initial_auto_mount, &error))
      << error;
  bool verified_restored = !initial_auto_mount;
  ASSERT_TRUE(
      QueryMountMgrAutoMount(mgr_handle.get(), &verified_restored, &error))
      << error;
  ASSERT_EQ(verified_restored, initial_auto_mount);
  restore_guard.restored = true;
}

// Verifies DokanCreateFileSystem synchronously arms Vcb->HasEventWait via a
// DOKAN_EVENT_INFO_NONBLOCKING FSCTL_EVENT_PROCESS_N_PULL probe before invoking
// Mounted so immediate opens enter normal event dispatch (#1210, #1488).
TEST(TeardownAndMountSuite, MountCallbackGuaranteesDispatchReady) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const int total_rounds =
      GetTestConfig().churn_mounts * GetTestConfig().churn_rounds;
  for (int round = 0; round < total_rounds; ++round) {
    SCOPED_TRACE("round=" + std::to_string(round));
    auto fs = ControllableFs::Create(L"ReadyProbeVol");
    auto observed = std::make_shared<std::atomic<bool>>(false);
    fs->SetHook(FsOp::kCreate, [observed](const OpContext &ctx, NTSTATUS *st) {
      if (ctx.normalized_path == L"\\__DISPATCH_PROBE__") {
        observed->store(true, std::memory_order_release);
        *st = STATUS_OBJECT_NAME_NOT_FOUND;
        return true;
      }
      return false;
    });

    ScopedMount mount;
    std::string error;
    ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;

    const std::wstring probe = mount.Path(L"__dispatch_probe__");
    ::SetLastError(ERROR_SUCCESS);
    fstest::core::UniqueHandle h(
        ::CreateFileW(probe.c_str(), FILE_READ_ATTRIBUTES, kShareAll, nullptr,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    const DWORD open_err = h.valid() ? ERROR_SUCCESS : ::GetLastError();
    const bool hit_create = observed->load(std::memory_order_acquire);
    const bool got_dummy_handle = h.valid();
    h.reset();

    ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;

    EXPECT_TRUE(hit_create)
        << "Immediate post-Mounted open bypassed user-mode FsOp::kCreate";
    EXPECT_FALSE(got_dummy_handle)
        << "Immediate post-Mounted open returned a dummy handle for a missing "
           "file";
    EXPECT_EQ(open_err, static_cast<DWORD>(ERROR_FILE_NOT_FOUND))
        << fstest::core::FormatWin32Error(open_err);
    if (!hit_create || got_dummy_handle ||
        open_err != static_cast<DWORD>(ERROR_FILE_NOT_FOUND)) {
      break;
    }
  }
}

void AssertPreMountPathsRejected(const wchar_t *const *paths, size_t count,
                                 const std::wstring &base_nt,
                                 DWORD timeout_ms) {
  for (size_t i = 0; i < count; ++i) {
    const std::wstring target = base_nt + paths[i];
    SCOPED_TRACE(fstest::core::WideToUtf8(target));
    auto status = std::make_shared<std::atomic<NTSTATUS>>(STATUS_UNSUCCESSFUL);
    ScopedWorker opener(timeout_ms);
    ASSERT_TRUE(opener.Start([target, status] {
      auto res = OpenNtObject(target, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                              kShareAll, FILE_SYNCHRONOUS_IO_NONALERT);
      status->store(res.status, std::memory_order_release);
    }));
    ASSERT_TRUE(opener.Join(timeout_ms))
        << "Pre-mount open deadlocked on " << fstest::core::WideToUtf8(target);
    const NTSTATUS got = status->load(std::memory_order_acquire);
    EXPECT_EQ(got, STATUS_NO_SUCH_FILE) << fstest::core::FormatNtStatus(got);
  }
}

struct PreMountVolumeQueryResult {
  NTSTATUS open_status = STATUS_UNSUCCESSFUL;
  ULONG_PTR open_info = 0;
  NTSTATUS dev_status = STATUS_UNSUCCESSFUL;
  ULONG_PTR dev_info = 0;
  fstest::nt::FileFsDeviceInfo dev{};
  NTSTATUS vol_status = STATUS_UNSUCCESSFUL;
  ULONG_PTR vol_info = 0;
  ULONG vol_serial = 0;
  BOOLEAN vol_supports_objects = TRUE;
  ULONG vol_label_len = 0;
  std::wstring vol_label;
  NTSTATUS size_status = STATUS_UNSUCCESSFUL;
  ULONG_PTR size_info = 0;
  fstest::nt::FileFsSizeInfo size{};
  NTSTATUS attr_status = STATUS_UNSUCCESSFUL;
  ULONG_PTR attr_info = 0;
  ULONG attr_flags = 0;
  LONG attr_max_comp = 0;
  ULONG attr_name_len = 0;
  std::wstring attr_name;
  NTSTATUS full_size_status = STATUS_UNSUCCESSFUL;
  ULONG_PTR full_size_info = 0;
  fstest::nt::FileFsFullSizeInfo full_size{};
};

void RunPreMountVolumeQueries(const std::wstring &root_nt,
                              PreMountVolumeQueryResult *out) {
  auto root = OpenNtObject(root_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           kShareAll, FILE_SYNCHRONOUS_IO_NONALERT);
  out->open_status = root.status;
  out->open_info = root.information;
  if (!root.ok()) {
    return;
  }
  const auto &ntdll = fstest::core::Ntdll();
  fstest::nt::IoStatusBlock iosb{};

  out->dev_status = ntdll.NtQueryVolumeInformationFile(
      root.value->get(), &iosb, &out->dev, static_cast<ULONG>(sizeof(out->dev)),
      fstest::nt::FsInfoClass::FileFsDeviceInformation);
  out->dev_info = iosb.information;

  alignas(uint64_t) uint8_t vol_buf[128] = {};
  iosb = {};
  out->vol_status = ntdll.NtQueryVolumeInformationFile(
      root.value->get(), &iosb, vol_buf, static_cast<ULONG>(sizeof(vol_buf)),
      fstest::nt::FsInfoClass::FileFsVolumeInformation);
  out->vol_info = iosb.information;
  constexpr size_t kVolHdr =
      offsetof(fstest::nt::FileFsVolumeInfo, volume_label);
  if (out->vol_status == STATUS_SUCCESS && iosb.information >= kVolHdr) {
    const auto *vi =
        reinterpret_cast<const fstest::nt::FileFsVolumeInfo *>(vol_buf);
    out->vol_serial = vi->volume_serial_number;
    out->vol_supports_objects = vi->supports_objects;
    out->vol_label_len = vi->volume_label_length;
    if (vi->volume_label_length <= sizeof(vol_buf) - kVolHdr &&
        (vi->volume_label_length % sizeof(wchar_t)) == 0) {
      out->vol_label.resize(vi->volume_label_length / sizeof(wchar_t));
      std::memcpy(out->vol_label.data(), vi->volume_label,
                  vi->volume_label_length);
    }
  }

  iosb = {};
  out->size_status = ntdll.NtQueryVolumeInformationFile(
      root.value->get(), &iosb, &out->size,
      static_cast<ULONG>(sizeof(out->size)),
      fstest::nt::FsInfoClass::FileFsSizeInformation);
  out->size_info = iosb.information;

  alignas(uint64_t) uint8_t attr_buf[128] = {};
  iosb = {};
  out->attr_status = ntdll.NtQueryVolumeInformationFile(
      root.value->get(), &iosb, attr_buf, static_cast<ULONG>(sizeof(attr_buf)),
      fstest::nt::FsInfoClass::FileFsAttributeInformation);
  out->attr_info = iosb.information;
  constexpr size_t kAttrHdr =
      offsetof(fstest::nt::FileFsAttributeInfo, file_system_name);
  if (out->attr_status == STATUS_SUCCESS && iosb.information >= kAttrHdr) {
    const auto *ai =
        reinterpret_cast<const fstest::nt::FileFsAttributeInfo *>(attr_buf);
    out->attr_flags = ai->file_system_attributes;
    out->attr_max_comp = ai->maximum_component_name_length;
    out->attr_name_len = ai->file_system_name_length;
    if (ai->file_system_name_length <= sizeof(attr_buf) - kAttrHdr &&
        (ai->file_system_name_length % sizeof(wchar_t)) == 0) {
      out->attr_name.resize(ai->file_system_name_length / sizeof(wchar_t));
      std::memcpy(out->attr_name.data(), ai->file_system_name,
                  ai->file_system_name_length);
    }
  }

  iosb = {};
  out->full_size_status = ntdll.NtQueryVolumeInformationFile(
      root.value->get(), &iosb, &out->full_size,
      static_cast<ULONG>(sizeof(out->full_size)),
      fstest::nt::FsInfoClass::FileFsFullSizeInformation);
  out->full_size_info = iosb.information;
}

TEST(TeardownAndMountSuite, PreMountWindowRejectsSpecialFilesWithoutDeadlock) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;

  const std::wstring base_nt =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":";
  const wchar_t *kRejectedPaths[] = {
      L"\\snapvol.cfg",
      L"\\SNAPVOL.CFG",
      L"\\System Volume Information",
  };
  ASSERT_NO_FATAL_FAILURE(AssertPreMountPathsRejected(
      kRejectedPaths, std::size(kRejectedPaths), base_nt, timeout_ms));

  // Opening the root and querying all five pre-mount FileFs* classes must also
  // complete immediately without event-pull threads attached.
  auto qres = std::make_shared<PreMountVolumeQueryResult>();
  const std::wstring root_nt = base_nt + L"\\";
  ScopedWorker query_worker(timeout_ms);
  ASSERT_TRUE(query_worker.Start(
      [root_nt, qres] { RunPreMountVolumeQueries(root_nt, qres.get()); }));
  ASSERT_TRUE(query_worker.Join(timeout_ms))
      << "Pre-mount FileFs* queries deadlocked";
  ASSERT_EQ(qres->open_status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(qres->open_status);
  EXPECT_EQ(qres->open_info, fstest::nt::kFileOpened);

  constexpr ULONG kFileDeviceIsMounted = 0x00000020u;
  EXPECT_EQ(qres->dev_status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(qres->dev_status);
  EXPECT_EQ(qres->dev_info, sizeof(fstest::nt::FileFsDeviceInfo));
  EXPECT_EQ(qres->dev.device_type, static_cast<ULONG>(FILE_DEVICE_DISK));
  EXPECT_EQ(qres->dev.characteristics, kFileDeviceIsMounted);

  // Pre-mount FileFsVolumeInformation sizes IoStatus.Information from
  // FIELD_OFFSET(FILE_FS_VOLUME_INFORMATION, VolumeLabel) (28 for "DOKAN").
  constexpr ULONG kExpectedVolLabelBytes = 5u * sizeof(wchar_t);
  EXPECT_EQ(qres->vol_status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(qres->vol_status);
  EXPECT_EQ(qres->vol_info,
            offsetof(fstest::nt::FileFsVolumeInfo, volume_label) +
                kExpectedVolLabelBytes);
  EXPECT_EQ(qres->vol_serial, 0x19831116u);
  EXPECT_EQ(qres->vol_supports_objects, FALSE);
  EXPECT_EQ(qres->vol_label_len, kExpectedVolLabelBytes);
  EXPECT_EQ(qres->vol_label, L"DOKAN");

  constexpr LONGLONG kExpectedTotalUnits =
      (1024LL * 1024LL * 1024LL) / DOKAN_DEFAULT_ALLOCATION_UNIT_SIZE;
  constexpr LONGLONG kExpectedFreeUnits =
      (512LL * 1024LL * 1024LL) / DOKAN_DEFAULT_ALLOCATION_UNIT_SIZE;
  EXPECT_EQ(qres->size_status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(qres->size_status);
  EXPECT_EQ(qres->size_info, sizeof(fstest::nt::FileFsSizeInfo));
  EXPECT_EQ(qres->size.total_allocation_units.QuadPart, kExpectedTotalUnits);
  EXPECT_EQ(qres->size.available_allocation_units.QuadPart, kExpectedFreeUnits);
  EXPECT_EQ(qres->size.sectors_per_allocation_unit,
            static_cast<ULONG>(DOKAN_DEFAULT_ALLOCATION_UNIT_SIZE /
                               DOKAN_DEFAULT_SECTOR_SIZE));
  EXPECT_EQ(qres->size.bytes_per_sector,
            static_cast<ULONG>(DOKAN_DEFAULT_SECTOR_SIZE));

  // Pre-mount FileFsAttributeInformation sizes IoStatus.Information from
  // FIELD_OFFSET(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName) (20 for
  // "NTFS") and reports NTFS's 255-character MaximumComponentNameLength.
  constexpr ULONG kExpectedFsNameBytes = 4u * sizeof(wchar_t);
  constexpr ULONG kExpectedAttrs = FILE_SUPPORTS_HARD_LINKS |
                                   FILE_CASE_SENSITIVE_SEARCH |
                                   FILE_CASE_PRESERVED_NAMES;
  EXPECT_EQ(qres->attr_status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(qres->attr_status);
  EXPECT_EQ(qres->attr_info,
            offsetof(fstest::nt::FileFsAttributeInfo, file_system_name) +
                kExpectedFsNameBytes);
  EXPECT_EQ(qres->attr_flags, kExpectedAttrs);
  EXPECT_EQ(qres->attr_max_comp, 255);
  EXPECT_EQ(qres->attr_name_len, kExpectedFsNameBytes);
  EXPECT_EQ(qres->attr_name, L"NTFS");

  EXPECT_EQ(qres->full_size_status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(qres->full_size_status);
  EXPECT_EQ(qres->full_size_info, sizeof(fstest::nt::FileFsFullSizeInfo));
  EXPECT_EQ(qres->full_size.total_allocation_units.QuadPart,
            kExpectedTotalUnits);
  EXPECT_EQ(qres->full_size.caller_available_allocation_units.QuadPart,
            kExpectedFreeUnits);
  EXPECT_EQ(qres->full_size.actual_available_allocation_units.QuadPart,
            kExpectedFreeUnits);
  EXPECT_EQ(qres->full_size.sectors_per_allocation_unit,
            static_cast<ULONG>(DOKAN_DEFAULT_ALLOCATION_UNIT_SIZE /
                               DOKAN_DEFAULT_SECTOR_SIZE));
  EXPECT_EQ(qres->full_size.bytes_per_sector,
            static_cast<ULONG>(DOKAN_DEFAULT_SECTOR_SIZE));

  bool primary_release = false;
  const bool released = session.Release(timeout_ms, &primary_release);
  const bool absent = WaitUntilMountAbsent(slot.mount_point(), timeout_ms);
  EXPECT_TRUE(released);
  EXPECT_TRUE(primary_release);
  EXPECT_TRUE(absent);
  if (released && absent) {
    slot_guard.Disarm();
  }
}

TEST(TeardownAndMountSuite,
     PreMountWindowRejectsSystemVolumeInformationCaseInsensitively) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;

  const std::wstring base_nt =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":";
  const wchar_t *kCaseVariantPaths[] = {
      L"\\system volume information",
      L"\\SYSTEM VOLUME INFORMATION",
      L"\\system volume information\\WPSettings.dat",
  };
  ASSERT_NO_FATAL_FAILURE(AssertPreMountPathsRejected(
      kCaseVariantPaths, std::size(kCaseVariantPaths), base_nt, timeout_ms));

  bool primary_release = false;
  const bool released = session.Release(timeout_ms, &primary_release);
  const bool absent = WaitUntilMountAbsent(slot.mount_point(), timeout_ms);
  EXPECT_TRUE(released);
  EXPECT_TRUE(primary_release);
  EXPECT_TRUE(absent);
  if (released && absent) {
    slot_guard.Disarm();
  }
}

constexpr uint8_t kPreStartPoisonByte = 0xCCu;
constexpr uint64_t kPreStartPoisonWord = 0xCCCCCCCCCCCCCCCCULL;
constexpr size_t kPreStartQueryBufWords = 8u;
constexpr size_t kPreStartQueryBufBytes =
    kPreStartQueryBufWords * sizeof(uint64_t);
constexpr ULONG kPreStartBaseFsAttrs = FILE_SUPPORTS_HARD_LINKS |
                                       FILE_CASE_SENSITIVE_SEARCH |
                                       FILE_CASE_PRESERVED_NAMES;
constexpr ULONG kPostPullBaseFsAttrs =
    kPreStartBaseFsAttrs | FILE_UNICODE_ON_DISK;

constexpr UCHAR kRawIrpMjCreate = 0x00;
constexpr UCHAR kRawIrpMjClose = 0x02;
constexpr UCHAR kRawIrpMjQueryVolumeInformation = 0x0A;
constexpr UCHAR kRawIrpMjCleanup = 0x12;

struct PreStartVarQuerySample {
  ULONG request_len = 0;
  NTSTATUS status = STATUS_UNSUCCESSFUL;
  ULONG_PTR information = 0;
  std::vector<uint8_t> bytes;
};

struct PreStartVarQueryExpectation {
  ULONG request_len;
  NTSTATUS status;
  size_t copy_bytes;
};

PreStartVarQuerySample QueryVolumeInfoPoisoned(
    HANDLE handle, fstest::nt::FsInfoClass info_class, ULONG request_len) {
  // Heap-allocate uint64_t words so the buffer stays 8-byte aligned on both
  // x64 and Win32 (MSVC x86 only guarantees 4-byte stack alignment).
  const size_t needed_words =
      (static_cast<size_t>(request_len) + sizeof(uint64_t) - 1u) /
      sizeof(uint64_t);
  const size_t word_count = (std::max)(kPreStartQueryBufWords, needed_words);
  const size_t total_bytes = word_count * sizeof(uint64_t);
  std::vector<uint64_t> words(word_count, kPreStartPoisonWord);
  fstest::nt::IoStatusBlock iosb{};
  PreStartVarQuerySample sample;
  sample.request_len = request_len;
  sample.status = fstest::core::Ntdll().NtQueryVolumeInformationFile(
      handle, &iosb, words.data(), request_len, info_class);
  sample.information = iosb.information;
  sample.bytes.resize(total_bytes);
  std::memcpy(sample.bytes.data(), words.data(), total_bytes);
  return sample;
}

void ExpectPoisonTail(const std::vector<uint8_t> &bytes, size_t start_offset) {
  for (size_t i = start_offset; i < bytes.size(); ++i) {
    if (bytes[i] != kPreStartPoisonByte) {
      ADD_FAILURE() << "Unexpected write at byte offset " << i << ": got 0x"
                    << std::hex << static_cast<unsigned>(bytes[i])
                    << ", expected 0xcc";
      return;
    }
  }
}

void ExpectPreStartVolumeInfoSample(const PreStartVarQuerySample &sample,
                                    const PreStartVarQueryExpectation &exp) {
  constexpr size_t kVolHdr =
      offsetof(fstest::nt::FileFsVolumeInfo, volume_label);
  static_assert(offsetof(fstest::nt::FileFsVolumeInfo, supports_objects) ==
                16u);
  static_assert(kVolHdr == 18u);
  static_assert(sizeof(fstest::nt::FileFsVolumeInfo) == 24u);
  constexpr wchar_t kLabel[] = L"DOKAN";
  constexpr ULONG kLabelBytes =
      static_cast<ULONG>((std::size(kLabel) - 1u) * sizeof(wchar_t));

  SCOPED_TRACE("FileFsVolumeInformation len=" +
               std::to_string(exp.request_len));
  ASSERT_EQ(sample.bytes.size(), kPreStartQueryBufBytes);
  EXPECT_EQ(sample.status, exp.status)
      << fstest::core::FormatNtStatus(sample.status);
  if (exp.status == STATUS_INFO_LENGTH_MISMATCH) {
    ExpectPoisonTail(sample.bytes, 0u);
    return;
  }

  const size_t expected_info = kVolHdr + exp.copy_bytes;
  EXPECT_EQ(sample.information, expected_info);
  fstest::nt::FileFsVolumeInfo hdr{};
  std::memcpy(&hdr, sample.bytes.data(), kVolHdr);
  EXPECT_EQ(hdr.volume_creation_time.QuadPart, 0);
  EXPECT_EQ(hdr.volume_serial_number, 0x19831116u);
  EXPECT_EQ(hdr.volume_label_length, kLabelBytes);
  EXPECT_EQ(hdr.supports_objects, FALSE);
  // Alignment padding byte between SupportsObjects (16) and VolumeLabel (18).
  EXPECT_EQ(sample.bytes[17], 0u);
  EXPECT_EQ(std::memcmp(sample.bytes.data() + kVolHdr, kLabel, exp.copy_bytes),
            0);
  ExpectPoisonTail(sample.bytes, expected_info);
}

void ExpectAttrInfoSample(const PreStartVarQuerySample &sample,
                          const PreStartVarQueryExpectation &exp,
                          ULONG expected_attrs) {
  constexpr size_t kAttrHdr =
      offsetof(fstest::nt::FileFsAttributeInfo, file_system_name);
  static_assert(kAttrHdr == 12u);
  static_assert(sizeof(fstest::nt::FileFsAttributeInfo) == 16u);
  constexpr wchar_t kFsName[] = L"NTFS";

  SCOPED_TRACE("FileFsAttributeInformation len=" +
               std::to_string(exp.request_len));
  ASSERT_EQ(sample.bytes.size(), kPreStartQueryBufBytes);
  EXPECT_EQ(sample.status, exp.status)
      << fstest::core::FormatNtStatus(sample.status);
  if (exp.status == STATUS_INFO_LENGTH_MISMATCH) {
    ExpectPoisonTail(sample.bytes, 0u);
    return;
  }

  const size_t expected_info = kAttrHdr + exp.copy_bytes;
  EXPECT_EQ(sample.information, expected_info);
  fstest::nt::FileFsAttributeInfo hdr{};
  std::memcpy(&hdr, sample.bytes.data(), kAttrHdr);
  EXPECT_EQ(hdr.file_system_attributes, expected_attrs);
  EXPECT_EQ(hdr.maximum_component_name_length, 255);
  EXPECT_EQ(hdr.file_system_name_length, static_cast<ULONG>(exp.copy_bytes));
  EXPECT_EQ(
      std::memcmp(sample.bytes.data() + kAttrHdr, kFsName, exp.copy_bytes), 0);
  ExpectPoisonTail(sample.bytes, expected_info);
}

struct PreStartSizingBatch {
  NTSTATUS open_status = STATUS_UNSUCCESSFUL;
  std::vector<PreStartVarQuerySample> vol_samples;
  std::vector<PreStartVarQuerySample> attr_samples;
  std::vector<PreStartVarQuerySample> size_samples;
  std::vector<PreStartVarQuerySample> full_size_samples;
};

void ExpectPreStartFixedSizeSample(const PreStartVarQuerySample &sample,
                                   bool full_size) {
  size_t struct_size = sizeof(fstest::nt::FileFsSizeInfo);
  if (full_size) {
    struct_size = sizeof(fstest::nt::FileFsFullSizeInfo);
  }
  SCOPED_TRACE("full_size=" + std::to_string(full_size ? 1 : 0) +
               " req_len=" + std::to_string(sample.request_len));
  if (sample.request_len < struct_size) {
    // NtQueryVolumeInformationFile rejects short user-mode buffers with
    // STATUS_INFO_LENGTH_MISMATCH in the I/O Manager before issuing an IRP;
    // dokan3.sys's STATUS_BUFFER_TOO_SMALL and NULL-SystemBuffer guards cover
    // direct kernel-mode callers.
    EXPECT_EQ(sample.status, STATUS_INFO_LENGTH_MISMATCH)
        << fstest::core::FormatNtStatus(sample.status);
    EXPECT_EQ(sample.information, 0u);
    ExpectPoisonTail(sample.bytes, 0u);
    return;
  }
  ASSERT_EQ(sample.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(sample.status);
  EXPECT_EQ(sample.information, struct_size);
  ASSERT_GE(sample.bytes.size(), struct_size);
  constexpr LONGLONG kExpectedTotalUnits =
      (1024LL * 1024LL * 1024LL) / DOKAN_DEFAULT_ALLOCATION_UNIT_SIZE;
  constexpr LONGLONG kExpectedFreeUnits =
      (512LL * 1024LL * 1024LL) / DOKAN_DEFAULT_ALLOCATION_UNIT_SIZE;
  constexpr ULONG kExpectedSectorsPerUnit = static_cast<ULONG>(
      DOKAN_DEFAULT_ALLOCATION_UNIT_SIZE / DOKAN_DEFAULT_SECTOR_SIZE);
  if (full_size) {
    fstest::nt::FileFsFullSizeInfo info{};
    std::memcpy(&info, sample.bytes.data(), sizeof(info));
    EXPECT_EQ(info.total_allocation_units.QuadPart, kExpectedTotalUnits);
    EXPECT_EQ(info.caller_available_allocation_units.QuadPart,
              kExpectedFreeUnits);
    EXPECT_EQ(info.actual_available_allocation_units.QuadPart,
              kExpectedFreeUnits);
    EXPECT_EQ(info.sectors_per_allocation_unit, kExpectedSectorsPerUnit);
    EXPECT_EQ(info.bytes_per_sector,
              static_cast<ULONG>(DOKAN_DEFAULT_SECTOR_SIZE));
  } else {
    fstest::nt::FileFsSizeInfo info{};
    std::memcpy(&info, sample.bytes.data(), sizeof(info));
    EXPECT_EQ(info.total_allocation_units.QuadPart, kExpectedTotalUnits);
    EXPECT_EQ(info.available_allocation_units.QuadPart, kExpectedFreeUnits);
    EXPECT_EQ(info.sectors_per_allocation_unit, kExpectedSectorsPerUnit);
    EXPECT_EQ(info.bytes_per_sector,
              static_cast<ULONG>(DOKAN_DEFAULT_SECTOR_SIZE));
  }
  ExpectPoisonTail(sample.bytes, struct_size);
}

TEST(TeardownAndMountSuite, PreStartVolumeAndAttributeInfoSizingAndZeroing) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;

  static constexpr PreStartVarQueryExpectation kVolCases[] = {
      {23u, STATUS_INFO_LENGTH_MISMATCH, 0u},
      {24u, STATUS_BUFFER_OVERFLOW, 6u},
      {25u, STATUS_BUFFER_OVERFLOW, 7u},
      {26u, STATUS_BUFFER_OVERFLOW, 8u},
      {27u, STATUS_BUFFER_OVERFLOW, 9u},
      {28u, STATUS_SUCCESS, 10u},
      {31u, STATUS_SUCCESS, 10u},
      {32u, STATUS_SUCCESS, 10u},
  };
  static constexpr PreStartVarQueryExpectation kAttrCases[] = {
      {15u, STATUS_INFO_LENGTH_MISMATCH, 0u},
      {16u, STATUS_BUFFER_OVERFLOW, 4u},
      {17u, STATUS_BUFFER_OVERFLOW, 5u},
      {18u, STATUS_BUFFER_OVERFLOW, 6u},
      {19u, STATUS_BUFFER_OVERFLOW, 7u},
      {20u, STATUS_SUCCESS, 8u},
      {21u, STATUS_SUCCESS, 8u},
      {22u, STATUS_SUCCESS, 8u},
  };

  static constexpr ULONG kSizeLens[] = {0u, 23u, 24u, 64u};
  static constexpr ULONG kFullSizeLens[] = {0u, 31u, 32u, 64u};

  const std::wstring root_nt =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":\\";
  auto batch = std::make_shared<PreStartSizingBatch>();
  ScopedWorker worker(timeout_ms);
  ASSERT_TRUE(worker.Start([root_nt, batch] {
    auto root = OpenNtObject(root_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                             kShareAll, FILE_SYNCHRONOUS_IO_NONALERT);
    batch->open_status = root.status;
    if (!root.ok()) {
      return;
    }
    for (const auto &tc : kVolCases) {
      batch->vol_samples.push_back(QueryVolumeInfoPoisoned(
          root.value->get(), fstest::nt::FsInfoClass::FileFsVolumeInformation,
          tc.request_len));
    }
    for (const auto &tc : kAttrCases) {
      batch->attr_samples.push_back(QueryVolumeInfoPoisoned(
          root.value->get(),
          fstest::nt::FsInfoClass::FileFsAttributeInformation, tc.request_len));
    }
    for (const ULONG len : kSizeLens) {
      batch->size_samples.push_back(QueryVolumeInfoPoisoned(
          root.value->get(), fstest::nt::FsInfoClass::FileFsSizeInformation,
          len));
    }
    for (const ULONG len : kFullSizeLens) {
      batch->full_size_samples.push_back(QueryVolumeInfoPoisoned(
          root.value->get(), fstest::nt::FsInfoClass::FileFsFullSizeInformation,
          len));
    }
  }));
  ASSERT_TRUE(worker.Join(timeout_ms))
      << "Pre-start FileFs* sizing queries deadlocked";
  ASSERT_EQ(batch->open_status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(batch->open_status);
  ASSERT_EQ(batch->vol_samples.size(), std::size(kVolCases));
  ASSERT_EQ(batch->attr_samples.size(), std::size(kAttrCases));

  for (size_t i = 0; i < std::size(kVolCases); ++i) {
    ExpectPreStartVolumeInfoSample(batch->vol_samples[i], kVolCases[i]);
  }
  for (size_t i = 0; i < std::size(kAttrCases); ++i) {
    ExpectAttrInfoSample(batch->attr_samples[i], kAttrCases[i],
                         kPreStartBaseFsAttrs);
  }
  ASSERT_EQ(batch->size_samples.size(), std::size(kSizeLens));
  for (const auto &sample : batch->size_samples) {
    ExpectPreStartFixedSizeSample(sample, /*full_size=*/false);
  }
  ASSERT_EQ(batch->full_size_samples.size(), std::size(kFullSizeLens));
  for (const auto &sample : batch->full_size_samples) {
    ExpectPreStartFixedSizeSample(sample, /*full_size=*/true);
  }

  bool primary_release = false;
  const bool released = session.Release(timeout_ms, &primary_release);
  const bool absent = WaitUntilMountAbsent(slot.mount_point(), timeout_ms);
  EXPECT_TRUE(released);
  EXPECT_TRUE(primary_release);
  EXPECT_TRUE(absent);
  if (released && absent) {
    slot_guard.Disarm();
  }
}

struct AlignedEventInfoBuffer {
  std::vector<uint64_t> words;
  ULONG byte_size = 0;

  EVENT_INFORMATION *Reset(ULONG64 serial_number, ULONG64 context,
                           ULONG payload_bytes = 0) {
    constexpr size_t kBufOffset = offsetof(EVENT_INFORMATION, Buffer);
    const size_t total =
        (std::max)(sizeof(EVENT_INFORMATION),
                   kBufOffset + static_cast<size_t>(payload_bytes));
    const size_t word_count =
        (total + sizeof(uint64_t) - 1u) / sizeof(uint64_t);
    words.assign(word_count, 0u);
    byte_size = static_cast<ULONG>(total);
    auto *info = reinterpret_cast<EVENT_INFORMATION *>(words.data());
    info->Length = byte_size;
    info->SerialNumber = serial_number;
    info->Context = context;
    info->BufferLength = payload_bytes;
    return info;
  }

  uint8_t *payload() noexcept {
    return reinterpret_cast<uint8_t *>(words.data()) +
           offsetof(EVENT_INFORMATION, Buffer);
  }

  const void *data() const noexcept { return words.data(); }
};

struct RawAttrPumpState {
  fstest::core::UniqueHandle disk;
  std::shared_ptr<std::atomic<bool>> stop;
  DWORD self_pid = 0;
  DWORD timeout_ms = 0;
  std::atomic<size_t> self_attr_queries{0};
  std::atomic<NTSTATUS> last_status{STATUS_SUCCESS};
  std::atomic<bool> last_timed_out{false};
};

void FillRawAttrPumpReply(RawAttrPumpState *state, const EVENT_CONTEXT *ev,
                          AlignedEventInfoBuffer *reply_buf) {
  if (ev->MajorFunction == kRawIrpMjCreate) {
    EVENT_INFORMATION *reply = reply_buf->Reset(ev->SerialNumber, 0u);
    reply->Flags = DOKAN_EVENT_INFO_CREATE_REPLY;
    reply->Status = STATUS_OBJECT_NAME_NOT_FOUND;
    return;
  }
  if (ev->MajorFunction == kRawIrpMjCleanup) {
    reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_SUCCESS;
    return;
  }
  constexpr ULONG kAttrClass =
      static_cast<ULONG>(fstest::nt::FsInfoClass::FileFsAttributeInformation);
  if (ev->MajorFunction != kRawIrpMjQueryVolumeInformation ||
      ev->Operation.Volume.FsInformationClass != kAttrClass) {
    reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_NOT_IMPLEMENTED;
    return;
  }

  if (ev->ProcessId == state->self_pid) {
    state->self_attr_queries.fetch_add(1u, std::memory_order_acq_rel);
  }
  const ULONG caller_len = ev->Operation.Volume.BufferLength;
  if (caller_len < sizeof(fstest::nt::FileFsAttributeInfo)) {
    reply_buf->Reset(ev->SerialNumber, 0u)->Status = STATUS_BUFFER_OVERFLOW;
    return;
  }

  constexpr wchar_t kFsName[] = L"NTFS";
  constexpr ULONG kFsNameBytes =
      static_cast<ULONG>((std::size(kFsName) - 1u) * sizeof(wchar_t));
  constexpr ULONG kAttrHdr = static_cast<ULONG>(
      offsetof(fstest::nt::FileFsAttributeInfo, file_system_name));
  const ULONG avail = caller_len - kAttrHdr;
  const bool overflow = avail < kFsNameBytes;
  const ULONG copy_bytes = overflow ? avail : kFsNameBytes;
  const ULONG payload_bytes = kAttrHdr + copy_bytes;

  // Intentionally omit FILE_READ_ONLY_VOLUME so
  // DokanCompleteQueryVolumeInformation is responsible for adding it on
  // write-protected mounts.
  fstest::nt::FileFsAttributeInfo hdr{};
  hdr.file_system_attributes = kPostPullBaseFsAttrs;
  hdr.maximum_component_name_length = 255;
  hdr.file_system_name_length = copy_bytes;

  EVENT_INFORMATION *reply =
      reply_buf->Reset(ev->SerialNumber, 0u, payload_bytes);
  uint8_t *out = reply_buf->payload();
  std::memcpy(out, &hdr, kAttrHdr);
  std::memcpy(out + kAttrHdr, kFsName, copy_bytes);
  reply->Status = overflow ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
}

void RunRawAttrQueryPump(const std::shared_ptr<RawAttrPumpState> &state) {
  constexpr size_t kOutWords =
      (EVENT_CONTEXT_MAX_SIZE + sizeof(uint64_t) - 1u) / sizeof(uint64_t);
  std::vector<uint64_t> out_words(kOutWords, 0u);
  AlignedEventInfoBuffer reply_buf;
  const void *in_ptr = nullptr;
  ULONG in_size = 0;

  while (!state->stop->load(std::memory_order_acquire)) {
    const FsctlOutcome res = SendFsctlBounded(
        state->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, in_ptr, in_size,
        out_words.data(), static_cast<ULONG>(EVENT_CONTEXT_MAX_SIZE),
        state->timeout_ms);
    in_ptr = nullptr;
    in_size = 0;
    if (!res.ok()) {
      if (!state->stop->load(std::memory_order_acquire)) {
        state->last_status.store(res.status, std::memory_order_release);
      }
      if (res.timed_out) {
        state->last_timed_out.store(true, std::memory_order_release);
      }
      return;
    }
    if (res.information < sizeof(EVENT_CONTEXT)) {
      continue;
    }
    const auto *ev = reinterpret_cast<const EVENT_CONTEXT *>(out_words.data());
    if (ev->SerialNumber == 0u || ev->MajorFunction == kRawIrpMjClose) {
      continue;
    }
    FillRawAttrPumpReply(state.get(), ev, &reply_buf);
    in_ptr = reply_buf.data();
    in_size = reply_buf.byte_size;
  }

  if (in_ptr != nullptr) {
    static_cast<void>(SendFsctlBounded(state->disk.get(),
                                       FSCTL_EVENT_PROCESS_N_PULL, in_ptr,
                                       in_size, nullptr, 0, state->timeout_ms));
  }
}

void RunPreStartReadOnlyAttrCase(bool write_protect, DWORD timeout_ms) {
  SCOPED_TRACE(write_protect ? "write_protect=true" : "write_protect=false");
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  const ULONG64 event_flags = write_protect ? DOKAN_EVENT_WRITE_PROTECT : 0ULL;
  ASSERT_TRUE(session.Start(slot.mount_point(), event_flags,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;

  static constexpr PreStartVarQueryExpectation kCases[] = {
      {16u, STATUS_BUFFER_OVERFLOW, 4u}, {17u, STATUS_BUFFER_OVERFLOW, 5u},
      {18u, STATUS_BUFFER_OVERFLOW, 6u}, {20u, STATUS_SUCCESS, 8u},
      {64u, STATUS_SUCCESS, 8u},
  };
  const std::wstring root_nt =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":\\";
  auto root_handle = std::make_shared<fstest::core::UniqueHandle>();
  auto open_status = std::make_shared<NTSTATUS>(STATUS_UNSUCCESSFUL);
  auto pre_samples = std::make_shared<std::vector<PreStartVarQuerySample>>();

  {
    ScopedWorker pre_worker(timeout_ms);
    ASSERT_TRUE(
        pre_worker.Start([root_nt, root_handle, open_status, pre_samples] {
          auto root = OpenNtObject(root_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                   kShareAll, FILE_SYNCHRONOUS_IO_NONALERT);
          *open_status = root.status;
          if (!root.ok()) {
            return;
          }
          *root_handle = std::move(*root.value);
          for (const auto &tc : kCases) {
            pre_samples->push_back(QueryVolumeInfoPoisoned(
                root_handle->get(),
                fstest::nt::FsInfoClass::FileFsAttributeInformation,
                tc.request_len));
          }
        }));
    ASSERT_TRUE(pre_worker.Join(timeout_ms))
        << "Pre-start FileFsAttributeInformation query deadlocked";
  }
  ASSERT_EQ(*open_status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(*open_status);
  ASSERT_EQ(pre_samples->size(), std::size(kCases));

  const ULONG ro_bit = write_protect ? FILE_READ_ONLY_VOLUME : 0u;
  const ULONG expected_pre_attrs = kPreStartBaseFsAttrs | ro_bit;
  for (size_t i = 0; i < std::size(kCases); ++i) {
    ExpectAttrInfoSample((*pre_samples)[i], kCases[i], expected_pre_attrs);
  }

  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;
  const std::wstring disk_nt = KernelDeviceToNtPath(session.info().device_name);
  auto pump_disk = OpenNtObject(disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
  ASSERT_TRUE(pump_disk.ok()) << fstest::core::FormatNtStatus(pump_disk.status);

  // Arm Vcb->HasEventWait deterministically without dequeuing any queued event
  // so subsequent queries take the post-start user-mode completion path.
  AlignedEventInfoBuffer arm_in;
  arm_in.Reset(/*serial_number=*/0u, /*context=*/0u)->Flags =
      DOKAN_EVENT_INFO_NONBLOCKING;
  const FsctlOutcome arm_res =
      SendFsctlBounded(session.disk_handle(), FSCTL_EVENT_PROCESS_N_PULL,
                       arm_in.data(), arm_in.byte_size, nullptr, 0, timeout_ms);
  ASSERT_TRUE(arm_res.succeeded_strict())
      << fstest::core::FormatNtStatus(arm_res.status);

  auto stop = std::make_shared<std::atomic<bool>>(false);
  auto pump_state = std::make_shared<RawAttrPumpState>();
  pump_state->disk = std::move(*pump_disk.value);
  pump_state->stop = stop;
  pump_state->self_pid = ::GetCurrentProcessId();
  pump_state->timeout_ms = timeout_ms;

  auto post_samples = std::make_shared<std::vector<PreStartVarQuerySample>>();
  bool released = false;
  bool primary_release = false;
  bool pump_joined = false;
  {
    ScopedWorker pump_worker(timeout_ms);
    ScopedWorker post_worker(timeout_ms);
    RawSessionStopGuard stop_guard(&session, stop, timeout_ms);

    ASSERT_TRUE(
        pump_worker.Start([pump_state] { RunRawAttrQueryPump(pump_state); }));
    ASSERT_TRUE(post_worker.Start([root_handle, post_samples] {
      for (const auto &tc : kCases) {
        post_samples->push_back(QueryVolumeInfoPoisoned(
            root_handle->get(),
            fstest::nt::FsInfoClass::FileFsAttributeInformation,
            tc.request_len));
      }
    }));
    ASSERT_TRUE(post_worker.Join(timeout_ms))
        << "Post-pull FileFsAttributeInformation query deadlocked";
    root_handle->reset();

    stop->store(true, std::memory_order_release);
    released = session.Release(timeout_ms, &primary_release);
    stop_guard.released = true;
    pump_joined = pump_worker.Join(timeout_ms);
    EXPECT_TRUE(pump_joined);
  }
  if (pump_joined) {
    pump_state->disk.reset();
  }

  const bool absent = WaitUntilMountAbsent(slot.mount_point(), timeout_ms);
  EXPECT_TRUE(released);
  EXPECT_TRUE(primary_release);
  EXPECT_TRUE(absent);
  if (released && absent) {
    slot_guard.Disarm();
  }

  EXPECT_FALSE(pump_state->last_timed_out.load(std::memory_order_acquire));
  EXPECT_EQ(pump_state->last_status.load(std::memory_order_acquire),
            STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             pump_state->last_status.load(std::memory_order_acquire));
  EXPECT_GE(pump_state->self_attr_queries.load(std::memory_order_acquire),
            std::size(kCases));
  ASSERT_EQ(post_samples->size(), std::size(kCases));

  const ULONG expected_post_attrs = kPostPullBaseFsAttrs | ro_bit;
  for (size_t i = 0; i < std::size(kCases); ++i) {
    ExpectAttrInfoSample((*post_samples)[i], kCases[i], expected_post_attrs);
    ULONG pre_flags = 0;
    ULONG post_flags = 0;
    std::memcpy(&pre_flags, (*pre_samples)[i].bytes.data(), sizeof(pre_flags));
    std::memcpy(&post_flags, (*post_samples)[i].bytes.data(),
                sizeof(post_flags));
    EXPECT_EQ(pre_flags & FILE_READ_ONLY_VOLUME,
              post_flags & FILE_READ_ONLY_VOLUME);
  }
}

TEST(TeardownAndMountSuite, PreStartFileFsAttributeReportsReadOnlyVolume) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  for (const bool write_protect : {false, true}) {
    RunPreStartReadOnlyAttrCase(write_protect, timeout_ms);
  }
}

struct RawPullStormState {
  explicit RawPullStormState(int parties) : barrier(parties) {}
  SyncBarrier barrier;
  SRWLOCK err_lock = SRWLOCK_INIT;
  std::vector<std::string> errors;
  std::atomic<int> exited_pullers{0};
  std::atomic<int> non_empty_events{0};
  std::atomic<int> empty_wakes{0};

  void AddError(std::string msg) {
    ::AcquireSRWLockExclusive(&err_lock);
    errors.push_back(std::move(msg));
    ::ReleaseSRWLockExclusive(&err_lock);
  }

  std::vector<std::string> TakeErrors() {
    ::AcquireSRWLockExclusive(&err_lock);
    std::vector<std::string> out = std::move(errors);
    errors.clear();
    ::ReleaseSRWLockExclusive(&err_lock);
    return out;
  }
};

void RunRawPullerWorker(const std::shared_ptr<RawPullStormState> &state,
                        const std::wstring &disk_nt, DWORD timeout_ms,
                        int worker_index) {
  auto h = OpenNtObject(disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
  if (!state->barrier.ArriveAndWait()) {
    return;
  }
  if (!h.ok()) {
    state->AddError("puller " + std::to_string(worker_index) +
                    " open failed: " + fstest::core::FormatNtStatus(h.status));
    return;
  }

  constexpr int kMaxConsecutiveEmptyWakes = 32;
  int consecutive_empty = 0;
  std::vector<uint8_t> out(EVENT_CONTEXT_MAX_SIZE, 0);
  for (;;) {
    const FsctlOutcome res = SendFsctlBounded(
        h.value->get(), FSCTL_EVENT_PROCESS_N_PULL, nullptr, 0, out.data(),
        static_cast<ULONG>(out.size()), timeout_ms);
    if (res.timed_out) {
      state->AddError("puller " + std::to_string(worker_index) +
                      " timed out waiting for unmount wake");
      break;
    }
    if (res.status == STATUS_NO_SUCH_DEVICE) {
      break;
    }
    if (res.status != STATUS_SUCCESS) {
      state->AddError("puller " + std::to_string(worker_index) +
                      " expected STATUS_NO_SUCH_DEVICE, got " +
                      fstest::core::FormatNtStatus(res.status));
      break;
    }
    if (res.information >= sizeof(EVENT_CONTEXT)) {
      state->non_empty_events.fetch_add(1, std::memory_order_relaxed);
      consecutive_empty = 0;
      continue;
    }
    if (res.information > 0) {
      state->AddError("puller " + std::to_string(worker_index) +
                      " returned truncated STATUS_SUCCESS with " +
                      std::to_string(res.information) + " bytes");
      break;
    }
    state->empty_wakes.fetch_add(1, std::memory_order_relaxed);
    if (++consecutive_empty > kMaxConsecutiveEmptyWakes) {
      state->AddError("puller " + std::to_string(worker_index) +
                      " spun on >32 consecutive 0-byte STATUS_SUCCESS replies");
      break;
    }
  }
  state->exited_pullers.fetch_add(1, std::memory_order_release);
}

void RunRawPullFiniteTimeoutPhase(const MountSlot &slot, DWORD timeout_ms,
                                  bool *slot_clean) {
  std::string error;
  RawDriverSession session;
  *slot_clean = false;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;

  EVENT_INFORMATION pull_in{};
  pull_in.Length = sizeof(pull_in);
  pull_in.PullEventTimeoutMs = 100;
  std::vector<uint8_t> pull_out(EVENT_CONTEXT_MAX_SIZE, 0);
  bool observed_idle_timeout = false;
  constexpr int kMaxIdleAttempts = 10;
  for (int attempt = 0; attempt < kMaxIdleAttempts; ++attempt) {
    const ULONGLONG t0 = ::GetTickCount64();
    const FsctlOutcome res =
        SendFsctlBounded(session.disk_handle(), FSCTL_EVENT_PROCESS_N_PULL,
                         &pull_in, sizeof(pull_in), pull_out.data(),
                         static_cast<ULONG>(pull_out.size()), timeout_ms);
    const ULONGLONG elapsed_ms = ::GetTickCount64() - t0;
    EXPECT_FALSE(res.timed_out);
    EXPECT_EQ(res.status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(res.status);
    if (res.timed_out || res.status != STATUS_SUCCESS) {
      break;
    }
    if (res.information == 0) {
      // Allow Windows 15.6 ms clock-tick granularity below 100 ms and generous
      // VM scheduling headroom above while still catching ignored timeouts.
      EXPECT_GE(elapsed_ms, 75u)
          << "Finite PullEventTimeoutMs=100 returned too quickly";
      EXPECT_LE(elapsed_ms, 2000u)
          << "Finite PullEventTimeoutMs=100 stalled unexpectedly";
      observed_idle_timeout = true;
      break;
    }
    // Any incidental OS probe on the freshly mounted drive letter must deliver
    // a complete EVENT_CONTEXT rather than a truncated frame.
    EXPECT_GE(res.information, sizeof(EVENT_CONTEXT));
  }
  EXPECT_TRUE(observed_idle_timeout)
      << "Never observed idle 0-byte STATUS_SUCCESS on finite timeout pull";

  bool primary_release = false;
  ASSERT_TRUE(session.Release(timeout_ms, &primary_release));
  EXPECT_TRUE(primary_release);
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  *slot_clean = true;
}

void RunRawPullUnmountRound(const MountSlot &slot, DWORD timeout_ms,
                            int num_pullers, int num_io_probes,
                            DWORD release_delay_ms, bool *slot_clean) {
  std::string error;
  RawDriverSession session;
  *slot_clean = false;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;
  if (num_io_probes > 0) {
    // Flip Vcb->HasEventWait = TRUE deterministically before launching probes
    // so io_probes enter DokanEventNotification rather than the pre-wait dummy
    // handle branch (sys/create.c).
    EVENT_INFORMATION warmup_in{};
    warmup_in.Length = sizeof(warmup_in);
    warmup_in.PullEventTimeoutMs = 1;
    std::vector<uint8_t> warmup_out(EVENT_CONTEXT_MAX_SIZE, 0);
    const FsctlOutcome warmup =
        SendFsctlBounded(session.disk_handle(), FSCTL_EVENT_PROCESS_N_PULL,
                         &warmup_in, sizeof(warmup_in), warmup_out.data(),
                         static_cast<ULONG>(warmup_out.size()), timeout_ms);
    ASSERT_TRUE(warmup.succeeded_strict())
        << fstest::core::FormatNtStatus(warmup.status);
  }
  const std::wstring disk_nt = KernelDeviceToNtPath(session.info().device_name);
  const std::wstring probe_nt =
      L"\\??\\" + std::wstring(1, slot.drive_letter()) + L":\\storm_probe.txt";

  auto state =
      std::make_shared<RawPullStormState>(num_pullers + num_io_probes + 1);
  std::vector<ScopedWorker> workers;
  BarrierAbortGuard abort_guard{
      std::shared_ptr<SyncBarrier>(state, &state->barrier)};
  workers.reserve(static_cast<size_t>(num_pullers + num_io_probes));

  for (int i = 0; i < num_pullers; ++i) {
    workers.emplace_back(timeout_ms);
    ASSERT_TRUE(workers.back().Start([state, disk_nt, timeout_ms, i] {
      RunRawPullerWorker(state, disk_nt, timeout_ms, i);
    }));
  }
  for (int i = 0; i < num_io_probes; ++i) {
    workers.emplace_back(timeout_ms);
    ASSERT_TRUE(workers.back().Start([state, probe_nt, i] {
      if (!state->barrier.ArriveAndWait()) {
        return;
      }
      // Trigger DokanEventNotification concurrently with pullers and unmount;
      // with HasEventWait already set and no responder, this must not succeed.
      auto probe_res =
          OpenNtObject(probe_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                       FILE_SYNCHRONOUS_IO_NONALERT);
      if (probe_res.ok()) {
        state->AddError("io_probe " + std::to_string(i) +
                        " unexpectedly succeeded with " +
                        fstest::core::FormatNtStatus(probe_res.status));
      }
    }));
  }

  ASSERT_TRUE(state->barrier.ArriveAndWait());
  ::Sleep(release_delay_ms);
  EXPECT_EQ(state->exited_pullers.load(std::memory_order_acquire), 0)
      << "Puller(s) exited prematurely before FSCTL_EVENT_RELEASE";
  bool primary_release = false;
  ASSERT_TRUE(session.Release(timeout_ms, &primary_release));
  EXPECT_TRUE(primary_release);

  for (size_t i = 0; i < workers.size(); ++i) {
    EXPECT_TRUE(workers[i].Join(timeout_ms))
        << "worker " << i << " stayed blocked after FSCTL_EVENT_RELEASE";
  }
  EXPECT_EQ(state->exited_pullers.load(std::memory_order_acquire), num_pullers);
  if (num_io_probes == 0) {
    const int incidental =
        state->non_empty_events.load(std::memory_order_relaxed);
    if (incidental == 0) {
      EXPECT_EQ(state->empty_wakes.load(std::memory_order_relaxed), 0)
          << "Quiet-volume unmount woke puller with 0-byte STATUS_SUCCESS";
    } else {
      ::testing::Test::RecordProperty("quiet_round_os_probes",
                                      std::to_string(incidental));
    }
  }
  const std::vector<std::string> round_errors = state->TakeErrors();
  std::string combined;
  for (const auto &e : round_errors) {
    if (!combined.empty()) {
      combined += "\n  ";
    }
    combined += e;
  }
  EXPECT_TRUE(round_errors.empty()) << "Storm failures:\n  " << combined;
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  *slot_clean = true;
}

TEST(TeardownAndMountSuite, RawPullTimeoutAndMultiThreadUnmountStorm) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  bool slot_clean = true;
  SlotAbandonGuard slot_guard(&slot, /*armed=*/false);

  // Phase 1: Finite PullEventTimeoutMs must preserve STATUS_SUCCESS with 0
  // bytes returned so dokan3.dll's idle worker-pool threads exit cleanly.
  slot_guard.Arm();
  RunRawPullFiniteTimeoutPhase(slot, timeout_ms, &slot_clean);
  ASSERT_TRUE(slot_clean);
  slot_guard.Disarm();

  // Phase 2: Quiet-volume multi-puller unmount (8 pullers > typical vCPU count)
  // verifies every blocked puller exits promptly with STATUS_NO_SUCH_DEVICE.
  {
    SCOPED_TRACE("quiet_unmount");
    slot_guard.Arm();
    RunRawPullUnmountRound(slot, timeout_ms, /*num_pullers=*/8,
                           /*num_io_probes=*/0, /*release_delay_ms=*/50,
                           &slot_clean);
    ASSERT_TRUE(slot_clean);
    slot_guard.Disarm();
  }

  // Phase 3: Race 8 indefinite-wait FSCTL_EVENT_PROCESS_N_PULL threads and
  // concurrent volume opens against FSCTL_EVENT_RELEASE across staggered
  // windows; every puller's terminal status must be STATUS_NO_SUCH_DEVICE.
  constexpr int kRounds = 6;
  for (int round = 0; round < kRounds; ++round) {
    SCOPED_TRACE("storm_round=" + std::to_string(round));
    const DWORD delay_ms = static_cast<DWORD>(15 + (round % 3) * 20);
    slot_guard.Arm();
    RunRawPullUnmountRound(slot, timeout_ms, /*num_pullers=*/8,
                           /*num_io_probes=*/2, delay_ms, &slot_clean);
    ASSERT_TRUE(slot_clean);
    slot_guard.Disarm();
  }
}

fstest::core::UniqueHandle OpenVolumeReadWrite(const ScopedMount &mount) {
  const std::wstring vol_p = mount.VolumeDevicePath();
  ::SetLastError(ERROR_SUCCESS);
  return fstest::core::UniqueHandle(
      ::CreateFileW(vol_p.c_str(), GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                    FILE_FLAG_OVERLAPPED, nullptr));
}

fstest::core::NtResult<fstest::core::UniqueHandle> OpenProbeFileForLockCheck(
    const std::wstring &nt_path) {
  return OpenNtObject(nt_path, FILE_READ_DATA | SYNCHRONIZE, kShareAll,
                      FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
}

TEST(TeardownAndMountSuite, VolumeIsMountedReportsSuccessOnActiveMount) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"MountedVol");
  fs->SeedFile(L"\\probe.txt", {'p'});
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring probe_path = mount.Path(L"probe.txt");
  fstest::core::UniqueHandle file_h(
      ::CreateFileW(probe_path.c_str(), FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                    kShareAll, nullptr, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(file_h.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  fstest::core::UniqueHandle vol_h = OpenVolumeReadWrite(mount);
  ASSERT_TRUE(vol_h.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  for (const HANDLE h : {file_h.get(), vol_h.get()}) {
    const FsctlOutcome mounted = SendFsctlBounded(
        h, FSCTL_IS_VOLUME_MOUNTED, nullptr, 0, nullptr, 0, timeout_ms);
    EXPECT_TRUE(mounted.succeeded_strict())
        << fstest::core::FormatNtStatus(mounted.status);
    EXPECT_EQ(mounted.information, 0u);
  }
  file_h.reset();
  vol_h.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Known dokan3.sys volume-lock / dismount gap tracked as GAP-09 (#1412) in
// baselines/dokan_driver.json: FSCTL_LOCK_VOLUME and FSCTL_UNLOCK_VOLUME return
// STATUS_SUCCESS on a mounted volume without tracking exclusive ownership, and
// FSCTL_DISMOUNT_VOLUME is unhandled.
TEST(TeardownAndMountSuite, VolumeLockRejectsBusyAndConcurrentOpens) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"LockVol");
  fs->SeedFile(L"\\held.txt", {'h'});
  fs->SeedFile(L"\\blocked.txt", {'b'});

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring held_p = mount.Path(L"held.txt");
  fstest::core::UniqueHandle held(
      ::CreateFileW(held_p.c_str(), GENERIC_READ, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(held.valid()) << fstest::core::FormatWin32Error(::GetLastError());

  fstest::core::UniqueHandle vol1 = OpenVolumeReadWrite(mount);
  ASSERT_TRUE(vol1.valid()) << fstest::core::FormatWin32Error(::GetLastError());

  // Lock must fail while another file handle is open on the volume.
  const FsctlOutcome lock_busy = SendFsctlBounded(
      vol1.get(), FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, timeout_ms);
  EXPECT_FALSE(lock_busy.timed_out);
  EXPECT_EQ(lock_busy.status, STATUS_ACCESS_DENIED)
      << fstest::core::FormatNtStatus(lock_busy.status);
  EXPECT_EQ(lock_busy.information, 0u);

  // Close the open file handle; locking must now succeed.
  held.reset();
  const FsctlOutcome lock_ok = SendFsctlBounded(
      vol1.get(), FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, timeout_ms);
  EXPECT_TRUE(lock_ok.succeeded_strict())
      << fstest::core::FormatNtStatus(lock_ok.status);
  EXPECT_EQ(lock_ok.information, 0u);

  // Concurrent file opens must be rejected while the volume is locked.
  const std::wstring blocked_nt =
      fstest::core::VerbatimToNtPath(mount.Path(L"blocked.txt"));
  auto blocked = OpenProbeFileForLockCheck(blocked_nt);
  EXPECT_EQ(blocked.status, STATUS_ACCESS_DENIED)
      << fstest::core::FormatNtStatus(blocked.status);
  if (blocked.ok()) {
    blocked.value->reset();
  }
  vol1.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(TeardownAndMountSuite, VolumeUnlockOwnershipAndCloseAutoUnlock) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"UnlockVol");
  fs->SeedFile(L"\\blocked.txt", {'b'});

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  fstest::core::UniqueHandle vol1 = OpenVolumeReadWrite(mount);
  ASSERT_TRUE(vol1.valid()) << fstest::core::FormatWin32Error(::GetLastError());

  const FsctlOutcome lock_ok = SendFsctlBounded(
      vol1.get(), FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, timeout_ms);
  ASSERT_TRUE(lock_ok.succeeded_strict())
      << fstest::core::FormatNtStatus(lock_ok.status);
  EXPECT_EQ(lock_ok.information, 0u);

  // Non-owner handle must not unlock the volume (either opening a second volume
  // handle is denied while locked, or FSCTL_UNLOCK_VOLUME returns
  // STATUS_NOT_LOCKED per WDK FastFAT FatUnlockVolume).
  {
    fstest::core::UniqueHandle vol2 = OpenVolumeReadWrite(mount);
    if (vol2.valid()) {
      const FsctlOutcome unlock_other = SendFsctlBounded(
          vol2.get(), FSCTL_UNLOCK_VOLUME, nullptr, 0, nullptr, 0, timeout_ms);
      EXPECT_FALSE(unlock_other.timed_out);
      EXPECT_EQ(unlock_other.status, STATUS_NOT_LOCKED)
          << fstest::core::FormatNtStatus(unlock_other.status);
      EXPECT_EQ(unlock_other.information, 0u);
    } else {
      EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_ACCESS_DENIED))
          << fstest::core::FormatWin32Error(::GetLastError());
    }
  }

  // Owner unlock succeeds and restores normal file opens.
  const FsctlOutcome unlock_owner = SendFsctlBounded(
      vol1.get(), FSCTL_UNLOCK_VOLUME, nullptr, 0, nullptr, 0, timeout_ms);
  EXPECT_TRUE(unlock_owner.succeeded_strict())
      << fstest::core::FormatNtStatus(unlock_owner.status);
  EXPECT_EQ(unlock_owner.information, 0u);

  const std::wstring blocked_nt =
      fstest::core::VerbatimToNtPath(mount.Path(L"blocked.txt"));
  auto unblocked = OpenProbeFileForLockCheck(blocked_nt);
  EXPECT_EQ(unblocked.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(unblocked.status);
  if (unblocked.ok()) {
    unblocked.value->reset();
  }

  // FSCTL_UNLOCK_VOLUME while unlocked must return STATUS_NOT_LOCKED.
  {
    fstest::core::UniqueHandle vol2 = OpenVolumeReadWrite(mount);
    ASSERT_TRUE(vol2.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    const FsctlOutcome unlock_unowned = SendFsctlBounded(
        vol2.get(), FSCTL_UNLOCK_VOLUME, nullptr, 0, nullptr, 0, timeout_ms);
    EXPECT_FALSE(unlock_unowned.timed_out);
    EXPECT_EQ(unlock_unowned.status, STATUS_NOT_LOCKED)
        << fstest::core::FormatNtStatus(unlock_unowned.status);
    EXPECT_EQ(unlock_unowned.information, 0u);
  }

  // Re-lock and close the locking handle without unlocking: closing must
  // release the lock automatically so subsequent opens succeed.
  const FsctlOutcome relock = SendFsctlBounded(
      vol1.get(), FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, timeout_ms);
  EXPECT_TRUE(relock.succeeded_strict())
      << fstest::core::FormatNtStatus(relock.status);
  EXPECT_EQ(relock.information, 0u);

  auto blocked2 = OpenProbeFileForLockCheck(blocked_nt);
  EXPECT_EQ(blocked2.status, STATUS_ACCESS_DENIED)
      << fstest::core::FormatNtStatus(blocked2.status);
  if (blocked2.ok()) {
    blocked2.value->reset();
  }

  vol1.reset();
  auto after_close = OpenProbeFileForLockCheck(blocked_nt);
  EXPECT_EQ(after_close.status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(after_close.status);
  if (after_close.ok()) {
    after_close.value->reset();
  }
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(TeardownAndMountSuite, VolumeDismountInvalidatesOpenHandles) {
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtReadFile, nullptr);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"DismountVol");
  fs->SeedFile(L"\\dismount_probe.bin",
               std::vector<uint8_t>(kBlockSize, 0x5Au));
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring probe_path = mount.Path(L"dismount_probe.bin");
  fstest::core::UniqueHandle open_file(::CreateFileW(
      probe_path.c_str(), GENERIC_READ, kShareAll, nullptr, OPEN_EXISTING,
      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING, nullptr));
  ASSERT_TRUE(open_file.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  fstest::core::UniqueHandle vol = OpenVolumeReadWrite(mount);
  ASSERT_TRUE(vol.valid()) << fstest::core::FormatWin32Error(::GetLastError());

  const FsctlOutcome dismount = SendFsctlBounded(
      vol.get(), FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, timeout_ms);
  EXPECT_TRUE(dismount.succeeded_strict())
      << fstest::core::FormatNtStatus(dismount.status);
  EXPECT_EQ(dismount.information, 0u);

  if (dismount.succeeded_strict()) {
    const FsctlOutcome mounted_after =
        SendFsctlBounded(open_file.get(), FSCTL_IS_VOLUME_MOUNTED, nullptr, 0,
                         nullptr, 0, timeout_ms);
    EXPECT_FALSE(mounted_after.timed_out);
    EXPECT_EQ(mounted_after.status, STATUS_VOLUME_DISMOUNTED)
        << fstest::core::FormatNtStatus(mounted_after.status);
    EXPECT_EQ(mounted_after.information, 0u);

    VirtualBuffer read_buf(kBlockSize);
    ASSERT_NE(read_buf.ptr, nullptr);
    constexpr uint8_t kSentinel = 0xA5u;
    std::memset(read_buf.ptr, kSentinel, kBlockSize);
    fstest::nt::IoStatusBlock iosb{};
    LARGE_INTEGER offset{};
    const NTSTATUS read_st =
        ntdll.NtReadFile(open_file.get(), nullptr, nullptr, nullptr, &iosb,
                         read_buf.ptr, kBlockSize, &offset, nullptr);
    EXPECT_EQ(read_st, STATUS_VOLUME_DISMOUNTED)
        << fstest::core::FormatNtStatus(read_st);
    EXPECT_EQ(iosb.information, 0u);
    const auto *raw = static_cast<const uint8_t *>(read_buf.ptr);
    EXPECT_TRUE(std::all_of(raw, raw + kBlockSize,
                            [](uint8_t b) { return b == kSentinel; }));
  }

  open_file.reset();
  vol.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

bool AppendNotifyRecords(const uint8_t *buf, DWORD bytes,
                         std::vector<NotifyRecord> *out) {
  std::string error;
  if (!TryParseNotifyRecords(buf, bytes, out, &error,
                             EmptyNotifyBehavior::kReject)) {
    ADD_FAILURE() << error;
    return false;
  }
  return true;
}

void AssertNotifySequence(HANDLE watch_h, DWORD filter, DWORD timeout_ms,
                          const std::function<void()> &trigger,
                          const std::vector<NotifyRecord> &expected) {
  AsyncRequestGuard guard{watch_h, std::make_unique<AsyncRequest>(kBlockSize)};
  ASSERT_TRUE(guard.req->valid());

  auto arm_watch = [&]() -> bool {
    guard.req->Reset();
    std::memset(guard.req->buf.ptr, 0, guard.req->size());
    if (::ReadDirectoryChangesW(watch_h, guard.req->buf.ptr, guard.req->size(),
                                /*bWatchSubtree=*/FALSE, filter, nullptr,
                                &guard.req->ov, nullptr) == FALSE) {
      return false;
    }
    guard.req->pending = true;
    return true;
  };

  ASSERT_TRUE(arm_watch()) << fstest::core::FormatWin32Error(::GetLastError());
  trigger();

  std::vector<NotifyRecord> observed;
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  while (observed.size() < expected.size()) {
    const ULONGLONG now = ::GetTickCount64();
    if (now >= deadline) {
      break;
    }
    const DWORD wait_ms =
        static_cast<DWORD>(std::min<ULONGLONG>(deadline - now, timeout_ms));
    const DWORD rc = ::WaitForSingleObject(guard.req->event.get(), wait_ms);
    if (rc != WAIT_OBJECT_0) {
      break;
    }
    guard.req->pending = false;
    DWORD bytes = 0;
    ASSERT_NE(::GetOverlappedResult(watch_h, &guard.req->ov, &bytes,
                                    /*bWait=*/FALSE),
              FALSE)
        << fstest::core::FormatWin32Error(::GetLastError());
    const NTSTATUS internal_st = static_cast<NTSTATUS>(guard.req->ov.Internal);
    ASSERT_EQ(internal_st, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(internal_st);
    ASSERT_GT(bytes, 0u) << "ReadDirectoryChangesW returned 0 bytes";
    ASSERT_TRUE(AppendNotifyRecords(guard.req->bytes(), bytes, &observed));
    if (observed.size() < expected.size()) {
      ASSERT_TRUE(arm_watch())
          << fstest::core::FormatWin32Error(::GetLastError());
    }
  }
  guard.CancelAndDrain();

  ASSERT_EQ(observed.size(), expected.size());
  for (size_t i = 0; i < expected.size(); ++i) {
    EXPECT_EQ(observed[i].action, expected[i].action) << "index=" << i;
    EXPECT_EQ(observed[i].name, expected[i].name) << "index=" << i;
  }
}

void RunNotifyPathGuardForMount(const char *label, MountKind kind,
                                DWORD timeout_ms) {
  SCOPED_TRACE(label);
  auto fs = ControllableFs::Create(L"NotifyVol");
  fs->SeedDirectory(L"\\watch");

  ScopedMount mount;
  MountConfig cfg;
  cfg.kind = kind;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring watch_dir = mount.Path(L"watch");
  fstest::core::UniqueHandle watch_h(::CreateFileW(
      watch_dir.c_str(), FILE_LIST_DIRECTORY, kShareAll, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(watch_h.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  const DWORD filter =
      FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME;
  const DOKAN_HANDLE instance = mount.dokan_handle();
  const auto &api = GetDokanApi();

  const std::wstring file_std = mount.Path(L"watch\\ext_item.txt");
  const std::wstring file_ext = fstest::core::ToExtendedWin32Path(file_std);
  ASSERT_NO_FATAL_FAILURE(AssertNotifySequence(
      watch_h.get(), filter, timeout_ms,
      [&] {
        EXPECT_NE(api.NotifyCreate(instance, file_std.c_str(),
                                   /*IsDirectory=*/FALSE),
                  FALSE);
      },
      {{FILE_ACTION_ADDED, L"ext_item.txt"}}));

  ASSERT_NO_FATAL_FAILURE(AssertNotifySequence(
      watch_h.get(), filter, timeout_ms,
      [&] {
        EXPECT_NE(api.NotifyDelete(instance, file_ext.c_str(),
                                   /*IsDirectory=*/FALSE),
                  FALSE);
      },
      {{FILE_ACTION_REMOVED, L"ext_item.txt"}}));

  const std::wstring old_dir_std = mount.Path(L"watch\\dir_old");
  const std::wstring new_dir_ext =
      fstest::core::ToExtendedWin32Path(mount.Path(L"watch\\dir_new"));
  ASSERT_NO_FATAL_FAILURE(AssertNotifySequence(
      watch_h.get(), filter, timeout_ms,
      [&] {
        EXPECT_NE(api.NotifyRename(instance, old_dir_std.c_str(),
                                   new_dir_ext.c_str(), /*IsDirectory=*/TRUE,
                                   /*IsInSameDirectory=*/TRUE),
                  FALSE);
      },
      {{FILE_ACTION_RENAMED_OLD_NAME, L"dir_old"},
       {FILE_ACTION_RENAMED_NEW_NAME, L"dir_new"}}));

  const std::wstring dir_std = mount.Path(L"watch\\ext_dir");
  const std::wstring dir_ext = fstest::core::ToExtendedWin32Path(dir_std);
  ASSERT_NO_FATAL_FAILURE(AssertNotifySequence(
      watch_h.get(), filter, timeout_ms,
      [&] {
        EXPECT_NE(
            api.NotifyCreate(instance, dir_ext.c_str(), /*IsDirectory=*/TRUE),
            FALSE);
      },
      {{FILE_ACTION_ADDED, L"ext_dir"}}));

  ASSERT_NO_FATAL_FAILURE(AssertNotifySequence(
      watch_h.get(), filter, timeout_ms,
      [&] {
        EXPECT_NE(
            api.NotifyDelete(instance, dir_std.c_str(), /*IsDirectory=*/TRUE),
            FALSE);
      },
      {{FILE_ACTION_REMOVED, L"ext_dir"}}));

  watch_h.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Regression guard (#1359 / #1397): verifies DokanNotifyCreate/Delete/Rename
// end-to-end delivery through ReadDirectoryChangesW across drive-letter,
// junction, Mount Manager drive, and \\?\ extended prefix forms, and verifies
// closing an activated raw keepalive handle unmounts the volume cleanly.
TEST(TeardownAndMountSuite, NotifyPathEventsAndRawKeepaliveUnmount) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  ASSERT_NO_FATAL_FAILURE(RunNotifyPathGuardForMount(
      "drive_letter", MountKind::kDriveLetter, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(
      RunNotifyPathGuardForMount("junction", MountKind::kJunction, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(RunNotifyPathGuardForMount(
      "mount_manager_drive", MountKind::kMountManagerDrive, timeout_ms));

  const DWORD neg_ms = GetTestConfig().negative_wait_ms;

  // FSCTL_ACTIVATE_KEEPALIVE on a regular volume file handle (not a raw disk
  // control handle) must be rejected without disturbing the mount.
  {
    auto fs = ControllableFs::Create(L"KeepRegVol");
    fs->SeedFile(L"\\regular.txt", {'r'});
    ScopedMount mount;
    std::string reg_err;
    ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &reg_err)) << reg_err;
    ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &reg_err))
        << reg_err;
    const std::wstring reg_nt =
        fstest::core::VerbatimToNtPath(mount.Path(L"regular.txt"));
    auto reg_h = OpenNtObject(reg_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                              kShareAll, FILE_NON_DIRECTORY_FILE);
    ASSERT_TRUE(reg_h.ok()) << fstest::core::FormatNtStatus(reg_h.status);
    const FsctlOutcome reg_act =
        SendFsctlBounded(reg_h.value->get(), FSCTL_ACTIVATE_KEEPALIVE, nullptr,
                         0, nullptr, 0, timeout_ms);
    EXPECT_FALSE(reg_act.timed_out);
    EXPECT_EQ(reg_act.status, STATUS_INVALID_DEVICE_REQUEST)
        << fstest::core::FormatNtStatus(reg_act.status);
    EXPECT_EQ(reg_act.information, 0u);
    reg_h.value->reset();
    EXPECT_TRUE(FindActiveMountPoint(mount.mount_point(), nullptr, &reg_err))
        << reg_err;
    ASSERT_TRUE(mount.Unmount(timeout_ms, &reg_err)) << reg_err;
  }

  // Verify unactivated keepalive closure does not unmount, a second activation
  // while one handle is active is rejected, and closing the activated handle
  // triggers clean unmount without explicit FSCTL_EVENT_RELEASE.
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;

  const std::wstring keepalive_nt =
      KernelDeviceToNtPath(session.info().device_name);
  {
    auto unactivated =
        OpenNtObject(keepalive_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                     FILE_SHARE_READ | FILE_SHARE_WRITE, /*create_options=*/0);
    ASSERT_TRUE(unactivated.ok())
        << fstest::core::FormatNtStatus(unactivated.status);
    unactivated.value->reset();
    EXPECT_FALSE(WaitUntilMountAbsent(slot.mount_point(), neg_ms))
        << "Closing unactivated keepalive handle unexpectedly unmounted volume";
    EXPECT_TRUE(FindActiveMountPoint(slot.mount_point(), nullptr, &error))
        << error;
  }

  auto keepalive =
      OpenNtObject(keepalive_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   FILE_SHARE_READ | FILE_SHARE_WRITE,
                   /*create_options=*/0);
  ASSERT_TRUE(keepalive.ok()) << fstest::core::FormatNtStatus(keepalive.status);

  const FsctlOutcome activate =
      SendFsctlBounded(keepalive.value->get(), FSCTL_ACTIVATE_KEEPALIVE,
                       nullptr, 0, nullptr, 0, timeout_ms);
  ASSERT_TRUE(activate.succeeded_strict())
      << fstest::core::FormatNtStatus(activate.status);
  EXPECT_EQ(activate.information, 0u);

  {
    auto second = OpenNtObject(keepalive_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE,
                               /*create_options=*/0);
    ASSERT_TRUE(second.ok()) << fstest::core::FormatNtStatus(second.status);
    const FsctlOutcome dup_act =
        SendFsctlBounded(second.value->get(), FSCTL_ACTIVATE_KEEPALIVE, nullptr,
                         0, nullptr, 0, timeout_ms);
    EXPECT_FALSE(dup_act.timed_out);
    EXPECT_EQ(dup_act.status, STATUS_INVALID_DEVICE_STATE)
        << fstest::core::FormatNtStatus(dup_act.status);
    EXPECT_EQ(dup_act.information, 0u);
    second.value->reset();
    EXPECT_FALSE(WaitUntilMountAbsent(slot.mount_point(), neg_ms))
        << "Closing rejected second keepalive handle unexpectedly unmounted";
  }

  EXPECT_TRUE(FindActiveMountPoint(slot.mount_point(), nullptr, &error))
      << error;

  keepalive.value->reset();
  const bool keepalive_unmounted =
      WaitUntilMountAbsent(slot.mount_point(), timeout_ms);
  EXPECT_TRUE(keepalive_unmounted)
      << "Closing activated raw keepalive handle did not unmount volume";
  if (keepalive_unmounted) {
    // Keepalive close already tore down the mount; mark the session released
    // so ~RawDriverSession does not issue a redundant FSCTL_EVENT_RELEASE.
    session.MarkReleased();
    slot_guard.Disarm();
  } else {
    // Only disarm SlotAbandonGuard if fallback release confirms the mount is
    // actually gone; otherwise abandon the drive letter to avoid collisions.
    const bool fallback_released = session.Release(timeout_ms);
    const bool absent_after_fallback =
        WaitUntilMountAbsent(slot.mount_point(), timeout_ms);
    EXPECT_TRUE(fallback_released);
    EXPECT_TRUE(absent_after_fallback);
    if (absent_after_fallback) {
      slot_guard.Disarm();
    }
  }
}

void RunPullTimerUnmountRaceRound(const MountSlot &slot, int round,
                                  DWORD timeout_ms, bool *slot_clean) {
  std::string error;
  RawDriverSession session;
  *slot_clean = false;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  const std::wstring disk_nt = KernelDeviceToNtPath(session.info().device_name);

  constexpr DWORD kFiniteTimeoutsMs[] = {10, 25, 40, 80};
  constexpr int kFiniteCount = 4;
  auto state = std::make_shared<RawPullStormState>(kFiniteCount + 2);
  std::vector<ScopedWorker> workers;
  BarrierAbortGuard abort_guard{
      std::shared_ptr<SyncBarrier>(state, &state->barrier)};
  workers.reserve(kFiniteCount + 1);

  for (int i = 0; i < kFiniteCount; ++i) {
    const DWORD pull_ms = kFiniteTimeoutsMs[i];
    workers.emplace_back(timeout_ms);
    ASSERT_TRUE(workers.back().Start([state, disk_nt, pull_ms, timeout_ms, i] {
      auto h = OpenNtObject(disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
      if (!state->barrier.ArriveAndWait()) {
        return;
      }
      if (!h.ok()) {
        state->AddError("finite puller " + std::to_string(i) + " open failed");
        return;
      }
      EVENT_INFORMATION in{};
      in.Length = sizeof(in);
      in.PullEventTimeoutMs = pull_ms;
      std::vector<uint8_t> out(EVENT_CONTEXT_MAX_SIZE, 0);
      const FsctlOutcome res = SendFsctlBounded(
          h.value->get(), FSCTL_EVENT_PROCESS_N_PULL, &in, sizeof(in),
          out.data(), static_cast<ULONG>(out.size()), timeout_ms);
      if (res.timed_out || (res.status != STATUS_SUCCESS &&
                            res.status != STATUS_NO_SUCH_DEVICE)) {
        state->AddError("finite puller " + std::to_string(i) +
                        " unexpected status " +
                        fstest::core::FormatNtStatus(res.status));
      }
      state->exited_pullers.fetch_add(1, std::memory_order_release);
    }));
  }
  workers.emplace_back(timeout_ms);
  ASSERT_TRUE(workers.back().Start([state, disk_nt, timeout_ms] {
    RunRawPullerWorker(state, disk_nt, timeout_ms, kFiniteCount);
  }));

  ASSERT_TRUE(state->barrier.ArriveAndWait());
  WaitBoundedMs(static_cast<DWORD>((round % 5) * 10));
  ASSERT_TRUE(session.Release(timeout_ms));

  for (size_t i = 0; i < workers.size(); ++i) {
    EXPECT_TRUE(workers[i].Join(timeout_ms))
        << "worker " << i << " stalled during timer/unmount race";
  }
  EXPECT_EQ(state->exited_pullers.load(std::memory_order_acquire),
            kFiniteCount + 1);
  const std::vector<std::string> round_errors = state->TakeErrors();
  std::string combined;
  for (const auto &e : round_errors) {
    if (!combined.empty()) {
      combined += "\n  ";
    }
    combined += e;
  }
  EXPECT_TRUE(round_errors.empty()) << "Timer race failures:\n  " << combined;
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  *slot_clean = true;
}

TEST(TeardownAndMountSuite, IdlePullTerminateProcessExitsAndUnmounts) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  const std::wstring ready_name = MakeUniqueKernelObjectName(L"idle_pull_rdy");
  fstest::core::UniqueHandle ready(
      ::CreateEventW(nullptr, /*bManualReset=*/TRUE, /*bInitialState=*/FALSE,
                     ready_name.c_str()));
  ASSERT_TRUE(ready.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  ChildHelperProcess child;
  ASSERT_TRUE(child.Launch(
      L"idle-pull-mount",
      {L"--mount-point=" + slot.mount_point(), L"--ready-event=" + ready_name},
      &error))
      << error;
  const HANDLE wait_handles[2] = {ready.get(), child.process_handle()};
  const DWORD wait_rc =
      ::WaitForMultipleObjects(2, wait_handles, /*bWaitAll=*/FALSE, timeout_ms);
  ASSERT_EQ(wait_rc, WAIT_OBJECT_0)
      << "idle-pull-mount helper did not become ready (rc=" << wait_rc << ")";
  ASSERT_TRUE(FindActiveMountPoint(slot.mount_point(), nullptr, &error))
      << error;

  // Give the helper thread a brief window to park in the synchronous pull IRP.
  WaitBoundedMs(100);

  constexpr DWORD kMaxKillAndUnmountMs = 2000;
  const ULONGLONG start_ms = ::GetTickCount64();
  const bool exited = child.Terminate(/*exit_code=*/1u, kMaxKillAndUnmountMs);
  const ULONGLONG after_exit_ms = ::GetTickCount64() - start_ms;
  const DWORD remaining_ms =
      after_exit_ms < kMaxKillAndUnmountMs
          ? static_cast<DWORD>(kMaxKillAndUnmountMs - after_exit_ms)
          : 1u;
  const bool unmounted =
      exited && WaitUntilMountAbsent(slot.mount_point(), remaining_ms);
  const ULONGLONG total_ms = ::GetTickCount64() - start_ms;

  EXPECT_TRUE(exited) << "TerminateProcess did not exit within 2 s";
  EXPECT_TRUE(unmounted) << "Idle volume did not unmount within 2 s without "
                            "FSCTL_EVENT_RELEASE (elapsed="
                         << total_ms << " ms)";
  EXPECT_LT(total_ms, kMaxKillAndUnmountMs);
  if (unmounted) {
    slot_guard.Disarm();
  } else {
    auto global = OpenGlobalControlDevice(0);
    if (global.ok()) {
      static_cast<void>(ReleaseMountByNameRaw(global.value->get(),
                                              slot.mount_point(), timeout_ms));
    }
    if (WaitUntilMountAbsent(slot.mount_point(), timeout_ms)) {
      slot_guard.Disarm();
    }
  }
}

TEST(TeardownAndMountSuite, PullFiniteTimeoutContractsNear100Ms) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  const std::wstring disk_win32 = ToGlobalRootPath(session.info().device_name);
  fstest::core::UniqueHandle long_handle(
      ::CreateFileW(disk_win32.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
  fstest::core::UniqueHandle short_handle(
      ::CreateFileW(disk_win32.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(long_handle.valid());
  ASSERT_TRUE(short_handle.valid());

  // Park a 4000 ms puller first so the subsequent 100 ms puller must re-arm the
  // earliest-deadline timer rather than waiting for 4000 ms.
  AsyncRequestGuard long_guard;
  long_guard.handle = long_handle.get();
  long_guard.req = std::make_unique<AsyncRequest>(EVENT_CONTEXT_MAX_SIZE);
  ASSERT_TRUE(long_guard.req->valid());
  EVENT_INFORMATION long_in{};
  long_in.Length = sizeof(long_in);
  long_in.PullEventTimeoutMs = 4000;
  for (int attempt = 0; attempt < 16; ++attempt) {
    long_guard.req->Reset();
    if (!::DeviceIoControl(long_handle.get(), FSCTL_EVENT_PROCESS_N_PULL,
                           &long_in, sizeof(long_in), long_guard.req->bytes(),
                           EVENT_CONTEXT_MAX_SIZE, nullptr,
                           &long_guard.req->ov)) {
      ASSERT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_IO_PENDING));
      long_guard.req->pending = true;
      break;
    }
  }
  ASSERT_TRUE(long_guard.req->pending);
  const ULONGLONG long_park_ms = ::GetTickCount64();

  EVENT_INFORMATION short_in{};
  short_in.Length = sizeof(short_in);
  short_in.PullEventTimeoutMs = 100;
  AsyncRequestGuard short_guard;
  short_guard.handle = short_handle.get();
  short_guard.req = std::make_unique<AsyncRequest>(EVENT_CONTEXT_MAX_SIZE);
  ASSERT_TRUE(short_guard.req->valid());
  bool saw_empty_timeout = false;
  ULONGLONG elapsed_ms = 0;
  for (int attempt = 0; attempt < 10; ++attempt) {
    short_guard.req->Reset();
    const ULONGLONG t0 = ::GetTickCount64();
    DWORD err = ERROR_SUCCESS;
    DWORD bytes = 0;
    const BOOL ok = ::DeviceIoControl(
        short_handle.get(), FSCTL_EVENT_PROCESS_N_PULL, &short_in,
        sizeof(short_in), short_guard.req->bytes(), EVENT_CONTEXT_MAX_SIZE,
        nullptr, &short_guard.req->ov);
    if (!ok) {
      ASSERT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_IO_PENDING));
      short_guard.req->pending = true;
      ASSERT_TRUE(WaitOverlappedError(short_handle.get(), short_guard.req.get(),
                                      3000, &err, &bytes));
    } else {
      ASSERT_TRUE(::GetOverlappedResult(short_handle.get(),
                                        &short_guard.req->ov, &bytes,
                                        /*bWait=*/TRUE));
    }
    elapsed_ms = ::GetTickCount64() - t0;
    ASSERT_EQ(err, static_cast<DWORD>(ERROR_SUCCESS));
    if (bytes == 0) {
      saw_empty_timeout = true;
      break;
    }
  }
  EXPECT_TRUE(saw_empty_timeout);
  EXPECT_GE(elapsed_ms, 50u);
  EXPECT_LT(elapsed_ms, 1500u) << "100 ms pull took " << elapsed_ms
                               << " ms (expected near 100 ms, not 4000 ms)";

  // Verify the 4000 ms puller was not prematurely expired alongside the 100 ms
  // puller (an incidental event with payload bytes is still allowed).
  if (::GetTickCount64() - long_park_ms < 3000u && long_guard.req != nullptr) {
    const DWORD long_wait = ::WaitForSingleObject(long_guard.req->event.get(),
                                                  /*dwMilliseconds=*/0);
    if (long_wait == WAIT_OBJECT_0) {
      DWORD long_bytes = 0;
      const BOOL long_ok = ::GetOverlappedResult(
          long_guard.handle, &long_guard.req->ov, &long_bytes, /*bWait=*/FALSE);
      const DWORD long_err = long_ok ? ERROR_SUCCESS : ::GetLastError();
      EXPECT_TRUE(long_ok && long_bytes >= sizeof(EVENT_CONTEXT))
          << "4000 ms puller completed early without event payload (ok="
          << long_ok << ", bytes=" << long_bytes << ", err=" << long_err << ")";
    } else {
      EXPECT_EQ(long_wait, WAIT_TIMEOUT);
    }
  }

  long_guard.CancelAndDrain();
  ASSERT_TRUE(session.Release(timeout_ms));
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
}

TEST(TeardownAndMountSuite, MountUnmountRacesArmedPullExpiryTimer) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot, /*armed=*/false);

  const int rounds = std::min(GetTestConfig().iterations, 12);
  for (int round = 0; round < rounds; ++round) {
    SCOPED_TRACE("timer_race_round=" + std::to_string(round));
    bool slot_clean = false;
    slot_guard.Arm();
    RunPullTimerUnmountRaceRound(slot, round, timeout_ms, &slot_clean);
    ASSERT_TRUE(slot_clean);
    slot_guard.Disarm();
  }
}

bool QueryDosDeviceFirstTarget(const std::wstring &dos_name,
                               std::wstring *target_out, DWORD *error_out) {
  constexpr DWORD kTargetBufChars = 512u;
  wchar_t buffer[kTargetBufChars]{};
  const DWORD chars =
      ::QueryDosDeviceW(dos_name.c_str(), buffer, kTargetBufChars);
  if (chars == 0u) {
    if (error_out != nullptr) {
      *error_out = ::GetLastError();
    }
    return false;
  }
  if (target_out != nullptr) {
    *target_out = buffer;
  }
  if (error_out != nullptr) {
    *error_out = ERROR_SUCCESS;
  }
  return true;
}

template <typename Fn>
bool ResolveProc(HMODULE module, const char *name, Fn *out) noexcept {
  const FARPROC proc = ::GetProcAddress(module, name);
  if (proc == nullptr) {
    return false;
  }
  static_assert(sizeof(Fn) == sizeof(FARPROC));
  std::memcpy(out, &proc, sizeof(Fn));
  return true;
}

bool TryDeleteNtSymbolicLink(const std::wstring &nt_name) {
  using NtOpenSymbolicLinkObjectFn =
      NTSTATUS(NTAPI *)(PHANDLE, ACCESS_MASK, fstest::nt::ObjectAttributes *);
  using NtMakeTemporaryObjectFn = NTSTATUS(NTAPI *)(HANDLE);

  const HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
  if (ntdll == nullptr) {
    return false;
  }
  NtOpenSymbolicLinkObjectFn open_fn = nullptr;
  NtMakeTemporaryObjectFn make_temp_fn = nullptr;
  if (!ResolveProc(ntdll, "NtOpenSymbolicLinkObject", &open_fn) ||
      !ResolveProc(ntdll, "NtMakeTemporaryObject", &make_temp_fn)) {
    return false;
  }
  std::wstring name_copy = nt_name;
  fstest::nt::UnicodeString us =
      fstest::nt::MakeUnicodeString(name_copy.data(), name_copy.size());
  fstest::nt::ObjectAttributes oa{};
  oa.object_name = &us;
  oa.attributes = fstest::nt::kObjCaseInsensitive;
  HANDLE raw_handle = nullptr;
  if (!fstest::nt::NtSuccess(open_fn(&raw_handle, DELETE, &oa))) {
    return false;
  }
  fstest::core::UniqueHandle handle(raw_handle);
  return fstest::nt::NtSuccess(make_temp_fn(handle.get()));
}

bool TryDeleteDosLinkViaNt(const std::wstring &dos_name) {
  return TryDeleteNtSymbolicLink(L"\\??\\" + dos_name);
}

void RemoveDosLinkBestEffort(const std::wstring &dos_name,
                             const std::wstring &target) {
  ::DefineDosDeviceW(DDD_REMOVE_DEFINITION | DDD_RAW_TARGET_PATH |
                         DDD_EXACT_MATCH_ON_REMOVE | DDD_NO_BROADCAST_SYSTEM,
                     dos_name.c_str(), target.c_str());
  std::wstring current;
  if (QueryDosDeviceFirstTarget(dos_name, &current, nullptr) &&
      ::_wcsicmp(current.c_str(), target.c_str()) == 0) {
    TryDeleteDosLinkViaNt(dos_name);
  }
}

class ScopedDosDeviceLink {
 public:
  ScopedDosDeviceLink(std::wstring dos_name, std::wstring target)
      : dos_name_(std::move(dos_name)), target_(std::move(target)) {}
  ~ScopedDosDeviceLink() {
    if (armed_) {
      RemoveDosLinkBestEffort(dos_name_, target_);
    }
  }
  ScopedDosDeviceLink(const ScopedDosDeviceLink &) = delete;
  ScopedDosDeviceLink &operator=(const ScopedDosDeviceLink &) = delete;

  bool Create(DWORD *error_out) {
    if (::DefineDosDeviceW(DDD_RAW_TARGET_PATH | DDD_NO_BROADCAST_SYSTEM,
                           dos_name_.c_str(), target_.c_str()) == FALSE) {
      if (error_out != nullptr) {
        *error_out = ::GetLastError();
      }
      return false;
    }
    armed_ = true;
    return true;
  }

 private:
  std::wstring dos_name_;
  std::wstring target_;
  bool armed_ = false;
};

void RecordFailedSessionMountDelete(const MountSlot &slot,
                                    const std::wstring &dos_name,
                                    DWORD timeout_ms,
                                    std::wstring *target_out) {
  std::string error;
  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), DOKAN_EVENT_CURRENT_SESSION,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;

  DWORD query_err = ERROR_SUCCESS;
  ASSERT_TRUE(QueryDosDeviceFirstTarget(dos_name, target_out, &query_err))
      << fstest::core::FormatWin32Error(query_err);
  ASSERT_FALSE(target_out->empty());

  // Remove the symlink before unmount so the driver's verified symlink delete
  // fails and records the (session, mount point, target device) entry for
  // cleanup.
  RemoveDosLinkBestEffort(dos_name, *target_out);
  ASSERT_FALSE(QueryDosDeviceFirstTarget(dos_name, nullptr, &query_err))
      << "Failed to remove session symlink before unmount";
  EXPECT_EQ(query_err, static_cast<DWORD>(ERROR_FILE_NOT_FOUND));

  ASSERT_TRUE(session.Release(timeout_ms));
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
}

void ExpectCleanupPreservesLink(HANDLE global_handle,
                                const std::wstring &dos_name,
                                const std::wstring &target, DWORD timeout_ms) {
  ScopedDosDeviceLink link(dos_name, target);
  DWORD link_err = ERROR_SUCCESS;
  ASSERT_TRUE(link.Create(&link_err))
      << fstest::core::FormatWin32Error(link_err);

  const FsctlOutcome cleanup =
      SendFsctlBounded(global_handle, FSCTL_MOUNTPOINT_CLEANUP, nullptr, 0,
                       nullptr, 0, timeout_ms);
  ASSERT_TRUE(cleanup.succeeded_strict())
      << fstest::core::FormatNtStatus(cleanup.status);

  std::wstring current_target;
  DWORD query_err = ERROR_SUCCESS;
  EXPECT_TRUE(QueryDosDeviceFirstTarget(dos_name, &current_target, &query_err))
      << fstest::core::FormatWin32Error(query_err);
  EXPECT_EQ(::_wcsicmp(current_target.c_str(), target.c_str()), 0);
}

TEST(TeardownAndMountSuite,
     SessionMountPointCleanupVerifiesTargetAndDeletesStaleLink) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

  const FsctlOutcome initial_cleanup =
      SendFsctlBounded(global.value->get(), FSCTL_MOUNTPOINT_CLEANUP, nullptr,
                       0, nullptr, 0, timeout_ms);
  ASSERT_TRUE(initial_cleanup.succeeded_strict())
      << fstest::core::FormatNtStatus(initial_cleanup.status);

  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);
  const std::wstring dos_name = std::wstring(1, slot.drive_letter()) + L":";

  // Mismatching target must be preserved while the recorded entry is detached,
  // so a subsequent link to the original target also stays untouched.
  std::wstring first_target;
  ASSERT_NO_FATAL_FAILURE(RecordFailedSessionMountDelete(
      slot, dos_name, timeout_ms, &first_target));
  ASSERT_NO_FATAL_FAILURE(ExpectCleanupPreservesLink(
      global.value->get(), dos_name, L"\\Device\\Null", timeout_ms));
  ASSERT_NO_FATAL_FAILURE(ExpectCleanupPreservesLink(
      global.value->get(), dos_name, first_target, timeout_ms));

  // Matching stale target must be removed, and a subsequent cleanup must not
  // delete a recreated link once the entry has been detached.
  std::wstring second_target;
  ASSERT_NO_FATAL_FAILURE(RecordFailedSessionMountDelete(
      slot, dos_name, timeout_ms, &second_target));
  {
    ScopedDosDeviceLink stale(dos_name, second_target);
    DWORD link_err = ERROR_SUCCESS;
    ASSERT_TRUE(stale.Create(&link_err))
        << fstest::core::FormatWin32Error(link_err);

    const FsctlOutcome cleanup =
        SendFsctlBounded(global.value->get(), FSCTL_MOUNTPOINT_CLEANUP, nullptr,
                         0, nullptr, 0, timeout_ms);
    ASSERT_TRUE(cleanup.succeeded_strict())
        << fstest::core::FormatNtStatus(cleanup.status);

    DWORD query_err = ERROR_SUCCESS;
    EXPECT_FALSE(QueryDosDeviceFirstTarget(dos_name, nullptr, &query_err))
        << "Expected matching stale session symlink to be removed";
    EXPECT_EQ(query_err, static_cast<DWORD>(ERROR_FILE_NOT_FOUND));
  }
  ASSERT_NO_FATAL_FAILURE(ExpectCleanupPreservesLink(
      global.value->get(), dos_name, second_target, timeout_ms));

  slot_guard.Disarm();
}

void ExpectCleanupAsTokenPreservesLink(const char *label, HANDLE global_handle,
                                       HANDLE primary_token,
                                       const std::wstring &dos_name,
                                       const std::wstring &expected_target,
                                       DWORD timeout_ms) {
  ASSERT_NO_FATAL_FAILURE(RunImpersonatedCheck(
      label, primary_token, /*is_primary=*/true, timeout_ms,
      [global_handle, timeout_ms](std::string *detail_out) {
        const FsctlOutcome out =
            SendFsctlBounded(global_handle, FSCTL_MOUNTPOINT_CLEANUP, nullptr,
                             0, nullptr, 0, timeout_ms);
        if (!out.timed_out && out.succeeded_strict()) {
          return true;
        }
        *detail_out = "FSCTL_MOUNTPOINT_CLEANUP returned status=" +
                      fstest::core::FormatNtStatus(out.status);
        return false;
      }));
  std::wstring current_target;
  DWORD query_err = ERROR_SUCCESS;
  EXPECT_TRUE(QueryDosDeviceFirstTarget(dos_name, &current_target, &query_err))
      << label << ": " << fstest::core::FormatWin32Error(query_err);
  EXPECT_EQ(::_wcsicmp(current_target.c_str(), expected_target.c_str()), 0)
      << label;
}

TEST(TeardownAndMountSuite,
     SessionMountPointCleanupIsolatesFilteredAdminAndOtherLogon) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);
  const std::wstring dos_name = std::wstring(1, slot.drive_letter()) + L":";

  std::wstring target;
  ASSERT_NO_FATAL_FAILURE(
      RecordFailedSessionMountDelete(slot, dos_name, timeout_ms, &target));

  ScopedDosDeviceLink stale(dos_name, target);
  DWORD link_err = ERROR_SUCCESS;
  ASSERT_TRUE(stale.Create(&link_err))
      << fstest::core::FormatWin32Error(link_err);

  // Filtered admin shares the logon AuthenticationId LUID but lacks the
  // elevated owner SID/privilege; it must neither delete nor detach the entry.
  fstest::core::UniqueHandle filtered_admin;
  ASSERT_TRUE(CreateFilteredAdminToken(&filtered_admin, &error)) << error;
  ASSERT_NO_FATAL_FAILURE(ExpectCleanupAsTokenPreservesLink(
      "filtered_admin", global.value->get(), filtered_admin.get(), dos_name,
      target, timeout_ms));

  // A distinct logon LUID in the same session must also leave the entry intact.
  const TestConfig &cfg = GetTestConfig();
  if (!cfg.unprivileged_user.empty()) {
    std::wstring password;
    ScopedWstringScrub wipe{&password};
    ASSERT_TRUE(ReadUnprivilegedPassword(cfg, &password));
    fstest::core::UniqueHandle user_token;
    ASSERT_TRUE(LogonLocalUserPrimaryToken(cfg.unprivileged_user, password,
                                           &user_token, &error))
        << error;
    ASSERT_NO_FATAL_FAILURE(ExpectCleanupAsTokenPreservesLink(
        "standard_local_user", global.value->get(), user_token.get(), dos_name,
        target, timeout_ms));
  }

  // The original elevated owner in the matching logon LUID must still see and
  // delete the retained entry afterward.
  const FsctlOutcome owner_cleanup =
      SendFsctlBounded(global.value->get(), FSCTL_MOUNTPOINT_CLEANUP, nullptr,
                       0, nullptr, 0, timeout_ms);
  ASSERT_TRUE(owner_cleanup.succeeded_strict())
      << fstest::core::FormatNtStatus(owner_cleanup.status);
  DWORD query_err = ERROR_SUCCESS;
  EXPECT_FALSE(QueryDosDeviceFirstTarget(dos_name, nullptr, &query_err))
      << "Expected owner cleanup to remove retained stale symlink";
  EXPECT_EQ(query_err, static_cast<DWORD>(ERROR_FILE_NOT_FOUND));

  slot_guard.Disarm();
}

bool TryFormatTokenDosLinkPath(HANDLE token, const std::wstring &dos_name,
                               std::wstring *nt_path_out) {
  TOKEN_STATISTICS stats{};
  DWORD returned = 0;
  if (::GetTokenInformation(token, TokenStatistics, &stats, sizeof(stats),
                            &returned) == FALSE) {
    return false;
  }
  wchar_t buf[96]{};
  const int written =
      std::swprintf(buf, sizeof(buf) / sizeof(buf[0]),
                    L"\\Sessions\\0\\DosDevices\\%08lx-%08lx\\%ls",
                    static_cast<unsigned long>(stats.AuthenticationId.HighPart),
                    static_cast<unsigned long>(stats.AuthenticationId.LowPart),
                    dos_name.c_str());
  if (written <= 0) {
    return false;
  }
  *nt_path_out = buf;
  return true;
}

TEST(TeardownAndMountSuite,
     SessionMountPointCleanupRemovesUnprivilegedDriverCreatedLink) {
  const TestConfig &cfg = GetTestConfig();
  if (cfg.unprivileged_user.empty()) {
    GTEST_SKIP() << "--unprivileged-user not configured";
  }
  const DWORD timeout_ms = cfg.timeout_ms;
  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

  std::wstring password;
  ScopedWstringScrub wipe{&password};
  ASSERT_TRUE(ReadUnprivilegedPassword(cfg, &password));
  std::string error;
  fstest::core::UniqueHandle user_token;
  ASSERT_TRUE(LogonLocalUserPrimaryToken(cfg.unprivileged_user, password,
                                         &user_token, &error))
      << error;

  MountSlot slot;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);
  const std::wstring mp = slot.mount_point();
  const std::wstring dos_name = std::wstring(1, slot.drive_letter()) + L":";
  std::wstring user_nt_link;
  const bool has_user_nt_link =
      TryFormatTokenDosLinkPath(user_token.get(), dos_name, &user_nt_link);

  // Mount per-session while impersonating the standard user so the driver's
  // own IoCreateSymbolicLink creates the link under the user's logon context.
  auto mounted_flag = std::make_shared<std::atomic<bool>>(false);
  auto user_sees_link = std::make_shared<std::atomic<bool>>(false);
  ASSERT_NO_FATAL_FAILURE(RunImpersonatedCheck(
      "standard_local_user_mount", user_token.get(), /*is_primary=*/true,
      timeout_ms,
      [mp, dos_name, timeout_ms, mounted_flag,
       user_sees_link](std::string *detail_out) {
        auto ug = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
        if (!ug.ok()) {
          *detail_out = "OpenGlobalControlDevice failed: " +
                        fstest::core::FormatWin32Error(ug.error);
          return false;
        }
        RawEventStartParams params;
        params.flags = DOKAN_EVENT_CURRENT_SESSION;
        params.mount_point = mp;
        const std::vector<uint8_t> start_buf = PackEventStart(params);
        EVENT_DRIVER_INFO info{};
        const FsctlOutcome out = SendFsctlBounded(
            ug.value->get(), FSCTL_EVENT_START, start_buf.data(),
            static_cast<ULONG>(start_buf.size()), &info, sizeof(info),
            timeout_ms);
        if (!out.ok() || info.Status != DOKAN_MOUNTED) {
          *detail_out = "FSCTL_EVENT_START failed: status=" +
                        fstest::core::FormatNtStatus(out.status) +
                        " driver_status=" + std::to_string(info.Status);
          return false;
        }
        mounted_flag->store(true, std::memory_order_release);
        DWORD qerr = ERROR_SUCCESS;
        std::wstring target;
        user_sees_link->store(
            QueryDosDeviceFirstTarget(dos_name, &target, &qerr),
            std::memory_order_release);
        return true;
      }));

  // Release from the elevated thread so the driver's verified symlink delete
  // runs in the elevated device map and records the orphaned user-session
  // symlink.
  const bool admin_saw_link =
      QueryDosDeviceFirstTarget(dos_name, nullptr, nullptr);
  bool mount_absent = false;
  if (mounted_flag->load(std::memory_order_acquire)) {
    const FsctlOutcome rel =
        ReleaseMountByNameRaw(global.value->get(), mp, timeout_ms);
    EXPECT_TRUE(rel.ok()) << fstest::core::FormatNtStatus(rel.status);
    mount_absent = WaitUntilMountAbsent(mp, timeout_ms);
    EXPECT_TRUE(mount_absent);
  }

  auto link_still_present = std::make_shared<std::atomic<bool>>(false);
  auto cleanup_checked = std::make_shared<std::atomic<bool>>(false);
  auto present_after = std::make_shared<std::atomic<bool>>(false);
  auto query_err_after = std::make_shared<std::atomic<DWORD>>(ERROR_SUCCESS);
  RunImpersonatedCheck(
      "standard_local_user_cleanup", user_token.get(), /*is_primary=*/true,
      timeout_ms,
      [dos_name, timeout_ms, link_still_present, cleanup_checked, present_after,
       query_err_after](std::string *detail_out) {
        link_still_present->store(
            QueryDosDeviceFirstTarget(dos_name, nullptr, nullptr),
            std::memory_order_release);
        auto ug = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
        if (!ug.ok()) {
          *detail_out = "OpenGlobalControlDevice failed: " +
                        fstest::core::FormatWin32Error(ug.error);
          return false;
        }
        const FsctlOutcome out =
            SendFsctlBounded(ug.value->get(), FSCTL_MOUNTPOINT_CLEANUP, nullptr,
                             0, nullptr, 0, timeout_ms);
        if (out.timed_out || !out.succeeded_strict()) {
          *detail_out = "FSCTL_MOUNTPOINT_CLEANUP returned status=" +
                        fstest::core::FormatNtStatus(out.status);
          return false;
        }
        DWORD qerr = ERROR_SUCCESS;
        present_after->store(
            QueryDosDeviceFirstTarget(dos_name, nullptr, &qerr),
            std::memory_order_release);
        query_err_after->store(qerr, std::memory_order_release);
        cleanup_checked->store(true, std::memory_order_release);
        return true;
      });

  const bool saw_user_link = user_sees_link->load(std::memory_order_acquire);
  const bool present_before =
      link_still_present->load(std::memory_order_acquire);
  const bool checked = cleanup_checked->load(std::memory_order_acquire);
  const bool orphaned_after = present_after->load(std::memory_order_acquire);
  if (orphaned_after || (!checked && (present_before || saw_user_link))) {
    if (has_user_nt_link) {
      TryDeleteNtSymbolicLink(user_nt_link);
    }
    TryDeleteDosLinkViaNt(dos_name);
  }

  EXPECT_TRUE(saw_user_link) << "admin_saw_link=" << admin_saw_link;
  EXPECT_TRUE(present_before) << "admin_saw_link=" << admin_saw_link;
  EXPECT_TRUE(checked);
  if (checked) {
    EXPECT_FALSE(orphaned_after)
        << "Expected unprivileged cleanup to delete driver-created symlink "
           "(admin_saw_link="
        << admin_saw_link << ", user_nt_link_known=" << has_user_nt_link << ")";
    EXPECT_EQ(query_err_after->load(std::memory_order_acquire),
              static_cast<DWORD>(ERROR_FILE_NOT_FOUND));
  }

  if (mount_absent && checked && !orphaned_after &&
      !QueryDosDeviceFirstTarget(dos_name, nullptr, nullptr)) {
    slot_guard.Disarm();
  }
}

bool WaitUntilDeviceObjectAbsent(const std::wstring &device_nt_path,
                                 HANDLE global_handle, DWORD max_wait_ms,
                                 NTSTATUS *last_status_out) {
  const ULONGLONG deadline = ::GetTickCount64() + max_wait_ms;
  NTSTATUS last_status = STATUS_SUCCESS;
  std::vector<uint8_t> scratch(4096u);
  for (;;) {
    // Issue FSCTL_EVENT_MOUNTPOINT_LIST to drive DokanScanForDismountedVcb in
    // case the single-shot dismount retry work item ran while a transient VPB
    // reference was still held.
    (void)SendFsctlBounded(global_handle, FSCTL_EVENT_MOUNTPOINT_LIST, nullptr,
                           0, scratch.data(),
                           static_cast<ULONG>(scratch.size()), 1000u);
    const auto opened =
        OpenNtObject(device_nt_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                     kShareAll, FILE_SYNCHRONOUS_IO_NONALERT);
    last_status = opened.ok() ? STATUS_SUCCESS : opened.status;
    if (!opened.ok() && (last_status == STATUS_OBJECT_NAME_NOT_FOUND ||
                         last_status == STATUS_OBJECT_PATH_NOT_FOUND)) {
      if (last_status_out != nullptr) {
        *last_status_out = last_status;
      }
      return true;
    }
    const ULONGLONG now = ::GetTickCount64();
    if (now >= deadline) {
      break;
    }
    WaitBoundedMs(static_cast<DWORD>(std::min<ULONGLONG>(50u, deadline - now)));
  }
  if (last_status_out != nullptr) {
    *last_status_out = last_status;
  }
  return false;
}

TEST(TeardownAndMountSuite, VolumeIsMountedReportsDismountedAfterUnmount) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"DismountedVol");
  fs->SeedFile(L"\\probe.txt", {'p'});
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  std::wstring device_name;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &device_name, &error))
      << error;
  const std::wstring device_nt = KernelDeviceToNtPath(device_name);

  fstest::core::UniqueHandle file_h(::CreateFileW(
      mount.Path(L"probe.txt").c_str(), FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      kShareAll, nullptr, OPEN_EXISTING,
      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(file_h.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  fstest::core::UniqueHandle vol_h = OpenVolumeReadWrite(mount);
  ASSERT_TRUE(vol_h.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  ASSERT_TRUE(WaitUntilMountAbsent(mount.mount_point(), timeout_ms));

  for (const HANDLE h : {file_h.get(), vol_h.get()}) {
    const FsctlOutcome after = SendFsctlBounded(
        h, FSCTL_IS_VOLUME_MOUNTED, nullptr, 0, nullptr, 0, timeout_ms);
    EXPECT_FALSE(after.timed_out);
    EXPECT_EQ(after.status, STATUS_VOLUME_DISMOUNTED)
        << fstest::core::FormatNtStatus(after.status);
    EXPECT_EQ(after.information, 0u);
  }
  const FsctlOutcome lock_after = SendFsctlBounded(
      vol_h.get(), FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, timeout_ms);
  EXPECT_FALSE(lock_after.timed_out);
  EXPECT_EQ(lock_after.status, STATUS_NO_SUCH_DEVICE)
      << fstest::core::FormatNtStatus(lock_after.status);
  const FsctlOutcome unlock_after = SendFsctlBounded(
      vol_h.get(), FSCTL_UNLOCK_VOLUME, nullptr, 0, nullptr, 0, timeout_ms);
  EXPECT_FALSE(unlock_after.timed_out);
  EXPECT_EQ(unlock_after.status, STATUS_NO_SUCH_DEVICE)
      << fstest::core::FormatNtStatus(unlock_after.status);

  // While open volume/file handles remain, the device object is not deleted
  // yet (cannot report OBJECT_NAME_NOT_FOUND).
  const auto while_open =
      OpenNtObject(device_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                   FILE_SYNCHRONOUS_IO_NONALERT);
  EXPECT_FALSE(while_open.ok());
  EXPECT_NE(while_open.status, STATUS_OBJECT_NAME_NOT_FOUND);

  file_h.reset();
  vol_h.reset();

  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
  NTSTATUS last_status = STATUS_SUCCESS;
  EXPECT_TRUE(WaitUntilDeviceObjectAbsent(device_nt, global.value->get(), 5000u,
                                          &last_status))
      << "Device still present after closing handles; last status="
      << fstest::core::FormatNtStatus(last_status);
}

TEST(TeardownAndMountSuite, UnmountDeletesVolumeDevicePromptly) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"PromptDelete");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  std::wstring device_name;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &device_name, &error))
      << error;
  const std::wstring device_nt = KernelDeviceToNtPath(device_name);
  const size_t last_slash = device_name.rfind(L'\\');
  const std::wstring volume_leaf = (last_slash == std::wstring::npos)
                                       ? device_name
                                       : device_name.substr(last_slash + 1u);
  const std::wstring link_nt = L"\\GLOBAL??\\" + volume_leaf;

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;

  const auto link_after =
      OpenNtObject(link_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
                   FILE_SYNCHRONOUS_IO_NONALERT);
  EXPECT_FALSE(link_after.ok());
  EXPECT_EQ(link_after.status, STATUS_OBJECT_NAME_NOT_FOUND)
      << fstest::core::FormatNtStatus(link_after.status);

  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
  NTSTATUS last_status = STATUS_SUCCESS;
  EXPECT_TRUE(WaitUntilDeviceObjectAbsent(device_nt, global.value->get(), 5000u,
                                          &last_status))
      << "Device still present after unmount; last status="
      << fstest::core::FormatNtStatus(last_status);
}

constexpr DWORD kIoctlMountMgrCreatePoint =
    CTL_CODE(kMountMgrControlType, 0u, METHOD_BUFFERED,
             FILE_READ_ACCESS | FILE_WRITE_ACCESS);
constexpr DWORD kIoctlMountMgrDeletePoints =
    CTL_CODE(kMountMgrControlType, 1u, METHOD_BUFFERED,
             FILE_READ_ACCESS | FILE_WRITE_ACCESS);
constexpr DWORD kIoctlMountMgrQueryPoints =
    CTL_CODE(kMountMgrControlType, 2u, METHOD_BUFFERED, FILE_ANY_ACCESS);
constexpr DWORD kIoctlMountMgrDeletePointsDbOnly =
    CTL_CODE(kMountMgrControlType, 3u, METHOD_BUFFERED,
             FILE_READ_ACCESS | FILE_WRITE_ACCESS);
constexpr ULONG kMountMgrInitialDeletePointsBytes = 32u + 1024u;
constexpr uint32_t kBuildWin10_2004 = 19041u;

// Mirrors WDK km/mountmgr.h layouts so user-mode tests avoid kernel headers.
struct MountMgrCreatePointInput {
  USHORT symbolic_link_name_offset;
  USHORT symbolic_link_name_length;
  USHORT device_name_offset;
  USHORT device_name_length;
};
static_assert(sizeof(MountMgrCreatePointInput) == 8u);

struct MountMgrMountPoint {
  ULONG symbolic_link_name_offset;
  USHORT symbolic_link_name_length;
  USHORT reserved1;
  ULONG unique_id_offset;
  USHORT unique_id_length;
  USHORT reserved2;
  ULONG device_name_offset;
  USHORT device_name_length;
  USHORT reserved3;
};
static_assert(sizeof(MountMgrMountPoint) == 24u);

struct MountMgrMountPoints {
  ULONG size;
  ULONG number_of_mount_points;
  MountMgrMountPoint mount_points[1];
};
static_assert(sizeof(MountMgrMountPoints) == 32u);
static_assert(offsetof(MountMgrMountPoints, mount_points) == 8u);
static_assert(sizeof(MountMgrMountPoints) + 1024u ==
              kMountMgrInitialDeletePointsBytes);

struct MountMgrPointRecord {
  std::wstring device_name;
  std::wstring symbolic_link;
};

std::vector<uint8_t> PackMountMgrPoint(std::wstring_view symbolic_link,
                                       std::wstring_view device_name) {
  const size_t sym_bytes = symbolic_link.size() * sizeof(wchar_t);
  const size_t dev_bytes = device_name.size() * sizeof(wchar_t);
  std::vector<uint8_t> buf(sizeof(MountMgrMountPoint) + sym_bytes + dev_bytes,
                           0u);
  MountMgrMountPoint hdr{};
  ULONG next_offset = static_cast<ULONG>(sizeof(MountMgrMountPoint));
  if (sym_bytes > 0u) {
    hdr.symbolic_link_name_offset = next_offset;
    hdr.symbolic_link_name_length = static_cast<USHORT>(sym_bytes);
    std::memcpy(buf.data() + next_offset, symbolic_link.data(), sym_bytes);
    next_offset += static_cast<ULONG>(sym_bytes);
  }
  if (dev_bytes > 0u) {
    hdr.device_name_offset = next_offset;
    hdr.device_name_length = static_cast<USHORT>(dev_bytes);
    std::memcpy(buf.data() + next_offset, device_name.data(), dev_bytes);
  }
  std::memcpy(buf.data(), &hdr, sizeof(hdr));
  return buf;
}

FsctlOutcome SendMountMgrCreatePoint(HANDLE mgr, std::wstring_view sym_link,
                                     std::wstring_view device_name,
                                     DWORD timeout_ms) {
  const size_t sym_bytes = sym_link.size() * sizeof(wchar_t);
  const size_t dev_bytes = device_name.size() * sizeof(wchar_t);
  std::vector<uint8_t> buf(
      sizeof(MountMgrCreatePointInput) + sym_bytes + dev_bytes, 0u);
  MountMgrCreatePointInput hdr{};
  hdr.symbolic_link_name_offset =
      static_cast<USHORT>(sizeof(MountMgrCreatePointInput));
  hdr.symbolic_link_name_length = static_cast<USHORT>(sym_bytes);
  hdr.device_name_offset =
      static_cast<USHORT>(sizeof(MountMgrCreatePointInput) + sym_bytes);
  hdr.device_name_length = static_cast<USHORT>(dev_bytes);
  std::memcpy(buf.data(), &hdr, sizeof(hdr));
  std::memcpy(buf.data() + hdr.symbolic_link_name_offset, sym_link.data(),
              sym_bytes);
  std::memcpy(buf.data() + hdr.device_name_offset, device_name.data(),
              dev_bytes);
  return SendNtDeviceIoctlBounded(mgr, kIoctlMountMgrCreatePoint, buf.data(),
                                  static_cast<ULONG>(buf.size()), nullptr, 0u,
                                  timeout_ms);
}

bool ReadMountMgrUtf16(const std::vector<uint8_t> &buf, size_t valid_bytes,
                       ULONG offset, USHORT length, std::wstring *out) {
  out->clear();
  if (length == 0u) {
    return true;
  }
  if ((length % sizeof(wchar_t)) != 0u ||
      static_cast<uint64_t>(offset) + length > valid_bytes) {
    return false;
  }
  out->assign(length / sizeof(wchar_t), L'\0');
  std::memcpy(out->data(), buf.data() + offset, length);
  return true;
}

bool QueryMountMgrPoints(HANDLE mgr, std::wstring_view device_filter,
                         DWORD timeout_ms,
                         std::vector<MountMgrPointRecord> *records_out,
                         ULONG *required_bytes_out, std::string *error_out) {
  records_out->clear();
  if (required_bytes_out != nullptr) {
    *required_bytes_out = 0u;
  }
  const std::vector<uint8_t> in_buf = PackMountMgrPoint(L"", device_filter);
  constexpr size_t kHeaderBytes = offsetof(MountMgrMountPoints, mount_points);
  constexpr ULONG kMaxBytes = 16u * 1024u * 1024u;
  std::vector<uint8_t> out_buf(sizeof(MountMgrMountPoints), 0u);
  FsctlOutcome res{};
  for (int attempt = 0; attempt < 4; ++attempt) {
    res = SendNtDeviceIoctlBounded(
        mgr, kIoctlMountMgrQueryPoints, in_buf.data(),
        static_cast<ULONG>(in_buf.size()), out_buf.data(),
        static_cast<ULONG>(out_buf.size()), timeout_ms);
    if (res.succeeded_strict()) {
      break;
    }
    if (res.timed_out || res.status != STATUS_BUFFER_OVERFLOW ||
        res.information < sizeof(ULONG)) {
      *error_out = "IOCTL_MOUNTMGR_QUERY_POINTS failed: " +
                   fstest::core::FormatNtStatus(res.status);
      return false;
    }
    ULONG needed = 0u;
    std::memcpy(&needed, out_buf.data(), sizeof(needed));
    if (needed <= out_buf.size() || needed > kMaxBytes) {
      *error_out =
          "IOCTL_MOUNTMGR_QUERY_POINTS invalid Size=" + std::to_string(needed);
      return false;
    }
    out_buf.assign(needed, 0u);
  }
  if (!res.succeeded_strict() || res.information < kHeaderBytes ||
      res.information > out_buf.size()) {
    *error_out = "IOCTL_MOUNTMGR_QUERY_POINTS incomplete: status=" +
                 fstest::core::FormatNtStatus(res.status) +
                 " info=" + std::to_string(res.information);
    return false;
  }
  MountMgrMountPoints hdr{};
  std::memcpy(&hdr, out_buf.data(), kHeaderBytes);
  const size_t valid = static_cast<size_t>(res.information);
  if (hdr.number_of_mount_points >
      (valid - kHeaderBytes) / sizeof(MountMgrMountPoint)) {
    *error_out = "IOCTL_MOUNTMGR_QUERY_POINTS truncated entry array";
    return false;
  }
  for (ULONG i = 0; i < hdr.number_of_mount_points; ++i) {
    MountMgrMountPoint entry{};
    std::memcpy(&entry,
                out_buf.data() + kHeaderBytes +
                    static_cast<size_t>(i) * sizeof(MountMgrMountPoint),
                sizeof(entry));
    MountMgrPointRecord rec;
    if (!ReadMountMgrUtf16(out_buf, valid, entry.device_name_offset,
                           entry.device_name_length, &rec.device_name) ||
        !ReadMountMgrUtf16(out_buf, valid, entry.symbolic_link_name_offset,
                           entry.symbolic_link_name_length,
                           &rec.symbolic_link)) {
      *error_out = "IOCTL_MOUNTMGR_QUERY_POINTS invalid UTF-16 slice";
      return false;
    }
    records_out->push_back(std::move(rec));
  }
  if (required_bytes_out != nullptr) {
    *required_bytes_out = hdr.size;
  }
  return true;
}

std::wstring_view NtPathLeaf(std::wstring_view path) noexcept {
  const size_t slash = path.rfind(L'\\');
  return (slash == std::wstring_view::npos) ? path : path.substr(slash + 1u);
}

bool LookupNtDirEntry(std::wstring_view dir_path, std::wstring_view leaf,
                      bool *found_out, std::wstring *target_out,
                      std::string *error_out) {
  *found_out = false;
  if (target_out != nullptr) {
    target_out->clear();
  }
  std::vector<std::wstring> entries;
  if (!ListNtObjectDirectory(dir_path, &entries, error_out)) {
    return false;
  }
  constexpr std::wstring_view kArrow = L" -> ";
  for (const std::wstring &entry : entries) {
    const size_t sep = entry.find(kArrow);
    const std::wstring_view name =
        (sep == std::wstring::npos) ? std::wstring_view(entry)
                                    : std::wstring_view(entry).substr(0u, sep);
    if (!fstest::core::EqualsIgnoreCase(name, leaf)) {
      continue;
    }
    *found_out = true;
    if (target_out != nullptr && sep != std::wstring::npos) {
      *target_out = entry.substr(sep + kArrow.size());
    }
    return true;
  }
  return true;
}

bool ContainsSymbolicLink(const std::vector<MountMgrPointRecord> &records,
                          std::wstring_view sym_link) {
  for (const MountMgrPointRecord &rec : records) {
    if (fstest::core::EqualsIgnoreCase(rec.symbolic_link, sym_link)) {
      return true;
    }
  }
  return false;
}

bool ContainsWideIgnoreCase(const std::vector<std::wstring> &items,
                            std::wstring_view needle) {
  for (const std::wstring &item : items) {
    if (fstest::core::EqualsIgnoreCase(item, needle)) {
      return true;
    }
  }
  return false;
}

struct ScopedRegKey {
  HKEY key = nullptr;
  ScopedRegKey() = default;
  ScopedRegKey(const ScopedRegKey &) = delete;
  ScopedRegKey &operator=(const ScopedRegKey &) = delete;
  ~ScopedRegKey() {
    if (key != nullptr) {
      static_cast<void>(::RegCloseKey(key));
    }
  }
};

enum class MountedDeviceState { kAbsent, kMatches, kOther };

// Checks HKLM\SYSTEM\MountedDevices\<value_name> against the raw UTF-16LE
// UniqueId reported by IOCTL_MOUNTDEV_QUERY_UNIQUE_ID (DiskDeviceName without
// trailing NUL). HKLM\SYSTEM is shared across WoW64.
bool QueryMountedDevicesValue(const std::wstring &value_name,
                              std::wstring_view expected_device_nt,
                              MountedDeviceState *state_out,
                              std::string *detail_out) {
  *state_out = MountedDeviceState::kOther;
  detail_out->clear();
  ScopedRegKey key;
  LSTATUS rc = ::RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\MountedDevices",
                               0u, KEY_QUERY_VALUE, &key.key);
  if (rc != ERROR_SUCCESS) {
    *detail_out = "RegOpenKeyExW(MountedDevices) failed: " +
                  fstest::core::FormatWin32Error(static_cast<DWORD>(rc));
    return false;
  }
  DWORD type = 0u;
  DWORD size = 0u;
  rc = ::RegQueryValueExW(key.key, value_name.c_str(), nullptr, &type, nullptr,
                          &size);
  if (rc == ERROR_FILE_NOT_FOUND) {
    *state_out = MountedDeviceState::kAbsent;
    return true;
  }
  if (rc != ERROR_SUCCESS) {
    *detail_out = "RegQueryValueExW(size) failed: " +
                  fstest::core::FormatWin32Error(static_cast<DWORD>(rc));
    return false;
  }
  const size_t expected_bytes = expected_device_nt.size() * sizeof(wchar_t);
  if (type != REG_BINARY || size != expected_bytes || size == 0u) {
    *detail_out = "type=" + std::to_string(type) +
                  " size=" + std::to_string(size) +
                  " expected=" + std::to_string(expected_bytes);
    return true;
  }
  std::vector<uint8_t> data(size, 0u);
  rc = ::RegQueryValueExW(key.key, value_name.c_str(), nullptr, &type,
                          data.data(), &size);
  if (rc == ERROR_FILE_NOT_FOUND) {
    *state_out = MountedDeviceState::kAbsent;
    return true;
  }
  if (rc == ERROR_MORE_DATA) {
    *detail_out =
        "value grew past expected size " + std::to_string(expected_bytes);
    return true;
  }
  if (rc != ERROR_SUCCESS) {
    *detail_out = "RegQueryValueExW(data) failed: " +
                  fstest::core::FormatWin32Error(static_cast<DWORD>(rc));
    return false;
  }
  if (type == REG_BINARY && size == expected_bytes &&
      std::memcmp(data.data(), expected_device_nt.data(), expected_bytes) ==
          0) {
    *state_out = MountedDeviceState::kMatches;
  } else {
    *detail_out = "value bytes did not match expected device UniqueId";
  }
  return true;
}

bool WaitUntilRawMountAbsentByDevice(HANDLE global_handle,
                                     std::wstring_view disk_nt,
                                     DWORD timeout_ms) {
  const std::wstring target(disk_nt);
  return WaitUntilRawMountAbsent(
      global_handle, timeout_ms, [&target](const RawMountPointEntry &entry) {
        return fstest::core::EqualsIgnoreCase(
            KernelDeviceToNtPath(entry.device_name), target);
      });
}

void AbandonSlotWithLeak(MountSlot *slot, SlotAbandonGuard *slot_guard) {
  if (slot != nullptr) {
    slot->Abandon();
  }
  MarkHarnessLeaked();
  RecordFatalTeardownFailure();
  if (slot_guard != nullptr) {
    slot_guard->Disarm();
  }
}

bool CleanupVerifiedMountMgrLink(HANDLE mgr, const std::wstring &link,
                                 std::wstring_view device_nt, DWORD timeout_ms,
                                 std::vector<uint8_t> *out_buf) {
  bool ok = true;
  MountedDeviceState reg_state = MountedDeviceState::kOther;
  std::string detail;
  if (!QueryMountedDevicesValue(link, device_nt, &reg_state, &detail)) {
    ADD_FAILURE() << "Cleanup query failed for MountedDevices\\"
                  << fstest::core::WideToUtf8(link) << ": " << detail;
    ok = false;
  } else if (reg_state == MountedDeviceState::kMatches) {
    const std::vector<uint8_t> by_link = PackMountMgrPoint(link, L"");
    static_cast<void>(SendNtDeviceIoctlBounded(
        mgr, kIoctlMountMgrDeletePointsDbOnly, by_link.data(),
        static_cast<ULONG>(by_link.size()), out_buf->data(),
        static_cast<ULONG>(out_buf->size()), timeout_ms));
    if (!QueryMountedDevicesValue(link, device_nt, &reg_state, &detail) ||
        reg_state == MountedDeviceState::kMatches) {
      ADD_FAILURE() << "Failed to remove MountedDevices\\"
                    << fstest::core::WideToUtf8(link);
      ok = false;
    }
  }

  bool found = false;
  std::wstring target;
  const std::wstring_view leaf = NtPathLeaf(link);
  if (!LookupNtDirEntry(L"\\GLOBAL??", leaf, &found, &target, &detail)) {
    ADD_FAILURE() << "Cleanup lookup failed for \\GLOBAL??\\"
                  << fstest::core::WideToUtf8(leaf) << ": " << detail;
    return false;
  }
  if (found && fstest::core::EqualsIgnoreCase(target, device_nt)) {
    const std::wstring global_link = L"\\GLOBAL??\\" + std::wstring(leaf);
    if (!TryDeleteNtSymbolicLink(global_link)) {
      ADD_FAILURE() << "Failed to remove "
                    << fstest::core::WideToUtf8(global_link);
      ok = false;
    }
  }
  return ok;
}

// Removes owned Mount Manager symbolic links on assertion failure so a failed
// run never leaves entries in \GLOBAL?? or HKLM\SYSTEM\MountedDevices. Declare
// before ScopedRawDeviceRelease (and call Arm once disk_nt is known) so
// synchronous FSCTL_EVENT_RELEASE finishes before fallback link deletion.
struct ScopedMountMgrLinksGuard {
  HANDLE mgr = nullptr;
  HANDLE global_handle = nullptr;
  MountSlot *slot = nullptr;
  SlotAbandonGuard *slot_guard = nullptr;
  std::wstring device_nt;
  std::vector<std::wstring> links;
  DWORD timeout_ms = 0;
  bool active = false;

  ScopedMountMgrLinksGuard(HANDLE mgr_handle, HANDLE global,
                           MountSlot *mount_slot, SlotAbandonGuard *guard,
                           DWORD ioctl_timeout_ms)
      : mgr(mgr_handle),
        global_handle(global),
        slot(mount_slot),
        slot_guard(guard),
        timeout_ms(ioctl_timeout_ms) {}
  ScopedMountMgrLinksGuard(const ScopedMountMgrLinksGuard &) = delete;
  ScopedMountMgrLinksGuard &operator=(const ScopedMountMgrLinksGuard &) =
      delete;

  void Arm(std::wstring dev_nt) {
    device_nt = std::move(dev_nt);
    active = !device_nt.empty();
  }

  ~ScopedMountMgrLinksGuard() {
    if (!active) {
      return;
    }
    const bool mount_absent =
        WaitUntilRawMountAbsentByDevice(global_handle, device_nt, timeout_ms);
    std::vector<uint8_t> out_buf(64u * 1024u, 0u);
    const std::vector<uint8_t> by_dev = PackMountMgrPoint(L"", device_nt);
    static_cast<void>(SendNtDeviceIoctlBounded(
        mgr, kIoctlMountMgrDeletePoints, by_dev.data(),
        static_cast<ULONG>(by_dev.size()), out_buf.data(),
        static_cast<ULONG>(out_buf.size()), timeout_ms));
    bool links_clean = true;
    for (const std::wstring &link : links) {
      if (!CleanupVerifiedMountMgrLink(mgr, link, device_nt, timeout_ms,
                                       &out_buf)) {
        links_clean = false;
      }
    }
    const bool device_absent =
        WaitUntilDeviceObjectAbsent(device_nt, global_handle, 5000u, nullptr);
    if (!mount_absent || !device_absent || !links_clean) {
      AbandonSlotWithLeak(slot, slot_guard);
    }
  }
};

void VerifyMountMgrLinksPresent(const std::vector<MountMgrPointRecord> &records,
                                const std::vector<std::wstring> &expected_links,
                                std::wstring_view expected_target,
                                const char *stage) {
  std::string error;
  for (const std::wstring &link : expected_links) {
    ASSERT_TRUE(ContainsSymbolicLink(records, link))
        << stage << ": missing MountMgr link "
        << fstest::core::WideToUtf8(link);
    bool found = false;
    std::wstring target;
    ASSERT_TRUE(LookupNtDirEntry(L"\\GLOBAL??", NtPathLeaf(link), &found,
                                 &target, &error))
        << stage << ": " << error;
    ASSERT_TRUE(found) << stage << ": missing \\GLOBAL??\\"
                       << fstest::core::WideToUtf8(NtPathLeaf(link));
    EXPECT_TRUE(fstest::core::EqualsIgnoreCase(target, expected_target))
        << stage << ": unexpected target " << fstest::core::WideToUtf8(target);
    // Also verify HKLM\SYSTEM\MountedDevices persistence so the post-unmount
    // absence check proves IOCTL_MOUNTMGR_DELETE_POINTS succeeded even on
    // build 19041+ where IOCTL_MOUNTMGR_VOLUME_REMOVAL_NOTIFICATION drops
    // in-memory records and online \GLOBAL?? links.
    MountedDeviceState reg_state = MountedDeviceState::kOther;
    ASSERT_TRUE(
        QueryMountedDevicesValue(link, expected_target, &reg_state, &error))
        << stage << ": " << error;
    ASSERT_EQ(reg_state, MountedDeviceState::kMatches)
        << stage << ": MountedDevices\\" << fstest::core::WideToUtf8(link)
        << " mismatch (" << error << ")";
  }
}

void VerifyMountMgrLinksAbsentAfterUnmount(
    HANDLE mgr, std::wstring_view disk_nt,
    const std::vector<std::wstring> &expected_links, DWORD timeout_ms,
    bool *all_clean_out) {
  *all_clean_out = false;
  bool clean = true;
  std::vector<MountMgrPointRecord> all_records;
  std::string error;
  ASSERT_TRUE(
      QueryMountMgrPoints(mgr, L"", timeout_ms, &all_records, nullptr, &error))
      << error;
  const fstest::core::OsInfo &os = fstest::core::GetOsInfo();
  const bool expects_device_removed =
      os.major > 10u ||
      (os.major == 10u && (os.minor > 0u || os.build >= kBuildWin10_2004));
  for (const MountMgrPointRecord &rec : all_records) {
    const bool same_dev =
        fstest::core::EqualsIgnoreCase(rec.device_name, disk_nt);
    const bool known_link =
        !rec.symbolic_link.empty() &&
        ContainsWideIgnoreCase(expected_links, rec.symbolic_link);
    if (known_link || (same_dev && !rec.symbolic_link.empty())) {
      clean = false;
      ADD_FAILURE() << "Lingering MountMgr point after unmount: dev="
                    << fstest::core::WideToUtf8(rec.device_name)
                    << " sym=" << fstest::core::WideToUtf8(rec.symbolic_link);
    } else if (same_dev && expects_device_removed) {
      clean = false;
      ADD_FAILURE() << "Lingering MountMgr device record after unmount: "
                    << fstest::core::WideToUtf8(rec.device_name);
    }
  }
  for (const std::wstring &link : expected_links) {
    bool found = false;
    std::wstring target;
    ASSERT_TRUE(LookupNtDirEntry(L"\\GLOBAL??", NtPathLeaf(link), &found,
                                 &target, &error))
        << error;
    if (found) {
      clean = false;
      ADD_FAILURE() << "Lingering \\GLOBAL??\\"
                    << fstest::core::WideToUtf8(NtPathLeaf(link)) << " -> "
                    << fstest::core::WideToUtf8(target);
    }
    MountedDeviceState reg_state = MountedDeviceState::kOther;
    ASSERT_TRUE(QueryMountedDevicesValue(link, disk_nt, &reg_state, &error))
        << error;
    if (reg_state != MountedDeviceState::kAbsent) {
      clean = false;
      ADD_FAILURE() << "Lingering MountedDevices\\"
                    << fstest::core::WideToUtf8(link) << " (" << error << ")";
    }
  }
  *all_clean_out = clean;
}

void VerifyInitialMountMgrLinks(
    const std::vector<MountMgrPointRecord> &initial_records,
    bool directory_mount, wchar_t actual_drive_letter,
    std::vector<std::wstring> *expected_links_out,
    ScopedMountMgrLinksGuard *links_guard) {
  constexpr std::wstring_view kVolPrefix = L"\\??\\Volume{";
  bool has_volume_guid = false;
  for (const MountMgrPointRecord &rec : initial_records) {
    if (rec.symbolic_link.empty()) {
      continue;
    }
    expected_links_out->push_back(rec.symbolic_link);
    links_guard->links.push_back(rec.symbolic_link);
    if (rec.symbolic_link.size() > kVolPrefix.size() &&
        fstest::core::EqualsIgnoreCase(
            std::wstring_view(rec.symbolic_link).substr(0u, kVolPrefix.size()),
            kVolPrefix)) {
      has_volume_guid = true;
    }
  }
  ASSERT_TRUE(has_volume_guid)
      << "Mount Manager did not report a \\??\\Volume{GUID} link";
  if (!directory_mount) {
    const std::wstring drive_link =
        L"\\DosDevices\\" + std::wstring(1u, actual_drive_letter) + L":";
    ASSERT_TRUE(ContainsSymbolicLink(initial_records, drive_link))
        << "Missing initial drive-letter link "
        << fstest::core::WideToUtf8(drive_link);
  }
}

void AddExtraMountMgrLinksAndProbeOverflow(
    HANDLE mgr, std::wstring_view disk_nt, DWORD timeout_ms,
    std::vector<std::wstring> *expected_links,
    ScopedMountMgrLinksGuard *links_guard) {
  LARGE_INTEGER qpc{};
  ::QueryPerformanceCounter(&qpc);
  const DWORD pid = ::GetCurrentProcessId();
  const std::wstring padding(40u, L'x');
  constexpr int kExtraLinkCount = 6;
  for (int i = 0; i < kExtraLinkCount; ++i) {
    const std::wstring link =
        L"\\DosDevices\\DokanMmOvf_" + std::to_wstring(pid) + L"_" +
        std::to_wstring(static_cast<uint64_t>(qpc.QuadPart)) + L"_" +
        std::to_wstring(i) + L"_" + padding;
    const FsctlOutcome create_out =
        SendMountMgrCreatePoint(mgr, link, disk_nt, timeout_ms);
    if (create_out.succeeded_strict() || create_out.timed_out) {
      links_guard->links.push_back(link);
    }
    ASSERT_TRUE(create_out.succeeded_strict())
        << "IOCTL_MOUNTMGR_CREATE_POINT(" << fstest::core::WideToUtf8(link)
        << ") failed: " << fstest::core::FormatNtStatus(create_out.status);
    expected_links->push_back(link);
  }

  std::string error;
  std::vector<MountMgrPointRecord> before_records;
  ULONG required_bytes = 0u;
  ASSERT_TRUE(QueryMountMgrPoints(mgr, disk_nt, timeout_ms, &before_records,
                                  &required_bytes, &error))
      << error;
  ASSERT_GT(required_bytes, kMountMgrInitialDeletePointsBytes);
  ASSERT_NO_FATAL_FAILURE(VerifyMountMgrLinksPresent(
      before_records, *expected_links, disk_nt, "before_overflow_probe"));

  // Confirm mountmgr.sys reports STATUS_BUFFER_OVERFLOW on the driver's initial
  // 1,056-byte buffer and deletes none of the matching triples on overflow.
  const std::vector<uint8_t> del_in = PackMountMgrPoint(L"", disk_nt);
  std::vector<uint8_t> small_out(kMountMgrInitialDeletePointsBytes, 0u);
  const FsctlOutcome probe_out = SendNtDeviceIoctlBounded(
      mgr, kIoctlMountMgrDeletePoints, del_in.data(),
      static_cast<ULONG>(del_in.size()), small_out.data(),
      static_cast<ULONG>(small_out.size()), timeout_ms);
  ASSERT_FALSE(probe_out.timed_out);
  ASSERT_EQ(probe_out.status, STATUS_BUFFER_OVERFLOW)
      << fstest::core::FormatNtStatus(probe_out.status);
  ASSERT_GE(probe_out.information, sizeof(ULONG));
  ULONG probe_needed = 0u;
  std::memcpy(&probe_needed, small_out.data(), sizeof(probe_needed));
  EXPECT_GT(probe_needed, kMountMgrInitialDeletePointsBytes);

  std::vector<MountMgrPointRecord> after_probe;
  ASSERT_TRUE(QueryMountMgrPoints(mgr, disk_nt, timeout_ms, &after_probe,
                                  nullptr, &error))
      << error;
  ASSERT_EQ(after_probe.size(), before_records.size());
  ASSERT_NO_FATAL_FAILURE(VerifyMountMgrLinksPresent(
      after_probe, *expected_links, disk_nt, "after_overflow_probe"));
}

void RunMountMgrDeletePointsOverflowCase(HANDLE mgr, HANDLE global_handle,
                                         bool directory_mount,
                                         DWORD timeout_ms) {
  MountSlot slot;
  std::string error;
  if (directory_mount) {
    ASSERT_TRUE(MountSlot::ReserveJunctionDir(&slot, &error)) << error;
  } else {
    ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  }
  SlotAbandonGuard slot_guard(&slot);
  ScopedMountMgrLinksGuard links_guard(mgr, global_handle, &slot, &slot_guard,
                                       timeout_ms);
  ScopedRawDeviceRelease release_guard(timeout_ms);

  EVENT_DRIVER_INFO info{};
  const FsctlOutcome start_out = SendRawMountManagerStart(
      global_handle, slot.mount_point(), &info, timeout_ms);
  std::wstring actual_mp = slot.mount_point();
  if (!directory_mount && start_out.ok() && info.ActualDriveLetter >= L'A' &&
      info.ActualDriveLetter <= L'Z') {
    actual_mp = std::wstring(1u, info.ActualDriveLetter) + L":\\";
  }
  if (start_out.ok() && info.Status == static_cast<ULONG>(DOKAN_MOUNTED)) {
    release_guard.Arm(info, actual_mp);
  }
  ASSERT_TRUE(start_out.succeeded_strict())
      << fstest::core::FormatNtStatus(start_out.status);
  ASSERT_EQ(info.Status, static_cast<ULONG>(DOKAN_MOUNTED));
  ASSERT_TRUE(release_guard.active);
  if (directory_mount) {
    const DWORD pre_attrs = ::GetFileAttributesW(slot.mount_point().c_str());
    ASSERT_NE(pre_attrs, INVALID_FILE_ATTRIBUTES);
    ASSERT_NE(pre_attrs & FILE_ATTRIBUTE_REPARSE_POINT, 0u);
  } else {
    ASSERT_GE(info.ActualDriveLetter, L'A');
    ASSERT_LE(info.ActualDriveLetter, L'Z');
  }

  const std::wstring disk_nt = KernelDeviceToNtPath(release_guard.device_name);
  links_guard.Arm(disk_nt);

  std::vector<MountMgrPointRecord> initial_records;
  ASSERT_TRUE(QueryMountMgrPoints(mgr, disk_nt, timeout_ms, &initial_records,
                                  nullptr, &error))
      << error;
  std::vector<std::wstring> expected_links;
  ASSERT_NO_FATAL_FAILURE(VerifyInitialMountMgrLinks(
      initial_records, directory_mount, info.ActualDriveLetter, &expected_links,
      &links_guard));
  ASSERT_NO_FATAL_FAILURE(AddExtraMountMgrLinksAndProbeOverflow(
      mgr, disk_nt, timeout_ms, &expected_links, &links_guard));

  ASSERT_TRUE(release_guard.ReleaseNow(&error)) << error;
  // Wait by device name rather than slot.mount_point() because adding
  // \DosDevices\ aliases can update Dcb->MountPoint via
  // IOCTL_MOUNTDEV_LINK_CREATED.
  const bool mount_absent =
      WaitUntilRawMountAbsentByDevice(global_handle, disk_nt, timeout_ms);
  EXPECT_TRUE(mount_absent) << "Mount entry still registered for "
                            << fstest::core::WideToUtf8(disk_nt);
  NTSTATUS last_status = STATUS_SUCCESS;
  const bool device_absent =
      WaitUntilDeviceObjectAbsent(disk_nt, global_handle, 5000u, &last_status);
  EXPECT_TRUE(device_absent)
      << "Device still present after unmount; last status="
      << fstest::core::FormatNtStatus(last_status);

  bool all_clean = false;
  ASSERT_NO_FATAL_FAILURE(VerifyMountMgrLinksAbsentAfterUnmount(
      mgr, disk_nt, expected_links, timeout_ms, &all_clean));
  if (all_clean) {
    links_guard.active = false;
  }

  bool junction_clean = true;
  if (directory_mount) {
    const DWORD post_attrs = ::GetFileAttributesW(slot.mount_point().c_str());
    EXPECT_NE(post_attrs, INVALID_FILE_ATTRIBUTES);
    if (post_attrs == INVALID_FILE_ATTRIBUTES ||
        (post_attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
      EXPECT_EQ(post_attrs & FILE_ATTRIBUTE_REPARSE_POINT, 0u);
      junction_clean = false;
    }
  }
  if (all_clean && mount_absent && device_absent && junction_clean) {
    slot_guard.Disarm();
  } else {
    AbandonSlotWithLeak(&slot, &slot_guard);
  }
}

TEST(TeardownAndMountSuite, MountMgrDeletePointsRetriesOnBufferOverflow) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  fstest::core::UniqueHandle mgr(
      ::CreateFileW(L"\\\\.\\MountPointManager", GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
  ASSERT_TRUE(mgr.valid()) << fstest::core::FormatWin32Error(::GetLastError());

  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

  {
    SCOPED_TRACE("drive_letter");
    ASSERT_NO_FATAL_FAILURE(RunMountMgrDeletePointsOverflowCase(
        mgr.get(), global.value->get(), /*directory_mount=*/false, timeout_ms));
  }
  {
    SCOPED_TRACE("directory_mount");
    ASSERT_NO_FATAL_FAILURE(RunMountMgrDeletePointsOverflowCase(
        mgr.get(), global.value->get(), /*directory_mount=*/true, timeout_ms));
  }
}

bool QueryCurrentProcessAuthId(LUID *auth_id_out, std::string *error_out) {
  HANDLE raw_token = nullptr;
  if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &raw_token) ==
      FALSE) {
    *error_out = "OpenProcessToken failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  fstest::core::UniqueHandle token(raw_token);
  TOKEN_STATISTICS stats{};
  DWORD return_len = 0u;
  if (::GetTokenInformation(token.get(), TokenStatistics, &stats,
                            static_cast<DWORD>(sizeof(stats)),
                            &return_len) == FALSE) {
    *error_out = "GetTokenInformation(TokenStatistics) failed: " +
                 fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  *auth_id_out = stats.AuthenticationId;
  return true;
}

// Queries `nt_name` with the exact `(Length + sizeof(WCHAR))` buffer capacity
// and `ReturnedLength = nullptr` used by DeleteVerifiedSymbolicLink in
// sys/init.c. Optionally records the full `ReturnedLength` (including any
// multi-sz tail) so callers can verify a link was not mutated in place.
bool VerifySymlinkMatchesExactQuery(const std::wstring &nt_name,
                                    std::wstring_view expected_target,
                                    ULONG *raw_ret_len_out,
                                    std::string *error_out) {
  using NtOpenSymbolicLinkObjectFn =
      NTSTATUS(NTAPI *)(PHANDLE, ACCESS_MASK, fstest::nt::ObjectAttributes *);
  using NtQuerySymbolicLinkObjectFn =
      NTSTATUS(NTAPI *)(HANDLE, fstest::nt::UnicodeString *, PULONG);
  constexpr ACCESS_MASK kSymbolicLinkQueryAccess = 0x0001u;
  constexpr size_t kRetLenProbeExtraChars = 64u;

  if (nt_name.empty() || nt_name.size() > fstest::nt::kMaxUnicodeStringChars ||
      expected_target.empty() ||
      expected_target.size() >
          fstest::nt::kMaxUnicodeStringChars - kRetLenProbeExtraChars) {
    *error_out = "Symbolic link path or expected target out of range";
    return false;
  }
  const HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
  NtOpenSymbolicLinkObjectFn open_fn = nullptr;
  NtQuerySymbolicLinkObjectFn query_fn = nullptr;
  if (ntdll == nullptr ||
      !ResolveProc(ntdll, "NtOpenSymbolicLinkObject", &open_fn) ||
      !ResolveProc(ntdll, "NtQuerySymbolicLinkObject", &query_fn)) {
    *error_out = "Failed to resolve NtOpen/QuerySymbolicLinkObject";
    return false;
  }

  std::wstring name_copy = nt_name;
  fstest::nt::UnicodeString name_us =
      fstest::nt::MakeUnicodeString(name_copy.data(), name_copy.size());
  fstest::nt::ObjectAttributes oa = fstest::nt::MakeObjectAttributes(
      &name_us, fstest::nt::kObjCaseInsensitive);
  HANDLE raw_handle = nullptr;
  const NTSTATUS open_st = open_fn(&raw_handle, kSymbolicLinkQueryAccess, &oa);
  if (!fstest::nt::NtSuccess(open_st) || raw_handle == nullptr) {
    *error_out = "NtOpenSymbolicLinkObject(" +
                 fstest::core::WideToUtf8(nt_name) +
                 ") failed: " + fstest::core::FormatNtStatus(open_st);
    return false;
  }
  fstest::core::UniqueHandle handle(raw_handle);

  std::vector<wchar_t> exact_buf(expected_target.size() + 1u, L'\0');
  fstest::nt::UnicodeString exact_us{};
  exact_us.length = 0u;
  exact_us.maximum_length =
      static_cast<USHORT>(exact_buf.size() * sizeof(wchar_t));
  exact_us.buffer = exact_buf.data();
  const NTSTATUS query_st = query_fn(handle.get(), &exact_us, nullptr);
  if (!fstest::nt::NtSuccess(query_st)) {
    *error_out =
        "NtQuerySymbolicLinkObject(" + fstest::core::WideToUtf8(nt_name) +
        ") exact query failed: " + fstest::core::FormatNtStatus(query_st);
    return false;
  }
  const size_t expected_bytes = expected_target.size() * sizeof(wchar_t);
  if (exact_us.length != expected_bytes) {
    *error_out = "Unexpected target length for " +
                 fstest::core::WideToUtf8(nt_name) + ": " +
                 std::to_string(exact_us.length);
    return false;
  }
  const std::wstring_view actual(exact_us.buffer, expected_target.size());
  if (!fstest::core::EqualsIgnoreCase(actual, expected_target)) {
    *error_out = "Unexpected target for " + fstest::core::WideToUtf8(nt_name) +
                 ": " + fstest::core::WideToUtf8(actual);
    return false;
  }

  if (raw_ret_len_out != nullptr) {
    std::vector<wchar_t> probe_buf(
        expected_target.size() + kRetLenProbeExtraChars, L'\0');
    fstest::nt::UnicodeString probe_us{};
    probe_us.length = 0u;
    probe_us.maximum_length =
        static_cast<USHORT>(probe_buf.size() * sizeof(wchar_t));
    probe_us.buffer = probe_buf.data();
    ULONG ret_len = 0u;
    const NTSTATUS probe_st = query_fn(handle.get(), &probe_us, &ret_len);
    if (!fstest::nt::NtSuccess(probe_st) &&
        probe_st != STATUS_BUFFER_TOO_SMALL) {
      *error_out =
          "NtQuerySymbolicLinkObject(" + fstest::core::WideToUtf8(nt_name) +
          ") length probe failed: " + fstest::core::FormatNtStatus(probe_st);
      return false;
    }
    *raw_ret_len_out = ret_len;
  }
  return true;
}

struct ScopedPerLogonDosLink {
  std::wstring session_dir;
  std::wstring dos_name;
  std::vector<std::wstring> owned_targets;

  ScopedPerLogonDosLink(std::wstring dir, std::wstring name)
      : session_dir(std::move(dir)), dos_name(std::move(name)) {}
  ScopedPerLogonDosLink(const ScopedPerLogonDosLink &) = delete;
  ScopedPerLogonDosLink &operator=(const ScopedPerLogonDosLink &) = delete;

  void AddOwnedTarget(std::wstring target) {
    if (!ContainsWideIgnoreCase(owned_targets, target)) {
      owned_targets.push_back(std::move(target));
    }
  }

  void RemoveNow() {
    if (owned_targets.empty()) {
      return;
    }
    std::vector<std::wstring> targets;
    targets.swap(owned_targets);
    bool found = false;
    std::wstring actual_target;
    std::string error;
    // Re-check the direct per-logon directory entry (NtQueryDirectoryObject,
    // without shadow fallback) before every DefineDosDeviceW removal so removal
    // can never fall through and delete a same-letter \GLOBAL?? entry.
    for (size_t attempt = 0u; attempt < targets.size(); ++attempt) {
      if (!LookupNtDirEntry(session_dir, dos_name, &found, &actual_target,
                            &error)) {
        ADD_FAILURE() << "Skipping per-logon symlink cleanup; lookup failed: "
                      << error;
        return;
      }
      if (!found) {
        return;
      }
      if (!ContainsWideIgnoreCase(targets, actual_target)) {
        ADD_FAILURE()
            << "Skipping per-logon symlink cleanup; unexpected target "
            << fstest::core::WideToUtf8(actual_target);
        return;
      }
      static_cast<void>(::DefineDosDeviceW(
          DDD_REMOVE_DEFINITION | DDD_RAW_TARGET_PATH |
              DDD_EXACT_MATCH_ON_REMOVE | DDD_NO_BROADCAST_SYSTEM,
          dos_name.c_str(), actual_target.c_str()));
    }
    if (!LookupNtDirEntry(session_dir, dos_name, &found, &actual_target,
                          &error)) {
      ADD_FAILURE() << "Post-remove per-logon symlink lookup failed: " << error;
      return;
    }
    if (found && ContainsWideIgnoreCase(targets, actual_target) &&
        !TryDeleteNtSymbolicLink(session_dir + L"\\" + dos_name)) {
      ADD_FAILURE() << "Failed to remove per-logon symlink "
                    << fstest::core::WideToUtf8(session_dir + L"\\" + dos_name);
    }
  }

  ~ScopedPerLogonDosLink() { RemoveNow(); }
};

// Seeds a direct permanent per-logon symlink before the global mount exists.
// When \GLOBAL??\<X>: already exists with no direct per-logon entry,
// BaseSrvDefineDosDevice follows the shadow lookup and updates \GLOBAL??\<X>:
// in place instead of creating \Sessions\0\DosDevices\<LUID>\<X>:.
void SeedPerLogonPlaceholderLink(const std::wstring &session_dir,
                                 const std::wstring &dos_name,
                                 const wchar_t *placeholder_target,
                                 ScopedPerLogonDosLink *session_link) {
  bool found = false;
  std::wstring target;
  std::string error;
  ASSERT_TRUE(
      LookupNtDirEntry(L"\\GLOBAL??", dos_name, &found, &target, &error))
      << error;
  ASSERT_FALSE(found) << "Unexpected pre-existing \\GLOBAL??\\"
                      << fstest::core::WideToUtf8(dos_name);
  ASSERT_TRUE(LookupNtDirEntry(session_dir, dos_name, &found, &target, &error))
      << error;
  ASSERT_FALSE(found) << "Unexpected pre-existing per-logon "
                      << fstest::core::WideToUtf8(dos_name);

  ASSERT_NE(::DefineDosDeviceW(DDD_RAW_TARGET_PATH | DDD_NO_BROADCAST_SYSTEM,
                               dos_name.c_str(), placeholder_target),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  session_link->AddOwnedTarget(placeholder_target);

  ASSERT_TRUE(
      LookupNtDirEntry(L"\\GLOBAL??", dos_name, &found, &target, &error))
      << error;
  if (found && fstest::core::EqualsIgnoreCase(target, placeholder_target)) {
    static_cast<void>(TryDeleteNtSymbolicLink(L"\\GLOBAL??\\" + dos_name));
  }
  ASSERT_FALSE(found) << "DefineDosDeviceW created \\GLOBAL??\\"
                      << fstest::core::WideToUtf8(dos_name)
                      << " instead of a per-logon entry";

  ASSERT_TRUE(LookupNtDirEntry(session_dir, dos_name, &found, &target, &error))
      << error;
  ASSERT_TRUE(found);
  ASSERT_TRUE(fstest::core::EqualsIgnoreCase(target, placeholder_target));
}

// Replaces the seeded per-logon placeholder with `disk_nt` by pushing `disk_nt`
// onto the direct per-logon entry and removing `placeholder_target`, then
// verifies both that \DosDevices\<X>: matches DeleteVerifiedSymbolicLink's
// exact query and that \GLOBAL??\<X>: was not mutated.
void RetargetPerLogonShadowLink(const std::wstring &session_dir,
                                const std::wstring &dos_name,
                                const wchar_t *placeholder_target,
                                const std::wstring &disk_nt,
                                ULONG global_ret_len_before,
                                ScopedPerLogonDosLink *session_link) {
  ASSERT_NE(::DefineDosDeviceW(DDD_RAW_TARGET_PATH | DDD_NO_BROADCAST_SYSTEM,
                               dos_name.c_str(), disk_nt.c_str()),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  session_link->AddOwnedTarget(disk_nt);

  bool session_found = false;
  std::wstring session_target;
  std::string error;
  ASSERT_TRUE(LookupNtDirEntry(session_dir, dos_name, &session_found,
                               &session_target, &error))
      << error;
  ASSERT_TRUE(session_found);
  ASSERT_TRUE(fstest::core::EqualsIgnoreCase(session_target, disk_nt));

  ASSERT_NE(::DefineDosDeviceW(DDD_REMOVE_DEFINITION | DDD_RAW_TARGET_PATH |
                                   DDD_EXACT_MATCH_ON_REMOVE |
                                   DDD_NO_BROADCAST_SYSTEM,
                               dos_name.c_str(), placeholder_target),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());

  ASSERT_TRUE(LookupNtDirEntry(session_dir, dos_name, &session_found,
                               &session_target, &error))
      << error;
  ASSERT_TRUE(session_found);
  ASSERT_TRUE(fstest::core::EqualsIgnoreCase(session_target, disk_nt));

  bool global_found = false;
  std::wstring global_target;
  ASSERT_TRUE(LookupNtDirEntry(L"\\GLOBAL??", dos_name, &global_found,
                               &global_target, &error))
      << error;
  ASSERT_TRUE(global_found);
  ASSERT_TRUE(fstest::core::EqualsIgnoreCase(global_target, disk_nt));

  ASSERT_TRUE(VerifySymlinkMatchesExactQuery(L"\\DosDevices\\" + dos_name,
                                             disk_nt, nullptr, &error))
      << error;
  ULONG global_ret_len_after = 0u;
  ASSERT_TRUE(VerifySymlinkMatchesExactQuery(
      L"\\GLOBAL??\\" + dos_name, disk_nt, &global_ret_len_after, &error))
      << error;
  ASSERT_EQ(global_ret_len_after, global_ret_len_before);
}

TEST(TeardownAndMountSuite,
     GlobalLegacyUnmountPreservesCallerPerSessionSymlink) {
  LUID auth_id{};
  std::string error;
  ASSERT_TRUE(QueryCurrentProcessAuthId(&auth_id, &error)) << error;
  const LUID system_luid = SYSTEM_LUID;
  if (auth_id.LowPart == system_luid.LowPart &&
      auth_id.HighPart == system_luid.HighPart) {
    GTEST_SKIP() << "SYSTEM_LUID maps \\DosDevices directly to \\GLOBAL??.";
  }

  wchar_t session_dir_buf[64]{};
  const int dir_len = std::swprintf(session_dir_buf, std::size(session_dir_buf),
                                    L"\\Sessions\\0\\DosDevices\\%08x-%08x",
                                    static_cast<unsigned int>(auth_id.HighPart),
                                    static_cast<unsigned int>(auth_id.LowPart));
  ASSERT_GT(dir_len, 0);
  const std::wstring session_dir(session_dir_buf, static_cast<size_t>(dir_len));

  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

  MountSlot slot;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);
  const std::wstring dos_name = std::wstring(1u, slot.drive_letter()) + L":";

  // Declare session_link before release_guard so unwind tears down the global
  // mount first and removes the direct per-logon entry second.
  constexpr wchar_t kPlaceholderTarget[] = L"\\Device\\Null";
  ScopedPerLogonDosLink session_link(session_dir, dos_name);
  ASSERT_NO_FATAL_FAILURE(SeedPerLogonPlaceholderLink(
      session_dir, dos_name, kPlaceholderTarget, &session_link));

  RawEventStartParams params;
  params.mount_point = slot.mount_point();
  params.flags = 0ULL;
  const std::vector<uint8_t> start_buf = PackEventStart(params);
  EVENT_DRIVER_INFO info{};
  ScopedRawDeviceRelease release_guard(timeout_ms);
  const FsctlOutcome start_out =
      SendFsctlBounded(global.value->get(), FSCTL_EVENT_START, start_buf.data(),
                       static_cast<ULONG>(start_buf.size()), &info,
                       static_cast<ULONG>(sizeof(info)), timeout_ms);
  if (start_out.ok() && info.Status == static_cast<ULONG>(DOKAN_MOUNTED)) {
    release_guard.Arm(info, slot.mount_point());
  }
  ASSERT_TRUE(start_out.succeeded_strict())
      << fstest::core::FormatNtStatus(start_out.status);
  ASSERT_EQ(info.Status, static_cast<ULONG>(DOKAN_MOUNTED));
  ASSERT_TRUE(release_guard.active);

  const std::wstring disk_nt = KernelDeviceToNtPath(release_guard.device_name);
  bool global_found = false;
  std::wstring global_target;
  ASSERT_TRUE(LookupNtDirEntry(L"\\GLOBAL??", dos_name, &global_found,
                               &global_target, &error))
      << error;
  ASSERT_TRUE(global_found);
  ASSERT_TRUE(fstest::core::EqualsIgnoreCase(global_target, disk_nt));
  ULONG global_ret_len_before = 0u;
  ASSERT_TRUE(VerifySymlinkMatchesExactQuery(
      L"\\GLOBAL??\\" + dos_name, disk_nt, &global_ret_len_before, &error))
      << error;

  // Point the caller's per-logon symlink at the same disk_nt target so opening
  // \DosDevices\<X>: instead of \GLOBAL??\<X>: would pass target verification
  // and delete the wrong directory entry.
  ASSERT_NO_FATAL_FAILURE(RetargetPerLogonShadowLink(
      session_dir, dos_name, kPlaceholderTarget, disk_nt, global_ret_len_before,
      &session_link));

  ASSERT_TRUE(release_guard.ReleaseNow(&error)) << error;
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));

  bool session_found = false;
  std::wstring session_target;

  bool global_still_present = true;
  if (!LookupNtDirEntry(L"\\GLOBAL??", dos_name, &global_found, &global_target,
                        &error)) {
    ADD_FAILURE() << error;
  } else {
    EXPECT_FALSE(global_found) << "Global symlink remained: "
                               << fstest::core::WideToUtf8(global_target);
    global_still_present = global_found;
    if (global_found &&
        fstest::core::EqualsIgnoreCase(global_target, disk_nt)) {
      static_cast<void>(TryDeleteNtSymbolicLink(L"\\GLOBAL??\\" + dos_name));
      if (!LookupNtDirEntry(L"\\GLOBAL??", dos_name, &global_still_present,
                            nullptr, &error)) {
        global_still_present = true;
      }
    }
  }

  if (!LookupNtDirEntry(session_dir, dos_name, &session_found, &session_target,
                        &error)) {
    ADD_FAILURE() << error;
  } else {
    EXPECT_TRUE(session_found)
        << "Caller per-logon symlink was deleted during global mount teardown";
    if (session_found) {
      EXPECT_TRUE(fstest::core::EqualsIgnoreCase(session_target, disk_nt));
    }
  }

  session_link.RemoveNow();
  bool session_after = false;
  if (!LookupNtDirEntry(session_dir, dos_name, &session_after, nullptr,
                        &error)) {
    ADD_FAILURE() << error;
    session_after = true;
  }
  EXPECT_FALSE(session_after);

  NTSTATUS last_status = STATUS_SUCCESS;
  const bool device_absent = WaitUntilDeviceObjectAbsent(
      disk_nt, global.value->get(), 5000u, &last_status);
  EXPECT_TRUE(device_absent)
      << "Device still present after unmount; last status="
      << fstest::core::FormatNtStatus(last_status);
  if (!global_still_present && !session_after && device_absent) {
    slot_guard.Disarm();
  } else {
    AbandonSlotWithLeak(&slot, &slot_guard);
  }
}

TEST(TeardownAndMountSuite,
     ReplacedByRenameMappedFileDoesNotPinVolumeAfterUnmount) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"ReplacedMapped");
  std::vector<uint8_t> page_a(4096u, 0x41u);
  std::vector<uint8_t> page_b(4096u, 0x42u);
  fs->SeedFile(L"\\a.bin", page_a);
  fs->SeedFile(L"\\b.bin", page_b);
  MountConfig cfg;
  cfg.extra_options = DOKAN_OPTION_POSIX_UNLINK_RENAME;
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  std::wstring device_name;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &device_name, &error))
      << error;
  const std::wstring device_nt = KernelDeviceToNtPath(device_name);

  const std::wstring path_a = mount.Path(L"a.bin");
  const std::wstring path_b = mount.Path(L"b.bin");
  const std::wstring nt_b = fstest::core::VerbatimToNtPath(path_b);
  const ULONG kPosixReplace = fstest::nt::kFileRenameReplaceIfExists |
                              fstest::nt::kFileRenamePosixSemantics;

  fstest::core::UniqueHandle hb(::CreateFileW(
      path_b.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(hb.valid()) << fstest::core::FormatWin32Error(::GetLastError());

  fstest::core::UniqueHandle mapping(
      ::CreateFileMappingW(hb.get(), nullptr, PAGE_READWRITE, 0, 0, nullptr));
  ASSERT_TRUE(mapping.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  const void *view = ::MapViewOfFile(mapping.get(), FILE_MAP_READ, 0, 0, 4096u);
  ASSERT_NE(view, nullptr) << fstest::core::FormatWin32Error(::GetLastError());
  const volatile uint8_t touched = *static_cast<const volatile uint8_t *>(view);
  EXPECT_EQ(touched, 0x42u);

  // Displace b.bin's FCB into Vcb->ReplacedFcbList while mapped.
  fstest::core::UniqueHandle ha(
      ::CreateFileW(path_a.c_str(), DELETE | SYNCHRONIZE, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  const bool ha_valid = ha.valid();
  const DWORD ha_err = ha_valid ? ERROR_SUCCESS : ::GetLastError();
  NTSTATUS rename_status = STATUS_UNSUCCESSFUL;
  if (ha_valid) {
    rename_status =
        fstest::core::SetRenameInfoEx(ha.get(), nt_b, nullptr, kPosixReplace)
            .status;
    ha.reset();
  }

  // Drop the active view/handle so only the displaced standby section remains
  // (always unmap before asserting so teardown cannot leak the mapping).
  EXPECT_NE(::UnmapViewOfFile(view), FALSE);
  mapping.reset();
  hb.reset();
  ASSERT_TRUE(ha_valid) << fstest::core::FormatWin32Error(ha_err);
  ASSERT_EQ(rename_status, STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(rename_status);

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;

  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
  NTSTATUS last_status = STATUS_SUCCESS;
  EXPECT_TRUE(WaitUntilDeviceObjectAbsent(device_nt, global.value->get(), 5000u,
                                          &last_status))
      << "Replaced-by-rename mapped file pinned device after unmount; status="
      << fstest::core::FormatNtStatus(last_status);
}

TEST(TeardownAndMountSuite, RelativeRenameWithDeviceRootDoesNotPinVolume) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"DevRootRename");
  fs->SeedDirectory(L"\\dir");
  fs->SeedDirectory(L"\\dir2");
  fs->SeedFile(L"\\dir\\file.txt", std::vector<uint8_t>{0x61u, 0x62u});
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  std::wstring device_name;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &device_name, &error))
      << error;
  const std::wstring device_nt = KernelDeviceToNtPath(device_name);

  const std::wstring src_path = mount.Path(L"dir\\file.txt");
  fstest::core::UniqueHandle file_h(
      ::CreateFileW(src_path.c_str(), GENERIC_READ | DELETE, FILE_SHARE_READ,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(file_h.valid())
      << fstest::core::FormatWin32Error(::GetLastError());

  // Open the disk device directly (FO_DIRECT_DEVICE_OPEN, Vpb == NULL) and use
  // it as FileRenameInformation.RootDirectory so IopParseDevice performs a
  // relative SL_OPEN_TARGET_DIRECTORY open with a fresh VPB reference.
  auto root_dev =
      OpenNtObject(device_nt, SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                   FILE_DIRECTORY_FILE | FILE_OPEN_FOR_BACKUP_INTENT);
  ASSERT_TRUE(root_dev.ok()) << fstest::core::FormatNtStatus(root_dev.status);

  const auto ren = fstest::core::SetRenameInfo(
      file_h.get(), L"\\dir2\\file2.txt", root_dev.value->get(),
      /*replace_if_exists=*/false);
  root_dev.value->reset();
  file_h.reset();
  ASSERT_TRUE(ren.ok()) << fstest::core::FormatNtStatus(ren.status);

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;

  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);
  NTSTATUS last_status = STATUS_SUCCESS;
  EXPECT_TRUE(WaitUntilDeviceObjectAbsent(device_nt, global.value->get(), 5000u,
                                          &last_status))
      << "Relative rename with direct disk-device RootDirectory pinned device "
         "after unmount; status="
      << fstest::core::FormatNtStatus(last_status);
}

constexpr UCHAR kLogPumpIrpMjCreate = 0x00u;
constexpr UCHAR kLogPumpIrpMjClose = 0x02u;
constexpr UCHAR kLogPumpIrpMjCleanup = 0x12u;
constexpr std::wstring_view kLogLockProbeName = L"\\__log_lock_probe__";

struct RawLogPumpState {
  fstest::core::UniqueHandle disk;
  std::shared_ptr<std::atomic<bool>> stop =
      std::make_shared<std::atomic<bool>>(false);
  DWORD timeout_ms = 15000;
  std::atomic<bool> first_pull_done{false};
  std::atomic<bool> exited{false};
  std::atomic<uint64_t> idle_pulls{0};
  std::atomic<uint64_t> log_messages_seen{0};
  std::atomic<uint64_t> pending_reg_logs{0};
  std::atomic<uint64_t> common_lock_logs{0};
  std::atomic<uint64_t> global_logs_seen{0};
  std::atomic<uint64_t> leaked_end_count{0};
  std::atomic<uint64_t> malformed_logs{0};
  BoundedErrorLog leaked_samples{8u};
  BoundedErrorLog errors{8u};

  void RecordLeakedLine(std::string_view line) {
    leaked_end_count.fetch_add(1u, std::memory_order_acq_rel);
    leaked_samples.Add(line);
  }
};

void InspectRawDriverLogFrame(const uint8_t *frame, size_t frame_len,
                              RawLogPumpState *state) {
  if (frame_len < sizeof(EVENT_CONTEXT)) {
    state->malformed_logs.fetch_add(1u, std::memory_order_relaxed);
    return;
  }
  EVENT_CONTEXT ev{};
  std::memcpy(&ev, frame, sizeof(ev));
  const size_t hdr_size = ev.HeaderSize;
  const ULONG msg_off = ev.Operation.Log.MessageOffset;
  const ULONG msg_len = ev.Operation.Log.MessageLength;
  const bool valid_slice =
      (msg_len == 0u) ? (msg_off == 0u)
                      : (msg_off >= hdr_size && msg_off <= frame_len &&
                         static_cast<size_t>(msg_len) <= frame_len - msg_off);
  if (hdr_size < DOKAN_EVENT_CONTEXT_V3_0_SIZE || hdr_size > frame_len ||
      ev.SerialNumber != 0u || !valid_slice) {
    state->malformed_logs.fetch_add(1u, std::memory_order_relaxed);
    return;
  }
  const std::string_view msg =
      (msg_len > 0u)
          ? std::string_view(reinterpret_cast<const char *>(frame + msg_off),
                             static_cast<size_t>(msg_len))
          : std::string_view{};
  state->log_messages_seen.fetch_add(1u, std::memory_order_relaxed);
  if (msg.find("Pending Registration: STATUS_PENDING") !=
      std::string_view::npos) {
    state->pending_reg_logs.fetch_add(1u, std::memory_order_relaxed);
  }
  if (msg.find("[DokanCommonLockControl]") != std::string_view::npos) {
    state->common_lock_logs.fetch_add(1u, std::memory_order_relaxed);
  }
  if (msg.find("Deleting VCB") != std::string_view::npos ||
      msg.find("[NotificationThread]") != std::string_view::npos) {
    state->global_logs_seen.fetch_add(1u, std::memory_order_relaxed);
  }
  if (msg.find("End - Irp is marked pending") != std::string_view::npos ||
      msg.find("End - Irp not completed") != std::string_view::npos) {
    state->RecordLeakedLine(msg);
  }
}

bool IsLogLockProbeCreate(const uint8_t *frame, size_t frame_len,
                          const EVENT_CONTEXT &ev) {
  constexpr size_t kExpectedBytes = kLogLockProbeName.size() * sizeof(WCHAR);
  const size_t hdr_size = ev.HeaderSize;
  const size_t name_len = ev.Operation.Create.FileNameLength;
  const size_t name_off = ev.Operation.Create.FileNameOffset;
  if (name_len != kExpectedBytes || hdr_size < DOKAN_EVENT_CONTEXT_V3_0_SIZE ||
      hdr_size > frame_len || name_off < hdr_size || name_off > frame_len ||
      name_len > frame_len - name_off) {
    return false;
  }
  std::wstring name(kLogLockProbeName.size(), L'\0');
  std::memcpy(name.data(), frame + name_off, kExpectedBytes);
  for (size_t i = 0; i < kLogLockProbeName.size(); ++i) {
    WCHAR ch = name[i];
    if (ch >= L'A' && ch <= L'Z') {
      ch = static_cast<WCHAR>(ch - L'A' + L'a');
    }
    if (ch != kLogLockProbeName[i]) {
      return false;
    }
  }
  return true;
}

void ReplyToRawLogPumpEvent(const uint8_t *frame, size_t frame_len,
                            const EVENT_CONTEXT &ev, RawLogPumpState *state) {
  if (ev.SerialNumber == 0u || ev.MajorFunction == kLogPumpIrpMjClose ||
      ev.MajorFunction == DOKAN_IRP_ORPHAN_CREATE) {
    return;
  }
  alignas(8) EVENT_INFORMATION reply{};
  reply.Length = static_cast<ULONG>(sizeof(reply));
  reply.SerialNumber = ev.SerialNumber;
  reply.Flags = DOKAN_EVENT_INFO_NO_PULL;
  EVENT_CONTEXT orphan_out{};
  void *out_ptr = nullptr;
  ULONG out_len = 0;
  if (ev.MajorFunction == kLogPumpIrpMjCreate) {
    reply.Flags |= DOKAN_EVENT_INFO_CREATE_REPLY;
    if (IsLogLockProbeCreate(frame, frame_len, ev)) {
      reply.Status = STATUS_SUCCESS;
      reply.Context = 1u;
      reply.Operation.Create.Information =
          static_cast<ULONG>(fstest::nt::kFileOpened);
      out_ptr = &orphan_out;
      out_len = DOKAN_EVENT_CONTEXT_V3_0_SIZE;
    } else {
      reply.Status = STATUS_OBJECT_NAME_NOT_FOUND;
    }
  } else if (ev.MajorFunction == kLogPumpIrpMjCleanup) {
    reply.Status = STATUS_SUCCESS;
  } else {
    reply.Status = STATUS_NOT_IMPLEMENTED;
  }
  const FsctlOutcome ack = SendFsctlBounded(
      state->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, &reply,
      static_cast<ULONG>(sizeof(reply)), out_ptr, out_len, state->timeout_ms);
  if (!ack.succeeded_strict() &&
      !state->stop->load(std::memory_order_acquire) &&
      ack.status != STATUS_NO_SUCH_DEVICE) {
    state->errors.Add("log pump reply failed: " +
                      fstest::core::FormatNtStatus(ack.status));
  }
}

void ProcessRawLogPullBuffer(const uint8_t *raw, size_t total_bytes,
                             RawLogPumpState *state) {
  size_t offset = 0;
  while (offset < total_bytes) {
    if (total_bytes - offset < sizeof(EVENT_CONTEXT)) {
      state->errors.Add("truncated EVENT_CONTEXT frame in log pump");
      return;
    }
    EVENT_CONTEXT ev{};
    std::memcpy(&ev, raw + offset, sizeof(ev));
    if (ev.Length < sizeof(EVENT_CONTEXT) ||
        static_cast<size_t>(ev.Length) > total_bytes - offset) {
      state->errors.Add("invalid EVENT_CONTEXT.Length in log pump: " +
                        std::to_string(ev.Length));
      return;
    }
    if (ev.MajorFunction == DOKAN_IRP_LOG_MESSAGE) {
      InspectRawDriverLogFrame(raw + offset, static_cast<size_t>(ev.Length),
                               state);
    } else {
      ReplyToRawLogPumpEvent(raw + offset, static_cast<size_t>(ev.Length), ev,
                             state);
    }
    offset += static_cast<size_t>(ev.Length);
  }
}

void RunRawLogPump(const std::shared_ptr<RawLogPumpState> &state) {
  static_assert(EVENT_CONTEXT_MAX_SIZE % sizeof(uint64_t) == 0);
  std::vector<uint64_t> out_buf(EVENT_CONTEXT_MAX_SIZE / sizeof(uint64_t), 0u);
  const auto *raw = reinterpret_cast<const uint8_t *>(out_buf.data());
  alignas(8) EVENT_INFORMATION pull_in{};
  pull_in.Length = static_cast<ULONG>(sizeof(pull_in));
  pull_in.PullEventTimeoutMs = 50u;

  while (!state->stop->load(std::memory_order_acquire)) {
    const FsctlOutcome pull = SendFsctlBounded(
        state->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, &pull_in,
        static_cast<ULONG>(sizeof(pull_in)), out_buf.data(),
        static_cast<ULONG>(EVENT_CONTEXT_MAX_SIZE), state->timeout_ms);
    if (!pull.succeeded_strict()) {
      if (!state->stop->load(std::memory_order_acquire) &&
          pull.status != STATUS_NO_SUCH_DEVICE) {
        state->errors.Add("log pump pull failed: timed_out=" +
                          std::to_string(pull.timed_out) + " status=" +
                          fstest::core::FormatNtStatus(pull.status));
      }
      break;
    }
    state->first_pull_done.store(true, std::memory_order_release);
    if (pull.information == 0u) {
      state->idle_pulls.fetch_add(1u, std::memory_order_release);
      continue;
    }
    if (pull.information > EVENT_CONTEXT_MAX_SIZE) {
      state->errors.Add("log pump pull exceeded buffer size");
      break;
    }
    ProcessRawLogPullBuffer(raw, static_cast<size_t>(pull.information),
                            state.get());
  }
  state->exited.store(true, std::memory_order_release);
  state->first_pull_done.store(true, std::memory_order_release);
}

// Triggers a logged PASSIVE_LEVEL IRP on the logging sibling mount so
// PushDokanLogEntry invokes PopDokanLogEntry and drains both mount-1 and
// global (Vcb == NULL) cached entries, then waits for two idle pulls.
::testing::AssertionResult FlushSiblingLogCache(
    const std::wstring &probe_nt, const std::shared_ptr<RawLogPumpState> &state,
    DWORD timeout_ms) {
  if (state->exited.load(std::memory_order_acquire)) {
    return ::testing::AssertionFailure() << "log pump already exited";
  }
  const auto probe = OpenNtObject(probe_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                  kShareAll, FILE_SYNCHRONOUS_IO_NONALERT);
  if (probe.ok() || probe.status != STATUS_OBJECT_NAME_NOT_FOUND) {
    return ::testing::AssertionFailure()
           << "log flush probe returned "
           << fstest::core::FormatNtStatus(probe.status)
           << " (expected STATUS_OBJECT_NAME_NOT_FOUND)";
  }
  const uint64_t target_idle =
      state->idle_pulls.load(std::memory_order_acquire) + 2u;
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  while (state->idle_pulls.load(std::memory_order_acquire) < target_idle) {
    if (state->exited.load(std::memory_order_acquire)) {
      return ::testing::AssertionFailure()
             << "log pump exited while draining cached logs";
    }
    if (::GetTickCount64() >= deadline) {
      return ::testing::AssertionFailure()
             << "timed out waiting for idle log pump pulls";
    }
    WaitBoundedMs(10u);
  }
  return ::testing::AssertionSuccess();
}

// Exercises a DoNotComplete = TRUE exit (DokanCommonLockControl ->
// FsRtlProcessFileLock) directly on the logging mount so reverting
// DOKAN_LOG_END_MJ's DoNotComplete branch to DOKAN_LOG_FINE_IRP is caught
// rather than dropped by PushDokanLogEntry's !Vcb->DispatchDriverLogs check.
void ExerciseLoggingMountDoNotComplete(const std::wstring &lock_probe_nt) {
  auto lock_probe = OpenNtObject(
      lock_probe_nt, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE, kShareAll,
      FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  ASSERT_TRUE(lock_probe.ok())
      << fstest::core::FormatNtStatus(lock_probe.status);
  OVERLAPPED lock_ov{};
  ASSERT_NE(::LockFileEx(lock_probe.value->get(),
                         LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0,
                         64u, 0, &lock_ov),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  OVERLAPPED unlock_ov{};
  ASSERT_NE(::UnlockFileEx(lock_probe.value->get(), 0, 64u, 0, &unlock_ov),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
}

struct SiblingIoRaceTotals {
  uint64_t io_ops = 0;
  uint64_t user_lock_ops = 0;
  uint64_t user_unlock_ops = 0;
  uint64_t kernel_lock_ops = 0;
  uint64_t kernel_unlock_ops = 0;
  uint64_t query_ops = 0;
};

struct SiblingIoRaceState {
  explicit SiblingIoRaceState(int parties) : barrier(parties) {}
  SyncBarrier barrier;
  std::shared_ptr<std::atomic<bool>> stop =
      std::make_shared<std::atomic<bool>>(false);
  std::atomic<bool> unmount_started{false};
  std::atomic<uint64_t> io_ops{0};
  std::atomic<uint64_t> lock_ops{0};
  std::atomic<uint64_t> unlock_ops{0};
  std::atomic<uint64_t> query_ops{0};
  BoundedErrorLog errors{8u};
};

void RunSiblingAsyncIoWorker(const std::shared_ptr<SiblingIoRaceState> &state,
                             const std::wstring &path, DWORD timeout_ms) {
  fstest::core::UniqueHandle h(::CreateFileW(
      path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING, nullptr));
  const DWORD open_err = h.valid() ? ERROR_SUCCESS : ::GetLastError();
  AsyncRequestGuard guard{h.get(), std::make_unique<AsyncRequest>(kBlockSize)};
  const DWORD req_err = guard.req->valid() ? ERROR_SUCCESS : ::GetLastError();
  const bool ready = h.valid() && guard.req->valid();
  if (!ready) {
    state->errors.Add(
        "sibling async I/O setup failed: " +
        fstest::core::FormatWin32Error(h.valid() ? req_err : open_err));
  }
  if (!state->barrier.ArriveAndWait() || !ready) {
    return;
  }
  std::memset(guard.req->bytes(), 0x5Au, kBlockSize);
  uint64_t iter = 0;
  while (!state->stop->load(std::memory_order_acquire)) {
    const uint64_t offset = (iter & 3u) * kBlockSize;
    guard.req->Reset(offset);
    ::SetLastError(ERROR_SUCCESS);
    const bool is_write = (iter & 1u) != 0u;
    const BOOL ok = is_write ? ::WriteFile(h.get(), guard.req->bytes(),
                                           kBlockSize, nullptr, &guard.req->ov)
                             : ::ReadFile(h.get(), guard.req->bytes(),
                                          kBlockSize, nullptr, &guard.req->ov);
    const UnmountRaceOp op =
        is_write ? UnmountRaceOp::kWriteLockOrQuery : UnmountRaceOp::kRead;
    if (!FinishOverlappedForUnmountRace(h.get(), ok, guard.req.get(),
                                        timeout_ms, op, state->unmount_started,
                                        is_write ? "WriteFile" : "ReadFile",
                                        &state->errors)) {
      break;
    }
    state->io_ops.fetch_add(1u, std::memory_order_relaxed);
    ++iter;
  }
  guard.CancelAndDrain();
  h.reset();
}

void RunSiblingLockWorker(const std::shared_ptr<SiblingIoRaceState> &state,
                          const std::wstring &path, DWORD timeout_ms) {
  fstest::core::UniqueHandle h(
      ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
                    nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
  const DWORD open_err = h.valid() ? ERROR_SUCCESS : ::GetLastError();
  AsyncRequestGuard guard{h.get(), std::make_unique<AsyncRequest>(64u)};
  const DWORD req_err = guard.req->valid() ? ERROR_SUCCESS : ::GetLastError();
  const bool ready = h.valid() && guard.req->valid();
  if (!ready) {
    state->errors.Add(
        "sibling lock setup failed: " +
        fstest::core::FormatWin32Error(h.valid() ? req_err : open_err));
  }
  if (!state->barrier.ArriveAndWait() || !ready) {
    return;
  }
  constexpr DWORD kLockLen = 64u;
  while (!state->stop->load(std::memory_order_acquire)) {
    guard.req->Reset(0u);
    ::SetLastError(ERROR_SUCCESS);
    const BOOL ok = ::LockFileEx(
        h.get(), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0,
        kLockLen, 0, &guard.req->ov);
    if (!FinishOverlappedForUnmountRace(
            h.get(), ok, guard.req.get(), timeout_ms,
            UnmountRaceOp::kWriteLockOrQuery, state->unmount_started,
            "LockFileEx", &state->errors)) {
      break;
    }
    state->lock_ops.fetch_add(1u, std::memory_order_relaxed);
    if (!UnlockFileRangeForUnmountRace(
            h.get(), 0u, kLockLen, state->unmount_started, &state->errors)) {
      break;
    }
    state->unlock_ops.fetch_add(1u, std::memory_order_relaxed);
  }
  guard.CancelAndDrain();
  h.reset();
}

void RunSiblingQueryWorker(const std::shared_ptr<SiblingIoRaceState> &state,
                           const std::wstring &dir_path) {
  fstest::core::UniqueHandle dir_h(::CreateFileW(
      dir_path.c_str(),
      FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll,
      nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  if (!dir_h.valid()) {
    state->errors.Add("sibling dir open failed: " +
                      fstest::core::FormatWin32Error(::GetLastError()));
  }
  if (!state->barrier.ArriveAndWait() || !dir_h.valid()) {
    return;
  }
  std::vector<uint64_t> dir_buf(512u, 0u);
  wchar_t vol_name[64] = {};
  while (!state->stop->load(std::memory_order_acquire)) {
    if (::GetFileInformationByHandleEx(
            dir_h.get(), FileIdBothDirectoryRestartInfo, dir_buf.data(),
            static_cast<DWORD>(dir_buf.size() * sizeof(uint64_t))) == FALSE) {
      const DWORD err = ::GetLastError();
      if (!IsExpectedUnmountIoError(err, UnmountRaceOp::kWriteLockOrQuery,
                                    state->unmount_started)) {
        state->errors.Add("GetFileInformationByHandleEx failed: " +
                          fstest::core::FormatWin32Error(err));
      }
      break;
    }
    if (::GetVolumeInformationByHandleW(
            dir_h.get(), vol_name, static_cast<DWORD>(std::size(vol_name)),
            nullptr, nullptr, nullptr, nullptr, 0) == FALSE) {
      const DWORD err = ::GetLastError();
      if (!IsExpectedUnmountIoError(err, UnmountRaceOp::kWriteLockOrQuery,
                                    state->unmount_started)) {
        state->errors.Add("GetVolumeInformationByHandleW failed: " +
                          fstest::core::FormatWin32Error(err));
      }
      break;
    }
    state->query_ops.fetch_add(1u, std::memory_order_relaxed);
  }
  dir_h.reset();
}

void RunSiblingMountUnmountRound(int round, HANDLE global_handle,
                                 DWORD timeout_ms,
                                 SiblingIoRaceTotals *totals) {
  const bool is_network = (round % 2) == 1;
  // Alternate user-mode and kernel-mode byte-range locks to exercise both
  // STATUS_PENDING and DoNotComplete (FsRtlProcessFileLock) dispatch exits.
  const bool user_mode_locks = (round / 2) % 2 == 0;
  SCOPED_TRACE("round=" + std::to_string(round) +
               " network=" + std::to_string(is_network) +
               " user_locks=" + std::to_string(user_mode_locks));

  auto fs = ControllableFs::Create(L"SiblingLogVictim");
  fs->SeedFile(L"\\io.bin", std::vector<uint8_t>(kBlockSize * 4u, 0x33u));
  fs->SeedFile(L"\\lock.bin", std::vector<uint8_t>(kBlockSize, 0x44u));
  fs->SeedDirectory(L"\\dir");
  fs->SeedFile(L"\\dir\\a.txt", {'a'});

  ScopedClearHooks clear_hooks(fs);
  MountConfig cfg;
  if (user_mode_locks) {
    // ControllableFs defaults lock/unlock to STATUS_NOT_IMPLEMENTED; install
    // single-owner hooks for the isolated lock.bin before mounting.
    auto allow_lock = [](const OpContext &ctx, NTSTATUS *st) {
      if (ctx.normalized_path != L"\\LOCK.BIN") {
        return false;
      }
      *st = STATUS_SUCCESS;
      return true;
    };
    fs->SetHook(FsOp::kLockFile, allow_lock);
    fs->SetHook(FsOp::kUnlockFile, allow_lock);
    cfg.extra_options |= DOKAN_OPTION_FILELOCK_USER_MODE;
  }
  if (is_network) {
    cfg.extra_options |= DOKAN_OPTION_NETWORK;
    cfg.unc_name = MakeUniqueTestUncName(L"siblog", round);
  }

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  std::wstring device_name;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &device_name, &error))
      << error;
  const std::wstring device_nt = KernelDeviceToNtPath(device_name);
  const std::wstring mount_point = mount.mount_point();

  // Keep one pending ReadDirectoryChangesW armed to exercise the
  // DoNotComplete + STATUS_PENDING exit path in DokanNotifyChangeDirectory.
  fstest::core::UniqueHandle watch_h(::CreateFileW(
      mount.Path(L"dir").c_str(), FILE_LIST_DIRECTORY | SYNCHRONIZE, kShareAll,
      nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
      nullptr));
  ASSERT_TRUE(watch_h.valid())
      << fstest::core::FormatWin32Error(::GetLastError());
  AsyncRequestGuard watch_guard{watch_h.get(),
                                std::make_unique<AsyncRequest>(kBlockSize)};
  ASSERT_TRUE(watch_guard.req->valid());
  DWORD watch_bytes = 0;
  ASSERT_NE(::ReadDirectoryChangesW(watch_h.get(), watch_guard.req->buf.ptr,
                                    watch_guard.req->size(), FALSE,
                                    FILE_NOTIFY_CHANGE_FILE_NAME, &watch_bytes,
                                    &watch_guard.req->ov, nullptr),
            FALSE)
      << fstest::core::FormatWin32Error(::GetLastError());
  watch_guard.req->pending = true;

  auto state = std::make_shared<SiblingIoRaceState>(4);
  std::vector<ScopedWorker> workers;
  workers.reserve(3u);
  BarrierAbortGuard barrier_guard{
      std::shared_ptr<SyncBarrier>(state, &state->barrier)};
  StopFlagGuard stop_guard(state->stop);

  const std::wstring io_path = mount.Path(L"io.bin");
  const std::wstring lock_path = mount.Path(L"lock.bin");
  const std::wstring dir_path = mount.Path(L"dir");
  workers.emplace_back(timeout_ms);
  ASSERT_TRUE(workers.back().Start([state, io_path, timeout_ms] {
    RunSiblingAsyncIoWorker(state, io_path, timeout_ms);
  }));
  workers.emplace_back(timeout_ms);
  ASSERT_TRUE(workers.back().Start([state, lock_path, timeout_ms] {
    RunSiblingLockWorker(state, lock_path, timeout_ms);
  }));
  workers.emplace_back(timeout_ms);
  ASSERT_TRUE(workers.back().Start(
      [state, dir_path] { RunSiblingQueryWorker(state, dir_path); }));

  ASSERT_TRUE(state->barrier.ArriveAndWait());
  const DWORD warm_ms = (std::min<DWORD>)(timeout_ms, 2000u);
  const ULONGLONG warm_deadline = ::GetTickCount64() + warm_ms;
  while (::GetTickCount64() < warm_deadline &&
         (state->io_ops.load(std::memory_order_relaxed) == 0u ||
          state->unlock_ops.load(std::memory_order_relaxed) == 0u ||
          state->query_ops.load(std::memory_order_relaxed) == 0u)) {
    WaitBoundedMs(2u);
  }

  state->unmount_started.store(true, std::memory_order_release);
  const FsctlOutcome rel =
      ReleaseMountByNameRaw(global_handle, mount_point, timeout_ms);
  EXPECT_TRUE(rel.succeeded_strict())
      << "FSCTL_EVENT_RELEASE failed: timed_out=" << rel.timed_out
      << " status=" << fstest::core::FormatNtStatus(rel.status);
  state->stop->store(true, std::memory_order_release);
  watch_guard.CancelAndDrain();
  watch_h.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;

  for (size_t i = 0; i < workers.size(); ++i) {
    EXPECT_TRUE(workers[i].Join(timeout_ms))
        << "sibling worker " << i << " did not exit after unmount";
  }
  const std::vector<std::string> errs = state->errors.Take();
  for (const std::string &e : errs) {
    ADD_FAILURE() << e;
  }
  totals->io_ops += state->io_ops.load(std::memory_order_relaxed);
  if (user_mode_locks) {
    totals->user_lock_ops += state->lock_ops.load(std::memory_order_relaxed);
    totals->user_unlock_ops +=
        state->unlock_ops.load(std::memory_order_relaxed);
  } else {
    totals->kernel_lock_ops += state->lock_ops.load(std::memory_order_relaxed);
    totals->kernel_unlock_ops +=
        state->unlock_ops.load(std::memory_order_relaxed);
  }
  totals->query_ops += state->query_ops.load(std::memory_order_relaxed);

  ASSERT_TRUE(WaitUntilMountAbsent(mount_point, timeout_ms));
  NTSTATUS last_status = STATUS_SUCCESS;
  EXPECT_TRUE(WaitUntilDeviceObjectAbsent(device_nt, global_handle, 5000u,
                                          &last_status))
      << "Sibling mount device still present after unmount; status="
      << fstest::core::FormatNtStatus(last_status);
}

// Verifies DOKAN_LOG_END_MJ does not invoke PushDokanLogEntry (which reads
// RequestContext->Vcb whenever any mounted volume enables driver log dispatch)
// or push global Vcb == NULL entries for STATUS_PENDING / DoNotComplete exits.
TEST(TeardownAndMountSuite,
     PendingIrpUnmountWhileSiblingMountDispatchesDriverLogs) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot log_slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&log_slot, &error)) << error;
  SlotAbandonGuard log_slot_guard(&log_slot);

  RawDriverSession log_session;
  ASSERT_TRUE(log_session.Start(log_slot.mount_point(),
                                DOKAN_EVENT_DISPATCH_DRIVER_LOGS,
                                /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  ASSERT_TRUE(log_session.OpenDiskDevice(&error)) << error;
  const std::wstring log_device_nt =
      KernelDeviceToNtPath(log_session.info().device_name);

  auto pump_disk =
      OpenNtObject(log_device_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
  ASSERT_TRUE(pump_disk.ok()) << fstest::core::FormatNtStatus(pump_disk.status);

  auto pump_state = std::make_shared<RawLogPumpState>();
  pump_state->disk = std::move(*pump_disk.value);
  pump_state->timeout_ms = timeout_ms;

  ScopedWorker pump_worker(timeout_ms);
  RawSessionStopGuard session_guard(&log_session, pump_state->stop, timeout_ms);
  ASSERT_TRUE(pump_worker.Start([pump_state] { RunRawLogPump(pump_state); }));

  const ULONGLONG ready_deadline = ::GetTickCount64() + timeout_ms;
  while (!pump_state->first_pull_done.load(std::memory_order_acquire) &&
         ::GetTickCount64() < ready_deadline) {
    WaitBoundedMs(5u);
  }
  ASSERT_TRUE(pump_state->first_pull_done.load(std::memory_order_acquire));
  ASSERT_FALSE(pump_state->exited.load(std::memory_order_acquire));

  const std::wstring log_base_nt =
      L"\\??\\" + std::wstring(1, log_slot.drive_letter()) + L":";
  const std::wstring log_probe_nt = log_base_nt + L"\\__log_flush_probe__";
  ASSERT_TRUE(FlushSiblingLogCache(log_probe_nt, pump_state, timeout_ms));
  ASSERT_NO_FATAL_FAILURE(ExerciseLoggingMountDoNotComplete(
      log_base_nt + std::wstring(kLogLockProbeName)));
  ASSERT_TRUE(FlushSiblingLogCache(log_probe_nt, pump_state, timeout_ms));
  const uint64_t global_before =
      pump_state->global_logs_seen.load(std::memory_order_acquire);

  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES | SYNCHRONIZE);
  ASSERT_TRUE(global.ok()) << fstest::core::FormatWin32Error(global.error);

  SiblingIoRaceTotals totals;
  constexpr int kRounds = 4;
  for (int round = 0; round < kRounds; ++round) {
    ASSERT_NO_FATAL_FAILURE(RunSiblingMountUnmountRound(
        round, global.value->get(), timeout_ms, &totals));
    ASSERT_TRUE(FlushSiblingLogCache(log_probe_nt, pump_state, timeout_ms))
        << "Failed to flush sibling log cache on round " << round;
  }

  EXPECT_GT(totals.io_ops, 0u);
  EXPECT_GT(totals.user_lock_ops, 0u);
  EXPECT_GT(totals.user_unlock_ops, 0u);
  EXPECT_GT(totals.kernel_lock_ops, 0u);
  EXPECT_GT(totals.kernel_unlock_ops, 0u);
  EXPECT_GT(totals.query_ops, 0u);
  EXPECT_GT(pump_state->log_messages_seen.load(std::memory_order_acquire), 0u);
  EXPECT_GT(pump_state->pending_reg_logs.load(std::memory_order_acquire), 0u)
      << "Expected cached 'Pending Registration: STATUS_PENDING' from mount 1";
  EXPECT_GT(pump_state->common_lock_logs.load(std::memory_order_acquire), 0u)
      << "Expected cached '[DokanCommonLockControl]' from mount 1 "
         "DoNotComplete control";
  EXPECT_GT(pump_state->global_logs_seen.load(std::memory_order_acquire),
            global_before)
      << "Expected mount 1 to drain global Vcb == NULL logs from mount 2";
  EXPECT_EQ(pump_state->malformed_logs.load(std::memory_order_acquire), 0u);

  const uint64_t leaked =
      pump_state->leaked_end_count.load(std::memory_order_acquire);
  if (leaked != 0u) {
    std::string samples;
    for (const std::string &line : pump_state->leaked_samples.Snapshot()) {
      samples += "\n  " + line;
    }
    ADD_FAILURE() << "Observed " << leaked
                  << " cached post-pending/DoNotComplete END_MJ log line(s):"
                  << samples;
  }

  session_guard.ReleaseNow();
  const bool pump_joined = pump_worker.Join(timeout_ms);
  EXPECT_TRUE(pump_joined) << "log pump worker did not exit";
  if (pump_joined) {
    pump_state->disk.reset();
  }
  for (const std::string &e : pump_state->errors.Take()) {
    ADD_FAILURE() << e;
  }

  ASSERT_TRUE(WaitUntilMountAbsent(log_slot.mount_point(), timeout_ms));
  NTSTATUS last_status = STATUS_SUCCESS;
  EXPECT_TRUE(WaitUntilDeviceObjectAbsent(log_device_nt, global.value->get(),
                                          5000u, &last_status))
      << "Logging sibling device still present after release; status="
      << fstest::core::FormatNtStatus(last_status);
  log_slot_guard.Disarm();
}

}  // namespace
}  // namespace dokan_driver_test
