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
#include "harness/raw_ioctl.h"
#include "harness/scoped_mount.h"
#include "harness/subprocess_helpers.h"
#include "harness/test_config.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/ntdll.h"
#include "fstest/core/path.h"
#include "fstest/core/status.h"
#include "fstest/core/temp_dir.h"
#include "sys/public.h"

#include <dbt.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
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
constexpr DWORD kBroadcastQuietFloorMs = 1000;
constexpr wchar_t kNotifyCloseHelperMode[] = L"notify-close-race";
constexpr DWORD kRaceWallCapMs = 8000;
constexpr DWORD kRaceFilterAll =
    FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
    FILE_NOTIFY_CHANGE_ATTRIBUTES | FILE_NOTIFY_CHANGE_SIZE |
    FILE_NOTIFY_CHANGE_LAST_WRITE;

// Matches SHChangeNotifyEntry in <shlobj_core.h>, which is 1-byte packed.
#pragma pack(push, 1)
struct ShellChangeNotifyEntry {
  const void *pidl;
  BOOL fRecursive;
};
#pragma pack(pop)
static_assert(alignof(ShellChangeNotifyEntry) == 1);
static_assert(offsetof(ShellChangeNotifyEntry, fRecursive) ==
              sizeof(const void *));
static_assert(sizeof(ShellChangeNotifyEntry) ==
              sizeof(const void *) + sizeof(BOOL));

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
  if (::ProcessIdToSessionId(::GetCurrentProcessId(), &session_id) == FALSE) {
    return 18;
  }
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
    if (::WaitForSingleObject(stop_handle, 0) == WAIT_OBJECT_0) {
      return 0;
    }
    const ULONGLONG now = ::GetTickCount64();
    if (now >= deadline) {
      return 16;
    }
    const DWORD wait_ms = static_cast<DWORD>(deadline - now);
    const DWORD rc = ui.MsgWaitForMultipleObjects(
        1, &stop_handle, /*bWaitAll=*/FALSE, wait_ms, QS_ALLINPUT);
    if (rc == WAIT_OBJECT_0) {
      return 0;
    }
    if (rc == WAIT_TIMEOUT) {
      return 16;
    }
    if (rc == WAIT_FAILED) {
      return 17;
    }
  }
}

const ScopedHelperRegistration kRegisterBroadcastListener(
    kBroadcastHelperMode, &RunBroadcastListenerHelper);

class BroadcastListenerSession {
 public:
  ~BroadcastListenerSession() { static_cast<void>(Stop()); }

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

  bool Stop(DWORD *exit_code_out = nullptr) noexcept {
    if (stop_ev_.valid()) {
      ::SetEvent(stop_ev_.get());
    }
    bool clean = true;
    DWORD exit_code = 0;
    if (child_.process_handle() != nullptr && !child_.Wait(5000, &exit_code)) {
      clean = false;
      child_.Terminate(1, 2000);
      exit_code = 1;
    }
    if (exit_code_out != nullptr) {
      *exit_code_out = exit_code;
    }
    child_.Close();
    ready_ev_.reset();
    stop_ev_.reset();
    if (temp_dir_.IsActive()) {
      std::string ignored;
      temp_dir_.Cleanup(&ignored);
    }
    return clean;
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

bool ParseDevBroadcastLine(std::string_view raw_line, std::string *kind_out,
                           unsigned long *mask_out, unsigned int *flags_out) {
  const std::string line(StripTimestampPrefix(raw_line));
  char parsed_kind[16] = {};
  if (::sscanf_s(line.c_str(), "DEV %15s %lx %x", parsed_kind,
                 static_cast<unsigned>(sizeof(parsed_kind)), mask_out,
                 flags_out) != 3) {
    return false;
  }
  *kind_out = parsed_kind;
  return true;
}

bool HasDevBroadcast(const std::vector<std::string> &lines,
                     std::string_view kind, DWORD expected_mask,
                     bool expect_net, size_t start_index = 0) {
  const unsigned int expected_flags =
      expect_net ? static_cast<unsigned int>(DBTF_NET) : 0u;
  for (size_t i = start_index; i < lines.size(); ++i) {
    std::string parsed_kind;
    unsigned long mask = 0;
    unsigned int flags = 0;
    if (ParseDevBroadcastLine(lines[i], &parsed_kind, &mask, &flags) &&
        kind == parsed_kind && mask == expected_mask &&
        flags == expected_flags) {
      return true;
    }
  }
  return false;
}

bool HasAnyDevBroadcastForMask(const std::vector<std::string> &lines,
                               std::string_view kind, DWORD unit_mask,
                               size_t start_index, size_t end_index) {
  const size_t limit = std::min(end_index, lines.size());
  for (size_t i = start_index; i < limit; ++i) {
    std::string parsed_kind;
    unsigned long mask = 0;
    unsigned int flags = 0;
    if (ParseDevBroadcastLine(lines[i], &parsed_kind, &mask, &flags) &&
        kind == parsed_kind && (mask & unit_mask) != 0) {
      return true;
    }
  }
  return false;
}

bool HasUnexpectedDevBroadcastForMask(const std::vector<std::string> &lines,
                                      DWORD unit_mask, bool expect_net,
                                      size_t start_index) {
  const unsigned int expected_flags =
      expect_net ? static_cast<unsigned int>(DBTF_NET) : 0u;
  for (size_t i = start_index; i < lines.size(); ++i) {
    std::string parsed_kind;
    unsigned long mask = 0;
    unsigned int flags = 0;
    if (ParseDevBroadcastLine(lines[i], &parsed_kind, &mask, &flags) &&
        (mask & unit_mask) != 0 &&
        (mask != unit_mask || flags != expected_flags)) {
      return true;
    }
  }
  return false;
}

bool HasShellDriveEvent(const std::vector<std::string> &lines,
                        std::string_view kind, wchar_t upper_letter,
                        size_t start_index = 0,
                        size_t end_index = std::string::npos) {
  const std::string expected_prefix =
      "SH " + std::string(kind) + " " + static_cast<char>(upper_letter) + ":";
  const size_t limit = std::min(end_index, lines.size());
  for (size_t i = start_index; i < limit; ++i) {
    const std::string_view line = StripTimestampPrefix(lines[i]);
    if (line.size() >= expected_prefix.size() &&
        _strnicmp(line.data(), expected_prefix.c_str(),
                  expected_prefix.size()) == 0) {
      const std::string_view tail = line.substr(expected_prefix.size());
      if (tail.empty() || tail == "\\") {
        return true;
      }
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

void ParseNotifyRecords(const uint8_t *buf, DWORD bytes,
                        std::vector<NotifyRecord> *out) {
  std::string err;
  if (!TryParseNotifyRecords(buf, bytes, out, &err)) {
    ADD_FAILURE() << err;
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

::testing::AssertionResult WaitNotifyOverlapped(HANDLE watch_h,
                                                AsyncRequest *req,
                                                DWORD wait_ms,
                                                DWORD *bytes_out) {
  DWORD err = ERROR_SUCCESS;
  DWORD bytes = 0;
  auto wait_res = WaitOverlappedError(watch_h, req, wait_ms, &err, &bytes);
  if (!wait_res) {
    return wait_res;
  }
  const auto status = static_cast<NTSTATUS>(req->ov.Internal);
  if (err != ERROR_SUCCESS) {
    return ::testing::AssertionFailure()
           << "ReadDirectoryChangesW failed: " << FormatWin32Error(err)
           << " (ov.Internal=" << FormatNtStatus(status) << ")";
  }
  if (status != STATUS_SUCCESS) {
    return ::testing::AssertionFailure()
           << "Expected STATUS_SUCCESS from ReadDirectoryChangesW, got "
           << FormatNtStatus(status) << " (bytes=" << bytes << ")";
  }
  if (bytes == 0u) {
    return ::testing::AssertionFailure()
           << "ReadDirectoryChangesW returned STATUS_SUCCESS with 0 bytes";
  }
  if (bytes_out != nullptr) {
    *bytes_out = bytes;
  }
  return ::testing::AssertionSuccess();
}

void ExpectSingleNotifyRecord(HANDLE watch_h, AsyncRequest *req, DWORD wait_ms,
                              DWORD expected_action,
                              const std::wstring &expected_name,
                              const char *label) {
  SCOPED_TRACE(label);
  DWORD bytes = 0;
  ASSERT_TRUE(WaitNotifyOverlapped(watch_h, req, wait_ms, &bytes));
  std::vector<NotifyRecord> records;
  ParseNotifyRecords(req->bytes(), bytes, &records);
  ASSERT_EQ(records.size(), 1u)
      << "Expected single notification (action=" << expected_action
      << ", name=\"" << WideToUtf8(expected_name)
      << "\"); got: " << FormatNotifyRecords(records);
  EXPECT_EQ(records[0].action, expected_action) << FormatNotifyRecords(records);
  EXPECT_EQ(records[0].name, expected_name) << FormatNotifyRecords(records);
}

void AssertPendingWatchSilent(HANDLE watch_h, AsyncRequest *req, DWORD wait_ms,
                              const char *context) {
  const DWORD rc = ::WaitForSingleObject(req->event.get(), wait_ms);
  if (rc == WAIT_OBJECT_0) {
    req->pending = false;
    DWORD bytes = 0;
    std::vector<NotifyRecord> observed;
    ::SetLastError(ERROR_SUCCESS);
    if (::GetOverlappedResult(watch_h, &req->ov, &bytes, /*bWait=*/FALSE) !=
        FALSE) {
      ParseNotifyRecords(req->bytes(), bytes, &observed);
    }
    ADD_FAILURE() << context << " (ov.Internal="
                  << FormatNtStatus(static_cast<NTSTATUS>(req->ov.Internal))
                  << ", bytes=" << bytes
                  << "): " << FormatNotifyRecords(observed);
  } else {
    EXPECT_EQ(rc, static_cast<DWORD>(WAIT_TIMEOUT)) << context;
  }
}

void AssertNotifySequence(HANDLE watch_h, bool subtree, DWORD filter,
                          DWORD timeout_ms,
                          const std::function<void()> &trigger,
                          const std::vector<NotifyRecord> &expected) {
  ASSERT_FALSE(expected.empty());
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
    DWORD bytes = 0;
    ASSERT_TRUE(
        WaitNotifyOverlapped(watch_h, guard.req.get(), /*wait_ms=*/0, &bytes));
    ParseNotifyRecords(guard.req->bytes(), bytes, &observed);
    if (observed.size() < expected.size()) {
      ASSERT_TRUE(ArmWatcher(guard.req.get(), watch_h, subtree, filter))
          << FormatWin32Error(::GetLastError());
    }
  }
  if (observed.size() == expected.size()) {
    ::SetLastError(ERROR_SUCCESS);
    ASSERT_TRUE(ArmWatcher(guard.req.get(), watch_h, subtree, filter))
        << "Re-arm for surplus-record check failed: "
        << FormatWin32Error(::GetLastError());
    AssertPendingWatchSilent(watch_h, guard.req.get(), /*wait_ms=*/0,
                             "Surplus buffered notification after sequence");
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

  AssertPendingWatchSilent(watch_h, guard.req.get(), negative_wait_ms,
                           "Unexpected notification received");
  guard.CancelAndDrain();
}

void StopListenerAndExpectClean(BroadcastListenerSession *listener) {
  DWORD listener_exit = 0;
  const bool stopped = listener->Stop(&listener_exit);
  EXPECT_TRUE(stopped)
      << "Broadcast listener did not exit cleanly after stop signal";
  if (stopped) {
    EXPECT_EQ(listener_exit, 0u);
  }
}

enum class BroadcastCheckMode {
  kDeviceChange,
  kShellNotify,
};

void RunDriveBroadcastCheck(const char *label, MountKind kind,
                            ULONG64 extra_options, const std::wstring &unc_name,
                            bool expect_net, BroadcastCheckMode mode) {
  SCOPED_TRACE(label);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD quiet_ms =
      std::max<DWORD>(GetTestConfig().negative_wait_ms, kBroadcastQuietFloorMs);

  BroadcastListenerSession listener;
  std::string error;
  ASSERT_TRUE(listener.Start(timeout_ms, &error)) << error;
  if (mode == BroadcastCheckMode::kShellNotify) {
    // Cross-process SHChangeNotify delivery requires an interactive desktop
    // shell (explorer.exe / Shell_TrayWnd). In Session 0 and on headless
    // Server Core, SHChangeNotifyRegister can succeed without dispatching
    // events, so skip explicitly instead of passing silently.
    if (listener.session_id() == 0 || !listener.has_shell_tray()) {
      const char *reason = (listener.session_id() == 0)
                               ? "Session 0 (no interactive desktop shell)"
                               : "Shell_TrayWnd absent (headless session)";
      StopListenerAndExpectClean(&listener);
      GTEST_SKIP() << "SHChangeNotify delivery requires an interactive "
                      "desktop shell: "
                   << reason;
    }
    ASSERT_TRUE(listener.shell_registered())
        << "SHChangeNotifyRegister failed in session " << listener.session_id();
  }
  size_t start_idx = 0;
  ASSERT_TRUE(listener.WaitForQuiet(quiet_ms, timeout_ms, &start_idx))
      << "Broadcast listener never went quiet before mount. Log:\n"
      << listener.ReadLog();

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

  if (mode == BroadcastCheckMode::kDeviceChange) {
    const bool got_arrival = listener.WaitForCondition(
        [&](const std::vector<std::string> &lines) {
          return HasDevBroadcast(lines, "arrival", unit_mask, expect_net,
                                 start_idx);
        },
        timeout_ms);
    EXPECT_TRUE(got_arrival) << "Missing WM_DEVICECHANGE DBT_DEVICEARRIVAL "
                                "(expect_net="
                             << expect_net << "). Log:\n"
                             << listener.ReadLog();
  } else {
    const bool got_sh_add = listener.WaitForCondition(
        [&](const std::vector<std::string> &lines) {
          return HasShellDriveEvent(lines, "add", upper_letter, start_idx);
        },
        timeout_ms);
    EXPECT_TRUE(got_sh_add) << "Missing SHCNE_DRIVEADD. Log:\n"
                            << listener.ReadLog();
  }

  const std::vector<std::string> pre_lines = listener.ReadLines();
  const size_t pre_unmount_idx = pre_lines.size();
  if (mode == BroadcastCheckMode::kDeviceChange) {
    EXPECT_FALSE(HasAnyDevBroadcastForMask(pre_lines, "remove", unit_mask,
                                           start_idx, pre_unmount_idx))
        << "Premature WM_DEVICECHANGE remove before unmount. Log:\n"
        << listener.ReadLog();
  } else {
    EXPECT_FALSE(HasShellDriveEvent(pre_lines, "remove", upper_letter,
                                    start_idx, pre_unmount_idx))
        << "Premature SHCNE_DRIVEREMOVED before unmount. Log:\n"
        << listener.ReadLog();
  }

  const bool unmounted = mount.Unmount(timeout_ms, &error);
  ASSERT_TRUE(unmounted) << error;
  slot_guard.Disarm();

  if (mode == BroadcastCheckMode::kDeviceChange) {
    const bool got_remove = listener.WaitForCondition(
        [&](const std::vector<std::string> &lines) {
          return HasDevBroadcast(lines, "remove", unit_mask, expect_net,
                                 pre_unmount_idx);
        },
        timeout_ms);
    EXPECT_TRUE(got_remove) << "Missing WM_DEVICECHANGE "
                               "DBT_DEVICEREMOVECOMPLETE (expect_net="
                            << expect_net << "). Log:\n"
                            << listener.ReadLog();
    const std::vector<std::string> final_lines = listener.ReadLines();
    EXPECT_FALSE(HasUnexpectedDevBroadcastForMask(final_lines, unit_mask,
                                                  expect_net, start_idx))
        << "Unexpected DEV_BROADCAST_VOLUME mask or flags for drive "
        << static_cast<char>(upper_letter) << " (expect_net=" << expect_net
        << "). Log:\n"
        << listener.ReadLog();
  } else {
    const bool got_sh_remove = listener.WaitForCondition(
        [&](const std::vector<std::string> &lines) {
          return HasShellDriveEvent(lines, "remove", upper_letter,
                                    pre_unmount_idx);
        },
        timeout_ms);
    EXPECT_TRUE(got_sh_remove) << "Missing SHCNE_DRIVEREMOVED. Log:\n"
                               << listener.ReadLog();
  }
  StopListenerAndExpectClean(&listener);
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
      FILE_NOTIFY_CHANGE_LAST_ACCESS | FILE_NOTIFY_CHANGE_CREATION |
      FILE_NOTIFY_CHANGE_SECURITY | kNotifyChangeEa;
  ASSERT_NO_FATAL_FAILURE(AssertNoNotify(
      unrelated_watch.get(), /*subtree=*/false, unrelated, neg_ms,
      [&] { EXPECT_NE(api.NotifyUpdate(inst, file_p.c_str()), FALSE); }));

  unrelated_watch.reset();
  attr_watch.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies DokanNotifyXAttrUpdate succeeds on valid file and directory paths,
// independently of the FILE_NOTIFY_CHANGE_EA delivery check below.
TEST(NotificationSuite, NotifyXAttrUpdateReturnsTrueOnValidPath) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"NotifyEaOkVol");
  fs->SeedDirectory(L"\\watch");

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const auto &api = GetDokanApi();
  const DOKAN_HANDLE inst = mount.dokan_handle();
  const std::wstring file_p = mount.Path(L"watch\\ea_item.txt");
  const std::wstring dir_p = mount.Path(L"watch\\ea_dir");
  EXPECT_NE(api.NotifyXAttrUpdate(inst, file_p.c_str()), FALSE);
  EXPECT_NE(api.NotifyXAttrUpdate(inst, dir_p.c_str()), FALSE);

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

  const DWORD ea_rc =
      ::WaitForSingleObject(ea_guard.req->event.get(), timeout_ms);
  const DWORD attr_wait_ms = (ea_rc == WAIT_OBJECT_0)
                                 ? GetTestConfig().negative_wait_ms
                                 : std::min<DWORD>(timeout_ms, 500);
  const DWORD attr_rc =
      ::WaitForSingleObject(attr_guard.req->event.get(), attr_wait_ms);
  if (attr_rc == WAIT_OBJECT_0) {
    attr_guard.req->pending = false;
  }
  if (ea_rc == WAIT_OBJECT_0) {
    ExpectSingleNotifyRecord(ea_watch.get(), ea_guard.req.get(), /*wait_ms=*/0,
                             FILE_ACTION_MODIFIED, L"ea_item.txt", "ea watch");
    EXPECT_EQ(attr_rc, static_cast<DWORD>(WAIT_TIMEOUT))
        << "DokanNotifyXAttrUpdate also triggered "
           "FILE_NOTIFY_CHANGE_ATTRIBUTES";
    const std::wstring dir_p = mount.Path(L"watch\\ea_dir");
    ASSERT_NO_FATAL_FAILURE(AssertNotifySequence(
        ea_watch.get(), /*subtree=*/false, kNotifyChangeEa, timeout_ms,
        [&] {
          EXPECT_NE(GetDokanApi().NotifyXAttrUpdate(mount.dokan_handle(),
                                                    dir_p.c_str()),
                    FALSE);
        },
        {{FILE_ACTION_MODIFIED, L"ea_dir"}}));
    const DWORD non_ea =
        FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
        FILE_NOTIFY_CHANGE_ATTRIBUTES | FILE_NOTIFY_CHANGE_SIZE |
        FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_LAST_ACCESS |
        FILE_NOTIFY_CHANGE_CREATION | FILE_NOTIFY_CHANGE_SECURITY;
    UniqueHandle other_watch = OpenWatchDir(mount.Path(L"watch"));
    ASSERT_TRUE(other_watch.valid()) << FormatWin32Error(::GetLastError());
    ASSERT_NO_FATAL_FAILURE(
        AssertNoNotify(other_watch.get(), /*subtree=*/false, non_ea,
                       GetTestConfig().negative_wait_ms, [&] {
                         EXPECT_NE(GetDokanApi().NotifyXAttrUpdate(
                                       mount.dokan_handle(), file_p.c_str()),
                                   FALSE);
                       }));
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

  const std::wstring d_old = mount.Path(L"watch\\d_old");
  const std::wstring d_new = mount.Path(L"watch\\d_new");
  ASSERT_NO_FATAL_FAILURE(assert_quiet(
      "file_watch_ignores_dir_rename", /*subtree=*/false,
      FILE_NOTIFY_CHANGE_FILE_NAME, [&] {
        EXPECT_NE(api.NotifyRename(inst, d_old.c_str(), d_new.c_str(),
                                   /*IsDirectory=*/TRUE,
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
  ExpectSingleNotifyRecord(dir_a.get(), a_guard.req.get(), timeout_ms,
                           FILE_ACTION_REMOVED, L"mv.txt", "dir_a watch");
  ExpectSingleNotifyRecord(dir_b.get(), b_guard.req.get(), timeout_ms,
                           FILE_ACTION_ADDED, L"mv2.txt", "dir_b watch");

  // Cross-directory directory move emits REMOVED then ADDED under DIR_NAME on
  // both subtree and separate parent watchers, and stays silent under
  // FILE_NAME.
  const std::wstring src_d = mount.Path(L"watch\\a\\sub_old");
  const std::wstring dst_d = mount.Path(L"watch\\b\\sub_new");
  UniqueHandle dir_a_dir = OpenWatchDir(mount.Path(L"watch\\a"));
  UniqueHandle dir_b_dir = OpenWatchDir(mount.Path(L"watch\\b"));
  ASSERT_TRUE(dir_a_dir.valid() && dir_b_dir.valid())
      << FormatWin32Error(::GetLastError());
  AsyncRequestGuard a_dir_guard{dir_a_dir.get(),
                                std::make_unique<AsyncRequest>(kNotifyBufSize)};
  AsyncRequestGuard b_dir_guard{dir_b_dir.get(),
                                std::make_unique<AsyncRequest>(kNotifyBufSize)};
  ASSERT_TRUE(a_dir_guard.req->valid() && b_dir_guard.req->valid());
  ASSERT_TRUE(ArmWatcher(a_dir_guard.req.get(), dir_a_dir.get(),
                         /*subtree=*/false, FILE_NOTIFY_CHANGE_DIR_NAME));
  ASSERT_TRUE(ArmWatcher(b_dir_guard.req.get(), dir_b_dir.get(),
                         /*subtree=*/false, FILE_NOTIFY_CHANGE_DIR_NAME));
  ASSERT_NO_FATAL_FAILURE(assert_quiet(
      "file_tree_ignores_cross_dir_dir_move", /*subtree=*/true,
      FILE_NOTIFY_CHANGE_FILE_NAME, [&] {
        ASSERT_NO_FATAL_FAILURE(AssertNotifySequence(
            tree_dir.get(), /*subtree=*/true, FILE_NOTIFY_CHANGE_DIR_NAME,
            timeout_ms,
            [&] {
              EXPECT_NE(api.NotifyRename(inst, src_d.c_str(), dst_d.c_str(),
                                         /*IsDirectory=*/TRUE,
                                         /*IsInSameDirectory=*/FALSE),
                        FALSE);
            },
            {{FILE_ACTION_REMOVED, L"a\\sub_old"},
             {FILE_ACTION_ADDED, L"b\\sub_new"}}));
      }));
  ExpectSingleNotifyRecord(dir_a_dir.get(), a_dir_guard.req.get(), timeout_ms,
                           FILE_ACTION_REMOVED, L"sub_old", "dir_a dir watch");
  ExpectSingleNotifyRecord(dir_b_dir.get(), b_dir_guard.req.get(), timeout_ms,
                           FILE_ACTION_ADDED, L"sub_new", "dir_b dir watch");
  a_dir_guard.CancelAndDrain();
  b_dir_guard.CancelAndDrain();
  dir_b_dir.reset();
  dir_a_dir.reset();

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
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const auto &api = GetDokanApi();
  const DOKAN_HANDLE inst = mount.dokan_handle();
  ASSERT_NE(inst, nullptr);
  const std::wstring pre = mount.Path(L"before.txt");
  if (api.NotifyCreate(inst, pre.c_str(), /*IsDirectory=*/FALSE) == FALSE) {
    RecordFatalSetupFailure();
    FAIL() << "Pre-unmount DokanNotifyCreate failed; NotifyHandle not ready";
  }
  ASSERT_TRUE(mount.UnmountKeepHandle(timeout_ms, &error)) << error;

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

  const size_t share_sep = unc_opt.rfind(L'\\');
  ASSERT_NE(share_sep, std::wstring::npos);
  const std::wstring unc_host_prefix = unc_opt.substr(0, share_sep);
  const std::wstring sibling_unc = unc_root + L"_other\\watch\\x.txt";
  const std::wstring sibling_ext = unc_ext_root + L"_other\\watch\\x.txt";
  const std::wstring diff_share_unc =
      L"\\" + unc_host_prefix + L"\\other_share\\watch\\x.txt";
  const std::wstring diff_share_ext =
      L"\\\\?\\UNC" + unc_host_prefix + L"\\other_share\\watch\\x.txt";
  ASSERT_NO_FATAL_FAILURE(
      AssertNoNotify(watch_h.get(), /*subtree=*/false, filter, neg_ms, [&] {
        EXPECT_EQ(api.NotifyCreate(inst, L"\\\\other_host\\share\\watch\\x.txt",
                                   FALSE),
                  FALSE);
        EXPECT_EQ(
            api.NotifyCreate(
                inst, L"\\\\?\\UNC\\other_host\\share\\watch\\x.txt", FALSE),
            FALSE);
        EXPECT_EQ(api.NotifyCreate(inst, sibling_unc.c_str(), FALSE), FALSE);
        EXPECT_EQ(api.NotifyCreate(inst, sibling_ext.c_str(), FALSE), FALSE);
        EXPECT_EQ(api.NotifyCreate(inst, diff_share_unc.c_str(), FALSE), FALSE);
        EXPECT_EQ(api.NotifyCreate(inst, diff_share_ext.c_str(), FALSE), FALSE);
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
  UniqueHandle name_watch = OpenWatchDir(mount.Path(L"watch"));
  ASSERT_TRUE(write_watch.valid() && stream_watch.valid() && name_watch.valid())
      << FormatWin32Error(::GetLastError());

  AsyncRequestGuard write_guard{write_watch.get(),
                                std::make_unique<AsyncRequest>(kNotifyBufSize)};
  AsyncRequestGuard stream_guard{
      stream_watch.get(), std::make_unique<AsyncRequest>(kNotifyBufSize)};
  AsyncRequestGuard name_guard{name_watch.get(),
                               std::make_unique<AsyncRequest>(kNotifyBufSize)};
  ASSERT_TRUE(write_guard.req->valid() && stream_guard.req->valid() &&
              name_guard.req->valid());
  ASSERT_TRUE(ArmWatcher(write_guard.req.get(), write_watch.get(),
                         /*subtree=*/false, FILE_NOTIFY_CHANGE_LAST_WRITE))
      << FormatWin32Error(::GetLastError());
  ASSERT_TRUE(ArmWatcher(stream_guard.req.get(), stream_watch.get(),
                         /*subtree=*/false, kNotifyChangeStreamWrite))
      << FormatWin32Error(::GetLastError());
  ASSERT_TRUE(
      ArmWatcher(name_guard.req.get(), name_watch.get(),
                 /*subtree=*/false,
                 kNotifyChangeStreamName | FILE_NOTIFY_CHANGE_FILE_NAME))
      << FormatWin32Error(::GetLastError());

  const std::wstring old_ads = mount.Path(L"watch\\host.txt:old");
  const std::wstring new_ads = mount.Path(L"watch\\host.txt:new");
  EXPECT_NE(GetDokanApi().NotifyRename(mount.dokan_handle(), old_ads.c_str(),
                                       new_ads.c_str(), /*IsDirectory=*/FALSE,
                                       /*IsInSameDirectory=*/TRUE),
            FALSE);

  const DWORD xfail_wait_ms = std::min<DWORD>(timeout_ms, kXfailNotifyWaitMs);
  const HANDLE pos_events[2] = {write_guard.req->event.get(),
                                stream_guard.req->event.get()};
  static_cast<void>(::WaitForMultipleObjects(2, pos_events, /*bWaitAll=*/TRUE,
                                             xfail_wait_ms));
  ExpectSingleNotifyRecord(write_watch.get(), write_guard.req.get(),
                           /*wait_ms=*/0, FILE_ACTION_MODIFIED, L"host.txt",
                           "host LAST_WRITE");
  ExpectSingleNotifyRecord(stream_watch.get(), stream_guard.req.get(),
                           /*wait_ms=*/0, kFileActionModifiedStream,
                           L"host.txt:new", "stream STREAM_WRITE");
  AssertPendingWatchSilent(
      name_watch.get(), name_guard.req.get(), GetTestConfig().negative_wait_ms,
      "Unexpected stream/file name notification on ADS rename");

  name_guard.CancelAndDrain();
  stream_guard.CancelAndDrain();
  write_guard.CancelAndDrain();
  name_watch.reset();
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
  const std::wstring notify_nt = KernelDeviceToNtPath(device_name);
  auto notify_h = OpenNtObject(notify_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE,
                               /*create_options=*/0);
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

bool OpenRawNotifyHandle(const std::wstring &mount_point, UniqueHandle *out,
                         std::string *error_out);

struct InvalidNotifyOutcomes {
  FsctlOutcome zero;
  FsctlOutcome odd;
  FsctlOutcome relative;
  FsctlOutcome relative_with_slash;
  FsctlOutcome one_byte;
  FsctlOutcome odd_rooted;
};

InvalidNotifyOutcomes SendInvalidNotifyPathEncodings(HANDLE notify_h,
                                                     DWORD timeout_ms) {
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
    return SendFsctlBounded(notify_h, FSCTL_NOTIFY_PATH, buf.data(),
                            static_cast<ULONG>(buf.size()), nullptr, 0,
                            timeout_ms);
  };
  InvalidNotifyOutcomes out;
  out.zero = send_raw(/*byte_len=*/0, nullptr, 0);
  const wchar_t odd_src[] = L"\\a";
  out.odd = send_raw(/*byte_len=*/3, odd_src, 3);
  const wchar_t rel_src[] = L"no_slash.txt";
  const USHORT rel_bytes =
      static_cast<USHORT>(std::wcslen(rel_src) * sizeof(wchar_t));
  out.relative = send_raw(rel_bytes, rel_src, rel_bytes);
  const wchar_t rel_slash_src[] = L"watch\\rel.txt";
  const USHORT rel_slash_bytes =
      static_cast<USHORT>(std::wcslen(rel_slash_src) * sizeof(wchar_t));
  out.relative_with_slash =
      send_raw(rel_slash_bytes, rel_slash_src, rel_slash_bytes);
  const wchar_t one_src[] = L"\\";
  out.one_byte = send_raw(/*byte_len=*/1, one_src, 1);
  const wchar_t odd_rooted_src[] = L"\\watch\\ab";
  const USHORT odd_rooted_bytes =
      static_cast<USHORT>(std::wcslen(odd_rooted_src) * sizeof(wchar_t) - 1u);
  out.odd_rooted = send_raw(odd_rooted_bytes, odd_rooted_src, odd_rooted_bytes);
  return out;
}

void ExpectArmedWatchAdded(HANDLE watch_h, AsyncRequest *req, DWORD wait_ms,
                           const std::wstring &expected_name,
                           const char *label) {
  ExpectSingleNotifyRecord(watch_h, req, wait_ms, FILE_ACTION_ADDED,
                           expected_name, label);
}

TEST(NotificationSuite,
     RawFsctlNotifyPathInvalidEncodingPreservesArmedWatchersAndLiveness) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;
  auto fs = ControllableFs::Create(L"NotifyEncLiveVol");
  fs->SeedDirectory(L"\\watch");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  UniqueHandle watch_h = OpenWatchDir(mount.Path(L"watch"));
  UniqueHandle root_watch = OpenWatchDir(mount.mount_point());
  ASSERT_TRUE(watch_h.valid() && root_watch.valid())
      << FormatWin32Error(::GetLastError());
  AsyncRequestGuard watch_guard{watch_h.get(),
                                std::make_unique<AsyncRequest>(kNotifyBufSize)};
  AsyncRequestGuard root_guard{root_watch.get(),
                               std::make_unique<AsyncRequest>(kNotifyBufSize)};
  ASSERT_TRUE(watch_guard.req->valid() && root_guard.req->valid());
  ASSERT_TRUE(ArmWatcher(watch_guard.req.get(), watch_h.get(),
                         /*subtree=*/false, FILE_NOTIFY_CHANGE_FILE_NAME))
      << FormatWin32Error(::GetLastError());
  ASSERT_TRUE(ArmWatcher(root_guard.req.get(), root_watch.get(),
                         /*subtree=*/true, FILE_NOTIFY_CHANGE_FILE_NAME))
      << FormatWin32Error(::GetLastError());

  UniqueHandle notify_h;
  ASSERT_TRUE(OpenRawNotifyHandle(mount.mount_point(), &notify_h, &error))
      << error;
  const InvalidNotifyOutcomes out =
      SendInvalidNotifyPathEncodings(notify_h.get(), timeout_ms);
  EXPECT_FALSE(out.zero.timed_out);
  EXPECT_FALSE(out.odd.timed_out);
  EXPECT_FALSE(out.relative.timed_out);
  EXPECT_FALSE(out.relative_with_slash.timed_out);
  EXPECT_FALSE(out.one_byte.timed_out);
  EXPECT_FALSE(out.odd_rooted.timed_out);

  // Neither watcher may spuriously wake or receive STATUS_NOTIFY_CLEANUP.
  EXPECT_EQ(::WaitForSingleObject(watch_guard.req->event.get(), neg_ms),
            WAIT_TIMEOUT);
  EXPECT_EQ(::WaitForSingleObject(root_guard.req->event.get(), neg_ms),
            WAIT_TIMEOUT);

  const std::wstring ok_path = mount.Path(L"watch\\still_alive.txt");
  ASSERT_NE(GetDokanApi().NotifyCreate(mount.dokan_handle(), ok_path.c_str(),
                                       /*IsDirectory=*/FALSE),
            FALSE);
  ExpectArmedWatchAdded(watch_h.get(), watch_guard.req.get(), timeout_ms,
                        L"still_alive.txt", "watch dir");
  ExpectArmedWatchAdded(root_watch.get(), root_guard.req.get(), timeout_ms,
                        L"watch\\still_alive.txt", "root subtree");

  root_guard.CancelAndDrain();
  watch_guard.CancelAndDrain();
  notify_h.reset();
  root_watch.reset();
  watch_h.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies FSCTL_NOTIFY_PATH rejects zero-length, 1-byte, odd-byte-length
// (including an odd-length path under \watch), and non-rooted paths (with and
// without backslashes) with STATUS_INVALID_PARAMETER (0 information bytes)
// without waking or tearing down an already-armed watcher.
TEST(NotificationSuite, RawFsctlNotifyPathRejectsInvalidPathEncoding) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;
  auto fs = ControllableFs::Create(L"NotifyEncVol");
  fs->SeedDirectory(L"\\watch");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  UniqueHandle watch_h = OpenWatchDir(mount.Path(L"watch"));
  ASSERT_TRUE(watch_h.valid()) << FormatWin32Error(::GetLastError());
  AsyncRequestGuard watch_guard{watch_h.get(),
                                std::make_unique<AsyncRequest>(kNotifyBufSize)};
  ASSERT_TRUE(watch_guard.req->valid());
  ASSERT_TRUE(ArmWatcher(watch_guard.req.get(), watch_h.get(),
                         /*subtree=*/false, FILE_NOTIFY_CHANGE_FILE_NAME))
      << FormatWin32Error(::GetLastError());

  UniqueHandle notify_h;
  ASSERT_TRUE(OpenRawNotifyHandle(mount.mount_point(), &notify_h, &error))
      << error;
  const InvalidNotifyOutcomes out =
      SendInvalidNotifyPathEncodings(notify_h.get(), timeout_ms);
  auto expect_invalid_param = [](const FsctlOutcome &res, const char *label) {
    EXPECT_FALSE(res.timed_out) << label;
    EXPECT_EQ(res.status, STATUS_INVALID_PARAMETER)
        << label << " returned " << FormatNtStatus(res.status);
    EXPECT_EQ(res.information, 0u) << label;
  };
  expect_invalid_param(out.zero, "zero-length path");
  expect_invalid_param(out.odd, "odd-length path");
  expect_invalid_param(out.relative, "non-rooted path");
  expect_invalid_param(out.relative_with_slash,
                       "non-rooted path containing backslash");
  expect_invalid_param(out.one_byte, "1-byte path");
  expect_invalid_param(out.odd_rooted, "odd-length watched-dir path");

  EXPECT_EQ(::WaitForSingleObject(watch_guard.req->event.get(), neg_ms),
            WAIT_TIMEOUT);

  watch_guard.CancelAndDrain();
  notify_h.reset();
  watch_h.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(NotificationSuite, DriveLetterMountAndUnmountBroadcasts) {
  RunDriveBroadcastCheck("fixed_drive", MountKind::kDriveLetter,
                         /*extra_options=*/0, /*unc_name=*/{},
                         /*expect_net=*/false,
                         BroadcastCheckMode::kDeviceChange);
}

TEST(NotificationSuite, MountManagerDriveMountAndUnmountBroadcasts) {
  RunDriveBroadcastCheck("mount_manager_drive", MountKind::kMountManagerDrive,
                         /*extra_options=*/0, /*unc_name=*/{},
                         /*expect_net=*/false,
                         BroadcastCheckMode::kDeviceChange);
}

TEST(NotificationSuite, NetworkDriveMountAndUnmountBroadcastsDbTfNet) {
  RunDriveBroadcastCheck("network_drive", MountKind::kDriveLetter,
                         DOKAN_OPTION_NETWORK, MakeUniqueUncName(L"bcast"),
                         /*expect_net=*/true,
                         BroadcastCheckMode::kDeviceChange);
}

TEST(NotificationSuite, DriveLetterMountAndUnmountShellBroadcasts) {
  RunDriveBroadcastCheck("fixed_drive_shell", MountKind::kDriveLetter,
                         /*extra_options=*/0, /*unc_name=*/{},
                         /*expect_net=*/false,
                         BroadcastCheckMode::kShellNotify);
}

TEST(NotificationSuite, MountManagerDriveMountAndUnmountShellBroadcasts) {
  RunDriveBroadcastCheck(
      "mount_manager_drive_shell", MountKind::kMountManagerDrive,
      /*extra_options=*/0, /*unc_name=*/{},
      /*expect_net=*/false, BroadcastCheckMode::kShellNotify);
}

TEST(NotificationSuite, NetworkDriveMountAndUnmountShellBroadcasts) {
  RunDriveBroadcastCheck("network_drive_shell", MountKind::kDriveLetter,
                         DOKAN_OPTION_NETWORK, MakeUniqueUncName(L"bcast_sh"),
                         /*expect_net=*/true, BroadcastCheckMode::kShellNotify);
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
  const DWORD quiet_ms = std::max<DWORD>(neg_ms, kBroadcastQuietFloorMs);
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
  EXPECT_FALSE(listener.WaitForCondition(has_new_broadcast, quiet_ms))
      << "Unexpected broadcast on junction mount (baseline_lines="
      << baseline_lines << "). Log:\n"
      << listener.ReadLog();

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  EXPECT_FALSE(listener.WaitForCondition(has_new_broadcast, quiet_ms))
      << "Unexpected broadcast on junction unmount (baseline_lines="
      << baseline_lines << "). Log:\n"
      << listener.ReadLog();
  StopListenerAndExpectClean(&listener);
}

struct StopSignal {
  std::atomic<bool> flag{false};
  UniqueHandle event;

  static std::shared_ptr<StopSignal> Create() {
    auto s = std::make_shared<StopSignal>();
    s->event.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                  /*bInitialState=*/FALSE, nullptr));
    return s;
  }

  bool valid() const noexcept { return event.valid(); }
  bool is_set() const noexcept { return flag.load(std::memory_order_acquire); }

  void Trigger() noexcept {
    flag.store(true, std::memory_order_release);
    if (event.valid()) {
      ::SetEvent(event.get());
    }
  }
};

// Signals a StopSignal on scope exit. Declare after ScopedWorker instances so
// early ASSERT unwinds unblock workers before joining.
struct StopSignalGuard {
  std::shared_ptr<StopSignal> signal;

  explicit StopSignalGuard(std::shared_ptr<StopSignal> target) noexcept
      : signal(std::move(target)) {}
  ~StopSignalGuard() {
    if (signal != nullptr) {
      signal->Trigger();
    }
  }

  StopSignalGuard(const StopSignalGuard &) = delete;
  StopSignalGuard &operator=(const StopSignalGuard &) = delete;
};

class ThreadSafeErrorLog {
 public:
  void Add(std::string msg) {
    ::AcquireSRWLockExclusive(&lock_);
    if (errors_.size() < kMaxErrors) {
      errors_.push_back(std::move(msg));
    }
    ++total_;
    ::ReleaseSRWLockExclusive(&lock_);
  }

  bool empty() {
    ::AcquireSRWLockShared(&lock_);
    const bool result = errors_.empty();
    ::ReleaseSRWLockShared(&lock_);
    return result;
  }

  std::string Format() {
    ::AcquireSRWLockShared(&lock_);
    std::string out;
    for (const auto &err : errors_) {
      if (!out.empty()) {
        out += "\n  ";
      }
      out += err;
    }
    if (total_ > errors_.size()) {
      out += "\n  ... (" + std::to_string(total_ - errors_.size()) + " more)";
    }
    ::ReleaseSRWLockShared(&lock_);
    return out;
  }

 private:
  static constexpr size_t kMaxErrors = 16;
  SRWLOCK lock_ = SRWLOCK_INIT;
  std::vector<std::string> errors_;
  size_t total_ = 0;
};

template <typename Pred>
bool WaitUntilCondition(ThreadSafeErrorLog *errors, ULONGLONG deadline,
                        const Pred &ready) {
  for (;;) {
    if (ready()) {
      return true;
    }
    if (!errors->empty() || ::GetTickCount64() >= deadline) {
      return false;
    }
    WaitBoundedMs(1);
  }
}

std::vector<uint8_t> BuildRawNotifyPayload(ULONG filter, ULONG action,
                                           std::wstring_view path) {
  const USHORT byte_len = static_cast<USHORT>(path.size() * sizeof(wchar_t));
  const size_t total =
      std::max<size_t>(sizeof(DOKAN_NOTIFY_PATH_INTERMEDIATE),
                       static_cast<size_t>(FIELD_OFFSET(
                           DOKAN_NOTIFY_PATH_INTERMEDIATE, Buffer)) +
                           byte_len);
  std::vector<uint8_t> buf(total, 0);
  auto *req = reinterpret_cast<PDOKAN_NOTIFY_PATH_INTERMEDIATE>(buf.data());
  req->CompletionFilter = filter;
  req->Action = action;
  req->Length = byte_len;
  if (byte_len > 0) {
    std::memcpy(req->Buffer, path.data(), byte_len);
  }
  return buf;
}

bool OpenRawNotifyHandle(const std::wstring &mount_point, UniqueHandle *out,
                         std::string *error_out) {
  std::wstring device_name;
  if (!FindActiveMountPoint(mount_point, &device_name, error_out)) {
    return false;
  }
  const std::wstring notify_nt = KernelDeviceToNtPath(device_name);
  auto opened = OpenNtObject(notify_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE,
                             /*create_options=*/0);
  if (!opened.ok()) {
    *error_out = "OpenNtObject(" + WideToUtf8(notify_nt) +
                 ") failed: " + FormatNtStatus(opened.status);
    return false;
  }
  *out = std::move(*opened.value);
  return true;
}

// Verifies raw FSCTL_NOTIFY_PATH on a pre-opened disk control handle fails with
// STATUS_NO_SUCH_DEVICE after unmount completes (independent of user-mode
// DokanInstance->NotifyHandle closure).
TEST(NotificationSuite, RawFsctlNotifyPathAfterUnmountReturnsNoSuchDevice) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"NotifyRawPostVol");
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  UniqueHandle raw_notify_h;
  if (!OpenRawNotifyHandle(mount.mount_point(), &raw_notify_h, &error)) {
    RecordFatalSetupFailure();
    FAIL() << error;
  }
  const auto payload = BuildRawNotifyPayload(
      FILE_NOTIFY_CHANGE_FILE_NAME, FILE_ACTION_ADDED, L"\\raw_probe.txt");
  const FsctlOutcome before = SendFsctlBounded(
      raw_notify_h.get(), FSCTL_NOTIFY_PATH, payload.data(),
      static_cast<ULONG>(payload.size()), nullptr, 0, timeout_ms);
  if (!before.succeeded_strict() || before.information != 0u) {
    RecordFatalSetupFailure();
    FAIL() << "Pre-unmount raw FSCTL_NOTIFY_PATH failed (timed_out="
           << before.timed_out << ", status=" << FormatNtStatus(before.status)
           << ", info=" << before.information << ")";
  }

  ASSERT_TRUE(mount.UnmountKeepHandle(timeout_ms, &error)) << error;
  const FsctlOutcome after = SendFsctlBounded(
      raw_notify_h.get(), FSCTL_NOTIFY_PATH, payload.data(),
      static_cast<ULONG>(payload.size()), nullptr, 0, timeout_ms);
  EXPECT_FALSE(after.timed_out);
  EXPECT_EQ(after.status, STATUS_NO_SUCH_DEVICE)
      << FormatNtStatus(after.status);
  EXPECT_EQ(after.information, 0u);

  raw_notify_h.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Reuses a single heap-allocated event and IO_STATUS_BLOCK across tight raw
// METHOD_BUFFERED FSCTL_NOTIFY_PATH race loops to avoid per-call event creation
// and input buffer copies. Abandons the state allocation if cancellation
// exceeds kCancelDrainTimeoutMs.
class ReusableFsctlSender {
 public:
  FsctlOutcome Send(HANDLE handle, ULONG fsctl_code, const void *in_buffer,
                    ULONG in_size, DWORD timeout_ms) {
    FsctlOutcome outcome;
    const auto &ntdll = fstest::core::Ntdll();
    if (ntdll.NtFsControlFile == nullptr) {
      outcome.status = STATUS_PROCEDURE_NOT_FOUND;
      return outcome;
    }
    if (state_ == nullptr) {
      auto next = std::make_unique<State>();
      next->event.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                       /*bInitialState=*/FALSE, nullptr));
      if (!next->event.valid()) {
        outcome.status = STATUS_INSUFFICIENT_RESOURCES;
        return outcome;
      }
      state_ = std::move(next);
    } else {
      ::ResetEvent(state_->event.get());
      state_->iosb = {};
    }
    const NTSTATUS st = ntdll.NtFsControlFile(
        handle, state_->event.get(), nullptr, &state_->iosb, &state_->iosb,
        fsctl_code, const_cast<void *>(in_buffer), in_size, nullptr, 0);
    if (st == STATUS_PENDING) {
      if (::WaitForSingleObject(state_->event.get(), timeout_ms) !=
          WAIT_OBJECT_0) {
        ::CancelIoEx(handle, reinterpret_cast<LPOVERLAPPED>(&state_->iosb));
        if (::WaitForSingleObject(state_->event.get(), kCancelDrainTimeoutMs) !=
            WAIT_OBJECT_0) {
          static_cast<void>(state_.release());
        }
        outcome.timed_out = true;
        outcome.status = STATUS_IO_TIMEOUT;
        return outcome;
      }
      outcome.status = state_->iosb.status;
      outcome.information = state_->iosb.information;
      return outcome;
    }
    outcome.status = st;
    outcome.information = state_->iosb.information;
    return outcome;
  }

 private:
  struct State {
    UniqueHandle event;
    fstest::nt::IoStatusBlock iosb{};
  };

  std::unique_ptr<State> state_;
};

bool IsExpectedUnmountNotifyStatus(NTSTATUS st) noexcept {
  return st == STATUS_SUCCESS || st == STATUS_NO_SUCH_DEVICE;
}

bool ArmWatcherRetryOverflow(AsyncRequest *req, HANDLE watch_h, bool subtree,
                             DWORD filter, bool *saw_overflow_out) {
  for (int attempt = 0; attempt < 8; ++attempt) {
    if (ArmWatcher(req, watch_h, subtree, filter)) {
      return true;
    }
    if (::GetLastError() != ERROR_NOTIFY_ENUM_DIR) {
      return false;
    }
    if (saw_overflow_out != nullptr) {
      *saw_overflow_out = true;
    }
  }
  ::SetLastError(ERROR_NOTIFY_ENUM_DIR);
  return false;
}

bool SendDokanNotifyStep(const DokanApi &api, DOKAN_HANDLE inst,
                         const std::wstring &path_a, const std::wstring &path_b,
                         const std::wstring &path_a_alt, int seq) {
  switch (seq % 5) {
    case 0:
      return api.NotifyCreate(inst, path_a.c_str(), /*IsDirectory=*/FALSE) !=
             FALSE;
    case 1:
      return api.NotifyUpdate(inst, path_b.c_str()) != FALSE;
    case 2:
      return api.NotifyDelete(inst, path_a.c_str(), /*IsDirectory=*/FALSE) !=
             FALSE;
    case 3:
      return api.NotifyRename(inst, path_a.c_str(), path_a_alt.c_str(),
                              /*IsDirectory=*/FALSE,
                              /*IsInSameDirectory=*/TRUE) != FALSE;
    default:
      return api.NotifyRename(inst, path_a.c_str(), path_b.c_str(),
                              /*IsDirectory=*/TRUE,
                              /*IsInSameDirectory=*/FALSE) != FALSE;
  }
}

constexpr uint32_t kActionMask1To5 =
    (1u << FILE_ACTION_ADDED) | (1u << FILE_ACTION_REMOVED) |
    (1u << FILE_ACTION_MODIFIED) | (1u << FILE_ACTION_RENAMED_OLD_NAME) |
    (1u << FILE_ACTION_RENAMED_NEW_NAME);

struct AllowedNotifySet {
  uint32_t action_mask = 0;
  std::vector<std::wstring> names;
};

bool ValidateNotifyRecordsAllowed(const std::vector<NotifyRecord> &records,
                                  const AllowedNotifySet &allowed,
                                  std::string *error_out) {
  for (const auto &rec : records) {
    if (rec.name.empty() || rec.name.find(L'\0') != std::wstring::npos ||
        rec.name.front() == L'\\') {
      *error_out =
          "Malformed FILE_NOTIFY_INFORMATION name: " + WideToUtf8(rec.name);
      return false;
    }
    if (rec.action >= 32u || (allowed.action_mask & (1u << rec.action)) == 0u) {
      *error_out = "Unexpected FILE_ACTION " + std::to_string(rec.action) +
                   " for " + WideToUtf8(rec.name);
      return false;
    }
    const bool matched = std::find(allowed.names.begin(), allowed.names.end(),
                                   rec.name) != allowed.names.end();
    if (!matched) {
      *error_out =
          "Unexpected FILE_NOTIFY_INFORMATION name: " + WideToUtf8(rec.name) +
          " (action=" + std::to_string(rec.action) + ")";
      return false;
    }
  }
  return true;
}

// Closes a watched directory handle while an overlapped ReadDirectoryChangesW
// may still be pending and waits for completion so the AsyncRequest buffer is
// never freed ahead of a late kernel write.
bool CloseWatchAndDrain(UniqueHandle *watch_h,
                        std::unique_ptr<AsyncRequest> *req, DWORD timeout_ms,
                        bool allow_cancelled, const AllowedNotifySet &allowed,
                        std::string *error_out) {
  watch_h->reset();
  if (*req == nullptr || !(*req)->pending) {
    return true;
  }
  const DWORD rc = ::WaitForSingleObject((*req)->event.get(), timeout_ms);
  if (rc != WAIT_OBJECT_0) {
    *error_out =
        "ReadDirectoryChangesW did not complete after CloseHandle "
        "(wait_rc=" +
        std::to_string(rc) + ")";
    // Intentionally leak AsyncRequest to avoid UAF on late kernel completion.
    static_cast<void>(req->release());
    return false;
  }
  (*req)->pending = false;
  const auto status = static_cast<NTSTATUS>((*req)->ov.Internal);
  const ULONG_PTR raw_bytes = (*req)->ov.InternalHigh;
  if (raw_bytes > (*req)->size()) {
    *error_out =
        "ReadDirectoryChangesW close completion exceeded buffer size "
        "(bytes=" +
        std::to_string(raw_bytes) + ")";
    return false;
  }
  if (status == STATUS_SUCCESS) {
    if (raw_bytes == 0) {
      *error_out =
          "ReadDirectoryChangesW close returned STATUS_SUCCESS with 0 bytes";
      return false;
    }
    std::vector<NotifyRecord> parsed;
    if (!TryParseNotifyRecords((*req)->bytes(), static_cast<DWORD>(raw_bytes),
                               &parsed, error_out)) {
      return false;
    }
    return ValidateNotifyRecordsAllowed(parsed, allowed, error_out);
  }
  if (status == STATUS_NOTIFY_ENUM_DIR || status == STATUS_NOTIFY_CLEANUP ||
      (allow_cancelled && status == STATUS_CANCELLED)) {
    if (raw_bytes != 0) {
      *error_out = "Expected 0 bytes for " + FormatNtStatus(status) + ", got " +
                   std::to_string(raw_bytes);
      return false;
    }
    return true;
  }
  *error_out = "Unexpected ReadDirectoryChangesW close completion status: " +
               FormatNtStatus(status);
  return false;
}

bool ValidateCompletedWatch(HANDLE watch_h, AsyncRequest *req,
                            const AllowedNotifySet &allowed,
                            std::string *error_out) {
  req->pending = false;
  DWORD bytes = 0;
  ::SetLastError(ERROR_SUCCESS);
  if (::GetOverlappedResult(watch_h, &req->ov, &bytes, /*bWait=*/FALSE) ==
      FALSE) {
    const DWORD err = ::GetLastError();
    if (err == ERROR_NOTIFY_ENUM_DIR) {
      if (bytes != 0 || req->ov.InternalHigh != 0) {
        *error_out = "ERROR_NOTIFY_ENUM_DIR returned non-zero bytes=" +
                     std::to_string(bytes) +
                     " info=" + std::to_string(req->ov.InternalHigh);
        return false;
      }
      return true;
    }
    *error_out = "GetOverlappedResult failed: " + FormatWin32Error(err);
    return false;
  }
  const auto status = static_cast<NTSTATUS>(req->ov.Internal);
  if (status == STATUS_NOTIFY_ENUM_DIR && bytes == 0) {
    return true;
  }
  if (status != STATUS_SUCCESS) {
    *error_out =
        "Unexpected watch completion status: " + FormatNtStatus(status) +
        " (bytes=" + std::to_string(bytes) + ")";
    return false;
  }
  if (bytes == 0) {
    *error_out = "Watch completed with STATUS_SUCCESS and 0 bytes";
    return false;
  }
  std::vector<NotifyRecord> parsed;
  if (!TryParseNotifyRecords(req->bytes(), bytes, &parsed, error_out)) {
    return false;
  }
  return ValidateNotifyRecordsAllowed(parsed, allowed, error_out);
}

bool ValidateQuietTeardownWatch(AsyncRequest *req, std::string *error_out) {
  req->pending = false;
  const auto status = static_cast<NTSTATUS>(req->ov.Internal);
  const ULONG_PTR bytes = req->ov.InternalHigh;
  if (status != STATUS_NOTIFY_CLEANUP || bytes != 0) {
    *error_out = "Unexpected quiet-watcher teardown completion: status=" +
                 FormatNtStatus(status) + ", bytes=" + std::to_string(bytes);
    return false;
  }
  return true;
}

void WaitForSentinelNotify(HANDLE watch_h, bool subtree, DWORD filter,
                           DOKAN_HANDLE inst, const std::wstring &trigger_path,
                           const std::wstring &expected_leaf,
                           const AllowedNotifySet &drain_allowed,
                           DWORD timeout_ms) {
  AsyncRequestGuard guard{watch_h,
                          std::make_unique<AsyncRequest>(kNotifyBufSize)};
  ASSERT_TRUE(guard.req->valid());
  ASSERT_TRUE(ArmWatcherRetryOverflow(guard.req.get(), watch_h, subtree, filter,
                                      nullptr))
      << FormatWin32Error(::GetLastError());

  // Flush and validate events already buffered during the preceding storm
  // before firing the sentinel notification.
  for (int drain = 0; drain < 64; ++drain) {
    if (::WaitForSingleObject(guard.req->event.get(), 0) != WAIT_OBJECT_0) {
      break;
    }
    std::string drain_err;
    ASSERT_TRUE(ValidateCompletedWatch(watch_h, guard.req.get(), drain_allowed,
                                       &drain_err))
        << "Pre-sentinel drain " << drain << ": " << drain_err;
    ASSERT_TRUE(ArmWatcherRetryOverflow(guard.req.get(), watch_h, subtree,
                                        filter, nullptr))
        << FormatWin32Error(::GetLastError());
  }

  ASSERT_NE(GetDokanApi().NotifyCreate(inst, trigger_path.c_str(),
                                       /*IsDirectory=*/FALSE),
            FALSE);

  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  bool found = false;
  bool retried_after_overflow = false;
  while (!found) {
    const ULONGLONG now = ::GetTickCount64();
    if (now >= deadline) {
      break;
    }
    const DWORD step =
        static_cast<DWORD>(std::min<ULONGLONG>(deadline - now, timeout_ms));
    if (::WaitForSingleObject(guard.req->event.get(), step) != WAIT_OBJECT_0) {
      break;
    }
    guard.req->pending = false;
    DWORD bytes = 0;
    bool overflow = false;
    ::SetLastError(ERROR_SUCCESS);
    if (::GetOverlappedResult(watch_h, &guard.req->ov, &bytes,
                              /*bWait=*/FALSE) == FALSE) {
      const DWORD err = ::GetLastError();
      ASSERT_EQ(err, static_cast<DWORD>(ERROR_NOTIFY_ENUM_DIR))
          << FormatWin32Error(err);
      EXPECT_EQ(bytes, 0u);
      EXPECT_EQ(guard.req->ov.InternalHigh, 0u);
      overflow = true;
    } else {
      const auto status = static_cast<NTSTATUS>(guard.req->ov.Internal);
      if (status == STATUS_NOTIFY_ENUM_DIR && bytes == 0) {
        overflow = true;
      } else {
        ASSERT_EQ(status, STATUS_SUCCESS)
            << "Unexpected sentinel watch status: " << FormatNtStatus(status);
        ASSERT_GT(bytes, 0u)
            << "Sentinel watch returned STATUS_SUCCESS with 0 bytes";
      }
    }
    if (overflow) {
      ASSERT_TRUE(ArmWatcherRetryOverflow(guard.req.get(), watch_h, subtree,
                                          filter, nullptr))
          << FormatWin32Error(::GetLastError());
      if (!retried_after_overflow) {
        retried_after_overflow = true;
        ASSERT_NE(GetDokanApi().NotifyCreate(inst, trigger_path.c_str(),
                                             /*IsDirectory=*/FALSE),
                  FALSE);
      }
      continue;
    }
    std::vector<NotifyRecord> records;
    ParseNotifyRecords(guard.req->bytes(), bytes, &records);
    for (const auto &rec : records) {
      if (rec.action == FILE_ACTION_ADDED && rec.name == expected_leaf) {
        found = true;
        break;
      }
    }
    if (!found) {
      bool sync_overflow = false;
      ASSERT_TRUE(ArmWatcherRetryOverflow(guard.req.get(), watch_h, subtree,
                                          filter, &sync_overflow))
          << FormatWin32Error(::GetLastError());
      if (sync_overflow && !retried_after_overflow) {
        retried_after_overflow = true;
        ASSERT_NE(GetDokanApi().NotifyCreate(inst, trigger_path.c_str(),
                                             /*IsDirectory=*/FALSE),
                  FALSE);
      }
    }
  }
  guard.CancelAndDrain();
  EXPECT_TRUE(found) << "Missing sentinel notification for "
                     << WideToUtf8(expected_leaf);
}

struct WatchEntrySpec {
  std::wstring rel_dir;
  bool subtree = false;
};

struct RenameRaceSpec {
  const char *label = "";
  std::wstring name_a;
  std::wstring name_b;
  std::vector<WatchEntrySpec> watches;
  std::wstring sentinel_stem;
  bool churn_watchers = false;
  bool prefix_sharing_sibling = false;
};

struct RenameRaceState {
  RenameRaceState(int parties, size_t watch_count)
      : barrier(std::make_shared<SyncBarrier>(parties)),
        stop(StopSignal::Create()) {
    watch_completions_by_idx.reserve(watch_count);
    for (size_t i = 0; i < watch_count; ++i) {
      watch_completions_by_idx.push_back(std::make_unique<std::atomic<int>>(0));
    }
  }

  std::shared_ptr<SyncBarrier> barrier;
  std::shared_ptr<StopSignal> stop;
  ThreadSafeErrorLog errors;
  std::atomic<int> renames{0};
  std::atomic<int> dokan_notifies{0};
  std::atomic<int> raw_notifies{0};
  std::atomic<int> raw_obj_name_invalid{0};
  std::atomic<int> raw_invalid_param{0};
  std::atomic<int> fs_ops{0};
  std::atomic<int> watch_completions{0};
  std::atomic<int> watch_churn_during_rename{0};
  std::atomic<int> watch_churn_closed{0};
  std::vector<std::unique_ptr<std::atomic<int>>> watch_completions_by_idx;
};

void RunWatcherPumpLoop(
    const std::shared_ptr<RenameRaceState> &st,
    const std::vector<std::shared_ptr<UniqueHandle>> &handles,
    const std::vector<bool> &subtrees,
    const std::vector<AllowedNotifySet> &allowed_per_watcher) {
  std::vector<std::unique_ptr<AsyncRequestGuard>> guards;
  guards.reserve(handles.size());
  for (size_t i = 0; i < handles.size(); ++i) {
    auto g = std::make_unique<AsyncRequestGuard>();
    g->handle = handles[i]->get();
    g->req = std::make_unique<AsyncRequest>(kNotifyBufSize);
    if (!g->req->valid()) {
      st->errors.Add("watcher AsyncRequest allocation failed");
    } else if (!ArmWatcher(g->req.get(), handles[i]->get(), subtrees[i],
                           kRaceFilterAll)) {
      st->errors.Add("initial ReadDirectoryChangesW failed: " +
                     FormatWin32Error(::GetLastError()));
    }
    guards.push_back(std::move(g));
  }
  if (!st->barrier->ArriveAndWait()) {
    return;
  }

  std::vector<HANDLE> waits;
  waits.reserve(guards.size() + 1);
  waits.push_back(st->stop->event.get());
  for (const auto &g : guards) {
    if (g->req != nullptr && g->req->valid()) {
      waits.push_back(g->req->event.get());
    }
  }
  auto sweep_ready = [&]() -> bool {
    for (size_t i = 0; i < guards.size(); ++i) {
      if (guards[i]->req == nullptr || !guards[i]->req->pending) {
        continue;
      }
      if (::WaitForSingleObject(guards[i]->req->event.get(), 0) !=
          WAIT_OBJECT_0) {
        continue;
      }
      st->watch_completions.fetch_add(1, std::memory_order_relaxed);
      st->watch_completions_by_idx[i]->fetch_add(1, std::memory_order_release);
      std::string err;
      if (!ValidateCompletedWatch(handles[i]->get(), guards[i]->req.get(),
                                  allowed_per_watcher[i], &err)) {
        st->errors.Add("watcher " + std::to_string(i) + ": " + err);
        return false;
      }
      if (!st->stop->is_set() &&
          !ArmWatcherRetryOverflow(guards[i]->req.get(), handles[i]->get(),
                                   subtrees[i], kRaceFilterAll, nullptr)) {
        st->errors.Add("watcher " + std::to_string(i) +
                       " re-arm failed: " + FormatWin32Error(::GetLastError()));
        return false;
      }
    }
    return true;
  };
  while (!st->stop->is_set()) {
    ::SetLastError(ERROR_SUCCESS);
    const DWORD rc = ::WaitForMultipleObjects(
        static_cast<DWORD>(waits.size()), waits.data(), /*bWaitAll=*/FALSE, 25);
    if (rc == WAIT_OBJECT_0) {
      break;
    }
    if (rc == WAIT_FAILED) {
      st->errors.Add("watcher WaitForMultipleObjects failed: " +
                     FormatWin32Error(::GetLastError()));
      return;
    }
    if (!sweep_ready()) {
      return;
    }
  }
  static_cast<void>(sweep_ready());
}

bool ArmMaybeCancelAndCloseWatch(UniqueHandle *watch_h, bool subtree,
                                 bool cancel, const AllowedNotifySet &allowed,
                                 DWORD timeout_ms, std::string *error_out) {
  auto req = std::make_unique<AsyncRequest>(kNotifyBufSize);
  if (!req->valid()) {
    *error_out = "churn AsyncRequest allocation failed";
    return false;
  }
  if (!ArmWatcher(req.get(), watch_h->get(), subtree, kRaceFilterAll)) {
    *error_out =
        "churn ArmWatcher failed: " + FormatWin32Error(::GetLastError());
    return false;
  }

  bool allow_cancelled = false;
  std::string cancel_error;
  if (cancel) {
    ::SetLastError(ERROR_SUCCESS);
    allow_cancelled = (::CancelIoEx(watch_h->get(), &req->ov) != FALSE);
    const DWORD cancel_err = allow_cancelled ? ERROR_SUCCESS : ::GetLastError();
    if (!allow_cancelled && cancel_err != ERROR_NOT_FOUND) {
      cancel_error = "churn CancelIoEx failed: " + FormatWin32Error(cancel_err);
    }
  }

  std::string drain_err;
  if (!CloseWatchAndDrain(watch_h, &req, timeout_ms, allow_cancelled, allowed,
                          &drain_err)) {
    *error_out = "churn " + drain_err;
    return false;
  }
  if (!cancel_error.empty()) {
    *error_out = std::move(cancel_error);
    return false;
  }
  return true;
}

// Repeatedly opens, arms, optionally cancels, and closes a watcher handle on
// the directory alternating between path_a and path_b, racing
// FsRtlNotifyFullChangeDirectory and FsRtlNotifyCleanup against DokanRenameFcb
// and concurrent FsRtlNotifyFullReportChange calls.
void RunWatchedDirChurnLoop(const std::shared_ptr<RenameRaceState> &st,
                            const std::wstring &path_a,
                            const std::wstring &path_b,
                            const AllowedNotifySet &flat_allowed,
                            const AllowedNotifySet &subtree_allowed,
                            DWORD timeout_ms) {
  if (!st->barrier->ArriveAndWait()) {
    return;
  }
  unsigned int seq = 0;
  int misses = 0;
  while (!st->stop->is_set()) {
    const int parity = st->renames.load(std::memory_order_acquire) + misses;
    const std::wstring &target = ((parity % 2) == 0) ? path_a : path_b;
    ::SetLastError(ERROR_SUCCESS);
    UniqueHandle h = OpenWatchDir(target);
    if (!h.valid()) {
      const DWORD err = ::GetLastError();
      if (err == ERROR_FILE_NOT_FOUND) {
        ++misses;
        continue;
      }
      st->errors.Add("churn OpenWatchDir failed: " + FormatWin32Error(err));
      return;
    }
    misses = 0;

    std::string step_err;
    const bool subtree = (seq & 1) != 0;
    const bool cancel = (seq & 2) != 0;
    const AllowedNotifySet &allowed = subtree ? subtree_allowed : flat_allowed;
    if (!ArmMaybeCancelAndCloseWatch(&h, subtree, cancel, allowed, timeout_ms,
                                     &step_err)) {
      st->errors.Add(step_err);
      return;
    }
    st->watch_churn_closed.fetch_add(1, std::memory_order_release);
    ++seq;
  }
}

void VerifyPostRaceSentinels(
    const RenameRaceSpec &spec, int completed_renames, const ScopedMount &mount,
    DOKAN_HANDLE inst,
    const std::vector<std::shared_ptr<UniqueHandle>> &watch_handles,
    const std::vector<bool> &watch_subtrees,
    const std::vector<AllowedNotifySet> &allowed_per_watcher,
    DWORD timeout_ms) {
  if ((completed_renames % 2) != 1) {
    return;
  }
  std::vector<std::wstring> prior_leaves;
  const DWORD neg_ms = GetTestConfig().negative_wait_ms;
  for (size_t i = 0; i < watch_handles.size(); ++i) {
    SCOPED_TRACE("watcher=" + std::to_string(i) + " (" +
                 WideToUtf8(spec.watches[i].rel_dir) +
                 ", subtree=" + (watch_subtrees[i] ? "true" : "false") + ")");
    AllowedNotifySet drain_allowed = allowed_per_watcher[i];
    for (const auto &prior_leaf : prior_leaves) {
      drain_allowed.names.push_back(prior_leaf);
    }
    const std::wstring leaf =
        spec.sentinel_stem + L"_" + std::to_wstring(i) + L".txt";
    const std::wstring sentinel_full = mount.Path(spec.name_b + L"\\" + leaf);
    EXPECT_NO_FATAL_FAILURE(
        WaitForSentinelNotify(watch_handles[i]->get(), watch_subtrees[i],
                              FILE_NOTIFY_CHANGE_FILE_NAME, inst, sentinel_full,
                              leaf, drain_allowed, timeout_ms));
    // Verify silence on the pre-rename directory name immediately after
    // draining watcher i (before iteration i + 1 emits another sentinel under
    // spec.name_b that FsRtl would buffer into disarmed sibling handles).
    const std::wstring stale_full = mount.Path(spec.name_a + L"\\stale_old_" +
                                               std::to_wstring(i) + L".txt");
    EXPECT_NO_FATAL_FAILURE(AssertNoNotify(
        watch_handles[i]->get(), watch_subtrees[i],
        FILE_NOTIFY_CHANGE_FILE_NAME, neg_ms, [&] {
          EXPECT_NE(GetDokanApi().NotifyCreate(inst, stale_full.c_str(),
                                               /*IsDirectory=*/FALSE),
                    FALSE);
        }));
    prior_leaves.push_back(leaf);
  }
}

void RunDirectoryRenameNotifyRace(const RenameRaceSpec &spec) {
  SCOPED_TRACE(spec.label);
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  // Round up to an odd count so the directory finishes on spec.name_b (not its
  // initial name) for the post-race sentinel checks.
  const int raw_target = GetTestConfig().rename_iters;
  const int target_renames =
      ((raw_target % 2) == 0) ? (raw_target + 1) : raw_target;
  // When prefix_sharing_sibling is set, share spec.name_b as a prefix (while
  // keeping components <= 255 chars and full paths under MAX_PATH) to exercise
  // sibling notifications and prefix-boundary isolation without opening any
  // descendant of the watched directory.
  std::wstring sib_file = L"sib_" + std::wstring(180, L's') + L".txt";
  std::wstring sib_dir = L"sib_dir";
  std::wstring sib_mut_rel =
      sib_dir + L"\\mut_" + std::wstring(120, L'm') + L"_";
  if (spec.prefix_sharing_sibling) {
    sib_file = spec.name_b + L"_sib.txt";
    sib_dir = spec.name_b + L"_s";
    sib_mut_rel = sib_dir + L"\\m_";
  }
  const std::wstring long_leaf = L"n_" + std::wstring(36, L'n') + L".txt";
  const std::wstring long_leaf_alt = L"m_" + std::wstring(36, L'm') + L".txt";

  auto fs = ControllableFs::Create(L"NotifyRenRace");
  fs->SeedDirectory(L"\\" + spec.name_a);
  fs->SeedDirectory(L"\\" + sib_dir);
  fs->SeedFile(L"\\" + sib_file, {'s'});

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  std::vector<std::shared_ptr<UniqueHandle>> watch_handles;
  std::vector<bool> watch_subtrees;
  for (const auto &w : spec.watches) {
    auto h =
        std::make_shared<UniqueHandle>(OpenWatchDir(mount.Path(w.rel_dir)));
    ASSERT_TRUE(h->valid())
        << WideToUtf8(w.rel_dir) << ": " << FormatWin32Error(::GetLastError());
    watch_handles.push_back(std::move(h));
    watch_subtrees.push_back(w.subtree);
  }

  auto rename_h = std::make_shared<UniqueHandle>(::CreateFileW(
      mount.Path(spec.name_a).c_str(), DELETE | SYNCHRONIZE, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  ASSERT_TRUE(rename_h->valid()) << FormatWin32Error(::GetLastError());

  auto sib_h = std::make_shared<UniqueHandle>(::CreateFileW(
      mount.Path(sib_file).c_str(), FILE_WRITE_ATTRIBUTES | SYNCHRONIZE,
      kShareAll, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(sib_h->valid()) << FormatWin32Error(::GetLastError());

  auto raw_notify_h1 = std::make_shared<UniqueHandle>();
  auto raw_notify_h2 = std::make_shared<UniqueHandle>();
  ASSERT_TRUE(
      OpenRawNotifyHandle(mount.mount_point(), raw_notify_h1.get(), &error))
      << error;
  ASSERT_TRUE(
      OpenRawNotifyHandle(mount.mount_point(), raw_notify_h2.get(), &error))
      << error;

  const std::wstring rel_a = spec.name_a + L"\\" + long_leaf;
  const std::wstring rel_b = spec.name_b + L"\\" + long_leaf;
  const std::wstring rel_a_alt = spec.name_a + L"\\" + long_leaf_alt;
  const std::wstring full_a = mount.Path(rel_a);
  const std::wstring full_b = mount.Path(rel_b);
  const std::wstring full_a_alt = mount.Path(rel_a_alt);
  const auto raw_a = BuildRawNotifyPayload(FILE_NOTIFY_CHANGE_FILE_NAME,
                                           FILE_ACTION_ADDED, L"\\" + rel_a);
  const auto raw_b = BuildRawNotifyPayload(FILE_NOTIFY_CHANGE_FILE_NAME,
                                           FILE_ACTION_ADDED, L"\\" + rel_b);
  const auto raw_b_direct =
      BuildRawNotifyPayload(FILE_NOTIFY_CHANGE_FILE_NAME, FILE_ACTION_ADDED,
                            L"\\" + spec.name_b + L"\\f.txt");
  // Deeper child under spec.name_b (no open descendant handle) exercises the
  // WatchTree prefix-plus-separator comparison and relative-name slicing path.
  const auto raw_b_nested =
      BuildRawNotifyPayload(FILE_NOTIFY_CHANGE_FILE_NAME, FILE_ACTION_ADDED,
                            L"\\" + spec.name_b + L"\\sub\\f.txt");
  const std::wstring nt_a =
      fstest::core::VerbatimToNtPath(mount.Path(spec.name_a));
  const std::wstring nt_b =
      fstest::core::VerbatimToNtPath(mount.Path(spec.name_b));
  const std::wstring sib_mut_prefix = mount.Path(sib_mut_rel);
  const DOKAN_HANDLE inst = mount.dokan_handle();
  const DWORD wall_cap_ms = std::min<DWORD>(timeout_ms / 2, kRaceWallCapMs);
  const DWORD drain_grace_ms = std::min<DWORD>(timeout_ms / 8, 1000);

  // 1 watcher + 1 renamer + 2 DokanNotify + 2 raw FSCTL + 1 FS mutator
  // (+ 1 optional watcher open/arm/close churn worker).
  const int worker_count = spec.churn_watchers ? 8 : 7;
  auto st =
      std::make_shared<RenameRaceState>(worker_count, spec.watches.size());
  ASSERT_TRUE(st->stop->valid());

  std::vector<ScopedWorker> workers;
  workers.reserve(static_cast<size_t>(worker_count));
  StopSignalGuard stop_guard{st->stop};
  BarrierAbortGuard barrier_guard{st->barrier};

  std::vector<AllowedNotifySet> allowed_per_watcher;
  allowed_per_watcher.reserve(spec.watches.size());
  for (const auto &w : spec.watches) {
    AllowedNotifySet allowed;
    allowed.action_mask = kActionMask1To5;
    allowed.names.push_back(long_leaf);
    allowed.names.push_back(long_leaf_alt);
    if (w.rel_dir == spec.name_a) {
      allowed.names.push_back(L"f.txt");
      if (w.subtree) {
        allowed.names.push_back(L"sub\\f.txt");
      }
    }
    allowed_per_watcher.push_back(std::move(allowed));
  }

  workers.emplace_back(timeout_ms);
  ASSERT_TRUE(workers.back().Start([st, watch_handles, watch_subtrees,
                                    allowed_per_watcher] {
    RunWatcherPumpLoop(st, watch_handles, watch_subtrees, allowed_per_watcher);
  }));

  const size_t watch_count = spec.watches.size();
  const bool churn_watchers = spec.churn_watchers;
  workers.emplace_back(timeout_ms);
  ASSERT_TRUE(workers.back().Start([st, rename_h, nt_a, nt_b, watch_count,
                                    churn_watchers, target_renames, wall_cap_ms,
                                    drain_grace_ms] {
    auto done = MakeScopeExit([&] { st->stop->Trigger(); });
    if (!st->barrier->ArriveAndWait()) {
      return;
    }
    const ULONGLONG deadline = ::GetTickCount64() + wall_cap_ms;
    for (int i = 0; i < target_renames && ::GetTickCount64() < deadline; ++i) {
      const std::wstring &dst = ((i % 2) == 0) ? nt_b : nt_a;
      const auto res =
          fstest::core::SetRenameInfo(rename_h->get(), dst, nullptr, false);
      if (!res.ok()) {
        st->errors.Add("SetRenameInfo iter=" + std::to_string(i) +
                       " failed: " + FormatNtStatus(res.status));
        return;
      }
      st->renames.fetch_add(1, std::memory_order_release);
    }
    st->watch_churn_during_rename.store(
        st->watch_churn_closed.load(std::memory_order_acquire),
        std::memory_order_relaxed);
    const ULONGLONG wait_deadline =
        std::max<ULONGLONG>(deadline, ::GetTickCount64() + drain_grace_ms);
    static_cast<void>(WaitUntilCondition(&st->errors, wait_deadline, [&] {
      if (st->dokan_notifies.load(std::memory_order_acquire) < 1 ||
          st->raw_notifies.load(std::memory_order_acquire) < 1 ||
          st->fs_ops.load(std::memory_order_acquire) < 1 ||
          (churn_watchers &&
           st->watch_churn_closed.load(std::memory_order_acquire) < 1)) {
        return false;
      }
      for (size_t i = 0; i < watch_count; ++i) {
        if (st->watch_completions_by_idx[i]->load(std::memory_order_acquire) <
            1) {
          return false;
        }
      }
      return true;
    }));
  }));

  for (int w = 0; w < 2; ++w) {
    workers.emplace_back(timeout_ms);
    ASSERT_TRUE(workers.back().Start([st, inst, full_a, full_b, full_a_alt, w] {
      if (!st->barrier->ArriveAndWait()) {
        return;
      }
      const auto &api = GetDokanApi();
      int seq = w;
      while (!st->stop->is_set()) {
        if (!SendDokanNotifyStep(api, inst, full_a, full_b, full_a_alt, seq)) {
          st->errors.Add("DokanNotify* failed at seq=" + std::to_string(seq) +
                         ": " + FormatWin32Error(::GetLastError()));
          return;
        }
        st->dokan_notifies.fetch_add(1, std::memory_order_release);
        ++seq;
      }
    }));
  }

  for (const auto &raw_h : {raw_notify_h1, raw_notify_h2}) {
    workers.emplace_back(timeout_ms);
    ASSERT_TRUE(workers.back().Start(
        [st, raw_h, raw_a, raw_b, raw_b_direct, raw_b_nested, timeout_ms] {
          if (!st->barrier->ArriveAndWait()) {
            return;
          }
          const std::array<const std::vector<uint8_t> *, 4> payloads = {
              &raw_b_direct, &raw_b, &raw_a, &raw_b_nested};
          ReusableFsctlSender sender;
          int seq = 0;
          while (!st->stop->is_set()) {
            const auto &payload =
                *payloads[static_cast<size_t>(seq) % payloads.size()];
            const FsctlOutcome out =
                sender.Send(raw_h->get(), FSCTL_NOTIFY_PATH, payload.data(),
                            static_cast<ULONG>(payload.size()), timeout_ms);
            if (out.timed_out) {
              st->errors.Add("raw FSCTL_NOTIFY_PATH timed out at seq=" +
                             std::to_string(seq));
              return;
            }
            if (out.status == STATUS_OBJECT_NAME_INVALID) {
              st->raw_obj_name_invalid.fetch_add(1, std::memory_order_relaxed);
            } else if (out.status == STATUS_INVALID_PARAMETER) {
              st->raw_invalid_param.fetch_add(1, std::memory_order_relaxed);
            } else if (out.status != STATUS_SUCCESS) {
              st->errors.Add("raw FSCTL_NOTIFY_PATH returned " +
                             FormatNtStatus(out.status));
              return;
            }
            st->raw_notifies.fetch_add(1, std::memory_order_release);
            ++seq;
          }
        }));
  }

  workers.emplace_back(timeout_ms);
  ASSERT_TRUE(workers.back().Start([st, sib_h, sib_mut_prefix] {
    if (!st->barrier->ArriveAndWait()) {
      return;
    }
    int seq = 0;
    while (!st->stop->is_set()) {
      FILE_BASIC_INFO basic{};
      basic.FileAttributes =
          ((seq % 2) == 0) ? FILE_ATTRIBUTE_ARCHIVE : FILE_ATTRIBUTE_NORMAL;
      if (::SetFileInformationByHandle(sib_h->get(), FileBasicInfo, &basic,
                                       sizeof(basic)) == FALSE) {
        st->errors.Add("SetFileInformationByHandle(FileBasicInfo) failed: " +
                       FormatWin32Error(::GetLastError()));
        return;
      }
      if ((seq % 4) == 0) {
        const std::wstring tmp = sib_mut_prefix + std::to_wstring(seq % 16);
        UniqueHandle f(::CreateFileW(
            tmp.c_str(), GENERIC_WRITE | DELETE, kShareAll, nullptr,
            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE,
            nullptr));
        if (!f.valid()) {
          st->errors.Add("sibling CreateFileW failed: " +
                         FormatWin32Error(::GetLastError()));
          return;
        }
      }
      st->fs_ops.fetch_add(1, std::memory_order_release);
      ++seq;
    }
  }));

  if (spec.churn_watchers) {
    const std::wstring dir_path_a = mount.Path(spec.name_a);
    const std::wstring dir_path_b = mount.Path(spec.name_b);
    const AllowedNotifySet churn_flat_allowed{
        kActionMask1To5, {long_leaf, long_leaf_alt, L"f.txt"}};
    AllowedNotifySet churn_subtree_allowed = churn_flat_allowed;
    churn_subtree_allowed.names.push_back(L"sub\\f.txt");
    workers.emplace_back(timeout_ms);
    ASSERT_TRUE(
        workers.back().Start([st, dir_path_a, dir_path_b, churn_flat_allowed,
                              churn_subtree_allowed, timeout_ms] {
          RunWatchedDirChurnLoop(st, dir_path_a, dir_path_b, churn_flat_allowed,
                                 churn_subtree_allowed, timeout_ms);
        }));
  }

  for (size_t i = 0; i < workers.size(); ++i) {
    ASSERT_TRUE(workers[i].Join(timeout_ms))
        << "worker " << i << " did not exit promptly";
  }

  int completed_renames = st->renames.load(std::memory_order_acquire);
  if (st->errors.empty() && completed_renames > 0 &&
      (completed_renames % 2) == 0) {
    const auto res =
        fstest::core::SetRenameInfo(rename_h->get(), nt_b, nullptr, false);
    if (res.ok()) {
      ++completed_renames;
    } else {
      st->errors.Add("final odd-parity SetRenameInfo failed: " +
                     FormatNtStatus(res.status));
    }
  }
  const int obj_invalid =
      st->raw_obj_name_invalid.load(std::memory_order_relaxed);
  const int inv_param = st->raw_invalid_param.load(std::memory_order_relaxed);
  std::printf(
      "[%s] renames=%d/%d dokan_notify=%d raw_notify=%d fs_ops=%d "
      "watch_done=%d churn_during_rename=%d churn_closed=%d "
      "obj_name_invalid=%d invalid_param=%d\n",
      spec.label, completed_renames, target_renames,
      st->dokan_notifies.load(std::memory_order_relaxed),
      st->raw_notifies.load(std::memory_order_relaxed),
      st->fs_ops.load(std::memory_order_relaxed),
      st->watch_completions.load(std::memory_order_relaxed),
      st->watch_churn_during_rename.load(std::memory_order_relaxed),
      st->watch_churn_closed.load(std::memory_order_relaxed), obj_invalid,
      inv_param);

  EXPECT_TRUE(st->errors.empty())
      << "Race failures:\n  " << st->errors.Format();
  EXPECT_GE(completed_renames, 1);
  EXPECT_GE(st->dokan_notifies.load(std::memory_order_relaxed), 1);
  EXPECT_GE(st->raw_notifies.load(std::memory_order_relaxed), 1);
  EXPECT_GE(st->fs_ops.load(std::memory_order_relaxed), 1);
  if (spec.churn_watchers) {
    EXPECT_GE(st->watch_churn_closed.load(std::memory_order_relaxed), 1);
  }
  for (size_t i = 0; i < spec.watches.size(); ++i) {
    EXPECT_GE(st->watch_completions_by_idx[i]->load(std::memory_order_relaxed),
              1)
        << "watcher " << i << " saw zero completions";
  }
  EXPECT_EQ(completed_renames % 2, 1)
      << "Expected race to finish on renamed directory "
      << WideToUtf8(spec.name_b);
  EXPECT_EQ(obj_invalid, 0)
      << "DokanNotifyReportChange0 returned STATUS_OBJECT_NAME_INVALID";
  EXPECT_EQ(inv_param, 0)
      << "DokanNotifyReportChange0 returned STATUS_INVALID_PARAMETER";

  VerifyPostRaceSentinels(spec, completed_renames, mount, inst, watch_handles,
                          watch_subtrees, allowed_per_watcher, timeout_ms);

  raw_notify_h2->reset();
  raw_notify_h1->reset();
  sib_h->reset();
  rename_h->reset();
  watch_handles.clear();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies that Vcb->DirNotifyNameLock serializes the uncopied &fcb->FileName
// pointer stored by FsRtlNotifyFullChangeDirectory (sys/directory.c) against
// DokanRenameFcb (sys/util/fcb.c) and subsequent DokanFree(oldFileName.Buffer)
// (sys/fileinfo.c) during concurrent DokanNotify*, raw FSCTL_NOTIFY_PATH, and
// filesystem metadata notifications, strictly rejecting torn relative names
// (#1544).
TEST(NotificationSuite, WatchedDirectoryRenameRacesConcurrentNotify) {
  RenameRaceSpec spec;
  spec.label = "WatchedDirectoryRenameRacesConcurrentNotify";
  // Share the short name as a prefix of the long name so a torn longer Length
  // paired with the shorter buffer passes the initial prefix comparison.
  spec.name_a = L"watch_a";
  spec.name_b = L"watch_a_" + std::wstring(180, L'b');
  spec.watches = {
      {L"watch_a", /*subtree=*/false},
      {L"watch_a", /*subtree=*/true},
  };
  spec.sentinel_stem = L"after_watch_rename";
  RunDirectoryRenameNotifyRace(spec);
}

// Alternates a watched directory (with zero open descendants) between a 1-char
// name and a 200-char prefix-sharing name while notifier workers report
// direct child events on both names (plus nested child events on the long
// name), the FS-mutator worker mutates prefix-sharing sibling paths, and a
// churn worker opens, arms, optionally cancels, and closes watchers on the
// renamed directory (#1544).
TEST(NotificationSuite, WatchedDirectoryRenameLongShortRacesSiblingNotify) {
  RenameRaceSpec spec;
  spec.label = "WatchedDirectoryRenameLongShortRacesSiblingNotify";
  spec.name_a = L"a";
  spec.name_b = L"a_" + std::wstring(198, L'b');
  spec.watches = {
      {L"a", /*subtree=*/false},
      {L"a", /*subtree=*/true},
  };
  spec.sentinel_stem = L"after_ls_rename";
  spec.churn_watchers = true;
  spec.prefix_sharing_sibling = true;
  RunDirectoryRenameNotifyRace(spec);
}

// Deterministically verifies that a single rename of a watched directory (with
// no open descendant handles) keeps both flat and recursive watchers delivering
// notifications under the new path.
TEST(NotificationSuite,
     WatchedDirectorySingleRenamePreservesSubtreeAndFlatWatchers) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"NotifySingleRen");
  fs->SeedDirectory(L"\\watch_old");
  fs->SeedDirectory(L"\\watch_old\\sub");

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  UniqueHandle flat_watch = OpenWatchDir(mount.Path(L"watch_old"));
  UniqueHandle tree_watch = OpenWatchDir(mount.Path(L"watch_old"));
  ASSERT_TRUE(flat_watch.valid() && tree_watch.valid())
      << FormatWin32Error(::GetLastError());

  AsyncRequestGuard flat_guard{flat_watch.get(),
                               std::make_unique<AsyncRequest>(kNotifyBufSize)};
  AsyncRequestGuard tree_guard{tree_watch.get(),
                               std::make_unique<AsyncRequest>(kNotifyBufSize)};
  ASSERT_TRUE(flat_guard.req->valid() && tree_guard.req->valid());
  ASSERT_TRUE(ArmWatcher(flat_guard.req.get(), flat_watch.get(),
                         /*subtree=*/false, FILE_NOTIFY_CHANGE_FILE_NAME))
      << FormatWin32Error(::GetLastError());
  ASSERT_TRUE(ArmWatcher(tree_guard.req.get(), tree_watch.get(),
                         /*subtree=*/true, FILE_NOTIFY_CHANGE_FILE_NAME))
      << FormatWin32Error(::GetLastError());

  UniqueHandle rename_h(::CreateFileW(
      mount.Path(L"watch_old").c_str(), DELETE | SYNCHRONIZE, kShareAll,
      nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  ASSERT_TRUE(rename_h.valid()) << FormatWin32Error(::GetLastError());
  const std::wstring nt_dst =
      fstest::core::VerbatimToNtPath(mount.Path(L"watch_new"));
  const auto res =
      fstest::core::SetRenameInfo(rename_h.get(), nt_dst, nullptr, false);
  rename_h.reset();
  ASSERT_EQ(res.status, STATUS_SUCCESS) << FormatNtStatus(res.status);

  ::SetLastError(ERROR_SUCCESS);
  EXPECT_EQ(::GetFileAttributesW(mount.Path(L"watch_old").c_str()),
            INVALID_FILE_ATTRIBUTES);
  EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_FILE_NOT_FOUND));
  EXPECT_NE(::GetFileAttributesW(mount.Path(L"watch_new").c_str()),
            INVALID_FILE_ATTRIBUTES);

  const std::wstring top_trigger = mount.Path(L"watch_new\\after_rename.txt");
  ASSERT_NE(
      GetDokanApi().NotifyCreate(mount.dokan_handle(), top_trigger.c_str(),
                                 /*IsDirectory=*/FALSE),
      FALSE);
  ExpectArmedWatchAdded(flat_watch.get(), flat_guard.req.get(), timeout_ms,
                        L"after_rename.txt", "flat watcher");
  ExpectArmedWatchAdded(tree_watch.get(), tree_guard.req.get(), timeout_ms,
                        L"after_rename.txt", "subtree watcher");

  flat_guard.CancelAndDrain();
  tree_guard.CancelAndDrain();

  const std::wstring nested_trigger =
      mount.Path(L"watch_new\\sub\\nested_after_rename.txt");
  ASSERT_NO_FATAL_FAILURE(AssertNotifySequence(
      tree_watch.get(), /*subtree=*/true, FILE_NOTIFY_CHANGE_FILE_NAME,
      timeout_ms,
      [&] {
        EXPECT_NE(GetDokanApi().NotifyCreate(mount.dokan_handle(),
                                             nested_trigger.c_str(),
                                             /*IsDirectory=*/FALSE),
                  FALSE);
      },
      {{FILE_ACTION_ADDED, L"sub\\nested_after_rename.txt"}}));

  const DWORD neg_ms = GetTestConfig().negative_wait_ms;
  const std::wstring stale_flat = mount.Path(L"watch_old\\stale_flat.txt");
  ASSERT_NO_FATAL_FAILURE(AssertNoNotify(
      flat_watch.get(), /*subtree=*/false, FILE_NOTIFY_CHANGE_FILE_NAME, neg_ms,
      [&] {
        EXPECT_NE(
            GetDokanApi().NotifyCreate(mount.dokan_handle(), stale_flat.c_str(),
                                       /*IsDirectory=*/FALSE),
            FALSE);
      }));
  const std::wstring stale_tree =
      mount.Path(L"watch_old\\sub\\stale_nested.txt");
  ASSERT_NO_FATAL_FAILURE(AssertNoNotify(
      tree_watch.get(), /*subtree=*/true, FILE_NOTIFY_CHANGE_FILE_NAME, neg_ms,
      [&] {
        EXPECT_NE(
            GetDokanApi().NotifyCreate(mount.dokan_handle(), stale_tree.c_str(),
                                       /*IsDirectory=*/FALSE),
            FALSE);
      }));

  tree_watch.reset();
  flat_watch.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Verifies NTFS [MS-FSA] 2.1.5.15.12 parity: renaming an ancestor directory
// while descendant directory watcher handles or a descendant file handle stay
// open must fail with STATUS_ACCESS_DENIED, leave the directory in place, and
// keep armed watchers delivering under the original path.
TEST(NotificationSuite, AncestorDirectoryRenameWithOpenDescendantRejected) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"NotifyAncDesc");
  fs->SeedDirectory(L"\\anc_a");
  fs->SeedDirectory(L"\\anc_a\\sub");
  fs->SeedDirectory(L"\\anc_file");
  fs->SeedDirectory(L"\\anc_file\\sub");
  fs->SeedFile(L"\\anc_file\\sub\\leaf.txt", {'l'});

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  {
    SCOPED_TRACE("open_descendant_watchers");
    UniqueHandle anc_watch = OpenWatchDir(mount.Path(L"anc_a"));
    UniqueHandle sub_flat = OpenWatchDir(mount.Path(L"anc_a\\sub"));
    UniqueHandle sub_tree = OpenWatchDir(mount.Path(L"anc_a\\sub"));
    ASSERT_TRUE(anc_watch.valid() && sub_flat.valid() && sub_tree.valid())
        << FormatWin32Error(::GetLastError());

    AsyncRequestGuard anc_guard{anc_watch.get(),
                                std::make_unique<AsyncRequest>(kNotifyBufSize)};
    AsyncRequestGuard flat_guard{
        sub_flat.get(), std::make_unique<AsyncRequest>(kNotifyBufSize)};
    AsyncRequestGuard tree_guard{
        sub_tree.get(), std::make_unique<AsyncRequest>(kNotifyBufSize)};
    ASSERT_TRUE(anc_guard.req->valid() && flat_guard.req->valid() &&
                tree_guard.req->valid());
    ASSERT_TRUE(ArmWatcher(anc_guard.req.get(), anc_watch.get(),
                           /*subtree=*/true, FILE_NOTIFY_CHANGE_FILE_NAME))
        << FormatWin32Error(::GetLastError());
    ASSERT_TRUE(ArmWatcher(flat_guard.req.get(), sub_flat.get(),
                           /*subtree=*/false, FILE_NOTIFY_CHANGE_FILE_NAME))
        << FormatWin32Error(::GetLastError());
    ASSERT_TRUE(ArmWatcher(tree_guard.req.get(), sub_tree.get(),
                           /*subtree=*/true, FILE_NOTIFY_CHANGE_FILE_NAME))
        << FormatWin32Error(::GetLastError());

    UniqueHandle rename_h(::CreateFileW(
        mount.Path(L"anc_a").c_str(), DELETE | SYNCHRONIZE, kShareAll, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    ASSERT_TRUE(rename_h.valid()) << FormatWin32Error(::GetLastError());
    const std::wstring nt_dst =
        fstest::core::VerbatimToNtPath(mount.Path(L"anc_renamed"));
    const auto res =
        fstest::core::SetRenameInfo(rename_h.get(), nt_dst, nullptr, false);
    EXPECT_EQ(res.status, STATUS_ACCESS_DENIED) << FormatNtStatus(res.status);
    rename_h.reset();

    if (res.status == STATUS_ACCESS_DENIED) {
      EXPECT_NE(::GetFileAttributesW(mount.Path(L"anc_a").c_str()),
                INVALID_FILE_ATTRIBUTES);
      EXPECT_EQ(::GetFileAttributesW(mount.Path(L"anc_renamed").c_str()),
                INVALID_FILE_ATTRIBUTES);
      EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_FILE_NOT_FOUND));
      const std::wstring trigger =
          mount.Path(L"anc_a\\sub\\after_rejected_rename.txt");
      ASSERT_NE(
          GetDokanApi().NotifyCreate(mount.dokan_handle(), trigger.c_str(),
                                     /*IsDirectory=*/FALSE),
          FALSE);
      ExpectArmedWatchAdded(anc_watch.get(), anc_guard.req.get(), timeout_ms,
                            L"sub\\after_rejected_rename.txt",
                            "ancestor subtree watcher");
      ExpectArmedWatchAdded(sub_flat.get(), flat_guard.req.get(), timeout_ms,
                            L"after_rejected_rename.txt",
                            "descendant flat watcher");
      ExpectArmedWatchAdded(sub_tree.get(), tree_guard.req.get(), timeout_ms,
                            L"after_rejected_rename.txt",
                            "descendant subtree watcher");
    }

    tree_guard.CancelAndDrain();
    flat_guard.CancelAndDrain();
    anc_guard.CancelAndDrain();
  }

  {
    SCOPED_TRACE("open_descendant_file");
    UniqueHandle leaf_h(
        ::CreateFileW(mount.Path(L"anc_file\\sub\\leaf.txt").c_str(),
                      FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll, nullptr,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    ASSERT_TRUE(leaf_h.valid()) << FormatWin32Error(::GetLastError());
    UniqueHandle rename_h(::CreateFileW(
        mount.Path(L"anc_file").c_str(), DELETE | SYNCHRONIZE, kShareAll,
        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    ASSERT_TRUE(rename_h.valid()) << FormatWin32Error(::GetLastError());
    const std::wstring nt_dst =
        fstest::core::VerbatimToNtPath(mount.Path(L"anc_file_renamed"));
    const auto res =
        fstest::core::SetRenameInfo(rename_h.get(), nt_dst, nullptr, false);
    EXPECT_EQ(res.status, STATUS_ACCESS_DENIED) << FormatNtStatus(res.status);
    if (res.status == STATUS_ACCESS_DENIED) {
      EXPECT_NE(::GetFileAttributesW(mount.Path(L"anc_file").c_str()),
                INVALID_FILE_ATTRIBUTES);
      EXPECT_EQ(::GetFileAttributesW(mount.Path(L"anc_file_renamed").c_str()),
                INVALID_FILE_ATTRIBUTES);
      EXPECT_EQ(::GetLastError(), static_cast<DWORD>(ERROR_FILE_NOT_FOUND));
    }
  }

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

// Races tight watcher open/arm/close churn (FsRtlNotifyCleanup in
// DokanDispatchCleanup, sys/cleanup.c) against concurrent DokanNotify*, raw
// FSCTL_NOTIFY_PATH, and attribute mutations while verifying a sibling watcher
// remains functional.
TEST(NotificationSuite, NotifyReportingRacesWatcherHandleClose) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const int close_iters = std::min(GetTestConfig().iterations, 100);
  const DWORD wall_cap_ms = std::min<DWORD>(timeout_ms / 2, kRaceWallCapMs);

  auto fs = ControllableFs::Create(L"NotifyCloseWatch");
  fs->SeedDirectory(L"\\watch");
  fs->SeedDirectory(L"\\sibling");
  fs->SeedFile(L"\\watch\\attr.txt", {'a'});

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  UniqueHandle sibling_watch = OpenWatchDir(mount.Path(L"sibling"));
  ASSERT_TRUE(sibling_watch.valid()) << FormatWin32Error(::GetLastError());
  AsyncRequestGuard sibling_guard{
      sibling_watch.get(), std::make_unique<AsyncRequest>(kNotifyBufSize)};
  ASSERT_TRUE(sibling_guard.req->valid());
  ASSERT_TRUE(ArmWatcher(sibling_guard.req.get(), sibling_watch.get(),
                         /*subtree=*/false, FILE_NOTIFY_CHANGE_FILE_NAME))
      << FormatWin32Error(::GetLastError());

  auto attr_h = std::make_shared<UniqueHandle>(
      ::CreateFileW(mount.Path(L"watch\\attr.txt").c_str(),
                    FILE_WRITE_ATTRIBUTES | SYNCHRONIZE, kShareAll, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  ASSERT_TRUE(attr_h->valid()) << FormatWin32Error(::GetLastError());

  auto raw_notify_h = std::make_shared<UniqueHandle>();
  ASSERT_TRUE(
      OpenRawNotifyHandle(mount.mount_point(), raw_notify_h.get(), &error))
      << error;

  const std::wstring watch_path = mount.Path(L"watch");
  const std::wstring p_a = mount.Path(L"watch\\close_a.txt");
  const std::wstring p_b = mount.Path(L"watch\\close_b.txt");
  const std::wstring p_alt = mount.Path(L"watch\\close_alt.txt");
  const auto raw_payload = BuildRawNotifyPayload(
      FILE_NOTIFY_CHANGE_FILE_NAME, FILE_ACTION_ADDED, L"\\watch\\raw_c.txt");
  const DOKAN_HANDLE inst = mount.dokan_handle();

  constexpr int kChurnWorkers = 2;
  auto barrier = std::make_shared<SyncBarrier>(kChurnWorkers + 3);
  auto stop = StopSignal::Create();
  ASSERT_TRUE(stop->valid());
  struct CloseRaceCounts {
    std::array<std::atomic<int>, kChurnWorkers> closed_per_worker{};
    std::atomic<int> dokan_notifies{0};
    std::atomic<int> raw_notifies{0};
    std::atomic<int> attr_ops{0};
  };
  auto remaining_churners = std::make_shared<std::atomic<int>>(kChurnWorkers);
  auto counts = std::make_shared<CloseRaceCounts>();
  auto errors = std::make_shared<ThreadSafeErrorLog>();

  std::vector<ScopedWorker> workers;
  workers.reserve(kChurnWorkers + 3);
  StopSignalGuard stop_guard{stop};
  BarrierAbortGuard barrier_guard{barrier};

  const AllowedNotifySet close_allowed{
      kActionMask1To5,
      {L"close_a.txt", L"close_b.txt", L"close_alt.txt", L"raw_c.txt",
       L"attr.txt"}};
  for (int w = 0; w < kChurnWorkers; ++w) {
    workers.emplace_back(timeout_ms);
    ASSERT_TRUE(workers.back().Start([barrier, stop, remaining_churners, counts,
                                      errors, watch_path, close_allowed,
                                      close_iters, wall_cap_ms, timeout_ms, w] {
      bool passed_barrier = false;
      ULONGLONG deadline = 0;
      auto finish = MakeScopeExit([&] {
        if (remaining_churners->fetch_sub(1, std::memory_order_acq_rel) == 1) {
          if (passed_barrier && errors->empty()) {
            static_cast<void>(WaitUntilCondition(errors.get(), deadline, [&] {
              return counts->dokan_notifies.load(std::memory_order_acquire) >=
                         1 &&
                     counts->raw_notifies.load(std::memory_order_acquire) >=
                         1 &&
                     counts->attr_ops.load(std::memory_order_acquire) >= 1;
            }));
          }
          stop->Trigger();
        }
      });
      if (!barrier->ArriveAndWait()) {
        return;
      }
      passed_barrier = true;
      deadline = ::GetTickCount64() + wall_cap_ms;
      for (int i = 0; i < close_iters && ::GetTickCount64() < deadline; ++i) {
        UniqueHandle h = OpenWatchDir(watch_path);
        if (!h.valid()) {
          errors->Add("OpenWatchDir failed: " +
                      FormatWin32Error(::GetLastError()));
          return;
        }
        auto req = std::make_unique<AsyncRequest>(kNotifyBufSize);
        if (!req->valid()) {
          errors->Add("AsyncRequest allocation failed");
          return;
        }
        const bool subtree = ((i + w) % 2) != 0;
        if (!ArmWatcher(req.get(), h.get(), subtree, kRaceFilterAll)) {
          errors->Add("ArmWatcher failed: " +
                      FormatWin32Error(::GetLastError()));
          return;
        }
        const bool canceled = (i % 2) == 0;
        bool allow_cancelled = false;
        bool cancel_failed = false;
        if (canceled) {
          ::SetLastError(ERROR_SUCCESS);
          allow_cancelled = (::CancelIoEx(h.get(), &req->ov) != FALSE);
          const DWORD cancel_err =
              allow_cancelled ? ERROR_SUCCESS : ::GetLastError();
          if (!allow_cancelled && cancel_err != ERROR_NOT_FOUND) {
            errors->Add("CancelIoEx failed: " + FormatWin32Error(cancel_err));
            cancel_failed = true;
          }
        }
        std::string drain_err;
        if (!CloseWatchAndDrain(&h, &req, timeout_ms, allow_cancelled,
                                close_allowed, &drain_err)) {
          errors->Add(drain_err);
          return;
        }
        if (cancel_failed) {
          return;
        }
        counts->closed_per_worker[static_cast<size_t>(w)].fetch_add(
            1, std::memory_order_relaxed);
      }
    }));
  }

  workers.emplace_back(timeout_ms);
  ASSERT_TRUE(workers.back().Start(
      [barrier, stop, counts, errors, inst, p_a, p_b, p_alt] {
        if (!barrier->ArriveAndWait()) {
          return;
        }
        const auto &api = GetDokanApi();
        int seq = 0;
        while (!stop->is_set()) {
          if (!SendDokanNotifyStep(api, inst, p_a, p_b, p_alt, seq)) {
            errors->Add("DokanNotify* failed: " +
                        FormatWin32Error(::GetLastError()));
            return;
          }
          counts->dokan_notifies.fetch_add(1, std::memory_order_release);
          ++seq;
        }
      }));

  workers.emplace_back(timeout_ms);
  ASSERT_TRUE(workers.back().Start(
      [barrier, stop, counts, errors, raw_notify_h, raw_payload, timeout_ms] {
        if (!barrier->ArriveAndWait()) {
          return;
        }
        ReusableFsctlSender sender;
        while (!stop->is_set()) {
          const FsctlOutcome out = sender.Send(
              raw_notify_h->get(), FSCTL_NOTIFY_PATH, raw_payload.data(),
              static_cast<ULONG>(raw_payload.size()), timeout_ms);
          if (out.timed_out || out.status != STATUS_SUCCESS) {
            errors->Add("raw FSCTL_NOTIFY_PATH failed (timed_out=" +
                        std::to_string(out.timed_out) +
                        ", status=" + FormatNtStatus(out.status) + ")");
            return;
          }
          counts->raw_notifies.fetch_add(1, std::memory_order_release);
        }
      }));

  workers.emplace_back(timeout_ms);
  ASSERT_TRUE(workers.back().Start([barrier, stop, counts, errors, attr_h] {
    if (!barrier->ArriveAndWait()) {
      return;
    }
    int seq = 0;
    while (!stop->is_set()) {
      FILE_BASIC_INFO basic{};
      basic.FileAttributes =
          ((seq % 2) == 0) ? FILE_ATTRIBUTE_ARCHIVE : FILE_ATTRIBUTE_NORMAL;
      if (::SetFileInformationByHandle(attr_h->get(), FileBasicInfo, &basic,
                                       sizeof(basic)) == FALSE) {
        errors->Add("SetFileInformationByHandle failed: " +
                    FormatWin32Error(::GetLastError()));
        return;
      }
      counts->attr_ops.fetch_add(1, std::memory_order_release);
      ++seq;
    }
  }));

  for (size_t i = 0; i < workers.size(); ++i) {
    ASSERT_TRUE(workers[i].Join(timeout_ms))
        << "worker " << i << " did not exit promptly";
  }
  EXPECT_TRUE(errors->empty())
      << "Close-race failures:\n  " << errors->Format();
  for (int w = 0; w < kChurnWorkers; ++w) {
    EXPECT_GE(counts->closed_per_worker[static_cast<size_t>(w)].load(
                  std::memory_order_relaxed),
              1)
        << "churn worker " << w << " completed zero iterations";
  }
  EXPECT_GE(counts->dokan_notifies.load(std::memory_order_relaxed), 1);
  EXPECT_GE(counts->raw_notifies.load(std::memory_order_relaxed), 1);
  EXPECT_GE(counts->attr_ops.load(std::memory_order_relaxed), 1);

  const std::wstring sentinel = mount.Path(L"sibling\\after_close_race.txt");
  EXPECT_NE(
      GetDokanApi().NotifyCreate(inst, sentinel.c_str(), /*IsDirectory=*/FALSE),
      FALSE);
  ASSERT_NO_FATAL_FAILURE(ExpectArmedWatchAdded(
      sibling_watch.get(), sibling_guard.req.get(), timeout_ms,
      L"after_close_race.txt", "sibling watcher"));

  sibling_guard.CancelAndDrain();
  sibling_watch.reset();
  raw_notify_h->reset();
  attr_h->reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

struct TeardownRaceCounts {
  std::atomic<int> raw_calls{0};
  std::atomic<int> dokan_calls{0};
  std::atomic<int> watch_armed{0};
};

bool WaitForTeardownWorkersActive(const TeardownRaceCounts &counts,
                                  bool require_dokan,
                                  ThreadSafeErrorLog *errors,
                                  DWORD max_wait_ms) {
  const ULONGLONG deadline = ::GetTickCount64() + max_wait_ms;
  return WaitUntilCondition(errors, deadline, [&] {
    const bool raw_ok = counts.raw_calls.load(std::memory_order_acquire) >= 1;
    const bool dokan_ok = !require_dokan || counts.dokan_calls.load(
                                                std::memory_order_acquire) >= 1;
    const bool watch_ok =
        counts.watch_armed.load(std::memory_order_acquire) >= 1;
    return raw_ok && dokan_ok && watch_ok;
  });
}

DWORD NoSuchDeviceWin32Error() noexcept {
  static const DWORD kMapped = []() noexcept -> DWORD {
    const auto &ntdll = fstest::core::Ntdll();
    return (ntdll.RtlNtStatusToDosError != nullptr)
               ? static_cast<DWORD>(
                     ntdll.RtlNtStatusToDosError(STATUS_NO_SUCH_DEVICE))
               : static_cast<DWORD>(ERROR_NO_SUCH_DEVICE);
  }();
  return kMapped;
}

bool IsAllowedTeardownOpenError(DWORD err) noexcept {
  // STATUS_NO_SUCH_DEVICE (sys/dispatch.c, sys/create.c; mapped via
  // RtlNtStatusToDosError because older Windows releases such as Server
  // 2016/2019 translate it to ERROR_FILE_NOT_FOUND rather than
  // ERROR_NO_SUCH_DEVICE), STATUS_DEVICE_DOES_NOT_EXIST (ERROR_DEV_NOT_EXIST)
  // returned by IopCheckVpbMounted / IopMountVolume once VPB_MOUNTED is
  // cleared and VPB_REMOVE_PENDING is set, removed mount point symlink, or
  // STATUS_CANCELLED for a create queued right before teardown.
  return err == NoSuchDeviceWin32Error() ||
         err == static_cast<DWORD>(ERROR_DEV_NOT_EXIST) ||
         err == static_cast<DWORD>(ERROR_PATH_NOT_FOUND) ||
         err == static_cast<DWORD>(ERROR_OPERATION_ABORTED);
}

bool IsAllowedTeardownArmError(DWORD err) noexcept {
  // STATUS_NO_SUCH_DEVICE (sys/dispatch.c, mapped via RtlNtStatusToDosError) or
  // STATUS_INVALID_PARAMETER when IsUnmountPendingVcb flips between dispatch
  // and DokanCheckCCB (sys/directory.c, sys/dokan.c).
  return err == NoSuchDeviceWin32Error() ||
         err == static_cast<DWORD>(ERROR_INVALID_PARAMETER);
}

void RunRawNotifyTeardownLoop(
    const std::shared_ptr<SyncBarrier> &barrier,
    const std::shared_ptr<StopSignal> &stop,
    const std::shared_ptr<std::atomic<bool>> &teardown_started,
    const std::shared_ptr<ThreadSafeErrorLog> &errors,
    const std::shared_ptr<TeardownRaceCounts> &counts,
    const std::shared_ptr<UniqueHandle> &raw_h,
    const std::vector<uint8_t> &raw_payload, DWORD timeout_ms) {
  if (!barrier->ArriveAndWait()) {
    return;
  }
  ReusableFsctlSender sender;
  while (!stop->is_set()) {
    const FsctlOutcome out =
        sender.Send(raw_h->get(), FSCTL_NOTIFY_PATH, raw_payload.data(),
                    static_cast<ULONG>(raw_payload.size()), timeout_ms);
    if (out.timed_out) {
      errors->Add("raw FSCTL_NOTIFY_PATH timed out during teardown");
      return;
    }
    const bool in_teardown = teardown_started->load(std::memory_order_acquire);
    const bool status_ok = in_teardown
                               ? IsExpectedUnmountNotifyStatus(out.status)
                               : (out.status == STATUS_SUCCESS);
    if (!status_ok) {
      errors->Add(std::string("raw FSCTL_NOTIFY_PATH unexpected ") +
                  (in_teardown ? "teardown " : "pre-teardown ") +
                  "status: " + FormatNtStatus(out.status));
      return;
    }
    if (out.information != 0) {
      errors->Add("raw FSCTL_NOTIFY_PATH returned non-zero information: " +
                  std::to_string(out.information) +
                  " (status=" + FormatNtStatus(out.status) + ")");
      return;
    }
    counts->raw_calls.fetch_add(1, std::memory_order_release);
  }
}

void RunWatchChurnTeardownLoop(
    const std::shared_ptr<SyncBarrier> &barrier,
    const std::shared_ptr<StopSignal> &stop,
    const std::shared_ptr<std::atomic<bool>> &teardown_started,
    const std::shared_ptr<ThreadSafeErrorLog> &errors,
    const std::shared_ptr<TeardownRaceCounts> &counts,
    const std::wstring &watch_path, const AllowedNotifySet &allowed,
    DWORD timeout_ms, int seed) {
  if (!barrier->ArriveAndWait()) {
    return;
  }
  int seq = seed;
  while (!stop->is_set()) {
    ::SetLastError(ERROR_SUCCESS);
    UniqueHandle h = OpenWatchDir(watch_path);
    if (!h.valid()) {
      const DWORD err = ::GetLastError();
      const bool in_teardown =
          teardown_started->load(std::memory_order_acquire);
      if (!in_teardown || !IsAllowedTeardownOpenError(err)) {
        errors->Add(std::string("OpenWatchDir unexpected ") +
                    (in_teardown ? "teardown " : "pre-teardown ") +
                    "error: " + FormatWin32Error(err));
        return;
      }
      continue;
    }
    auto req = std::make_unique<AsyncRequest>(kNotifyBufSize);
    if (!req->valid()) {
      errors->Add("churn AsyncRequest allocation failed");
      return;
    }
    ::SetLastError(ERROR_SUCCESS);
    if (!ArmWatcher(req.get(), h.get(), (seq % 2) != 0, kRaceFilterAll)) {
      const DWORD err = ::GetLastError();
      const bool in_teardown =
          teardown_started->load(std::memory_order_acquire);
      if (!in_teardown || !IsAllowedTeardownArmError(err)) {
        errors->Add(std::string("ArmWatcher unexpected ") +
                    (in_teardown ? "teardown " : "pre-teardown ") +
                    "error: " + FormatWin32Error(err));
        return;
      }
      continue;
    }
    counts->watch_armed.fetch_add(1, std::memory_order_release);
    std::string drain_err;
    if (!CloseWatchAndDrain(&h, &req, timeout_ms, /*allow_cancelled=*/false,
                            allowed, &drain_err)) {
      errors->Add(drain_err);
      return;
    }
    ++seq;
  }
}

void RunNotifyUnmountRaceRound(int round, bool ensure_overlap, DWORD timeout_ms,
                               int *total_raw, int *total_dokan,
                               int *total_watch_armed) {
  SCOPED_TRACE("round=" + std::to_string(round));
  auto fs = ControllableFs::Create(L"NotifyUnmRace");
  fs->SeedDirectory(L"\\watch");
  fs->SeedDirectory(L"\\quiet");

  auto raw_h1 = std::make_shared<UniqueHandle>();
  auto raw_h2 = std::make_shared<UniqueHandle>();
  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;
  ASSERT_TRUE(OpenRawNotifyHandle(mount.mount_point(), raw_h1.get(), &error))
      << error;
  ASSERT_TRUE(OpenRawNotifyHandle(mount.mount_point(), raw_h2.get(), &error))
      << error;

  const std::wstring mount_point = mount.mount_point();
  const std::wstring watch_path = mount.Path(L"watch");
  const std::wstring quiet_path = mount.Path(L"quiet");
  // Arm persistent watchers on an untouched sibling directory so their IRPs
  // remain pending in DirNotifyList until DokanRemoveMountPoint runs
  // FsRtlNotifyCleanupAll.
  UniqueHandle quiet_flat = OpenWatchDir(quiet_path);
  UniqueHandle quiet_tree = OpenWatchDir(quiet_path);
  ASSERT_TRUE(quiet_flat.valid() && quiet_tree.valid())
      << FormatWin32Error(::GetLastError());
  AsyncRequestGuard flat_guard{quiet_flat.get(),
                               std::make_unique<AsyncRequest>(kNotifyBufSize)};
  AsyncRequestGuard tree_guard{quiet_tree.get(),
                               std::make_unique<AsyncRequest>(kNotifyBufSize)};
  ASSERT_TRUE(flat_guard.req->valid() && tree_guard.req->valid());
  ASSERT_TRUE(ArmWatcher(flat_guard.req.get(), quiet_flat.get(),
                         /*subtree=*/false, kRaceFilterAll))
      << FormatWin32Error(::GetLastError());
  ASSERT_TRUE(ArmWatcher(tree_guard.req.get(), quiet_tree.get(),
                         /*subtree=*/true, kRaceFilterAll))
      << FormatWin32Error(::GetLastError());

  const std::wstring p_a = mount.Path(L"watch\\u_a.txt");
  const std::wstring p_b = mount.Path(L"watch\\u_b.txt");
  const std::wstring p_alt = mount.Path(L"watch\\u_alt.txt");
  const auto raw_payload = BuildRawNotifyPayload(
      FILE_NOTIFY_CHANGE_FILE_NAME, FILE_ACTION_ADDED, L"\\watch\\u_raw.txt");
  const DOKAN_HANDLE inst = mount.dokan_handle();

  auto barrier = std::make_shared<SyncBarrier>(7);
  auto unmount_stop = StopSignal::Create();
  auto close_stop = StopSignal::Create();
  ASSERT_TRUE(unmount_stop->valid() && close_stop->valid());
  auto errors = std::make_shared<ThreadSafeErrorLog>();
  auto counts = std::make_shared<TeardownRaceCounts>();
  auto teardown_started = std::make_shared<std::atomic<bool>>(false);

  // Declare worker pools after mount/raw handles and guards after pools so
  // early ASSERT unwinds stop and join all callers before releasing handles.
  std::vector<ScopedWorker> raw_workers;
  std::vector<ScopedWorker> unmount_workers;
  StopSignalGuard close_guard{close_stop};
  StopSignalGuard unmount_guard{unmount_stop};
  BarrierAbortGuard barrier_guard{barrier};

  for (const auto &raw_h : {raw_h1, raw_h2}) {
    raw_workers.emplace_back(timeout_ms);
    ASSERT_TRUE(raw_workers.back().Start([barrier, close_stop, teardown_started,
                                          errors, counts, raw_h, raw_payload,
                                          timeout_ms] {
      RunRawNotifyTeardownLoop(barrier, close_stop, teardown_started, errors,
                               counts, raw_h, raw_payload, timeout_ms);
    }));
  }

  for (int w = 0; w < 2; ++w) {
    unmount_workers.emplace_back(timeout_ms);
    ASSERT_TRUE(unmount_workers.back().Start([barrier, unmount_stop, errors,
                                              counts, teardown_started, inst,
                                              p_a, p_b, p_alt, w] {
      if (!barrier->ArriveAndWait()) {
        return;
      }
      const auto &api = GetDokanApi();
      int seq = w;
      while (!unmount_stop->is_set()) {
        if (SendDokanNotifyStep(api, inst, p_a, p_b, p_alt, seq++)) {
          counts->dokan_calls.fetch_add(1, std::memory_order_release);
        } else if (!teardown_started->load(std::memory_order_acquire)) {
          // DokanNotify* only contracts a BOOL return and does not preserve
          // GetLastError across DbgPrint/free or closed NotifyHandle, so once
          // teardown begins accept FALSE and leave exact STATUS_NO_SUCH_DEVICE
          // checks to the raw NtFsControlFile paths.
          errors->Add("DokanNotify* failed before teardown");
          return;
        }
      }
    }));
  }

  const AllowedNotifySet unmount_allowed{
      kActionMask1To5, {L"u_a.txt", L"u_b.txt", L"u_alt.txt", L"u_raw.txt"}};
  for (int w = 0; w < 2; ++w) {
    unmount_workers.emplace_back(timeout_ms);
    ASSERT_TRUE(unmount_workers.back().Start(
        [barrier, unmount_stop, teardown_started, errors, counts, watch_path,
         unmount_allowed, timeout_ms, w] {
          RunWatchChurnTeardownLoop(barrier, unmount_stop, teardown_started,
                                    errors, counts, watch_path, unmount_allowed,
                                    timeout_ms, w);
        }));
  }

  ASSERT_TRUE(barrier->ArriveAndWait());
  if (ensure_overlap &&
      !WaitForTeardownWorkersActive(*counts, /*require_dokan=*/true,
                                    errors.get(),
                                    std::min<DWORD>(timeout_ms, 5000)) &&
      errors->empty()) {
    errors->Add(
        "Timed out waiting for teardown race workers to execute before "
        "teardown");
  }
  const DWORD stagger_ms = static_cast<DWORD>((round % 5) * 3);
  if (stagger_ms > 0) {
    WaitBoundedMs(stagger_ms);
  }
  ASSERT_EQ(::WaitForSingleObject(flat_guard.req->event.get(), 0), WAIT_TIMEOUT)
      << "quiet flat watcher completed before DokanRemoveMountPoint";
  ASSERT_EQ(::WaitForSingleObject(tree_guard.req->event.get(), 0), WAIT_TIMEOUT)
      << "quiet tree watcher completed before DokanRemoveMountPoint";
  teardown_started->store(true, std::memory_order_release);
  EXPECT_NE(GetDokanApi().RemoveMountPoint(mount_point.c_str()), FALSE);
  ASSERT_TRUE(mount.UnmountKeepHandle(timeout_ms, &error)) << error;

  const DWORD flat_rc =
      ::WaitForSingleObject(flat_guard.req->event.get(), timeout_ms);
  const DWORD tree_rc =
      ::WaitForSingleObject(tree_guard.req->event.get(), timeout_ms);
  EXPECT_EQ(flat_rc, WAIT_OBJECT_0)
      << "quiet flat watcher stayed pending after DokanRemoveMountPoint";
  EXPECT_EQ(tree_rc, WAIT_OBJECT_0)
      << "quiet tree watcher stayed pending after DokanRemoveMountPoint";
  std::string teardown_err;
  if (flat_rc == WAIT_OBJECT_0) {
    EXPECT_TRUE(ValidateQuietTeardownWatch(flat_guard.req.get(), &teardown_err))
        << teardown_err;
  }
  if (tree_rc == WAIT_OBJECT_0) {
    teardown_err.clear();
    EXPECT_TRUE(ValidateQuietTeardownWatch(tree_guard.req.get(), &teardown_err))
        << teardown_err;
  }

  // Stop DokanNotify* callers before Unmount() invokes DokanCloseHandle, while
  // keeping raw FSCTL_NOTIFY_PATH callers active across DokanCloseHandle.
  unmount_stop->Trigger();
  for (size_t i = 0; i < unmount_workers.size(); ++i) {
    ASSERT_TRUE(unmount_workers[i].Join(timeout_ms))
        << "unmount_worker " << i << " did not exit promptly";
  }
  flat_guard.CancelAndDrain();
  tree_guard.CancelAndDrain();
  quiet_tree.reset();
  quiet_flat.reset();

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  close_stop->Trigger();
  for (size_t i = 0; i < raw_workers.size(); ++i) {
    ASSERT_TRUE(raw_workers[i].Join(timeout_ms))
        << "raw_worker " << i << " did not exit promptly";
  }
  raw_h2->reset();
  raw_h1->reset();

  *total_raw += counts->raw_calls.load(std::memory_order_acquire);
  *total_dokan += counts->dokan_calls.load(std::memory_order_acquire);
  *total_watch_armed += counts->watch_armed.load(std::memory_order_acquire);
  EXPECT_TRUE(errors->empty())
      << "Unmount-race failures:\n  " << errors->Format();
  EXPECT_TRUE(WaitUntilMountAbsent(mount_point, timeout_ms));
}

// Races concurrent DokanNotify*, raw FSCTL_NOTIFY_PATH, and watcher handle
// close churn against DokanRemoveMountPoint (FsRtlNotifyCleanupAll in
// DokanCleanupAllChangeNotificationWaiters via DokanEventRelease,
// sys/notification.c), keeping raw FSCTL_NOTIFY_PATH active across
// DokanCloseHandle.
TEST(NotificationSuite, NotifyReportingAndWatcherCloseRaceUnmount) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const int rounds = std::min(GetTestConfig().churn_rounds, 6);
  int total_raw = 0;
  int total_dokan = 0;
  int total_watch_armed = 0;
  for (int round = 0; round < rounds; ++round) {
    const bool ensure_overlap = (round == 1 || rounds == 1);
    ASSERT_NO_FATAL_FAILURE(
        RunNotifyUnmountRaceRound(round, ensure_overlap, timeout_ms, &total_raw,
                                  &total_dokan, &total_watch_armed));
  }
  EXPECT_GE(total_raw, 1);
  EXPECT_GE(total_dokan, 1);
  EXPECT_GE(total_watch_armed, 1);
}

int RunNotifyCloseRaceHelper(const std::vector<std::wstring> &args) {
  ::SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX |
                 SEM_NOOPENFILEERRORBOX);
  std::wstring dll_path;
  std::wstring mount_point;
  std::wstring rounds_str;
  if (!GetHelperArgValue(args, L"mount-point", &mount_point)) {
    return 10;
  }
  GetHelperArgValue(args, L"dokan-dll", &dll_path);
  int rounds = 5;
  if (GetHelperArgValue(args, L"rounds", &rounds_str)) {
    unsigned long parsed = 0;
    if (::swscanf_s(rounds_str.c_str(), L"%lu", &parsed) == 1 && parsed >= 1 &&
        parsed <= 50) {
      rounds = static_cast<int>(parsed);
    }
  }
  const DWORD timeout_ms = ParseHelperTimeoutMs(args, 15000);

  DokanRuntime runtime;
  std::string error;
  if (!runtime.Initialize(dll_path, &error)) {
    std::fprintf(stderr, "[notify-close-race] %s\n", error.c_str());
    return 11;
  }
  SetDokanApi(&runtime.api());
  auto clear_api = MakeScopeExit([] { SetDokanApi(nullptr); });
  const DokanApi api = runtime.api();

  struct RawInstanceCtx {
    std::shared_ptr<ControllableFs> fs;
    std::wstring mount_point;
    DOKAN_OPTIONS options{};
    DOKAN_OPERATIONS operations{};
  };

  const std::wstring watch_path = fstest::core::JoinPath(mount_point, L"watch");
  const std::wstring quiet_path = fstest::core::JoinPath(mount_point, L"quiet");
  const auto raw_payload = BuildRawNotifyPayload(
      FILE_NOTIFY_CHANGE_FILE_NAME, FILE_ACTION_ADDED, L"\\watch\\c_raw.txt");

  int total_raw = 0;
  int total_watch_armed = 0;
  for (int r = 0; r < rounds; ++r) {
    auto ctx = std::make_unique<RawInstanceCtx>();
    ctx->fs = ControllableFs::Create(L"NotifyCloseHlp");
    ctx->fs->SeedDirectory(L"\\watch");
    ctx->fs->SeedDirectory(L"\\quiet");
    ctx->mount_point = mount_point;
    ctx->operations = ctx->fs->BuildOperations();
    ctx->options.StructSize = sizeof(ctx->options);
    ctx->options.Version = DOKAN_VERSION;
    ctx->options.GlobalContext =
        static_cast<ULONG64>(reinterpret_cast<uintptr_t>(&ctx->fs));
    ctx->options.MountPoint = ctx->mount_point.c_str();
    ctx->options.AllocationUnitSize = 4096;
    ctx->options.SectorSize = 512;

    DOKAN_HANDLE inst = nullptr;
    const int rc = api.CreateFileSystem(&ctx->options, &ctx->operations, &inst);
    if (rc != DOKAN_SUCCESS || inst == nullptr) {
      std::fprintf(stderr, "[notify-close-race] round %d mount failed: %d\n", r,
                   rc);
      return 12;
    }

    auto raw_h1 = std::make_shared<UniqueHandle>();
    auto raw_h2 = std::make_shared<UniqueHandle>();
    auto flat_req = std::make_unique<AsyncRequest>(kNotifyBufSize);
    auto tree_req = std::make_unique<AsyncRequest>(kNotifyBufSize);
    UniqueHandle quiet_flat;
    UniqueHandle quiet_tree;
    const AllowedNotifySet quiet_allowed{};
    auto watch_cleanup = MakeScopeExit([&] {
      std::string ignored;
      static_cast<void>(CloseWatchAndDrain(&quiet_tree, &tree_req, timeout_ms,
                                           /*allow_cancelled=*/false,
                                           quiet_allowed, &ignored));
      static_cast<void>(CloseWatchAndDrain(&quiet_flat, &flat_req, timeout_ms,
                                           /*allow_cancelled=*/false,
                                           quiet_allowed, &ignored));
    });
    bool inst_closed = false;
    auto inst_cleanup = MakeScopeExit([&] {
      if (!inst_closed && inst != nullptr) {
        api.CloseHandle(inst);
      }
    });

    std::string ready_err;
    if (!ctx->fs->WaitForMounted(timeout_ms) ||
        !WaitForDispatchReady(ctx->fs, mount_point, timeout_ms, &ready_err)) {
      if (!ready_err.empty()) {
        std::fprintf(stderr, "[notify-close-race] round %d: %s\n", r,
                     ready_err.c_str());
      }
      return 13;
    }
    std::string open_err;
    if (!OpenRawNotifyHandle(mount_point, raw_h1.get(), &open_err) ||
        !OpenRawNotifyHandle(mount_point, raw_h2.get(), &open_err)) {
      std::fprintf(stderr, "[notify-close-race] round %d: %s\n", r,
                   open_err.c_str());
      return 14;
    }

    quiet_flat = OpenWatchDir(quiet_path);
    quiet_tree = OpenWatchDir(quiet_path);
    if (!quiet_flat.valid() || !quiet_tree.valid() || !flat_req->valid() ||
        !tree_req->valid() ||
        !ArmWatcher(flat_req.get(), quiet_flat.get(), /*subtree=*/false,
                    kRaceFilterAll) ||
        !ArmWatcher(tree_req.get(), quiet_tree.get(), /*subtree=*/true,
                    kRaceFilterAll)) {
      return 14;
    }

    auto barrier = std::make_shared<SyncBarrier>(5);
    auto stop = StopSignal::Create();
    if (!stop->valid()) {
      return 14;
    }
    auto errors = std::make_shared<ThreadSafeErrorLog>();
    auto counts = std::make_shared<TeardownRaceCounts>();
    auto teardown_started = std::make_shared<std::atomic<bool>>(false);

    std::vector<ScopedWorker> workers;
    workers.reserve(4);
    StopSignalGuard stop_guard{stop};
    BarrierAbortGuard barrier_guard{barrier};

    for (const auto &raw_h : {raw_h1, raw_h2}) {
      workers.emplace_back(timeout_ms);
      if (!workers.back().Start([barrier, stop, teardown_started, errors,
                                 counts, raw_h, raw_payload, timeout_ms] {
            RunRawNotifyTeardownLoop(barrier, stop, teardown_started, errors,
                                     counts, raw_h, raw_payload, timeout_ms);
          })) {
        return 15;
      }
    }
    const AllowedNotifySet helper_allowed{1u << FILE_ACTION_ADDED,
                                          {L"c_raw.txt"}};
    for (int w = 0; w < 2; ++w) {
      workers.emplace_back(timeout_ms);
      if (!workers.back().Start([barrier, stop, teardown_started, errors,
                                 counts, watch_path, helper_allowed, timeout_ms,
                                 w] {
            RunWatchChurnTeardownLoop(barrier, stop, teardown_started, errors,
                                      counts, watch_path, helper_allowed,
                                      timeout_ms, w);
          })) {
        return 15;
      }
    }

    if (!barrier->ArriveAndWait()) {
      return 15;
    }
    if ((r == 1 || rounds == 1) &&
        !WaitForTeardownWorkersActive(*counts, /*require_dokan=*/false,
                                      errors.get(),
                                      std::min<DWORD>(timeout_ms, 5000)) &&
        errors->empty()) {
      errors->Add(
          "Timed out waiting for teardown race workers to execute before "
          "teardown");
    }
    const DWORD stagger_ms = static_cast<DWORD>((r % 4) * 2);
    if (stagger_ms > 0) {
      WaitBoundedMs(stagger_ms);
    }
    if (::WaitForSingleObject(flat_req->event.get(), 0) != WAIT_TIMEOUT ||
        ::WaitForSingleObject(tree_req->event.get(), 0) != WAIT_TIMEOUT) {
      std::fprintf(stderr,
                   "[notify-close-race] round %d: quiet watcher completed "
                   "before DokanCloseHandle\n",
                   r);
      return 19;
    }
    inst_closed = true;
    teardown_started->store(true, std::memory_order_release);
    api.CloseHandle(inst);

    if (::WaitForSingleObject(flat_req->event.get(), timeout_ms) !=
            WAIT_OBJECT_0 ||
        ::WaitForSingleObject(tree_req->event.get(), timeout_ms) !=
            WAIT_OBJECT_0) {
      std::fprintf(stderr,
                   "[notify-close-race] round %d: quiet watcher stayed pending "
                   "after DokanCloseHandle\n",
                   r);
      return 20;
    }
    std::string teardown_err;
    if (!ValidateQuietTeardownWatch(flat_req.get(), &teardown_err) ||
        !ValidateQuietTeardownWatch(tree_req.get(), &teardown_err)) {
      std::fprintf(stderr, "[notify-close-race] round %d: %s\n", r,
                   teardown_err.c_str());
      return 21;
    }

    stop->Trigger();
    for (auto &w : workers) {
      if (!w.Join(timeout_ms)) {
        std::_Exit(16);
      }
    }
    watch_cleanup.dismiss();
    std::string drain_err;
    if (!CloseWatchAndDrain(&quiet_tree, &tree_req, timeout_ms,
                            /*allow_cancelled=*/false, quiet_allowed,
                            &drain_err) ||
        !CloseWatchAndDrain(&quiet_flat, &flat_req, timeout_ms,
                            /*allow_cancelled=*/false, quiet_allowed,
                            &drain_err)) {
      std::fprintf(stderr, "[notify-close-race] round %d: %s\n", r,
                   drain_err.c_str());
      return 17;
    }
    raw_h2->reset();
    raw_h1->reset();
    total_raw += counts->raw_calls.load(std::memory_order_acquire);
    total_watch_armed += counts->watch_armed.load(std::memory_order_acquire);
    if (!errors->empty()) {
      std::fprintf(stderr, "[notify-close-race] round %d: %s\n", r,
                   errors->Format().c_str());
      return 22;
    }
    if (!WaitUntilMountAbsent(mount_point, timeout_ms)) {
      return 18;
    }
  }

  if (total_raw < 1 || total_watch_armed < 1) {
    std::fprintf(stderr,
                 "[notify-close-race] incomplete worker participation "
                 "(raw=%d watch_armed=%d)\n",
                 total_raw, total_watch_armed);
    return 23;
  }

  return 0;
}

const ScopedHelperRegistration kRegisterNotifyCloseRace(
    kNotifyCloseHelperMode, &RunNotifyCloseRaceHelper);

// Races independently opened raw FSCTL_NOTIFY_PATH handles and watcher
// open/arm/close churn directly against DokanCloseHandle on a live mount
// (without a prior DokanRemoveMountPoint), verifying quiet persistent watchers
// wake with teardown status. Isolated in a child helper so child_wait_ms bounds
// DokanCloseHandle's wait. DokanNotify* is not invoked concurrently with
// DokanCloseHandle because DokanCloseHandle closes NotifyHandle and frees
// DOKAN_INSTANCE in dokan/dokan.c without synchronizing with DokanNotify*.
TEST(NotificationSuite, NotifyPathRacesDokanCloseHandle) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const int rounds = std::min(GetTestConfig().churn_rounds, 6);
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  ChildHelperProcess child;
  const std::vector<std::wstring> args = {
      L"--dokan-dll=" + GetDokanApi().loaded_path,
      L"--mount-point=" + slot.mount_point(),
      L"--rounds=" + std::to_wstring(rounds),
      L"--timeout-ms=" + std::to_wstring(timeout_ms),
  };
  ASSERT_TRUE(child.Launch(kNotifyCloseHelperMode, args, &error)) << error;

  const DWORD child_wait_ms = std::max<DWORD>(timeout_ms * 4, 60000);
  DWORD exit_code = 0;
  const bool exited = child.Wait(child_wait_ms, &exit_code);
  if (!exited) {
    child.Terminate(0xBADu, 5000);
  }
  const bool absent = WaitUntilMountAbsent(slot.mount_point(), timeout_ms);
  if (absent) {
    slot_guard.Disarm();
  }
  ASSERT_TRUE(exited) << "notify-close-race helper timed out after "
                      << child_wait_ms << " ms";
  EXPECT_EQ(exit_code, 0u) << "notify-close-race helper exited with "
                           << FormatNtStatus(static_cast<NTSTATUS>(exit_code));
  EXPECT_TRUE(absent) << "Mount remained active after notify-close-race exit";
}

constexpr wchar_t kNetMountExitHelperMode[] = L"net-mount-exit";

int RunNetMountExitHelper(const std::vector<std::wstring> &args) {
  std::wstring dll_path;
  std::wstring mount_point;
  std::wstring unc_name;
  std::wstring ready_event_name;
  if (!GetHelperArgValue(args, L"dokan-dll", &dll_path) ||
      !GetHelperArgValue(args, L"mount-point", &mount_point) ||
      !GetHelperArgValue(args, L"unc-name", &unc_name) ||
      !GetHelperArgValue(args, L"ready-event", &ready_event_name)) {
    std::fprintf(stderr, "[net-mount-exit] missing required arguments\n");
    return 10;
  }

  DokanRuntime runtime;
  std::string error;
  if (!runtime.Initialize(dll_path, &error)) {
    std::fprintf(stderr, "[net-mount-exit] %s\n", error.c_str());
    return 11;
  }
  using FnDokanMain =
      int(DOKANAPI *)(const DOKAN_OPTIONS *, const DOKAN_OPERATIONS *);
  FnDokanMain dokan_main = nullptr;
  if (!ResolveProc(runtime.api().module, "DokanMain", &dokan_main)) {
    std::fprintf(stderr, "[net-mount-exit] missing DokanMain export\n");
    return 12;
  }

  UniqueHandle ready_ev(
      ::OpenEventW(EVENT_MODIFY_STATE, FALSE, ready_event_name.c_str()));
  if (!ready_ev.valid()) {
    std::fprintf(stderr, "[net-mount-exit] OpenEventW failed: %lu\n",
                 ::GetLastError());
    return 13;
  }

  auto fs = ControllableFs::Create(L"NetExitVol");
  const std::string seed = "ok";
  fs->SeedFile(L"\\probe.txt", std::vector<uint8_t>(seed.begin(), seed.end()));
  DOKAN_OPERATIONS ops = fs->BuildOperations();
  static HANDLE g_ready_handle = nullptr;
  static decltype(ops.Mounted) g_orig_mounted = nullptr;
  g_ready_handle = ready_ev.get();
  g_orig_mounted = ops.Mounted;
  ops.Mounted = [](LPCWSTR mp, const DOKAN_FILE_INFO *info) -> NTSTATUS {
    const NTSTATUS st =
        (g_orig_mounted != nullptr) ? g_orig_mounted(mp, info) : STATUS_SUCCESS;
    if (g_ready_handle != nullptr) {
      ::SetEvent(g_ready_handle);
    }
    return st;
  };

  DOKAN_OPTIONS opts{};
  opts.StructSize = sizeof(opts);
  opts.Version = DOKAN_VERSION;
  opts.GlobalContext = static_cast<ULONG64>(reinterpret_cast<uintptr_t>(&fs));
  opts.MountPoint = mount_point.c_str();
  opts.UNCName = unc_name.c_str();
  opts.Options = DOKAN_OPTION_NETWORK;
  opts.AllocationUnitSize = 4096;
  opts.SectorSize = 512;

  const int rc = dokan_main(&opts, &ops);
  return (rc == DOKAN_SUCCESS) ? 0 : (100 + rc);
}

const ScopedHelperRegistration kRegisterNetMountExit(kNetMountExitHelperMode,
                                                     &RunNetMountExitHelper);

void RunNetMountExitLifecycle(DWORD timeout_ms,
                              BroadcastListenerSession *listener,
                              DWORD *unit_mask_out,
                              size_t *pre_unmount_idx_out) {
  std::string error;
  MountSlot slot;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);
  const wchar_t upper_letter =
      static_cast<wchar_t>(std::towupper(slot.drive_letter()));
  const DWORD unit_mask = 1UL << static_cast<ULONG>(upper_letter - L'A');
  const std::wstring unc_name = MakeUniqueUncName(L"netexit");
  const std::wstring ready_name = MakeUniqueKernelObjectName(L"netexit_ready");
  UniqueHandle ready_ev(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                       /*bInitialState=*/FALSE,
                                       ready_name.c_str()));
  ASSERT_TRUE(ready_ev.valid()) << FormatWin32Error(::GetLastError());

  ChildHelperProcess child;
  const std::vector<std::wstring> args = {
      L"--dokan-dll=" + GetDokanApi().loaded_path,
      L"--mount-point=" + slot.mount_point(),
      L"--unc-name=" + unc_name,
      L"--ready-event=" + ready_name,
  };
  ASSERT_TRUE(child.Launch(kNetMountExitHelperMode, args, &error)) << error;
  bool unmount_completed = false;
  auto unmount_guard = MakeScopeExit([&] {
    if (unmount_completed) {
      return;
    }
    static_cast<void>(
        GetDokanApi().RemoveMountPoint(slot.mount_point().c_str()));
    DWORD ignored_code = 0;
    if (!child.Wait(timeout_ms, &ignored_code)) {
      child.Terminate(0xBADu, 5000);
    }
    if (WaitUntilMountAbsent(slot.mount_point(), timeout_ms)) {
      slot_guard.Disarm();
    }
  });
  const HANDLE ready_handles[] = {ready_ev.get(), child.process_handle()};
  const DWORD ready_rc =
      ::WaitForMultipleObjects(2, ready_handles, FALSE, timeout_ms);
  if (ready_rc == WAIT_OBJECT_0 + 1) {
    DWORD early_code = 0;
    static_cast<void>(child.Wait(0, &early_code));
    FAIL() << "net-mount-exit helper exited early before mounting (code="
           << early_code << ")";
  }
  ASSERT_EQ(ready_rc, WAIT_OBJECT_0)
      << "net-mount-exit helper did not mount within timeout (rc=" << ready_rc
      << ")";

  // Exercise a file open/read/close on the network drive before unmount.
  {
    const std::wstring probe =
        fstest::core::JoinPath(slot.mount_point(), L"probe.txt");
    UniqueHandle h(::CreateFileW(probe.c_str(), GENERIC_READ, kShareAll,
                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                                 nullptr));
    ASSERT_TRUE(h.valid()) << FormatWin32Error(::GetLastError());
    char buf[8]{};
    DWORD n = 0;
    ASSERT_NE(::ReadFile(h.get(), buf, sizeof(buf), &n, nullptr), FALSE);
    EXPECT_EQ(std::string(buf, buf + n), "ok");
  }

  if (listener != nullptr && pre_unmount_idx_out != nullptr) {
    *pre_unmount_idx_out = listener->ReadLines().size();
  }
  EXPECT_NE(GetDokanApi().RemoveMountPoint(slot.mount_point().c_str()), FALSE);

  DWORD exit_code = 0;
  const bool exited = child.Wait(timeout_ms, &exit_code);
  if (!exited) {
    child.Terminate(0xBADu, 5000);
  }
  const bool absent = WaitUntilMountAbsent(slot.mount_point(), timeout_ms);
  if (absent) {
    slot_guard.Disarm();
  }
  unmount_completed = true;
  ASSERT_TRUE(exited) << "net-mount-exit helper did not exit after unmount";
  EXPECT_EQ(exit_code, 0u) << "net-mount-exit exit_code=" << exit_code;
  EXPECT_TRUE(absent);

  const std::wstring dos_name = std::wstring(1, upper_letter) + L":";
  wchar_t target[260]{};
  EXPECT_EQ(::QueryDosDeviceW(dos_name.c_str(), target,
                              static_cast<DWORD>(std::size(target))),
            0u);
  EXPECT_EQ(::GetLogicalDrives() & unit_mask, 0u);
  if (unit_mask_out != nullptr) {
    *unit_mask_out = unit_mask;
  }
}

// Verifies that when a separate process running DokanMain with
// DOKAN_OPTION_NETWORK exits immediately after DokanRemoveMountPoint, the DOS
// device and logical-drive bit are cleaned up cleanly (#1326).
TEST(NotificationSuite, NetworkDriveChildExitAfterUnmountCleansDrive) {
  RunNetMountExitLifecycle(GetTestConfig().timeout_ms, nullptr, nullptr,
                           nullptr);
}

// Verifies that when a separate process running DokanMain with
// DOKAN_OPTION_NETWORK exits immediately after DokanRemoveMountPoint, an
// external listener still receives DBT_DEVICEREMOVECOMPLETE (DBTF_NET) (#1326).
// Kept separate from NetworkDriveChildExitAfterUnmountCleansDrive because
// DokanBroadcastLink posts DokanBroadcastCallback via an unwaited threadpool
// callback that races ExitProcess.
TEST(NotificationSuite, NetworkDriveChildExitAfterUnmountBroadcastsRemove) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD quiet_ms =
      std::max<DWORD>(GetTestConfig().negative_wait_ms, kBroadcastQuietFloorMs);

  BroadcastListenerSession listener;
  std::string error;
  ASSERT_TRUE(listener.Start(timeout_ms, &error)) << error;
  size_t start_idx = 0;
  ASSERT_TRUE(listener.WaitForQuiet(quiet_ms, timeout_ms, &start_idx))
      << listener.ReadLog();

  DWORD unit_mask = 0;
  size_t pre_unmount_idx = 0;
  ASSERT_NO_FATAL_FAILURE(RunNetMountExitLifecycle(
      timeout_ms, &listener, &unit_mask, &pre_unmount_idx));

  const bool got_remove = listener.WaitForCondition(
      [&](const std::vector<std::string> &lines) {
        return HasDevBroadcast(lines, "remove", /*expected_mask=*/unit_mask,
                               /*expect_net=*/true, pre_unmount_idx);
      },
      timeout_ms);
  EXPECT_TRUE(got_remove)
      << "Missing DBT_DEVICEREMOVECOMPLETE (DBTF_NET) after child exit. Log:\n"
      << listener.ReadLog();
  StopListenerAndExpectClean(&listener);
}

bool IsTransientResourceError(DWORD err) {
  return err == ERROR_NO_SYSTEM_RESOURCES || err == ERROR_NOT_ENOUGH_MEMORY ||
         err == ERROR_OUTOFMEMORY;
}

bool ProbeDirectoryExistsWithRetry(const std::wstring &path) {
  for (int probe = 0; probe < 8; ++probe) {
    const DWORD attrs = ::GetFileAttributesW(path.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES) {
      return (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u;
    }
    if (!IsTransientResourceError(::GetLastError())) {
      return false;
    }
  }
  return false;
}

bool RenameDirectoryWithResourceRetry(const std::wstring &src,
                                      const std::wstring &dst,
                                      DWORD *last_err_out) {
  // Retry briefly if Low Resources Simulation injects a transient pool failure
  // on the rename IRP itself; a leaked Fcb->MainResource would deadlock rather
  // than return a transient resource error. If a prior attempt committed the
  // user-mode rename before a kernel completion allocation fault, a retry may
  // observe ERROR_FILE_NOT_FOUND while dst already exists.
  bool saw_resource_error = false;
  DWORD last_err = ERROR_SUCCESS;
  for (int attempt = 0; attempt < 16; ++attempt) {
    if (::MoveFileExW(src.c_str(), dst.c_str(), 0) != FALSE) {
      *last_err_out = ERROR_SUCCESS;
      return true;
    }
    last_err = ::GetLastError();
    if (IsTransientResourceError(last_err)) {
      saw_resource_error = true;
      continue;
    }
    if (saw_resource_error && last_err == ERROR_FILE_NOT_FOUND &&
        ProbeDirectoryExistsWithRetry(dst)) {
      *last_err_out = ERROR_SUCCESS;
      return true;
    }
    break;
  }
  *last_err_out = last_err;
  return false;
}

// Exercises repeated ReadDirectoryChangesW registrations, cancellations, and a
// subsequent rename of the watched directory. Under standard Driver Verifier
// this is a non-fault-injected smoke test of the notify registration/cancel
// lifecycle; it also tolerates transient pool-exhaustion errors when run
// manually with Low Resources Simulation enabled.
TEST(NotificationSuite,
     RepeatedNotifyRegistrationAllowsSubsequentDirectoryRename) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"NotifySehVol");
  fs->SeedDirectory(L"\\watch_seh");

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring watch_path = mount.Path(L"watch_seh");
  constexpr int kIterations = 64;
  int armed_count = 0;
  int cancelled_count = 0;
  for (int i = 0; i < kIterations; ++i) {
    UniqueHandle watch_h = OpenWatchDir(watch_path);
    if (!watch_h.valid()) {
      const DWORD open_err = ::GetLastError();
      ASSERT_TRUE(IsTransientResourceError(open_err))
          << "iter=" << i
          << " OpenWatchDir failed: " << FormatWin32Error(open_err);
      continue;
    }

    AsyncRequestGuard guard;
    guard.handle = watch_h.get();
    guard.req = std::make_unique<AsyncRequest>(kNotifyBufSize);
    ASSERT_TRUE(guard.req->valid());

    if (!ArmWatcher(
            guard.req.get(), watch_h.get(), /*subtree=*/true,
            FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME)) {
      const DWORD err = ::GetLastError();
      EXPECT_TRUE(IsTransientResourceError(err))
          << "iter=" << i << " unexpected ReadDirectoryChangesW failure: "
          << FormatWin32Error(err);
      continue;
    }
    ++armed_count;
    guard.CancelAndDrain();
    ASSERT_NE(guard.req, nullptr)
        << "iter=" << i << " cancelled watcher timed out during drain";
    const auto io_status = static_cast<NTSTATUS>(guard.req->ov.Internal);
    const ULONG_PTR bytes = guard.req->ov.InternalHigh;
    if (io_status == STATUS_CANCELLED && bytes == 0u) {
      ++cancelled_count;
    } else if (!(io_status == STATUS_SUCCESS && bytes == 0u) &&
               io_status != STATUS_INSUFFICIENT_RESOURCES &&
               io_status != STATUS_NO_MEMORY) {
      ADD_FAILURE() << "iter=" << i << " unexpected async completion: "
                    << FormatNtStatus(io_status) << " (bytes=" << bytes << ")";
    }
  }
  EXPECT_GT(armed_count, 0)
      << "No ReadDirectoryChangesW registration succeeded across "
      << kIterations << " iterations";
  EXPECT_GT(cancelled_count, 0)
      << "No ReadDirectoryChangesW cancellation completed cleanly across "
      << armed_count << " armed iterations";

  const std::wstring renamed_path = mount.Path(L"watch_seh_renamed");
  DWORD last_err = ERROR_SUCCESS;
  EXPECT_TRUE(
      RenameDirectoryWithResourceRetry(watch_path, renamed_path, &last_err))
      << "MoveFileExW failed after notify loop: " << FormatWin32Error(last_err);

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

constexpr int kSameHandleCloseWatchers = 3;
constexpr int kSameHandleCloseDoneCount = kSameHandleCloseWatchers + 1;

void AbandonAsyncRequest(std::unique_ptr<AsyncRequest> *req) noexcept {
  MarkHarnessLeaked();
  RecordFatalTeardownFailure();
  static_cast<void>(req->release());
}

struct SameHandleCloseRaceState {
  SameHandleCloseRaceState()
      : start_barrier(
            std::make_shared<SyncBarrier>(kSameHandleCloseWatchers + 2)) {}

  std::shared_ptr<SyncBarrier> start_barrier;
  std::array<UniqueHandle, kSameHandleCloseDoneCount> done_events;
  UniqueHandle iter0_armed_event;
  std::atomic<HANDLE> target_handle{INVALID_HANDLE_VALUE};
  std::atomic<int> iter_index{0};
  std::atomic<bool> done{false};
  std::array<std::unique_ptr<AsyncRequest>, kSameHandleCloseWatchers> reqs;
  std::array<bool, kSameHandleCloseWatchers> armed{};
  std::array<DWORD, kSameHandleCloseWatchers> sync_err{};
  ThreadSafeErrorLog errors;
};

void SpinYieldCount(int count) noexcept {
  for (int i = 0; i < count; ++i) {
    YieldProcessor();
  }
}

bool ValidateSameHandleCloseWatcher(int iter, int watcher_idx,
                                    std::unique_ptr<AsyncRequest> *req,
                                    bool armed, DWORD sync_err,
                                    DWORD timeout_ms, int *saw_notify_cleanup,
                                    int *saw_invalid_handle,
                                    std::string *error_out) {
  if (!armed) {
    if (sync_err == ERROR_NOTIFY_CLEANUP) {
      ++(*saw_notify_cleanup);
      return true;
    }
    if (sync_err == ERROR_INVALID_HANDLE) {
      ++(*saw_invalid_handle);
      return true;
    }
    *error_out = "iter=" + std::to_string(iter) +
                 " watcher=" + std::to_string(watcher_idx) +
                 " unexpected ReadDirectoryChangesW error: " +
                 FormatWin32Error(sync_err);
    return false;
  }

  const DWORD rc = ::WaitForSingleObject((*req)->event.get(), timeout_ms);
  if (rc != WAIT_OBJECT_0) {
    *error_out = "iter=" + std::to_string(iter) +
                 " watcher=" + std::to_string(watcher_idx) +
                 " ReadDirectoryChangesW orphaned after CloseHandle (wait_rc=" +
                 std::to_string(rc) + ")";
    AbandonAsyncRequest(req);
    return false;
  }
  (*req)->pending = false;
  const auto status = static_cast<NTSTATUS>((*req)->ov.Internal);
  const ULONG_PTR bytes = (*req)->ov.InternalHigh;
  if (status != STATUS_NOTIFY_CLEANUP || bytes != 0u) {
    *error_out = "iter=" + std::to_string(iter) +
                 " watcher=" + std::to_string(watcher_idx) +
                 " expected STATUS_NOTIFY_CLEANUP (0 bytes), got " +
                 FormatNtStatus(status) + " (bytes=" + std::to_string(bytes) +
                 ")";
    return false;
  }
  ++(*saw_notify_cleanup);
  return true;
}

void RunSameHandleCloseWatcherWorker(
    const std::shared_ptr<SameHandleCloseRaceState> &st, int w,
    AsyncRequest *req) {
  const auto idx = static_cast<size_t>(w);
  const bool subtree = (w % 2) != 0;
  while (st->start_barrier->ArriveAndWait()) {
    if (st->done.load(std::memory_order_acquire)) {
      return;
    }
    const int iter = st->iter_index.load(std::memory_order_acquire);
    const HANDLE raw_h = st->target_handle.load(std::memory_order_acquire);
    const int yields =
        ((iter == 0 || (iter % 3) == 1) && w == 0) ? 0 : ((iter + w) % 4);
    SpinYieldCount(yields);
    ::SetLastError(ERROR_SUCCESS);
    if (::ReadDirectoryChangesW(raw_h, req->buf.ptr, req->size(),
                                static_cast<BOOL>(subtree), kRaceFilterAll,
                                nullptr, &req->ov, nullptr) != FALSE) {
      req->pending = true;
      st->armed[idx] = true;
    } else {
      st->sync_err[idx] = ::GetLastError();
    }
    if (iter == 0 && w == 0) {
      ::SetEvent(st->iter0_armed_event.get());
    }
    ::SetEvent(st->done_events[idx].get());
  }
}

void RunSameHandleCloseCloserWorker(
    const std::shared_ptr<SameHandleCloseRaceState> &st, DWORD timeout_ms) {
  const auto done_idx = static_cast<size_t>(kSameHandleCloseWatchers);
  const DWORD iter0_wait_ms = std::min<DWORD>(timeout_ms, 2000);
  while (st->start_barrier->ArriveAndWait()) {
    if (st->done.load(std::memory_order_acquire)) {
      return;
    }
    const int iter = st->iter_index.load(std::memory_order_acquire);
    const HANDLE raw_h = st->target_handle.load(std::memory_order_acquire);
    if (iter == 0) {
      ::WaitForSingleObject(st->iter0_armed_event.get(), iter0_wait_ms);
    } else {
      SpinYieldCount(((iter % 3) == 1) ? 8 : (iter % 3));
    }
    if (::CloseHandle(raw_h) == FALSE) {
      st->errors.Add("iter=" + std::to_string(iter) + " CloseHandle failed: " +
                     FormatWin32Error(::GetLastError()));
    }
    ::SetEvent(st->done_events[done_idx].get());
  }
}

bool RunSameHandleCloseIteration(
    int iter, const std::wstring &watch_path, const std::wstring &watch_probe,
    const std::wstring &other_probe, DOKAN_HANDLE inst, DWORD timeout_ms,
    const std::shared_ptr<SameHandleCloseRaceState> &st,
    int *saw_notify_cleanup, int *saw_invalid_handle) {
  UniqueHandle watch_h = OpenWatchDir(watch_path);
  if (!watch_h.valid()) {
    st->errors.Add("iter=" + std::to_string(iter) + " OpenWatchDir failed: " +
                   FormatWin32Error(::GetLastError()));
    return false;
  }
  if (iter == 0) {
    ::ResetEvent(st->iter0_armed_event.get());
  }
  HANDLE done_handles[kSameHandleCloseDoneCount]{};
  for (size_t i = 0; i < static_cast<size_t>(kSameHandleCloseDoneCount); ++i) {
    ::ResetEvent(st->done_events[i].get());
    done_handles[i] = st->done_events[i].get();
  }
  for (int w = 0; w < kSameHandleCloseWatchers; ++w) {
    const auto idx = static_cast<size_t>(w);
    st->reqs[idx]->Reset();
    std::memset(st->reqs[idx]->buf.ptr, 0, st->reqs[idx]->size());
    st->armed[idx] = false;
    st->sync_err[idx] = ERROR_SUCCESS;
  }
  st->iter_index.store(iter, std::memory_order_release);
  st->target_handle.store(watch_h.release(), std::memory_order_release);

  if (!st->start_barrier->ArriveAndWait()) {
    st->errors.Add("iter=" + std::to_string(iter) + " start barrier aborted");
    return false;
  }
  const DWORD done_rc = ::WaitForMultipleObjects(
      kSameHandleCloseDoneCount, done_handles, /*bWaitAll=*/TRUE, timeout_ms);
  if (done_rc != WAIT_OBJECT_0) {
    for (int w = 0; w < kSameHandleCloseWatchers; ++w) {
      AbandonAsyncRequest(&st->reqs[static_cast<size_t>(w)]);
    }
    st->start_barrier->Abort();
    st->errors.Add("iter=" + std::to_string(iter) +
                   " workers timed out in ReadDirectoryChangesW/CloseHandle "
                   "(wait_rc=" +
                   std::to_string(done_rc) + ")");
    return false;
  }

  // CloseHandle has returned (FsRtlNotifyCleanup already ran). Fire a child
  // notification under watch_path so any orphaned post-cleanup waiter completes
  // immediately with unexpected STATUS_SUCCESS (and drops its FILE_OBJECT ref),
  // then ALWAYS drain every armed watcher before returning so pending
  // AsyncRequest buffers are never freed ahead of kernel completion.
  bool ok = true;
  if (GetDokanApi().NotifyCreate(inst, watch_probe.c_str(),
                                 /*IsDirectory=*/FALSE) == FALSE) {
    st->errors.Add("iter=" + std::to_string(iter) +
                   " post-close watch probe NotifyCreate failed");
    ok = false;
  }

  for (int w = 0; w < kSameHandleCloseWatchers; ++w) {
    const auto idx = static_cast<size_t>(w);
    std::string check_err;
    if (!ValidateSameHandleCloseWatcher(
            iter, w, &st->reqs[idx], st->armed[idx], st->sync_err[idx],
            timeout_ms, saw_notify_cleanup, saw_invalid_handle, &check_err)) {
      st->errors.Add(check_err);
      ok = false;
    }
  }
  if (!ok) {
    return false;
  }
  if (GetDokanApi().NotifyCreate(inst, other_probe.c_str(),
                                 /*IsDirectory=*/FALSE) == FALSE) {
    st->errors.Add("iter=" + std::to_string(iter) +
                   " sibling probe NotifyCreate failed");
    return false;
  }
  return true;
}

// Hammers ReadDirectoryChangesW against concurrent CloseHandle on the same
// directory handle (with zero handle allocations during the race window so the
// handle slot is never recycled). Any post-cleanup orphan is caught by the
// post-close child notification / bounded wait, and subsequent sibling
// notifications walk Vcb->DirNotifyList after the closed directory's FCB is
// freed to surface stale &fcb->FileName pointers under Special Pool.
TEST(NotificationSuite, NotifyRegistrationRacesSameHandleClose) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const int target_iters = std::min(GetTestConfig().iterations, 200);
  const DWORD wall_cap_ms = std::min<DWORD>(timeout_ms / 2, kRaceWallCapMs);

  const std::wstring watch_dir = L"watch_close_" + std::wstring(64, L'w');
  auto fs = ControllableFs::Create(L"NotifySameClose");
  fs->SeedDirectory(L"\\" + watch_dir);
  fs->SeedDirectory(L"\\sibling");
  fs->SeedDirectory(L"\\probe_other");

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  UniqueHandle sibling_watch = OpenWatchDir(mount.Path(L"sibling"));
  ASSERT_TRUE(sibling_watch.valid()) << FormatWin32Error(::GetLastError());
  AsyncRequestGuard sibling_guard{
      sibling_watch.get(), std::make_unique<AsyncRequest>(kNotifyBufSize)};
  ASSERT_TRUE(sibling_guard.req->valid());
  ASSERT_TRUE(ArmWatcher(sibling_guard.req.get(), sibling_watch.get(),
                         /*subtree=*/false, FILE_NOTIFY_CHANGE_FILE_NAME))
      << FormatWin32Error(::GetLastError());

  auto st = std::make_shared<SameHandleCloseRaceState>();
  st->iter0_armed_event.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                             /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(st->iter0_armed_event.valid())
      << FormatWin32Error(::GetLastError());
  for (size_t i = 0; i < static_cast<size_t>(kSameHandleCloseDoneCount); ++i) {
    st->done_events[i].reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                            /*bInitialState=*/FALSE, nullptr));
    ASSERT_TRUE(st->done_events[i].valid())
        << FormatWin32Error(::GetLastError());
  }
  for (int w = 0; w < kSameHandleCloseWatchers; ++w) {
    st->reqs[static_cast<size_t>(w)] =
        std::make_unique<AsyncRequest>(kNotifyBufSize);
    ASSERT_TRUE(st->reqs[static_cast<size_t>(w)]->valid());
  }

  std::vector<ScopedWorker> workers;
  workers.reserve(static_cast<size_t>(kSameHandleCloseWatchers + 1));
  BarrierAbortGuard start_guard{st->start_barrier};

  for (int w = 0; w < kSameHandleCloseWatchers; ++w) {
    AsyncRequest *req = st->reqs[static_cast<size_t>(w)].get();
    workers.emplace_back(timeout_ms);
    ASSERT_TRUE(workers.back().Start(
        [st, w, req] { RunSameHandleCloseWatcherWorker(st, w, req); }));
  }

  workers.emplace_back(timeout_ms);
  ASSERT_TRUE(workers.back().Start(
      [st, timeout_ms] { RunSameHandleCloseCloserWorker(st, timeout_ms); }));

  const std::wstring watch_path = mount.Path(watch_dir);
  const std::wstring watch_probe =
      mount.Path(watch_dir + L"\\post_close_probe.txt");
  const std::wstring other_probe = mount.Path(L"probe_other\\uaf_probe.txt");
  const DOKAN_HANDLE inst = mount.dokan_handle();
  const ULONGLONG deadline = ::GetTickCount64() + wall_cap_ms;

  int completed_iters = 0;
  int saw_notify_cleanup = 0;
  int saw_invalid_handle = 0;

  for (int iter = 0; iter < target_iters && ::GetTickCount64() < deadline;
       ++iter) {
    ++completed_iters;
    if (!RunSameHandleCloseIteration(iter, watch_path, watch_probe, other_probe,
                                     inst, timeout_ms, st, &saw_notify_cleanup,
                                     &saw_invalid_handle)) {
      break;
    }
  }

  st->done.store(true, std::memory_order_release);
  st->start_barrier->Abort();
  for (size_t i = 0; i < workers.size(); ++i) {
    ASSERT_TRUE(workers[i].Join(timeout_ms))
        << "worker " << i << " did not exit promptly";
  }

  EXPECT_TRUE(st->errors.empty())
      << "Same-handle close race failures:\n  " << st->errors.Format();
  EXPECT_GE(completed_iters, 1);
  EXPECT_GE(saw_notify_cleanup, 1)
      << "Never observed STATUS_NOTIFY_CLEANUP / ERROR_NOTIFY_CLEANUP across "
      << completed_iters << " iterations (invalid_handle=" << saw_invalid_handle
      << ")";

  const std::wstring sentinel =
      mount.Path(L"sibling\\after_same_handle_close.txt");
  EXPECT_NE(
      GetDokanApi().NotifyCreate(inst, sentinel.c_str(), /*IsDirectory=*/FALSE),
      FALSE);
  ASSERT_NO_FATAL_FAILURE(ExpectArmedWatchAdded(
      sibling_watch.get(), sibling_guard.req.get(), timeout_ms,
      L"after_same_handle_close.txt", "sibling watcher"));

  sibling_guard.CancelAndDrain();
  sibling_watch.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

constexpr int kRearmUnmountWorkers = 4;

struct RearmUnmountRaceState {
  explicit RearmUnmountRaceState(int parties)
      : barrier(std::make_shared<SyncBarrier>(parties)),
        stop(StopSignal::Create()) {}

  std::shared_ptr<SyncBarrier> barrier;
  std::shared_ptr<StopSignal> stop;
  std::atomic<bool> teardown_started{false};
  std::atomic<bool> unmount_completed{false};
  std::array<std::atomic<int>, kRearmUnmountWorkers> arms_per_worker{};
  std::atomic<int> pulse_calls{0};
  std::atomic<int> worker_no_such_device{0};
  ThreadSafeErrorLog errors;
};

bool AllRearmWorkersActive(const RearmUnmountRaceState &st) noexcept {
  if (st.pulse_calls.load(std::memory_order_acquire) < 1) {
    return false;
  }
  for (const auto &arms : st.arms_per_worker) {
    if (arms.load(std::memory_order_acquire) < 1) {
      return false;
    }
  }
  return true;
}

bool ValidateRearmUnmountCompletion(AsyncRequest *req, bool allow_cancelled,
                                    const AllowedNotifySet &allowed,
                                    std::string *error_out) {
  req->pending = false;
  const auto status = static_cast<NTSTATUS>(req->ov.Internal);
  const ULONG_PTR bytes = req->ov.InternalHigh;
  if (bytes > req->size()) {
    *error_out =
        "ReadDirectoryChangesW completion exceeded buffer size (bytes=" +
        std::to_string(bytes) + ")";
    return false;
  }
  if (status == STATUS_NOTIFY_CLEANUP || status == STATUS_NOTIFY_ENUM_DIR ||
      (allow_cancelled && status == STATUS_CANCELLED)) {
    if (bytes != 0u) {
      *error_out = FormatNtStatus(status) +
                   " returned non-zero bytes=" + std::to_string(bytes);
      return false;
    }
    return true;
  }
  if (status != STATUS_SUCCESS || bytes == 0u) {
    *error_out = "Unexpected re-arm completion: " + FormatNtStatus(status) +
                 " (bytes=" + std::to_string(bytes) + ")";
    return false;
  }
  std::vector<NotifyRecord> parsed;
  if (!TryParseNotifyRecords(req->bytes(), static_cast<DWORD>(bytes), &parsed,
                             error_out)) {
    return false;
  }
  return ValidateNotifyRecordsAllowed(parsed, allowed, error_out);
}

void DrainRearmWatcherOnStop(const std::shared_ptr<RearmUnmountRaceState> &st,
                             HANDLE watch_h, std::unique_ptr<AsyncRequest> *req,
                             const AllowedNotifySet &allowed,
                             DWORD timeout_ms) {
  if (st->unmount_completed.load(std::memory_order_acquire)) {
    // DokanEventRelease already ran FsRtlNotifyCleanupAll; allow the completion
    // APC to signal req->event without CancelIoEx so a truly orphaned waiter
    // cannot be masked by user-mode cancellation.
    const DWORD drain_rc = ::WaitForSingleObject(
        (*req)->event.get(), std::min<DWORD>(timeout_ms, 5000));
    if (drain_rc == WAIT_OBJECT_0) {
      std::string check_err;
      if (!ValidateRearmUnmountCompletion(req->get(), /*allow_cancelled=*/false,
                                          allowed, &check_err)) {
        st->errors.Add(check_err);
      }
      return;
    }
    ::CancelIoEx(watch_h, &(*req)->ov);
    if (::WaitForSingleObject((*req)->event.get(), timeout_ms) !=
        WAIT_OBJECT_0) {
      AbandonAsyncRequest(req);
    } else {
      (*req)->pending = false;
    }
    st->errors.Add(
        "ReadDirectoryChangesW waiter stayed pending after DokanEventRelease");
    return;
  }

  ::CancelIoEx(watch_h, &(*req)->ov);
  if (::WaitForSingleObject((*req)->event.get(), timeout_ms) != WAIT_OBJECT_0) {
    AbandonAsyncRequest(req);
    st->errors.Add(
        "ReadDirectoryChangesW remained orphaned after cancel on stop");
    return;
  }
  (*req)->pending = false;
}

bool HandleRearmArmError(const std::shared_ptr<RearmUnmountRaceState> &st,
                         DWORD err) {
  const bool in_teardown = st->teardown_started.load(std::memory_order_acquire);
  if (err == ERROR_NOTIFY_ENUM_DIR) {
    return true;
  }
  if (in_teardown && err == NoSuchDeviceWin32Error()) {
    st->worker_no_such_device.fetch_add(1, std::memory_order_release);
    YieldProcessor();
    return true;
  }
  if (in_teardown && err == ERROR_INVALID_PARAMETER) {
    YieldProcessor();
    return true;
  }
  st->errors.Add(std::string("re-arm ReadDirectoryChangesW unexpected ") +
                 (in_teardown ? "teardown " : "pre-teardown ") +
                 "error: " + FormatWin32Error(err));
  return false;
}

void RunNotifyRearmWorkerLoop(const std::shared_ptr<RearmUnmountRaceState> &st,
                              int worker_idx,
                              const std::shared_ptr<UniqueHandle> &watch_h,
                              bool subtree, bool cancel_mode,
                              const AllowedNotifySet &allowed,
                              DWORD timeout_ms) {
  auto req = std::make_unique<AsyncRequest>(kNotifyBufSize);
  if (!req->valid()) {
    st->errors.Add("re-arm AsyncRequest allocation failed");
    st->barrier->Abort();
    return;
  }
  if (!st->barrier->ArriveAndWait()) {
    return;
  }

  const HANDLE raw_h = watch_h->get();
  const HANDLE wait_handles[] = {req->event.get(), st->stop->event.get()};
  while (!st->stop->is_set()) {
    ::SetLastError(ERROR_SUCCESS);
    if (!ArmWatcher(req.get(), raw_h, subtree, kRaceFilterAll)) {
      if (!HandleRearmArmError(st, ::GetLastError())) {
        return;
      }
      continue;
    }

    st->arms_per_worker[static_cast<size_t>(worker_idx)].fetch_add(
        1, std::memory_order_release);
    if (cancel_mode) {
      ::CancelIoEx(raw_h, &req->ov);
    }

    const DWORD wait_rc =
        cancel_mode ? ::WaitForSingleObject(req->event.get(), timeout_ms)
                    : ::WaitForMultipleObjects(2, wait_handles,
                                               /*bWaitAll=*/FALSE, timeout_ms);
    if (wait_rc == WAIT_OBJECT_0 + 1) {
      DrainRearmWatcherOnStop(st, raw_h, &req, allowed, timeout_ms);
      return;
    }
    if (wait_rc != WAIT_OBJECT_0) {
      AbandonAsyncRequest(&req);
      st->errors.Add(
          "ReadDirectoryChangesW timed out waiting for completion (wait_rc=" +
          std::to_string(wait_rc) + ")");
      return;
    }

    std::string check_err;
    if (!ValidateRearmUnmountCompletion(req.get(), cancel_mode, allowed,
                                        &check_err)) {
      st->errors.Add(check_err);
      return;
    }
  }
}

void RunRearmPulseWorker(const std::shared_ptr<RearmUnmountRaceState> &st,
                         DOKAN_HANDLE inst, const std::wstring &pulse_a,
                         const std::wstring &pulse_b) {
  if (!st->barrier->ArriveAndWait()) {
    return;
  }
  const auto &api = GetDokanApi();
  int seq = 0;
  while (!st->stop->is_set()) {
    const std::wstring &target = ((seq % 2) == 0) ? pulse_a : pulse_b;
    if (api.NotifyCreate(inst, target.c_str(), /*IsDirectory=*/FALSE) !=
        FALSE) {
      st->pulse_calls.fetch_add(1, std::memory_order_release);
    } else if (!st->teardown_started.load(std::memory_order_acquire)) {
      st->errors.Add("pulse NotifyCreate failed before teardown");
      return;
    }
    ++seq;
  }
}

void RunNotifyRearmUnmountRound(int round, DWORD timeout_ms,
                                int *total_worker_no_such_device) {
  SCOPED_TRACE("round=" + std::to_string(round));

  auto fs = ControllableFs::Create(L"NotifyRearmUnm");
  fs->SeedDirectory(L"\\watch_a");
  fs->SeedDirectory(L"\\watch_b");
  fs->SeedDirectory(L"\\quiet");

  auto mount = std::make_unique<ScopedMount>();
  std::string error;
  ASSERT_TRUE(mount->Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, *mount, timeout_ms, &error)) << error;

  // Pin mount only if a worker genuinely fails to join on teardown/unwind so
  // DokanCloseHandle never frees dokan_handle() out from under a detached pulse
  // worker, without leaking the mount on ordinary early ASSERT failures.
  bool any_worker_hung = false;
  auto mount_pin_guard = MakeScopeExit([&] {
    if (any_worker_hung && mount != nullptr) {
      MarkMountAbandoned();
      MarkHarnessLeaked();
      RecordFatalTeardownFailure();
      static_cast<void>(mount.release());
    }
  });

  const std::wstring mount_point = mount->mount_point();
  const std::wstring watch_a = mount->Path(L"watch_a");
  const std::wstring watch_b = mount->Path(L"watch_b");
  const std::wstring quiet_path = mount->Path(L"quiet");

  std::vector<std::shared_ptr<UniqueHandle>> watch_handles;
  watch_handles.reserve(static_cast<size_t>(kRearmUnmountWorkers));
  for (int w = 0; w < kRearmUnmountWorkers; ++w) {
    watch_handles.push_back(std::make_shared<UniqueHandle>(
        OpenWatchDir(((w % 2) == 0) ? watch_a : watch_b)));
    ASSERT_TRUE(watch_handles.back()->valid())
        << "worker=" << w << " " << FormatWin32Error(::GetLastError());
  }

  UniqueHandle quiet_watch = OpenWatchDir(quiet_path);
  ASSERT_TRUE(quiet_watch.valid()) << FormatWin32Error(::GetLastError());
  AsyncRequestGuard quiet_guard{quiet_watch.get(),
                                std::make_unique<AsyncRequest>(kNotifyBufSize)};
  ASSERT_TRUE(quiet_guard.req->valid());
  ASSERT_TRUE(ArmWatcher(quiet_guard.req.get(), quiet_watch.get(),
                         /*subtree=*/true, kRaceFilterAll))
      << FormatWin32Error(::GetLastError());

  auto st = std::make_shared<RearmUnmountRaceState>(kRearmUnmountWorkers + 2);
  ASSERT_TRUE(st->stop->valid());

  const std::wstring pulse_a = mount->Path(L"watch_a\\pulse.txt");
  const std::wstring pulse_b = mount->Path(L"watch_b\\pulse.txt");
  const DOKAN_HANDLE inst = mount->dokan_handle();
  const AllowedNotifySet rearm_allowed{kActionMask1To5, {L"pulse.txt"}};

  std::vector<ScopedWorker> workers;
  workers.reserve(static_cast<size_t>(kRearmUnmountWorkers + 1));
  bool join_attempted = false;
  auto join_workers = [&] {
    if (join_attempted) {
      return;
    }
    join_attempted = true;
    for (size_t i = 0; i < workers.size(); ++i) {
      if (!workers[i].Join(timeout_ms)) {
        ADD_FAILURE() << "worker " << i << " did not exit promptly";
        any_worker_hung = true;
      }
    }
  };
  auto join_guard = MakeScopeExit([&] { join_workers(); });
  StopSignalGuard stop_guard{st->stop};
  BarrierAbortGuard barrier_guard{st->barrier};

  for (int w = 0; w < kRearmUnmountWorkers; ++w) {
    const auto h = watch_handles[static_cast<size_t>(w)];
    const bool subtree = (w >= 2);
    const bool cancel_mode = ((w % 2) == 1);
    workers.emplace_back(timeout_ms);
    ASSERT_TRUE(workers.back().Start(
        [st, w, h, subtree, cancel_mode, rearm_allowed, timeout_ms] {
          RunNotifyRearmWorkerLoop(st, w, h, subtree, cancel_mode,
                                   rearm_allowed, timeout_ms);
        }));
  }

  workers.emplace_back(timeout_ms);
  ASSERT_TRUE(workers.back().Start([st, inst, pulse_a, pulse_b] {
    RunRearmPulseWorker(st, inst, pulse_a, pulse_b);
  }));

  ASSERT_TRUE(st->barrier->ArriveAndWait());
  const ULONGLONG active_deadline =
      ::GetTickCount64() + std::min<DWORD>(timeout_ms, 5000);
  ASSERT_TRUE(WaitUntilCondition(&st->errors, active_deadline, [&] {
    return AllRearmWorkersActive(*st);
  })) << st->errors.Format();

  const DWORD stagger_ms = static_cast<DWORD>((round % 5) * 2);
  if (stagger_ms > 0) {
    WaitBoundedMs(stagger_ms);
  }
  ASSERT_EQ(::WaitForSingleObject(quiet_guard.req->event.get(), 0),
            WAIT_TIMEOUT)
      << "quiet watcher completed before DokanRemoveMountPoint";

  st->teardown_started.store(true, std::memory_order_release);
  EXPECT_NE(GetDokanApi().RemoveMountPoint(mount_point.c_str()), FALSE);
  ASSERT_TRUE(mount->UnmountKeepHandle(timeout_ms, &error)) << error;
  st->unmount_completed.store(true, std::memory_order_release);

  const DWORD quiet_rc =
      ::WaitForSingleObject(quiet_guard.req->event.get(), timeout_ms);
  EXPECT_EQ(quiet_rc, WAIT_OBJECT_0)
      << "quiet watcher stayed pending after DokanRemoveMountPoint";
  if (quiet_rc == WAIT_OBJECT_0) {
    std::string quiet_err;
    EXPECT_TRUE(ValidateQuietTeardownWatch(quiet_guard.req.get(), &quiet_err))
        << quiet_err;
  }

  // Verify post-unmount ReadDirectoryChangesW on an open directory handle
  // fails cleanly with STATUS_NO_SUCH_DEVICE without registering an orphan.
  {
    AsyncRequestGuard post_guard{
        quiet_watch.get(), std::make_unique<AsyncRequest>(kNotifyBufSize)};
    ASSERT_TRUE(post_guard.req->valid());
    ::SetLastError(ERROR_SUCCESS);
    const bool armed_after_unmount =
        ArmWatcher(post_guard.req.get(), quiet_watch.get(), /*subtree=*/false,
                   kRaceFilterAll);
    const DWORD post_err = ::GetLastError();
    EXPECT_FALSE(armed_after_unmount);
    EXPECT_EQ(post_err, NoSuchDeviceWin32Error())
        << "Expected STATUS_NO_SUCH_DEVICE after unmount, got "
        << FormatWin32Error(post_err);
    post_guard.CancelAndDrain();
  }

  // Wait boundedly for at least one concurrent re-arm worker to observe
  // STATUS_NO_SUCH_DEVICE before stopping the storm.
  const ULONGLONG reject_deadline =
      ::GetTickCount64() + std::min<DWORD>(timeout_ms, 2000);
  EXPECT_TRUE(WaitUntilCondition(&st->errors, reject_deadline, [&] {
    return st->worker_no_such_device.load(std::memory_order_acquire) >= 1;
  })) << st->errors.Format();

  st->stop->Trigger();
  join_workers();
  ASSERT_FALSE(any_worker_hung);

  quiet_guard.CancelAndDrain();
  quiet_watch.reset();
  watch_handles.clear();

  ASSERT_TRUE(mount->Unmount(timeout_ms, &error)) << error;
  EXPECT_TRUE(WaitUntilMountAbsent(mount_point, timeout_ms));
  EXPECT_TRUE(st->errors.empty())
      << "Re-arm unmount race failures:\n  " << st->errors.Format();

  *total_worker_no_such_device +=
      st->worker_no_such_device.load(std::memory_order_acquire);
}

// Hammers tight ReadDirectoryChangesW re-arms on pre-opened directory handles
// against concurrent DokanRemoveMountPoint, verifying clean
// STATUS_NO_SUCH_DEVICE rejections and timely VCB teardown with zero orphaned
// waiters in Vcb->DirNotifyList.
TEST(NotificationSuite, NotifyRearmStormRacesVolumeUnmount) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const int rounds = std::min(GetTestConfig().churn_rounds, 6);
  int total_worker_no_such_device = 0;
  for (int round = 0; round < rounds; ++round) {
    ASSERT_NO_FATAL_FAILURE(RunNotifyRearmUnmountRound(
        round, timeout_ms, &total_worker_no_such_device));
  }
  EXPECT_GE(total_worker_no_such_device, rounds);
}

bool LeafEqualsOrdinalIgnoreCase(std::wstring_view a,
                                 std::wstring_view b) noexcept {
  return ::CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(),
                                static_cast<int>(b.size()),
                                /*bIgnoreCase=*/TRUE) == CSTR_EQUAL;
}

void WriteSyncAtOffset(HANDLE h, DWORD offset, DWORD len, uint8_t fill) {
  std::vector<uint8_t> buf(len, fill);
  OVERLAPPED ov{};
  ov.Offset = offset;
  DWORD written = 0;
  ASSERT_NE(::WriteFile(h, buf.data(), len, &written, &ov), FALSE)
      << FormatWin32Error(::GetLastError());
  ASSERT_EQ(written, len);
}

void FenceSizeNotifyAndCheck(HANDLE watch_h, AsyncRequestGuard *guard,
                             HANDLE sentinel_h, DWORD *sentinel_eof,
                             std::wstring_view target_leaf, bool expect_seen,
                             DWORD timeout_ms) {
  constexpr DWORD kFenceLen = 16u;
  ASSERT_NO_FATAL_FAILURE(
      WriteSyncAtOffset(sentinel_h, *sentinel_eof, kFenceLen, 0x5Au));
  *sentinel_eof += kFenceLen;

  bool saw_target = false;
  for (int attempt = 0; attempt < 16; ++attempt) {
    DWORD bytes = 0;
    ASSERT_TRUE(
        WaitNotifyOverlapped(watch_h, guard->req.get(), timeout_ms, &bytes));
    std::vector<NotifyRecord> records;
    std::string parse_err;
    ASSERT_TRUE(
        TryParseNotifyRecords(guard->req->bytes(), bytes, &records, &parse_err))
        << parse_err;
    bool saw_sentinel = false;
    for (const NotifyRecord &rec : records) {
      if (LeafEqualsOrdinalIgnoreCase(rec.name, target_leaf)) {
        saw_target = true;
      }
      if (LeafEqualsOrdinalIgnoreCase(rec.name, L"sentinel.bin")) {
        saw_sentinel = true;
      }
    }
    if (saw_sentinel) {
      EXPECT_EQ(saw_target, expect_seen)
          << "Unexpected FILE_NOTIFY_CHANGE_SIZE for "
          << fstest::core::WideToUtf8(target_leaf);
      return;
    }
    ASSERT_TRUE(ArmWatcher(guard->req.get(), watch_h, /*subtree=*/false,
                           FILE_NOTIFY_CHANGE_SIZE))
        << FormatWin32Error(::GetLastError());
  }
  FAIL() << "Did not observe sentinel.bin FILE_NOTIFY_CHANGE_SIZE barrier";
}

// End-to-end dokan3.dll test (#1555): DOKAN_WRITE_RESULT_GROWTH_KNOWN and
// DOKAN_WRITE_RESULT_EOF_EXTENDED emit FILE_NOTIFY_CHANGE_SIZE on sub-4 KiB
// extending writes (including below an already-cached 4 KiB FCB FileSize) and
// suppress it on non-extending overwrites (including past cached FileSize).
TEST(NotificationSuite, WriteResultGrowthKnownControlsSubClusterSizeNotify) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD self_pid = ::GetCurrentProcessId();

  auto fs = ControllableFs::Create(L"WriteGrowthNotifyVol");
  fs->SeedDirectory(L"\\watch");
  fs->SeedFile(L"\\watch\\sub4k.bin", std::vector<uint8_t>(10u, 0x11u));
  fs->SeedFile(L"\\watch\\cached4k.bin", std::vector<uint8_t>(4096u, 0x22u));
  fs->SeedFile(L"\\watch\\big.bin", std::vector<uint8_t>(8192u, 0x33u));
  fs->SeedFile(L"\\watch\\sentinel.bin", std::vector<uint8_t>(4096u, 0x44u));

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const auto open_rw = [&](LPCWSTR rel) {
    return UniqueHandle(::CreateFileW(
        mount.Path(rel).c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  };
  UniqueHandle watch_h = OpenWatchDir(mount.Path(L"watch"));
  ASSERT_TRUE(watch_h.valid()) << FormatWin32Error(::GetLastError());
  UniqueHandle sub4k = open_rw(L"watch\\sub4k.bin");
  ASSERT_TRUE(sub4k.valid()) << FormatWin32Error(::GetLastError());
  UniqueHandle cached4k = open_rw(L"watch\\cached4k.bin");
  ASSERT_TRUE(cached4k.valid()) << FormatWin32Error(::GetLastError());
  UniqueHandle big = open_rw(L"watch\\big.bin");
  ASSERT_TRUE(big.valid()) << FormatWin32Error(::GetLastError());
  UniqueHandle sentinel = open_rw(L"watch\\sentinel.bin");
  ASSERT_TRUE(sentinel.valid()) << FormatWin32Error(::GetLastError());

  // Pin cached FCB FileSize of cached4k.bin to 4096 regardless of host
  // minifilters.
  LARGE_INTEGER cached_sz{};
  ASSERT_NE(::GetFileSizeEx(cached4k.get(), &cached_sz), FALSE)
      << FormatWin32Error(::GetLastError());
  ASSERT_EQ(cached_sz.QuadPart, 4096);

  AsyncRequestGuard guard{watch_h.get(),
                          std::make_unique<AsyncRequest>(kNotifyBufSize)};
  ASSERT_TRUE(guard.req->valid());
  DWORD sentinel_eof = 4096u;

  // (1) Sub-4 KiB extending write (10 -> 20) emits FILE_NOTIFY_CHANGE_SIZE.
  ASSERT_TRUE(ArmWatcher(guard.req.get(), watch_h.get(), /*subtree=*/false,
                         FILE_NOTIFY_CHANGE_SIZE))
      << FormatWin32Error(::GetLastError());
  ASSERT_NO_FATAL_FAILURE(WriteSyncAtOffset(sub4k.get(), 10u, 10u, 0x77u));
  ASSERT_NO_FATAL_FAILURE(FenceSizeNotifyAndCheck(
      watch_h.get(), &guard, sentinel.get(), &sentinel_eof, L"sub4k.bin",
      /*expect_seen=*/true, timeout_ms));

  // (2) In-place overwrite (0..10) suppresses FILE_NOTIFY_CHANGE_SIZE.
  ASSERT_TRUE(ArmWatcher(guard.req.get(), watch_h.get(), /*subtree=*/false,
                         FILE_NOTIFY_CHANGE_SIZE))
      << FormatWin32Error(::GetLastError());
  ASSERT_NO_FATAL_FAILURE(WriteSyncAtOffset(sub4k.get(), 0u, 10u, 0x88u));
  ASSERT_NO_FATAL_FAILURE(FenceSizeNotifyAndCheck(
      watch_h.get(), &guard, sentinel.get(), &sentinel_eof, L"sub4k.bin",
      /*expect_seen=*/false, timeout_ms));

  // (3) & (4) Authoritative GROWTH_KNOWN overrides cached 4096-byte FileSize in
  // both directions (0..16 with EOF_EXTENDED emits; 5000..5016 without
  // EOF_EXTENDED suppresses).
  {
    ScopedClearHooks clear_hooks(fs);
    auto report_extended = std::make_shared<std::atomic<bool>>(true);
    fs->SetHook(FsOp::kWrite, [self_pid, report_extended](const OpContext &ctx,
                                                          NTSTATUS *st) {
      if (ctx.normalized_path != L"\\WATCH\\CACHED4K.BIN" ||
          ctx.file_info == nullptr || ctx.write_result == nullptr ||
          ctx.file_info->PagingIo != FALSE ||
          ctx.file_info->ProcessId != self_pid) {
        return false;
      }
      ctx.write_result->BytesWritten = ctx.length;
      ctx.write_result->EndOffset.QuadPart =
          ctx.offset + static_cast<LONGLONG>(ctx.length);
      ctx.write_result->Flags =
          DOKAN_WRITE_RESULT_HAS_END_OFFSET | DOKAN_WRITE_RESULT_GROWTH_KNOWN;
      if (report_extended->load(std::memory_order_acquire)) {
        ctx.write_result->Flags |= DOKAN_WRITE_RESULT_EOF_EXTENDED;
      }
      *st = STATUS_SUCCESS;
      return true;
    });

    ASSERT_TRUE(ArmWatcher(guard.req.get(), watch_h.get(), /*subtree=*/false,
                           FILE_NOTIFY_CHANGE_SIZE))
        << FormatWin32Error(::GetLastError());
    ASSERT_NO_FATAL_FAILURE(WriteSyncAtOffset(cached4k.get(), 0u, 16u, 0x99u));
    ASSERT_NO_FATAL_FAILURE(FenceSizeNotifyAndCheck(
        watch_h.get(), &guard, sentinel.get(), &sentinel_eof, L"cached4k.bin",
        /*expect_seen=*/true, timeout_ms));

    report_extended->store(false, std::memory_order_release);
    ASSERT_TRUE(ArmWatcher(guard.req.get(), watch_h.get(), /*subtree=*/false,
                           FILE_NOTIFY_CHANGE_SIZE))
        << FormatWin32Error(::GetLastError());
    ASSERT_NO_FATAL_FAILURE(
        WriteSyncAtOffset(cached4k.get(), 5000u, 16u, 0xAAu));
    ASSERT_NO_FATAL_FAILURE(FenceSizeNotifyAndCheck(
        watch_h.get(), &guard, sentinel.get(), &sentinel_eof, L"cached4k.bin",
        /*expect_seen=*/false, timeout_ms));
  }

  // (5) Unhooked overwrite inside an 8 KiB file above 4 KiB stays silent.
  ASSERT_TRUE(ArmWatcher(guard.req.get(), watch_h.get(), /*subtree=*/false,
                         FILE_NOTIFY_CHANGE_SIZE))
      << FormatWin32Error(::GetLastError());
  ASSERT_NO_FATAL_FAILURE(WriteSyncAtOffset(big.get(), 5000u, 16u, 0xBBu));
  ASSERT_NO_FATAL_FAILURE(FenceSizeNotifyAndCheck(
      watch_h.get(), &guard, sentinel.get(), &sentinel_eof, L"big.bin",
      /*expect_seen=*/false, timeout_ms));

  guard.CancelAndDrain();
  sentinel.reset();
  big.reset();
  cached4k.reset();
  sub4k.reset();
  watch_h.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

}  // namespace
}  // namespace dokan_driver_test
