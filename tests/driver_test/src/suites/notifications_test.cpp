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
#include "harness/mount_allocator.h"
#include "harness/raw_ioctl.h"
#include "harness/scoped_mount.h"
#include "harness/subprocess_helpers.h"
#include "harness/test_config.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/status.h"
#include "fstest/core/temp_dir.h"
#include "sys/public.h"

#include <dbt.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dokan_driver_test {
namespace {

using fstest::core::FormatNtStatus;
using fstest::core::FormatWin32Error;
using fstest::core::kShareAll;
using fstest::core::ScopedTempDir;
using fstest::core::UniqueHandle;
using fstest::core::WideToUtf8;

constexpr DWORD kNotifyBufSize = 4096;
// Shorter cap for currently xfailed notification waits so expected timeouts do
// not add 45 s per run while still leaving headroom under Driver Verifier.
constexpr DWORD kXfailNotifyWaitMs = 5000;
constexpr DWORD kNotifyChangeEa = 0x00000080UL;
constexpr DWORD kNotifyChangeStreamName = 0x00000200UL;
constexpr DWORD kNotifyChangeStreamWrite = 0x00000800UL;
constexpr DWORD kFileActionAddedStream = 0x00000006UL;
constexpr DWORD kFileActionRemovedStream = 0x00000007UL;
constexpr DWORD kFileActionModifiedStream = 0x00000008UL;

constexpr UINT kMsgShellNotify = WM_APP + 1;
constexpr int kCsidlDesktop = 0x0000;
constexpr int kShcnrfInterruptLevel = 0x0001;
constexpr int kShcnrfShellLevel = 0x0002;
constexpr int kShcnrfNewDelivery = 0x8000;
constexpr LONG kShcneDriveRemoved = 0x00000080L;
constexpr LONG kShcneDriveAdd = 0x00000100L;
constexpr DWORD kCoinitApartmentThreaded = 0x2UL;
constexpr wchar_t kBroadcastHelperMode[] = L"broadcast-listener";

#include <pshpack1.h>
struct ShellChangeNotifyEntry {
  const void *pidl;
  BOOL fRecursive;
};
#include <poppack.h>

class ScopedModule {
 public:
  ScopedModule() = default;
  ~ScopedModule() { reset(); }

  ScopedModule(const ScopedModule &) = delete;
  ScopedModule &operator=(const ScopedModule &) = delete;

  bool LoadSystem32(const wchar_t *name) noexcept {
    reset(::LoadLibraryExW(name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32));
    return valid();
  }

  void reset(HMODULE next = nullptr) noexcept {
    if (handle_ != nullptr) {
      ::FreeLibrary(handle_);
    }
    handle_ = next;
  }

  HMODULE get() const noexcept { return handle_; }
  bool valid() const noexcept { return handle_ != nullptr; }

 private:
  HMODULE handle_ = nullptr;
};

template <typename Fn>
class ScopeExit {
 public:
  explicit ScopeExit(Fn fn) noexcept : fn_(std::move(fn)) {}
  ~ScopeExit() {
    if (active_) {
      fn_();
    }
  }

  ScopeExit(const ScopeExit &) = delete;
  ScopeExit &operator=(const ScopeExit &) = delete;

  void dismiss() noexcept { active_ = false; }

 private:
  Fn fn_;
  bool active_ = true;
};

template <typename Fn>
ScopeExit<Fn> MakeScopeExit(Fn fn) noexcept {
  return ScopeExit<Fn>(std::move(fn));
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

// Dynamically bound user32/ole32/shell32 entry points keep dokan_driver_test's
// static import table within the Server 2016 base-OS allowlist.
struct BroadcastUiApi {
  using FnRegisterClassExW = ATOM(WINAPI *)(const WNDCLASSEXW *);
  using FnUnregisterClassW = BOOL(WINAPI *)(LPCWSTR, HINSTANCE);
  using FnCreateWindowExW = HWND(WINAPI *)(DWORD, LPCWSTR, LPCWSTR, DWORD, int,
                                           int, int, int, HWND, HMENU,
                                           HINSTANCE, LPVOID);
  using FnDestroyWindow = BOOL(WINAPI *)(HWND);
  using FnFindWindowW = HWND(WINAPI *)(LPCWSTR, LPCWSTR);
  using FnDefWindowProcW = LRESULT(WINAPI *)(HWND, UINT, WPARAM, LPARAM);
  using FnPeekMessageW = BOOL(WINAPI *)(LPMSG, HWND, UINT, UINT, UINT);
  using FnTranslateMessage = BOOL(WINAPI *)(const MSG *);
  using FnDispatchMessageW = LRESULT(WINAPI *)(const MSG *);
  using FnMsgWaitForMultipleObjects = DWORD(WINAPI *)(DWORD, const HANDLE *,
                                                      BOOL, DWORD, DWORD);
  using FnGetWindowLongPtrW = LONG_PTR(WINAPI *)(HWND, int);
  using FnSetWindowLongPtrW = LONG_PTR(WINAPI *)(HWND, int, LONG_PTR);

  using FnCoInitializeEx = HRESULT(WINAPI *)(LPVOID, DWORD);
  using FnCoUninitialize = void(WINAPI *)();

  using FnSHGetSpecialFolderLocation = HRESULT(WINAPI *)(HWND, int, void **);
  using FnILFree = void(WINAPI *)(void *);
  using FnSHChangeNotifyRegister = ULONG(WINAPI *)(
      HWND, int, LONG, UINT, int, const ShellChangeNotifyEntry *);
  using FnSHChangeNotifyDeregister = BOOL(WINAPI *)(ULONG);
  using FnSHChangeNotificationLock = HANDLE(WINAPI *)(HANDLE, DWORD, void ***,
                                                      LONG *);
  using FnSHChangeNotificationUnlock = BOOL(WINAPI *)(HANDLE);
  using FnSHGetPathFromIDListW = BOOL(WINAPI *)(const void *, LPWSTR);

  ScopedModule user32;
  ScopedModule ole32;
  ScopedModule shell32;

  FnRegisterClassExW RegisterClassExW = nullptr;
  FnUnregisterClassW UnregisterClassW = nullptr;
  FnCreateWindowExW CreateWindowExW = nullptr;
  FnDestroyWindow DestroyWindow = nullptr;
  FnFindWindowW FindWindowW = nullptr;
  FnDefWindowProcW DefWindowProcW = nullptr;
  FnPeekMessageW PeekMessageW = nullptr;
  FnTranslateMessage TranslateMessage = nullptr;
  FnDispatchMessageW DispatchMessageW = nullptr;
  FnMsgWaitForMultipleObjects MsgWaitForMultipleObjects = nullptr;
  FnGetWindowLongPtrW GetWindowLongPtrW = nullptr;
  FnSetWindowLongPtrW SetWindowLongPtrW = nullptr;

  FnCoInitializeEx CoInitializeEx = nullptr;
  FnCoUninitialize CoUninitialize = nullptr;

  FnSHGetSpecialFolderLocation SHGetSpecialFolderLocation = nullptr;
  FnILFree ILFree = nullptr;
  FnSHChangeNotifyRegister SHChangeNotifyRegister = nullptr;
  FnSHChangeNotifyDeregister SHChangeNotifyDeregister = nullptr;
  FnSHChangeNotificationLock SHChangeNotificationLock = nullptr;
  FnSHChangeNotificationUnlock SHChangeNotificationUnlock = nullptr;
  FnSHGetPathFromIDListW SHGetPathFromIDListW = nullptr;

  bool Load() {
    if (!user32.LoadSystem32(L"user32.dll")) {
      return false;
    }
#ifdef _WIN64
    constexpr const char *kGetLongName = "GetWindowLongPtrW";
    constexpr const char *kSetLongName = "SetWindowLongPtrW";
#else
    constexpr const char *kGetLongName = "GetWindowLongW";
    constexpr const char *kSetLongName = "SetWindowLongW";
#endif
    if (!ResolveProc(user32.get(), "RegisterClassExW", &RegisterClassExW) ||
        !ResolveProc(user32.get(), "UnregisterClassW", &UnregisterClassW) ||
        !ResolveProc(user32.get(), "CreateWindowExW", &CreateWindowExW) ||
        !ResolveProc(user32.get(), "DestroyWindow", &DestroyWindow) ||
        !ResolveProc(user32.get(), "FindWindowW", &FindWindowW) ||
        !ResolveProc(user32.get(), "DefWindowProcW", &DefWindowProcW) ||
        !ResolveProc(user32.get(), "PeekMessageW", &PeekMessageW) ||
        !ResolveProc(user32.get(), "TranslateMessage", &TranslateMessage) ||
        !ResolveProc(user32.get(), "DispatchMessageW", &DispatchMessageW) ||
        !ResolveProc(user32.get(), "MsgWaitForMultipleObjects",
                     &MsgWaitForMultipleObjects) ||
        !ResolveProc(user32.get(), kGetLongName, &GetWindowLongPtrW) ||
        !ResolveProc(user32.get(), kSetLongName, &SetWindowLongPtrW)) {
      return false;
    }

    if (ole32.LoadSystem32(L"ole32.dll")) {
      ResolveProc(ole32.get(), "CoInitializeEx", &CoInitializeEx);
      ResolveProc(ole32.get(), "CoUninitialize", &CoUninitialize);
    }

    if (shell32.LoadSystem32(L"shell32.dll")) {
      ResolveProc(shell32.get(), "SHGetSpecialFolderLocation",
                  &SHGetSpecialFolderLocation);
      ResolveProc(shell32.get(), "ILFree", &ILFree);
      ResolveProc(shell32.get(), "SHChangeNotifyRegister",
                  &SHChangeNotifyRegister);
      ResolveProc(shell32.get(), "SHChangeNotifyDeregister",
                  &SHChangeNotifyDeregister);
      ResolveProc(shell32.get(), "SHChangeNotification_Lock",
                  &SHChangeNotificationLock);
      ResolveProc(shell32.get(), "SHChangeNotification_Unlock",
                  &SHChangeNotificationUnlock);
      ResolveProc(shell32.get(), "SHGetPathFromIDListW", &SHGetPathFromIDListW);
    }
    return true;
  }

  bool has_shell() const noexcept {
    return SHGetSpecialFolderLocation != nullptr && ILFree != nullptr &&
           SHChangeNotifyRegister != nullptr &&
           SHChangeNotifyDeregister != nullptr &&
           SHChangeNotificationLock != nullptr &&
           SHChangeNotificationUnlock != nullptr &&
           SHGetPathFromIDListW != nullptr;
  }
};

struct BroadcastListenerState {
  const BroadcastUiApi *ui = nullptr;
  HANDLE log_file = INVALID_HANDLE_VALUE;
  ULONGLONG start_tick = 0;

  void WriteLine(const std::string &line) const {
    if (log_file == INVALID_HANDLE_VALUE) {
      return;
    }
    const unsigned long long elapsed = ::GetTickCount64() - start_tick;
    const std::string out =
        "[" + std::to_string(elapsed) + "ms] " + line + "\n";
    DWORD written = 0;
    ::WriteFile(log_file, out.data(), static_cast<DWORD>(out.size()), &written,
                nullptr);
  }
};

void HandleDeviceChangeBroadcast(const BroadcastListenerState &state,
                                 WPARAM wparam, LPARAM lparam) {
  if ((wparam != DBT_DEVICEARRIVAL && wparam != DBT_DEVICEREMOVECOMPLETE) ||
      lparam == 0) {
    return;
  }
  const auto *hdr = reinterpret_cast<const DEV_BROADCAST_HDR *>(lparam);
  if (hdr->dbch_devicetype != DBT_DEVTYP_VOLUME ||
      hdr->dbch_size < sizeof(DEV_BROADCAST_VOLUME)) {
    return;
  }
  const auto *vol = reinterpret_cast<const DEV_BROADCAST_VOLUME *>(lparam);
  char buf[96];
  std::snprintf(buf, sizeof(buf), "DEV %s %08lx %04x",
                (wparam == DBT_DEVICEARRIVAL) ? "arrival" : "remove",
                static_cast<unsigned long>(vol->dbcv_unitmask),
                static_cast<unsigned int>(vol->dbcv_flags));
  state.WriteLine(buf);
}

void HandleShellChangeNotify(const BroadcastListenerState &state, WPARAM wparam,
                             LPARAM lparam) {
  void **pidls = nullptr;
  LONG event = 0;
  HANDLE lock = state.ui->SHChangeNotificationLock(
      reinterpret_cast<HANDLE>(wparam), static_cast<DWORD>(lparam), &pidls,
      &event);
  if (lock == nullptr) {
    return;
  }
  auto unlock =
      MakeScopeExit([&] { state.ui->SHChangeNotificationUnlock(lock); });
  std::wstring path;
  if (pidls != nullptr && pidls[0] != nullptr) {
    wchar_t path_buf[MAX_PATH] = {};
    if (state.ui->SHGetPathFromIDListW(pidls[0], path_buf) != FALSE) {
      path = path_buf;
    }
  }
  const std::string utf8_path = path.empty() ? "<nopath>" : WideToUtf8(path);
  if ((event & kShcneDriveAdd) != 0) {
    state.WriteLine("SH add " + utf8_path);
  }
  if ((event & kShcneDriveRemoved) != 0) {
    state.WriteLine("SH remove " + utf8_path);
  }
}

BroadcastListenerState *LookupBroadcastState(
    HWND hwnd, BroadcastUiApi::FnDefWindowProcW *def_proc_out) {
  static BroadcastUiApi::FnGetWindowLongPtrW g_get_long = nullptr;
  static BroadcastUiApi::FnDefWindowProcW g_def_proc = nullptr;
  if (g_get_long == nullptr || g_def_proc == nullptr) {
    HMODULE u32 = ::GetModuleHandleW(L"user32.dll");
    if (u32 != nullptr) {
#ifdef _WIN64
      ResolveProc(u32, "GetWindowLongPtrW", &g_get_long);
#else
      ResolveProc(u32, "GetWindowLongW", &g_get_long);
#endif
      ResolveProc(u32, "DefWindowProcW", &g_def_proc);
    }
  }
  *def_proc_out = g_def_proc;
  if (g_get_long == nullptr) {
    return nullptr;
  }
  return reinterpret_cast<BroadcastListenerState *>(
      g_get_long(hwnd, GWLP_USERDATA));
}

LRESULT CALLBACK BroadcastWndProc(HWND hwnd, UINT msg, WPARAM wparam,
                                  LPARAM lparam) {
  if (msg == WM_NCCREATE) {
    const auto *cs = reinterpret_cast<const CREATESTRUCTW *>(lparam);
    auto *state = static_cast<BroadcastListenerState *>(cs->lpCreateParams);
    if (state == nullptr || state->ui == nullptr) {
      return TRUE;
    }
    state->ui->SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                                 reinterpret_cast<LONG_PTR>(state));
    return state->ui->DefWindowProcW(hwnd, msg, wparam, lparam);
  }

  // Messages such as WM_GETMINMAXINFO can arrive for WS_OVERLAPPEDWINDOW before
  // WM_NCCREATE installs GWLP_USERDATA, so state may still be null here.
  BroadcastUiApi::FnDefWindowProcW def_proc = nullptr;
  BroadcastListenerState *state = LookupBroadcastState(hwnd, &def_proc);
  if (state == nullptr || state->ui == nullptr) {
    return (def_proc != nullptr) ? def_proc(hwnd, msg, wparam, lparam) : 0;
  }
  if (msg == WM_DEVICECHANGE) {
    HandleDeviceChangeBroadcast(*state, wparam, lparam);
    return TRUE;
  }
  if (msg == kMsgShellNotify && state->ui->has_shell()) {
    HandleShellChangeNotify(*state, wparam, lparam);
    return 0;
  }
  return state->ui->DefWindowProcW(hwnd, msg, wparam, lparam);
}

int RunBroadcastListenerHelper(const std::vector<std::wstring> &args) {
  std::wstring ready_name;
  std::wstring stop_name;
  std::wstring log_path;
  if (!GetHelperArgValue(args, L"ready-event", &ready_name) ||
      !GetHelperArgValue(args, L"stop-event", &stop_name) ||
      !GetHelperArgValue(args, L"log-file", &log_path)) {
    return 10;
  }
  const DWORD timeout_ms = ParseHelperTimeoutMs(args, 30000);

  UniqueHandle ready_ev(::OpenEventW(
      EVENT_MODIFY_STATE, /*bInheritHandle=*/FALSE, ready_name.c_str()));
  UniqueHandle stop_ev(
      ::OpenEventW(SYNCHRONIZE, /*bInheritHandle=*/FALSE, stop_name.c_str()));
  if (!ready_ev.valid() || !stop_ev.valid()) {
    return 11;
  }

  UniqueHandle log_file(::CreateFileW(
      log_path.c_str(), GENERIC_WRITE, kShareAll, nullptr, CREATE_ALWAYS,
      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr));
  if (!log_file.valid()) {
    return 12;
  }

  BroadcastUiApi ui;
  if (!ui.Load()) {
    return 13;
  }

  auto com_guard = MakeScopeExit([&] { ui.CoUninitialize(); });
  if (ui.CoInitializeEx == nullptr || ui.CoUninitialize == nullptr ||
      FAILED(ui.CoInitializeEx(nullptr, kCoinitApartmentThreaded))) {
    com_guard.dismiss();
  }

  const HINSTANCE hinst = ::GetModuleHandleW(nullptr);
  const std::wstring class_name =
      L"DokanDriverTestBroadcast_" + std::to_wstring(::GetCurrentProcessId()) +
      L"_" + std::to_wstring(::GetCurrentThreadId());

  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = &BroadcastWndProc;
  wc.hInstance = hinst;
  wc.lpszClassName = class_name.c_str();
  if (ui.RegisterClassExW(&wc) == 0) {
    return 14;
  }
  auto class_guard =
      MakeScopeExit([&] { ui.UnregisterClassW(class_name.c_str(), hinst); });

  BroadcastListenerState state{&ui, log_file.get(), ::GetTickCount64()};
  // BroadcastSystemMessage(BSM_APPLICATIONS) delivers only to top-level
  // windows, not HWND_MESSAGE windows.
  HWND hwnd = ui.CreateWindowExW(
      /*dwExStyle=*/0, class_name.c_str(), L"DokanBroadcastListener",
      WS_OVERLAPPEDWINDOW, 0, 0, 0, 0, nullptr, nullptr, hinst, &state);
  if (hwnd == nullptr) {
    return 15;
  }
  auto hwnd_guard = MakeScopeExit([&] { ui.DestroyWindow(hwnd); });

  ULONG sh_reg_id = 0;
  if (ui.has_shell()) {
    void *desktop_pidl = nullptr;
    if (SUCCEEDED(ui.SHGetSpecialFolderLocation(nullptr, kCsidlDesktop,
                                                &desktop_pidl)) &&
        desktop_pidl != nullptr) {
      auto pidl_guard = MakeScopeExit([&] { ui.ILFree(desktop_pidl); });
      ShellChangeNotifyEntry entry{desktop_pidl, TRUE};
      sh_reg_id = ui.SHChangeNotifyRegister(
          hwnd, kShcnrfInterruptLevel | kShcnrfShellLevel | kShcnrfNewDelivery,
          kShcneDriveAdd | kShcneDriveRemoved, kMsgShellNotify, 1, &entry);
    }
  }
  auto sh_guard = MakeScopeExit([&] {
    if (sh_reg_id != 0) {
      ui.SHChangeNotifyDeregister(sh_reg_id);
    }
  });

  DWORD session_id = 0;
  ::ProcessIdToSessionId(::GetCurrentProcessId(), &session_id);
  const bool has_shell_tray =
      (ui.FindWindowW(L"Shell_TrayWnd", nullptr) != nullptr);
  char init_line[96];
  std::snprintf(init_line, sizeof(init_line),
                "INIT session=%lu shreg=%d shell_tray=%d",
                static_cast<unsigned long>(session_id),
                (sh_reg_id != 0) ? 1 : 0, has_shell_tray ? 1 : 0);
  state.WriteLine(init_line);

  MSG msg{};
  ui.PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE);
  ::SetEvent(ready_ev.get());

  const HANDLE stop_handle = stop_ev.get();
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  for (;;) {
    while (ui.PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE) != FALSE) {
      ui.TranslateMessage(&msg);
      ui.DispatchMessageW(&msg);
    }
    const ULONGLONG now = ::GetTickCount64();
    if (now >= deadline) {
      break;
    }
    const DWORD wait_ms = static_cast<DWORD>(deadline - now);
    const DWORD rc = ui.MsgWaitForMultipleObjects(
        1, &stop_handle, /*bWaitAll=*/FALSE, wait_ms, QS_ALLINPUT);
    if (rc == WAIT_OBJECT_0 || rc == WAIT_TIMEOUT || rc == WAIT_FAILED) {
      break;
    }
  }
  return 0;
}

const ScopedHelperRegistration kRegisterBroadcastListener(
    kBroadcastHelperMode, &RunBroadcastListenerHelper);

class BroadcastListenerSession {
 public:
  ~BroadcastListenerSession() { Stop(); }

  bool Start(DWORD timeout_ms, std::string *error_out) {
    wchar_t temp_root[MAX_PATH] = {};
    const DWORD len = ::GetTempPathW(MAX_PATH, temp_root);
    if (len == 0 || len >= MAX_PATH) {
      *error_out = "GetTempPathW failed: " + FormatWin32Error(::GetLastError());
      return false;
    }
    auto dir = ScopedTempDir::Create(temp_root, L"dokan_bcast");
    if (!dir.ok()) {
      *error_out =
          "ScopedTempDir::Create failed: " + FormatWin32Error(dir.error);
      return false;
    }
    temp_dir_ = std::move(*dir.value);
    log_path_ = temp_dir_.ChildPath(L"events.log");

    const std::wstring ready_name = MakeUniqueKernelObjectName(L"bcast_ready");
    const std::wstring stop_name = MakeUniqueKernelObjectName(L"bcast_stop");
    ready_ev_.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                   /*bInitialState=*/FALSE,
                                   ready_name.c_str()));
    stop_ev_.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                  /*bInitialState=*/FALSE, stop_name.c_str()));
    if (!ready_ev_.valid() || !stop_ev_.valid()) {
      *error_out = "CreateEventW failed: " + FormatWin32Error(::GetLastError());
      return false;
    }

    const DWORD helper_timeout_ms = std::max<DWORD>(timeout_ms * 4, 30000);
    const std::vector<std::wstring> args = {
        L"--ready-event=" + ready_name,
        L"--stop-event=" + stop_name,
        L"--log-file=" + log_path_,
        L"--timeout-ms=" + std::to_wstring(helper_timeout_ms),
    };
    if (!child_.Launch(kBroadcastHelperMode, args, error_out)) {
      return false;
    }

    const HANDLE waits[2] = {ready_ev_.get(), child_.process_handle()};
    const DWORD rc =
        ::WaitForMultipleObjects(2, waits, /*bWaitAll=*/FALSE, timeout_ms);
    if (rc != WAIT_OBJECT_0) {
      DWORD exit_code = 0;
      child_.Wait(1000, &exit_code);
      *error_out = "broadcast-listener did not become ready (wait_rc=" +
                   std::to_string(rc) + ", exit=" + std::to_string(exit_code) +
                   ")";
      return false;
    }

    const std::string log = ReadLog();
    const size_t init_pos = log.find("INIT ");
    unsigned long sid = 0;
    int shreg = 0;
    int shell_tray = 0;
    if (init_pos == std::string::npos ||
        ::sscanf_s(log.c_str() + init_pos,
                   "INIT session=%lu shreg=%d shell_tray=%d", &sid, &shreg,
                   &shell_tray) != 3) {
      *error_out = "broadcast-listener log missing valid INIT line: " + log;
      return false;
    }
    session_id_ = static_cast<DWORD>(sid);
    shell_registered_ = (shreg != 0);
    has_shell_tray_ = (shell_tray != 0);
    return true;
  }

  void Stop() noexcept {
    if (stop_ev_.valid()) {
      ::SetEvent(stop_ev_.get());
    }
    DWORD exit_code = 0;
    if (child_.process_handle() != nullptr && !child_.Wait(5000, &exit_code)) {
      child_.Terminate(1, 2000);
    }
    child_.Close();
    ready_ev_.reset();
    stop_ev_.reset();
    if (temp_dir_.IsActive()) {
      std::string ignored;
      temp_dir_.Cleanup(&ignored);
    }
  }

  std::string ReadLog() const {
    UniqueHandle h(::CreateFileW(log_path_.c_str(), GENERIC_READ, kShareAll,
                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                                 nullptr));
    if (!h.valid()) {
      return {};
    }
    std::string data;
    char chunk[1024];
    DWORD read = 0;
    while (::ReadFile(h.get(), chunk, sizeof(chunk), &read, nullptr) != FALSE &&
           read > 0) {
      data.append(chunk, read);
    }
    return data;
  }

  std::vector<std::string> ReadLines() const {
    std::vector<std::string> lines;
    std::istringstream iss(ReadLog());
    std::string line;
    while (std::getline(iss, line)) {
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      if (!line.empty()) {
        lines.push_back(std::move(line));
      }
    }
    return lines;
  }

  bool WaitForCondition(
      const std::function<bool(const std::vector<std::string> &)> &pred,
      DWORD timeout_ms) const {
    UniqueHandle wait_ev(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                        /*bInitialState=*/FALSE, nullptr));
    const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
    for (;;) {
      if (pred(ReadLines())) {
        return true;
      }
      const ULONGLONG now = ::GetTickCount64();
      if (now >= deadline) {
        return false;
      }
      const DWORD step =
          static_cast<DWORD>(std::min<ULONGLONG>(25, deadline - now));
      if (wait_ev.valid()) {
        ::WaitForSingleObject(wait_ev.get(), step);
      } else {
        ::Sleep(step);
      }
    }
  }

  bool WaitForQuiet(DWORD quiet_ms, DWORD max_wait_ms,
                    size_t *line_count_out) const {
    UniqueHandle wait_ev(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                        /*bInitialState=*/FALSE, nullptr));
    size_t last_count = ReadLines().size();
    const ULONGLONG start = ::GetTickCount64();
    ULONGLONG last_change = start;
    for (;;) {
      const ULONGLONG now = ::GetTickCount64();
      const size_t current = ReadLines().size();
      if (current != last_count) {
        last_count = current;
        last_change = now;
      } else if (now - last_change >= quiet_ms) {
        if (line_count_out != nullptr) {
          *line_count_out = last_count;
        }
        return true;
      }
      if (now - start >= max_wait_ms) {
        if (line_count_out != nullptr) {
          *line_count_out = last_count;
        }
        return false;
      }
      const DWORD step = static_cast<DWORD>(
          std::min<ULONGLONG>(25, max_wait_ms - (now - start)));
      if (wait_ev.valid()) {
        ::WaitForSingleObject(wait_ev.get(), step);
      } else {
        ::Sleep(step);
      }
    }
  }

  DWORD session_id() const noexcept { return session_id_; }
  bool shell_registered() const noexcept { return shell_registered_; }
  bool has_shell_tray() const noexcept { return has_shell_tray_; }

 private:
  ScopedTempDir temp_dir_;
  std::wstring log_path_;
  UniqueHandle ready_ev_;
  UniqueHandle stop_ev_;
  ChildHelperProcess child_;
  DWORD session_id_ = 0;
  bool shell_registered_ = false;
  bool has_shell_tray_ = false;
};

std::string_view StripTimestampPrefix(std::string_view line) noexcept {
  if (!line.empty() && line.front() == '[') {
    const size_t close = line.find("] ");
    if (close != std::string_view::npos) {
      return line.substr(close + 2);
    }
  }
  return line;
}

bool HasDevBroadcast(const std::vector<std::string> &lines,
                     std::string_view kind, DWORD expected_mask,
                     bool expect_net) {
  for (const auto &raw_line : lines) {
    const std::string line(StripTimestampPrefix(raw_line));
    char parsed_kind[16] = {};
    unsigned long mask = 0;
    unsigned int flags = 0;
    if (::sscanf_s(line.c_str(), "DEV %15s %lx %x", parsed_kind,
                   static_cast<unsigned>(sizeof(parsed_kind)), &mask,
                   &flags) == 3) {
      if (kind == parsed_kind && (mask & expected_mask) != 0) {
        const bool is_net = (flags & DBTF_NET) != 0;
        if (is_net == expect_net) {
          return true;
        }
      }
    }
  }
  return false;
}

bool HasShellDriveEvent(const std::vector<std::string> &lines,
                        std::string_view kind, wchar_t upper_letter) {
  const std::string expected_prefix =
      "SH " + std::string(kind) + " " + static_cast<char>(upper_letter) + ":";
  for (const auto &raw_line : lines) {
    const std::string_view line = StripTimestampPrefix(raw_line);
    if (line.size() >= expected_prefix.size() &&
        _strnicmp(line.data(), expected_prefix.c_str(),
                  expected_prefix.size()) == 0) {
      return true;
    }
  }
  return false;
}

bool HasAnyDriveBroadcastSince(const std::vector<std::string> &lines,
                               size_t start_index) {
  for (size_t i = start_index; i < lines.size(); ++i) {
    const std::string_view line = StripTimestampPrefix(lines[i]);
    if (line.starts_with("DEV ") || line.starts_with("SH ")) {
      return true;
    }
  }
  return false;
}

struct NotifyRecord {
  DWORD action = 0;
  std::wstring name;
};

void ParseNotifyRecords(const uint8_t *buf, DWORD bytes,
                        std::vector<NotifyRecord> *out) {
  constexpr DWORD kHeaderBytes =
      static_cast<DWORD>(offsetof(FILE_NOTIFY_INFORMATION, FileName));
  DWORD offset = 0;
  while (offset + kHeaderBytes <= bytes) {
    const auto *info =
        reinterpret_cast<const FILE_NOTIFY_INFORMATION *>(buf + offset);
    const DWORD remaining_name = bytes - (offset + kHeaderBytes);
    EXPECT_EQ(info->FileNameLength % sizeof(wchar_t), size_t{0})
        << "offset=" << offset;
    EXPECT_LE(info->FileNameLength, remaining_name) << "offset=" << offset;
    if (info->FileNameLength > remaining_name ||
        (info->FileNameLength % sizeof(wchar_t)) != 0) {
      return;
    }
    NotifyRecord rec;
    rec.action = info->Action;
    rec.name.assign(info->FileName, info->FileNameLength / sizeof(wchar_t));
    out->push_back(std::move(rec));
    if (info->NextEntryOffset == 0) {
      return;
    }
    const DWORD min_entry = kHeaderBytes + info->FileNameLength;
    if ((info->NextEntryOffset % 4u) != 0u ||
        info->NextEntryOffset < min_entry ||
        info->NextEntryOffset > bytes - offset) {
      ADD_FAILURE() << "FILE_NOTIFY_INFORMATION.NextEntryOffset "
                    << info->NextEntryOffset << " invalid at offset " << offset
                    << " (min=" << min_entry
                    << ", remaining=" << (bytes - offset) << ")";
      return;
    }
    offset += info->NextEntryOffset;
  }
  if (bytes > 0) {
    ADD_FAILURE() << "Truncated FILE_NOTIFY_INFORMATION header at offset "
                  << offset << " of " << bytes << " bytes";
  }
}

std::string FormatNotifyRecords(const std::vector<NotifyRecord> &records) {
  std::ostringstream oss;
  oss << "[";
  for (size_t i = 0; i < records.size(); ++i) {
    if (i > 0) {
      oss << ", ";
    }
    oss << "{action=" << records[i].action << ", name=\""
        << WideToUtf8(records[i].name) << "\"}";
  }
  oss << "]";
  return oss.str();
}

UniqueHandle OpenWatchDir(const std::wstring &path) {
  return UniqueHandle(::CreateFileW(
      path.c_str(), FILE_LIST_DIRECTORY, kShareAll, nullptr, OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr));
}

bool ArmWatcher(AsyncRequest *req, HANDLE watch_h, bool subtree, DWORD filter) {
  req->Reset();
  std::memset(req->buf.ptr, 0, req->size());
  if (::ReadDirectoryChangesW(watch_h, req->buf.ptr, req->size(),
                              static_cast<BOOL>(subtree), filter, nullptr,
                              &req->ov, nullptr) == FALSE) {
    return false;
  }
  req->pending = true;
  return true;
}

void AssertNotifySequence(HANDLE watch_h, bool subtree, DWORD filter,
                          DWORD timeout_ms,
                          const std::function<void()> &trigger,
                          const std::vector<NotifyRecord> &expected) {
  AsyncRequestGuard guard{watch_h,
                          std::make_unique<AsyncRequest>(kNotifyBufSize)};
  ASSERT_TRUE(guard.req->valid());
  ASSERT_TRUE(ArmWatcher(guard.req.get(), watch_h, subtree, filter))
      << FormatWin32Error(::GetLastError());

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
        << FormatWin32Error(::GetLastError());
    ParseNotifyRecords(guard.req->bytes(), bytes, &observed);
    if (observed.size() < expected.size()) {
      ASSERT_TRUE(ArmWatcher(guard.req.get(), watch_h, subtree, filter))
          << FormatWin32Error(::GetLastError());
    }
  }
  guard.CancelAndDrain();

  ASSERT_EQ(observed.size(), expected.size())
      << "expected=" << FormatNotifyRecords(expected)
      << " observed=" << FormatNotifyRecords(observed);
  for (size_t i = 0; i < expected.size(); ++i) {
    EXPECT_EQ(observed[i].action, expected[i].action)
        << "index=" << i << " observed=" << FormatNotifyRecords(observed);
    EXPECT_EQ(observed[i].name, expected[i].name)
        << "index=" << i << " observed=" << FormatNotifyRecords(observed);
  }
}

void AssertNoNotify(HANDLE watch_h, bool subtree, DWORD filter,
                    DWORD negative_wait_ms,
                    const std::function<void()> &trigger) {
  AsyncRequestGuard guard{watch_h,
                          std::make_unique<AsyncRequest>(kNotifyBufSize)};
  ASSERT_TRUE(guard.req->valid());
  ASSERT_TRUE(ArmWatcher(guard.req.get(), watch_h, subtree, filter))
      << FormatWin32Error(::GetLastError());

  trigger();

  const DWORD rc =
      ::WaitForSingleObject(guard.req->event.get(), negative_wait_ms);
  if (rc == WAIT_OBJECT_0) {
    guard.req->pending = false;
    DWORD bytes = 0;
    std::vector<NotifyRecord> observed;
    if (::GetOverlappedResult(watch_h, &guard.req->ov, &bytes,
                              /*bWait=*/FALSE) != FALSE) {
      ParseNotifyRecords(guard.req->bytes(), bytes, &observed);
    }
    ADD_FAILURE() << "Unexpected notification received: "
                  << FormatNotifyRecords(observed);
  } else {
    EXPECT_EQ(rc, static_cast<DWORD>(WAIT_TIMEOUT));
  }
  guard.CancelAndDrain();
}

void RunDriveBroadcastCheck(const char *label, MountKind kind,
                            ULONG extra_options, const std::wstring &unc_name,
                            bool expect_net) {
  SCOPED_TRACE(label);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  BroadcastListenerSession listener;
  std::string error;
  ASSERT_TRUE(listener.Start(timeout_ms, &error)) << error;

  MountSlot slot;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);
  const wchar_t upper_letter =
      static_cast<wchar_t>(std::towupper(slot.drive_letter()));
  const DWORD unit_mask = 1UL << static_cast<ULONG>(upper_letter - L'A');

  auto fs = ControllableFs::Create(L"BcastVol");
  ScopedMount mount;
  MountConfig cfg;
  cfg.kind = kind;
  cfg.explicit_mount_point = slot.mount_point();
  cfg.extra_options = extra_options;
  cfg.unc_name = unc_name;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const bool got_arrival = listener.WaitForCondition(
      [&](const std::vector<std::string> &lines) {
        return HasDevBroadcast(lines, "arrival", unit_mask, expect_net);
      },
      timeout_ms);
  EXPECT_TRUE(got_arrival) << "Missing WM_DEVICECHANGE DBT_DEVICEARRIVAL "
                              "(expect_net="
                           << expect_net << "). Log:\n"
                           << listener.ReadLog();

  // Cross-process SHChangeNotify delivery requires an interactive desktop shell
  // (explorer.exe / Shell_TrayWnd). In Session 0 and on headless Server Core,
  // SHChangeNotifyRegister can succeed without dispatching events.
  const bool check_shell =
      listener.session_id() != 0 && listener.has_shell_tray();
  if (!check_shell) {
    ::testing::Test::RecordProperty(
        "shell_notify_skipped",
        (listener.session_id() == 0) ? "session_0" : "no_shell_tray");
  }
  if (check_shell) {
    EXPECT_TRUE(listener.shell_registered())
        << "SHChangeNotifyRegister failed in session " << listener.session_id();
    if (listener.shell_registered()) {
      const bool got_sh_add = listener.WaitForCondition(
          [&](const std::vector<std::string> &lines) {
            return HasShellDriveEvent(lines, "add", upper_letter);
          },
          timeout_ms);
      EXPECT_TRUE(got_sh_add) << "Missing SHCNE_DRIVEADD. Log:\n"
                              << listener.ReadLog();
    }
  }

  const bool unmounted = mount.Unmount(timeout_ms, &error);
  ASSERT_TRUE(unmounted) << error;
  slot_guard.Disarm();

  const bool got_remove = listener.WaitForCondition(
      [&](const std::vector<std::string> &lines) {
        return HasDevBroadcast(lines, "remove", unit_mask, expect_net);
      },
      timeout_ms);
  EXPECT_TRUE(got_remove) << "Missing WM_DEVICECHANGE DBT_DEVICEREMOVECOMPLETE "
                             "(expect_net="
                          << expect_net << "). Log:\n"
                          << listener.ReadLog();

  if (check_shell && listener.shell_registered()) {
    const bool got_sh_remove = listener.WaitForCondition(
        [&](const std::vector<std::string> &lines) {
          return HasShellDriveEvent(lines, "remove", upper_letter);
        },
        timeout_ms);
    EXPECT_TRUE(got_sh_remove) << "Missing SHCNE_DRIVEREMOVED. Log:\n"
                               << listener.ReadLog();
  }
  listener.Stop();
}

std::wstring MakeUniqueUncName(const wchar_t *tag) {
  return std::wstring(L"\\dokan_dt_") + tag + L"_" +
         std::to_wstring(::GetCurrentProcessId()) + L"\\share";
}

// Verifies DokanNotifyUpdate delivers FILE_ACTION_MODIFIED under
// FILE_NOTIFY_CHANGE_ATTRIBUTES for files and directories without firing on
// unrelated filters.
TEST(NotificationSuite, NotifyUpdateDeliversAttributeChange) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;
  auto fs = ControllableFs::Create(L"NotifyUpdVol");
  fs->SeedDirectory(L"\\watch");

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  // Use separate handles because ReadDirectoryChangesW latches the completion
  // filter on the first call per directory handle.
  UniqueHandle attr_watch = OpenWatchDir(mount.Path(L"watch"));
  UniqueHandle unrelated_watch = OpenWatchDir(mount.Path(L"watch"));
  ASSERT_TRUE(attr_watch.valid() && unrelated_watch.valid())
      << FormatWin32Error(::GetLastError());

  const auto &api = GetDokanApi();
  const DOKAN_HANDLE inst = mount.dokan_handle();
  const std::wstring file_p = mount.Path(L"watch\\item.txt");
  const std::wstring dir_p = mount.Path(L"watch\\sub");

  ASSERT_NO_FATAL_FAILURE(AssertNotifySequence(
      attr_watch.get(), /*subtree=*/false, FILE_NOTIFY_CHANGE_ATTRIBUTES,
      timeout_ms,
      [&] { EXPECT_NE(api.NotifyUpdate(inst, file_p.c_str()), FALSE); },
      {{FILE_ACTION_MODIFIED, L"item.txt"}}));

  ASSERT_NO_FATAL_FAILURE(AssertNotifySequence(
      attr_watch.get(), /*subtree=*/false, FILE_NOTIFY_CHANGE_ATTRIBUTES,
      timeout_ms,
      [&] { EXPECT_NE(api.NotifyUpdate(inst, dir_p.c_str()), FALSE); },
      {{FILE_ACTION_MODIFIED, L"sub"}}));

  const DWORD unrelated =
      FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
      FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE |
      FILE_NOTIFY_CHANGE_SECURITY;
  ASSERT_NO_FATAL_FAILURE(AssertNoNotify(
      unrelated_watch.get(), /*subtree=*/false, unrelated, neg_ms,
      [&] { EXPECT_NE(api.NotifyUpdate(inst, file_p.c_str()), FALSE); }));

  unrelated_watch.reset();
  attr_watch.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// DokanNotifyXAttrUpdate is documented in dokan/dokan.h as signaling extended
// attribute changes, so a listener filtering on FILE_NOTIFY_CHANGE_EA (0x80)
// should receive FILE_ACTION_MODIFIED.
TEST(NotificationSuite, NotifyXAttrUpdateDeliversEaChange) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"NotifyEaVol");
  fs->SeedDirectory(L"\\watch");

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  UniqueHandle ea_watch = OpenWatchDir(mount.Path(L"watch"));
  UniqueHandle attr_watch = OpenWatchDir(mount.Path(L"watch"));
  ASSERT_TRUE(ea_watch.valid() && attr_watch.valid())
      << FormatWin32Error(::GetLastError());

  AsyncRequestGuard ea_guard{ea_watch.get(),
                             std::make_unique<AsyncRequest>(kNotifyBufSize)};
  AsyncRequestGuard attr_guard{attr_watch.get(),
                               std::make_unique<AsyncRequest>(kNotifyBufSize)};
  ASSERT_TRUE(ea_guard.req->valid() && attr_guard.req->valid());
  ASSERT_TRUE(ArmWatcher(ea_guard.req.get(), ea_watch.get(), /*subtree=*/false,
                         kNotifyChangeEa))
      << FormatWin32Error(::GetLastError());
  ASSERT_TRUE(ArmWatcher(attr_guard.req.get(), attr_watch.get(),
                         /*subtree=*/false, FILE_NOTIFY_CHANGE_ATTRIBUTES))
      << FormatWin32Error(::GetLastError());

  const std::wstring file_p = mount.Path(L"watch\\ea_item.txt");
  EXPECT_NE(
      GetDokanApi().NotifyXAttrUpdate(mount.dokan_handle(), file_p.c_str()),
      FALSE);

  const DWORD xfail_wait_ms = std::min<DWORD>(timeout_ms, kXfailNotifyWaitMs);
  const DWORD ea_rc =
      ::WaitForSingleObject(ea_guard.req->event.get(), xfail_wait_ms);
  const DWORD attr_wait_ms = (ea_rc == WAIT_OBJECT_0)
                                 ? GetTestConfig().negative_wait_ms
                                 : std::min<DWORD>(timeout_ms, 500);
  const DWORD attr_rc =
      ::WaitForSingleObject(attr_guard.req->event.get(), attr_wait_ms);
  if (attr_rc == WAIT_OBJECT_0) {
    attr_guard.req->pending = false;
  }
  if (ea_rc == WAIT_OBJECT_0) {
    ea_guard.req->pending = false;
    DWORD bytes = 0;
    std::vector<NotifyRecord> observed;
    ASSERT_NE(::GetOverlappedResult(ea_watch.get(), &ea_guard.req->ov, &bytes,
                                    /*bWait=*/FALSE),
              FALSE);
    ParseNotifyRecords(ea_guard.req->bytes(), bytes, &observed);
    ASSERT_EQ(observed.size(), 1u) << FormatNotifyRecords(observed);
    EXPECT_EQ(observed[0].action, static_cast<DWORD>(FILE_ACTION_MODIFIED));
    EXPECT_EQ(observed[0].name, L"ea_item.txt");
    EXPECT_EQ(attr_rc, static_cast<DWORD>(WAIT_TIMEOUT))
        << "DokanNotifyXAttrUpdate also triggered "
           "FILE_NOTIFY_CHANGE_ATTRIBUTES";
  } else {
    ADD_FAILURE() << "DokanNotifyXAttrUpdate did not trigger "
                     "FILE_NOTIFY_CHANGE_EA (wait_rc="
                  << ea_rc << "; FILE_NOTIFY_CHANGE_ATTRIBUTES signaled="
                  << (attr_rc == WAIT_OBJECT_0 ? "true" : "false") << ")";
  }
  ea_guard.CancelAndDrain();
  attr_guard.CancelAndDrain();
  ea_watch.reset();
  attr_watch.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies file vs. directory filter isolation for DokanNotifyCreate and
// DokanNotifyDelete, same-dir file rename, cross-dir file and directory moves,
// and subtree vs. non-recursive delivery.
TEST(NotificationSuite, NotifyCreateDeleteAndRenameFilterAndCrossDir) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;
  auto fs = ControllableFs::Create(L"NotifyFiltVol");
  fs->SeedDirectory(L"\\watch");
  fs->SeedDirectory(L"\\watch\\a");
  fs->SeedDirectory(L"\\watch\\b");

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  // Open a fresh handle per negative check so FsRtl cannot replay matching
  // events buffered while an earlier handle sat disarmed between calls.
  const std::wstring watch_path = mount.Path(L"watch");
  auto assert_quiet = [&](const char *trace, bool subtree, DWORD filter,
                          const std::function<void()> &trigger) {
    SCOPED_TRACE(trace);
    UniqueHandle h = OpenWatchDir(watch_path);
    ASSERT_TRUE(h.valid()) << FormatWin32Error(::GetLastError());
    AssertNoNotify(h.get(), subtree, filter, neg_ms, trigger);
  };

  UniqueHandle flat_file = OpenWatchDir(watch_path);
  UniqueHandle tree_file = OpenWatchDir(watch_path);
  UniqueHandle tree_dir = OpenWatchDir(watch_path);
  UniqueHandle dir_a = OpenWatchDir(mount.Path(L"watch\\a"));
  UniqueHandle dir_b = OpenWatchDir(mount.Path(L"watch\\b"));
  ASSERT_TRUE(flat_file.valid() && tree_file.valid() && tree_dir.valid() &&
              dir_a.valid() && dir_b.valid())
      << FormatWin32Error(::GetLastError());

  const auto &api = GetDokanApi();
  const DOKAN_HANDLE inst = mount.dokan_handle();
  const std::wstring f_path = mount.Path(L"watch\\only_file.txt");
  const std::wstring d_path = mount.Path(L"watch\\only_dir");

  ASSERT_NO_FATAL_FAILURE(assert_quiet(
      "dir_watch_ignores_file_create_delete", /*subtree=*/false,
      FILE_NOTIFY_CHANGE_DIR_NAME, [&] {
        EXPECT_NE(api.NotifyCreate(inst, f_path.c_str(), /*IsDirectory=*/FALSE),
                  FALSE);
        EXPECT_NE(api.NotifyDelete(inst, f_path.c_str(), /*IsDirectory=*/FALSE),
                  FALSE);
      }));

  ASSERT_NO_FATAL_FAILURE(assert_quiet(
      "file_watch_ignores_dir_create_delete", /*subtree=*/false,
      FILE_NOTIFY_CHANGE_FILE_NAME, [&] {
        EXPECT_NE(api.NotifyCreate(inst, d_path.c_str(), /*IsDirectory=*/TRUE),
                  FALSE);
        EXPECT_NE(api.NotifyDelete(inst, d_path.c_str(), /*IsDirectory=*/TRUE),
                  FALSE);
      }));

  // Same-directory file rename triggers FILE_NAME only.
  const std::wstring f_old = mount.Path(L"watch\\f_old.txt");
  const std::wstring f_new = mount.Path(L"watch\\f_new.txt");
  ASSERT_NO_FATAL_FAILURE(AssertNotifySequence(
      flat_file.get(), /*subtree=*/false, FILE_NOTIFY_CHANGE_FILE_NAME,
      timeout_ms,
      [&] {
        EXPECT_NE(api.NotifyRename(inst, f_old.c_str(), f_new.c_str(),
                                   /*IsDirectory=*/FALSE,
                                   /*IsInSameDirectory=*/TRUE),
                  FALSE);
      },
      {{FILE_ACTION_RENAMED_OLD_NAME, L"f_old.txt"},
       {FILE_ACTION_RENAMED_NEW_NAME, L"f_new.txt"}}));

  ASSERT_NO_FATAL_FAILURE(assert_quiet(
      "dir_watch_ignores_file_rename", /*subtree=*/false,
      FILE_NOTIFY_CHANGE_DIR_NAME, [&] {
        EXPECT_NE(api.NotifyRename(inst, f_old.c_str(), f_new.c_str(),
                                   /*IsDirectory=*/FALSE,
                                   /*IsInSameDirectory=*/TRUE),
                  FALSE);
      }));

  // Cross-directory file move emits REMOVED then ADDED across subtree and
  // separate parent watchers.
  const std::wstring src_f = mount.Path(L"watch\\a\\mv.txt");
  const std::wstring dst_f = mount.Path(L"watch\\b\\mv2.txt");
  AsyncRequestGuard a_guard{dir_a.get(),
                            std::make_unique<AsyncRequest>(kNotifyBufSize)};
  AsyncRequestGuard b_guard{dir_b.get(),
                            std::make_unique<AsyncRequest>(kNotifyBufSize)};
  ASSERT_TRUE(a_guard.req->valid() && b_guard.req->valid());
  ASSERT_TRUE(ArmWatcher(a_guard.req.get(), dir_a.get(), /*subtree=*/false,
                         FILE_NOTIFY_CHANGE_FILE_NAME));
  ASSERT_TRUE(ArmWatcher(b_guard.req.get(), dir_b.get(), /*subtree=*/false,
                         FILE_NOTIFY_CHANGE_FILE_NAME));
  ASSERT_NO_FATAL_FAILURE(AssertNotifySequence(
      tree_file.get(), /*subtree=*/true, FILE_NOTIFY_CHANGE_FILE_NAME,
      timeout_ms,
      [&] {
        EXPECT_NE(api.NotifyRename(inst, src_f.c_str(), dst_f.c_str(),
                                   /*IsDirectory=*/FALSE,
                                   /*IsInSameDirectory=*/FALSE),
                  FALSE);
      },
      {{FILE_ACTION_REMOVED, L"a\\mv.txt"},
       {FILE_ACTION_ADDED, L"b\\mv2.txt"}}));
  DWORD err_a = 0;
  DWORD bytes_a = 0;
  ASSERT_TRUE(WaitOverlappedError(dir_a.get(), a_guard.req.get(), timeout_ms,
                                  &err_a, &bytes_a));
  EXPECT_EQ(err_a, static_cast<DWORD>(ERROR_SUCCESS));
  std::vector<NotifyRecord> recs_a;
  ParseNotifyRecords(a_guard.req->bytes(), bytes_a, &recs_a);
  ASSERT_EQ(recs_a.size(), 1u) << FormatNotifyRecords(recs_a);
  EXPECT_EQ(recs_a[0].action, static_cast<DWORD>(FILE_ACTION_REMOVED));
  EXPECT_EQ(recs_a[0].name, L"mv.txt");

  DWORD err_b = 0;
  DWORD bytes_b = 0;
  ASSERT_TRUE(WaitOverlappedError(dir_b.get(), b_guard.req.get(), timeout_ms,
                                  &err_b, &bytes_b));
  EXPECT_EQ(err_b, static_cast<DWORD>(ERROR_SUCCESS));
  std::vector<NotifyRecord> recs_b;
  ParseNotifyRecords(b_guard.req->bytes(), bytes_b, &recs_b);
  ASSERT_EQ(recs_b.size(), 1u) << FormatNotifyRecords(recs_b);
  EXPECT_EQ(recs_b[0].action, static_cast<DWORD>(FILE_ACTION_ADDED));
  EXPECT_EQ(recs_b[0].name, L"mv2.txt");

  // Cross-directory directory move emits REMOVED then ADDED under DIR_NAME.
  const std::wstring src_d = mount.Path(L"watch\\a\\sub_old");
  const std::wstring dst_d = mount.Path(L"watch\\b\\sub_new");
  ASSERT_NO_FATAL_FAILURE(AssertNotifySequence(
      tree_dir.get(), /*subtree=*/true, FILE_NOTIFY_CHANGE_DIR_NAME, timeout_ms,
      [&] {
        EXPECT_NE(api.NotifyRename(inst, src_d.c_str(), dst_d.c_str(),
                                   /*IsDirectory=*/TRUE,
                                   /*IsInSameDirectory=*/FALSE),
                  FALSE);
      },
      {{FILE_ACTION_REMOVED, L"a\\sub_old"},
       {FILE_ACTION_ADDED, L"b\\sub_new"}}));

  // Nested file create notifies recursive watcher but stays silent on flat one.
  const std::wstring nested = mount.Path(L"watch\\a\\deep.txt");
  ASSERT_NO_FATAL_FAILURE(assert_quiet(
      "flat_watch_ignores_nested_file", /*subtree=*/false,
      FILE_NOTIFY_CHANGE_FILE_NAME, [&] {
        ASSERT_NO_FATAL_FAILURE(AssertNotifySequence(
            tree_file.get(), /*subtree=*/true, FILE_NOTIFY_CHANGE_FILE_NAME,
            timeout_ms,
            [&] {
              EXPECT_NE(
                  api.NotifyCreate(inst, nested.c_str(), /*IsDirectory=*/FALSE),
                  FALSE);
            },
            {{FILE_ACTION_ADDED, L"a\\deep.txt"}}));
      }));

  a_guard.CancelAndDrain();
  b_guard.CancelAndDrain();
  dir_b.reset();
  dir_a.reset();
  tree_dir.reset();
  tree_file.reset();
  flat_file.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies case-insensitive mount-prefix matching, redundant slash stripping,
// rejection of invalid/foreign/sibling paths, atomic DokanNotifyRename
// validation, and cross-mount isolation.
TEST(NotificationSuite, NotifyPathNormalizationRejectionAndMountIsolation) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;

  auto fs_a = ControllableFs::Create(L"NotifyA");
  auto fs_b = ControllableFs::Create(L"NotifyB");
  auto fs_j = ControllableFs::Create(L"NotifyJ");
  fs_a->SeedDirectory(L"\\watch");
  fs_b->SeedDirectory(L"\\watch");
  fs_j->SeedDirectory(L"\\watch");

  ScopedMount mount_a;
  ScopedMount mount_b;
  ScopedMount mount_j;
  MountConfig j_cfg;
  j_cfg.kind = MountKind::kJunction;
  std::string error;
  ASSERT_TRUE(mount_a.Mount(fs_a, MountConfig{}, &error)) << error;
  ASSERT_TRUE(mount_b.Mount(fs_b, MountConfig{}, &error)) << error;
  ASSERT_TRUE(mount_j.Mount(fs_j, j_cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs_a, mount_a, timeout_ms, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs_b, mount_b, timeout_ms, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs_j, mount_j, timeout_ms, &error)) << error;

  UniqueHandle watch_a = OpenWatchDir(mount_a.Path(L"watch"));
  UniqueHandle watch_b = OpenWatchDir(mount_b.Path(L"watch"));
  UniqueHandle watch_j = OpenWatchDir(mount_j.Path(L"watch"));
  ASSERT_TRUE(watch_a.valid() && watch_b.valid() && watch_j.valid())
      << FormatWin32Error(::GetLastError());

  const auto &api = GetDokanApi();
  const DOKAN_HANDLE inst_a = mount_a.dokan_handle();
  const DOKAN_HANDLE inst_j = mount_j.dokan_handle();
  const wchar_t lower_a =
      static_cast<wchar_t>(std::towlower(mount_a.mount_point()[0]));
  const wchar_t upper_a =
      static_cast<wchar_t>(std::towupper(mount_a.mount_point()[0]));

  const std::wstring lower_path =
      std::wstring(1, lower_a) + L":\\watch\\lower.txt";
  const std::wstring double_slash =
      std::wstring(1, upper_a) + L":\\\\watch\\dbl.txt";
  const std::wstring trail_dir =
      std::wstring(1, upper_a) + L":\\watch\\trail\\\\";

  ASSERT_NO_FATAL_FAILURE(AssertNoNotify(
      watch_b.get(), /*subtree=*/false,
      FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME, neg_ms, [&] {
        ASSERT_NO_FATAL_FAILURE(AssertNotifySequence(
            watch_a.get(), /*subtree=*/false,
            FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME,
            timeout_ms,
            [&] {
              EXPECT_NE(api.NotifyCreate(inst_a, lower_path.c_str(), FALSE),
                        FALSE);
              EXPECT_NE(api.NotifyCreate(inst_a, double_slash.c_str(), FALSE),
                        FALSE);
              EXPECT_NE(api.NotifyCreate(inst_a, trail_dir.c_str(), TRUE),
                        FALSE);
            },
            {{FILE_ACTION_ADDED, L"lower.txt"},
             {FILE_ACTION_ADDED, L"dbl.txt"},
             {FILE_ACTION_ADDED, L"trail"}}));
      }));

  std::wstring j_prefix = mount_j.mount_point();
  while (!j_prefix.empty() && j_prefix.back() == L'\\') {
    j_prefix.pop_back();
  }
  std::wstring j_upper = j_prefix;
  for (wchar_t &ch : j_upper) {
    ch = static_cast<wchar_t>(std::towupper(ch));
  }
  const std::wstring j_case_path = j_upper + L"\\watch\\jcase.txt";
  ASSERT_NO_FATAL_FAILURE(AssertNotifySequence(
      watch_j.get(), /*subtree=*/false, FILE_NOTIFY_CHANGE_FILE_NAME,
      timeout_ms,
      [&] {
        EXPECT_NE(api.NotifyCreate(inst_j, j_case_path.c_str(), FALSE), FALSE);
      },
      {{FILE_ACTION_ADDED, L"jcase.txt"}}));

  const std::wstring foreign_b = mount_b.Path(L"watch\\foreign.txt");
  const std::wstring valid_a = mount_a.Path(L"watch\\valid.txt");
  const std::wstring sibling_j = j_prefix + L"_other\\watch\\sib.txt";
  const DWORD all_names = FILE_NOTIFY_CHANGE_FILE_NAME |
                          FILE_NOTIFY_CHANGE_DIR_NAME |
                          FILE_NOTIFY_CHANGE_ATTRIBUTES | kNotifyChangeEa;

  // Use a fresh directory handle because watch_a already latched only
  // FILE_NAME | DIR_NAME on its first ReadDirectoryChangesW call.
  UniqueHandle quiet_a = OpenWatchDir(mount_a.Path(L"watch"));
  ASSERT_TRUE(quiet_a.valid()) << FormatWin32Error(::GetLastError());
  ASSERT_NO_FATAL_FAILURE(
      AssertNoNotify(quiet_a.get(), /*subtree=*/false, all_names, neg_ms, [&] {
        EXPECT_EQ(api.NotifyCreate(nullptr, valid_a.c_str(), FALSE), FALSE);
        EXPECT_EQ(api.NotifyCreate(inst_a, nullptr, FALSE), FALSE);
        EXPECT_EQ(api.NotifyCreate(inst_a, L"", FALSE), FALSE);
        EXPECT_EQ(api.NotifyCreate(inst_a, L"\\watch\\rel.txt", FALSE), FALSE);
        EXPECT_EQ(api.NotifyCreate(inst_a, L"watch\\rel.txt", FALSE), FALSE);
        EXPECT_EQ(api.NotifyCreate(inst_a, foreign_b.c_str(), FALSE), FALSE);
        EXPECT_EQ(api.NotifyDelete(inst_a, foreign_b.c_str(), FALSE), FALSE);
        EXPECT_EQ(api.NotifyUpdate(nullptr, valid_a.c_str()), FALSE);
        EXPECT_EQ(api.NotifyUpdate(inst_a, foreign_b.c_str()), FALSE);
        EXPECT_EQ(api.NotifyXAttrUpdate(nullptr, valid_a.c_str()), FALSE);
        EXPECT_EQ(api.NotifyXAttrUpdate(inst_a, foreign_b.c_str()), FALSE);
        // Valid OldPath with invalid NewPath must fail without emitting the
        // first half of the rename pair.
        EXPECT_EQ(api.NotifyRename(inst_a, valid_a.c_str(), foreign_b.c_str(),
                                   FALSE, TRUE),
                  FALSE);
        EXPECT_EQ(
            api.NotifyRename(inst_a, valid_a.c_str(), nullptr, FALSE, TRUE),
            FALSE);
      }));

  ASSERT_NO_FATAL_FAILURE(AssertNoNotify(
      watch_j.get(), /*subtree=*/false, FILE_NOTIFY_CHANGE_FILE_NAME, neg_ms,
      [&] {
        EXPECT_EQ(api.NotifyCreate(inst_j, sibling_j.c_str(), FALSE), FALSE);
      }));

  quiet_a.reset();
  watch_j.reset();
  watch_b.reset();
  watch_a.reset();
  ASSERT_TRUE(mount_j.Unmount(timeout_ms, &error)) << error;
  ASSERT_TRUE(mount_b.Unmount(timeout_ms, &error)) << error;
  ASSERT_TRUE(mount_a.Unmount(timeout_ms, &error)) << error;
}

// Verifies DokanNotify* calls issued after unmount completes (before
// DokanCloseHandle releases NotifyHandle) return FALSE cleanly.
TEST(NotificationSuite, NotifyPathAfterUnmountReturnsFalse) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"NotifyPostVol");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(mount.UnmountKeepHandle(timeout_ms, &error)) << error;

  const auto &api = GetDokanApi();
  const DOKAN_HANDLE inst = mount.dokan_handle();
  ASSERT_NE(inst, nullptr);
  const std::wstring p1 = mount.Path(L"after1.txt");
  const std::wstring p2 = mount.Path(L"after2.txt");
  EXPECT_EQ(api.NotifyCreate(inst, p1.c_str(), FALSE), FALSE);
  EXPECT_EQ(api.NotifyDelete(inst, p1.c_str(), FALSE), FALSE);
  EXPECT_EQ(api.NotifyUpdate(inst, p1.c_str()), FALSE);
  EXPECT_EQ(api.NotifyXAttrUpdate(inst, p1.c_str()), FALSE);
  EXPECT_EQ(api.NotifyRename(inst, p1.c_str(), p2.c_str(), FALSE, TRUE), FALSE);

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies DokanNotify* resolves standard UNC, mixed-case UNC, \\?\UNC\, and
// drive-letter paths on a DOKAN_OPTION_NETWORK mount and rejects foreign UNCs.
TEST(NotificationSuite, NotifyPathNetworkUncAndExtendedUnc) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;
  auto fs = ControllableFs::Create(L"NotifyNetVol");
  fs->SeedDirectory(L"\\watch");

  const std::wstring unc_opt = MakeUniqueUncName(L"notify");
  const std::wstring unc_root = L"\\" + unc_opt;  // \\server\share
  std::wstring unc_upper = unc_root;
  for (wchar_t &ch : unc_upper) {
    ch = static_cast<wchar_t>(std::towupper(ch));
  }
  const std::wstring unc_ext_root = L"\\\\?\\UNC" + unc_opt;

  ScopedMount mount;
  MountConfig cfg;
  cfg.kind = MountKind::kDriveLetter;
  cfg.extra_options = DOKAN_OPTION_NETWORK;
  cfg.unc_name = unc_opt;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  UniqueHandle watch_h = OpenWatchDir(mount.Path(L"watch"));
  ASSERT_TRUE(watch_h.valid()) << FormatWin32Error(::GetLastError());

  const auto &api = GetDokanApi();
  const DOKAN_HANDLE inst = mount.dokan_handle();
  const DWORD filter =
      FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_ATTRIBUTES;

  const std::wstring p_unc = unc_root + L"\\watch\\u1.txt";
  const std::wstring p_upper = unc_upper + L"\\watch\\u2.txt";
  const std::wstring p_ext = unc_ext_root + L"\\watch\\u3.txt";
  const std::wstring p_drive = mount.Path(L"watch\\u4.txt");

  ASSERT_NO_FATAL_FAILURE(AssertNotifySequence(
      watch_h.get(), /*subtree=*/false, filter, timeout_ms,
      [&] {
        EXPECT_NE(api.NotifyCreate(inst, p_unc.c_str(), FALSE), FALSE);
        EXPECT_NE(api.NotifyUpdate(inst, p_upper.c_str()), FALSE);
        EXPECT_NE(api.NotifyDelete(inst, p_ext.c_str(), FALSE), FALSE);
        EXPECT_NE(api.NotifyCreate(inst, p_drive.c_str(), FALSE), FALSE);
      },
      {{FILE_ACTION_ADDED, L"u1.txt"},
       {FILE_ACTION_MODIFIED, L"u2.txt"},
       {FILE_ACTION_REMOVED, L"u3.txt"},
       {FILE_ACTION_ADDED, L"u4.txt"}}));

  ASSERT_NO_FATAL_FAILURE(AssertNotifySequence(
      watch_h.get(), /*subtree=*/false, FILE_NOTIFY_CHANGE_FILE_NAME,
      timeout_ms,
      [&] {
        EXPECT_NE(
            api.NotifyRename(inst, p_unc.c_str(), p_ext.c_str(), FALSE, TRUE),
            FALSE);
      },
      {{FILE_ACTION_RENAMED_OLD_NAME, L"u1.txt"},
       {FILE_ACTION_RENAMED_NEW_NAME, L"u3.txt"}}));

  ASSERT_NO_FATAL_FAILURE(
      AssertNoNotify(watch_h.get(), /*subtree=*/false, filter, neg_ms, [&] {
        EXPECT_EQ(api.NotifyCreate(inst, L"\\\\other_host\\share\\watch\\x.txt",
                                   FALSE),
                  FALSE);
        EXPECT_EQ(
            api.NotifyCreate(
                inst, L"\\\\?\\UNC\\other_host\\share\\watch\\x.txt", FALSE),
            FALSE);
      }));

  watch_h.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies DokanNotifyCreate and DokanNotifyDelete on an alternate data stream
// path map to FILE_ACTION_*_STREAM under FILE_NOTIFY_CHANGE_STREAM_NAME.
TEST(NotificationSuite, NotifyPathAlternateDataStreamCreateAndDelete) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;
  auto fs = ControllableFs::Create(L"NotifyAdsVol");
  fs->SeedDirectory(L"\\watch");

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  UniqueHandle stream_watch = OpenWatchDir(mount.Path(L"watch"));
  UniqueHandle file_watch = OpenWatchDir(mount.Path(L"watch"));
  ASSERT_TRUE(stream_watch.valid() && file_watch.valid())
      << FormatWin32Error(::GetLastError());

  const auto &api = GetDokanApi();
  const DOKAN_HANDLE inst = mount.dokan_handle();
  const std::wstring ads = mount.Path(L"watch\\host.txt:ads");

  ASSERT_NO_FATAL_FAILURE(AssertNotifySequence(
      stream_watch.get(), /*subtree=*/false, kNotifyChangeStreamName,
      timeout_ms,
      [&] {
        EXPECT_NE(api.NotifyCreate(inst, ads.c_str(), FALSE), FALSE);
        EXPECT_NE(api.NotifyDelete(inst, ads.c_str(), FALSE), FALSE);
      },
      {{kFileActionAddedStream, L"host.txt:ads"},
       {kFileActionRemovedStream, L"host.txt:ads"}}));

  ASSERT_NO_FATAL_FAILURE(AssertNoNotify(
      file_watch.get(), /*subtree=*/false, FILE_NOTIFY_CHANGE_FILE_NAME, neg_ms,
      [&] {
        EXPECT_NE(api.NotifyCreate(inst, ads.c_str(), FALSE), FALSE);
        EXPECT_NE(api.NotifyDelete(inst, ads.c_str(), FALSE), FALSE);
      }));

  file_watch.reset();
  stream_watch.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Checks DokanNotifyRename on an alternate data stream against real NTFS stream
// rename output (FILE_ACTION_MODIFIED on host under LAST_WRITE and
// FILE_ACTION_MODIFIED_STREAM on destination stream under STREAM_WRITE).
TEST(NotificationSuite, NotifyPathAlternateDataStreamRename) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"NotifyAdsRenVol");
  fs->SeedDirectory(L"\\watch");

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  UniqueHandle write_watch = OpenWatchDir(mount.Path(L"watch"));
  UniqueHandle stream_watch = OpenWatchDir(mount.Path(L"watch"));
  ASSERT_TRUE(write_watch.valid() && stream_watch.valid())
      << FormatWin32Error(::GetLastError());

  const std::wstring old_ads = mount.Path(L"watch\\host.txt:old");
  const std::wstring new_ads = mount.Path(L"watch\\host.txt:new");

  const DWORD xfail_wait_ms = std::min<DWORD>(timeout_ms, kXfailNotifyWaitMs);
  EXPECT_NO_FATAL_FAILURE(AssertNotifySequence(
      write_watch.get(), /*subtree=*/false, FILE_NOTIFY_CHANGE_LAST_WRITE,
      xfail_wait_ms,
      [&] {
        EXPECT_NE(GetDokanApi().NotifyRename(mount.dokan_handle(),
                                             old_ads.c_str(), new_ads.c_str(),
                                             /*IsDirectory=*/FALSE,
                                             /*IsInSameDirectory=*/TRUE),
                  FALSE);
      },
      {{FILE_ACTION_MODIFIED, L"host.txt"}}));

  EXPECT_NO_FATAL_FAILURE(AssertNotifySequence(
      stream_watch.get(), /*subtree=*/false, kNotifyChangeStreamWrite,
      xfail_wait_ms,
      [&] {
        EXPECT_NE(GetDokanApi().NotifyRename(mount.dokan_handle(),
                                             old_ads.c_str(), new_ads.c_str(),
                                             /*IsDirectory=*/FALSE,
                                             /*IsInSameDirectory=*/TRUE),
                  FALSE);
      },
      {{kFileActionModifiedStream, L"host.txt:new"}}));

  stream_watch.reset();
  write_watch.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies FSCTL_NOTIFY_PATH rejects truncated headers and Length fields that
// extend past InputBufferLength with STATUS_BUFFER_TOO_SMALL.
TEST(NotificationSuite, RawFsctlNotifyPathRejectsTruncatedBuffers) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"NotifyBoundsVol");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  std::wstring device_name;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &device_name, &error))
      << error;
  const std::wstring notify_nt =
      KernelDeviceToNtPath(device_name) + DOKAN_NOTIFICATION_FILE_NAME;
  auto notify_h = OpenNtObject(notify_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                               kShareAll, FILE_OPEN_FOR_BACKUP_INTENT);
  ASSERT_TRUE(notify_h.ok()) << FormatNtStatus(notify_h.status);

  const FsctlOutcome empty_out =
      SendFsctlBounded(notify_h.value->get(), FSCTL_NOTIFY_PATH, nullptr, 0,
                       nullptr, 0, timeout_ms);
  EXPECT_FALSE(empty_out.timed_out);
  EXPECT_EQ(empty_out.status, STATUS_BUFFER_TOO_SMALL)
      << FormatNtStatus(empty_out.status);

  std::vector<uint8_t> short_hdr(sizeof(DOKAN_NOTIFY_PATH_INTERMEDIATE) - 1, 0);
  const FsctlOutcome short_out = SendFsctlBounded(
      notify_h.value->get(), FSCTL_NOTIFY_PATH, short_hdr.data(),
      static_cast<ULONG>(short_hdr.size()), nullptr, 0, timeout_ms);
  EXPECT_FALSE(short_out.timed_out);
  EXPECT_EQ(short_out.status, STATUS_BUFFER_TOO_SMALL)
      << FormatNtStatus(short_out.status);

  DOKAN_NOTIFY_PATH_INTERMEDIATE overflow{};
  overflow.CompletionFilter = FILE_NOTIFY_CHANGE_FILE_NAME;
  overflow.Action = FILE_ACTION_ADDED;
  overflow.Length = 16;
  const FsctlOutcome overflow_out =
      SendFsctlBounded(notify_h.value->get(), FSCTL_NOTIFY_PATH, &overflow,
                       sizeof(overflow), nullptr, 0, timeout_ms);
  EXPECT_FALSE(overflow_out.timed_out);
  EXPECT_EQ(overflow_out.status, STATUS_BUFFER_TOO_SMALL)
      << FormatNtStatus(overflow_out.status);

  notify_h.value->reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies FSCTL_NOTIFY_PATH rejects zero-length, odd-byte-length, and
// non-rooted paths instead of forwarding them to FsRtlNotifyFullReportChange.
TEST(NotificationSuite, RawFsctlNotifyPathRejectsInvalidPathEncoding) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"NotifyEncVol");
  fs->SeedDirectory(L"\\watch");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  UniqueHandle watch_h = OpenWatchDir(mount.Path(L"watch"));
  ASSERT_TRUE(watch_h.valid()) << FormatWin32Error(::GetLastError());

  std::wstring device_name;
  ASSERT_TRUE(FindActiveMountPoint(mount.mount_point(), &device_name, &error))
      << error;
  const std::wstring notify_nt =
      KernelDeviceToNtPath(device_name) + DOKAN_NOTIFICATION_FILE_NAME;
  auto notify_h = OpenNtObject(notify_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                               kShareAll, FILE_OPEN_FOR_BACKUP_INTENT);
  ASSERT_TRUE(notify_h.ok()) << FormatNtStatus(notify_h.status);

  auto send_raw = [&](USHORT byte_len, const void *payload, size_t copy_bytes) {
    const size_t total =
        std::max<size_t>(sizeof(DOKAN_NOTIFY_PATH_INTERMEDIATE),
                         static_cast<size_t>(FIELD_OFFSET(
                             DOKAN_NOTIFY_PATH_INTERMEDIATE, Buffer)) +
                             byte_len);
    std::vector<uint8_t> buf(total, 0);
    auto *req = reinterpret_cast<PDOKAN_NOTIFY_PATH_INTERMEDIATE>(buf.data());
    req->CompletionFilter = FILE_NOTIFY_CHANGE_FILE_NAME;
    req->Action = FILE_ACTION_ADDED;
    req->Length = byte_len;
    if (copy_bytes > 0) {
      std::memcpy(req->Buffer, payload, copy_bytes);
    }
    return SendFsctlBounded(notify_h.value->get(), FSCTL_NOTIFY_PATH,
                            buf.data(), static_cast<ULONG>(buf.size()), nullptr,
                            0, timeout_ms);
  };

  const FsctlOutcome zero_out = send_raw(/*byte_len=*/0, nullptr, 0);
  EXPECT_FALSE(zero_out.timed_out);
  EXPECT_FALSE(zero_out.ok())
      << "zero-length path returned " << FormatNtStatus(zero_out.status);

  const wchar_t odd_src[] = L"\\a";
  const FsctlOutcome odd_out = send_raw(/*byte_len=*/3, odd_src, 3);
  EXPECT_FALSE(odd_out.timed_out);
  EXPECT_FALSE(odd_out.ok())
      << "odd-length path returned " << FormatNtStatus(odd_out.status);

  const wchar_t rel_src[] = L"no_slash.txt";
  const USHORT rel_bytes =
      static_cast<USHORT>(std::wcslen(rel_src) * sizeof(wchar_t));
  const FsctlOutcome rel_out = send_raw(rel_bytes, rel_src, rel_bytes);
  EXPECT_FALSE(rel_out.timed_out);
  EXPECT_FALSE(rel_out.ok())
      << "non-rooted path returned " << FormatNtStatus(rel_out.status);

  // Subsequent valid notification must still succeed and wake the watcher.
  const std::wstring ok_path = mount.Path(L"watch\\still_alive.txt");
  ASSERT_NO_FATAL_FAILURE(AssertNotifySequence(
      watch_h.get(), /*subtree=*/false, FILE_NOTIFY_CHANGE_FILE_NAME,
      timeout_ms,
      [&] {
        EXPECT_NE(GetDokanApi().NotifyCreate(mount.dokan_handle(),
                                             ok_path.c_str(), FALSE),
                  FALSE);
      },
      {{FILE_ACTION_ADDED, L"still_alive.txt"}}));

  notify_h.value->reset();
  watch_h.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(NotificationSuite, DriveLetterMountAndUnmountBroadcasts) {
  RunDriveBroadcastCheck("fixed_drive", MountKind::kDriveLetter,
                         /*extra_options=*/0, /*unc_name=*/{},
                         /*expect_net=*/false);
}

TEST(NotificationSuite, MountManagerDriveMountAndUnmountBroadcasts) {
  RunDriveBroadcastCheck("mount_manager_drive", MountKind::kMountManagerDrive,
                         /*extra_options=*/0, /*unc_name=*/{},
                         /*expect_net=*/false);
}

TEST(NotificationSuite, NetworkDriveMountAndUnmountBroadcastsDbTfNet) {
  RunDriveBroadcastCheck("network_drive", MountKind::kDriveLetter,
                         DOKAN_OPTION_NETWORK, MakeUniqueUncName(L"bcast"),
                         /*expect_net=*/true);
}

TEST(NotificationSuite, JunctionMountDoesNotBroadcastDriveEvents) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;

  BroadcastListenerSession listener;
  std::string error;
  ASSERT_TRUE(listener.Start(timeout_ms, &error)) << error;

  // Drain any delayed asynchronous shell notifications queued by earlier
  // drive-letter tests before measuring the junction mount/unmount window.
  size_t baseline_lines = 0;
  const DWORD quiet_ms = std::max<DWORD>(neg_ms, 1000);
  ASSERT_TRUE(listener.WaitForQuiet(quiet_ms, timeout_ms, &baseline_lines))
      << "Broadcast listener never went quiet before junction mount. Log:\n"
      << listener.ReadLog();

  auto fs = ControllableFs::Create(L"BcastJuncVol");
  ScopedMount mount;
  MountConfig cfg;
  cfg.kind = MountKind::kJunction;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  auto has_new_broadcast = [&](const std::vector<std::string> &lines) {
    return HasAnyDriveBroadcastSince(lines, baseline_lines);
  };
  EXPECT_FALSE(listener.WaitForCondition(has_new_broadcast, neg_ms))
      << "Unexpected broadcast on junction mount (baseline_lines="
      << baseline_lines << "). Log:\n"
      << listener.ReadLog();

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  EXPECT_FALSE(listener.WaitForCondition(has_new_broadcast, neg_ms))
      << "Unexpected broadcast on junction unmount (baseline_lines="
      << baseline_lines << "). Log:\n"
      << listener.ReadLog();
  listener.Stop();
}

}  // namespace
}  // namespace dokan_driver_test
