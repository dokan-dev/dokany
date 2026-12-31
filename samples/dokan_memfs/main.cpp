/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2019 Adrien J. <liryna.stark@gmail.com>
  Copyright (C) 2020 - 2026 Google, Inc.

  http://dokan-dev.github.io

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
*/

#include "memfs.h"

#include <spdlog/spdlog.h>
#include <cwctype>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace {

enum class parse_result {
  kRun,
  kHelp,
  kError,
};

class dokan_runtime_guard {
 public:
  dokan_runtime_guard() {
    const int status = DokanInit(nullptr);
    if (status != DOKAN_SUCCESS) {
      const DWORD last_error = GetLastError();
      throw std::runtime_error("DokanInit failed (status " +
                               std::to_string(status) + ", error " +
                               std::to_string(last_error) + ")");
    }
  }
  int shutdown() noexcept {
    if (!initialized_) {
      return DOKAN_SUCCESS;
    }
    initialized_ = false;
    return DokanShutdown();
  }
  ~dokan_runtime_guard() { static_cast<void>(shutdown()); }
  dokan_runtime_guard(const dokan_runtime_guard&) = delete;
  dokan_runtime_guard& operator=(const dokan_runtime_guard&) = delete;
  dokan_runtime_guard(dokan_runtime_guard &&) = delete;
  dokan_runtime_guard &operator=(dokan_runtime_guard &&) = delete;

 private:
  bool initialized_ = true;
};

void show_usage() {
  // clang-format off
  spdlog::error(
      "memfs.exe - Dokan Memory filesystem that can be mounted as a local or network drive.\n"
      "  /l MountPoint (ex. /l m)\t\t\t Mount point. Can be M:\\ (drive letter) or empty NTFS folder C:\\mount\\dokan .\n"
      "  /m (use removable drive)\t\t\t Show device as removable media.\n"
      "  /b (case sensitive drive)\t\t\t Supports case-sensitive file names.\n"
      "  /n UNCName (ex. /n \\myfs\\fs1)\t\t\t Show device as network device with a UNC name (registers a global MUP provider; requires an elevated administrator or SeLoadDriverPrivilege, even with /c).\n"
      "  /c (mount for current session only)\t\t Drive letter uses the caller's DOS device map (global for LocalSystem); a /n UNC path remains machine-global.\n"
      "  /t Single thread\t\t\t\t Only use a single thread to process events.\n"
      "\t\t\t\t\t\t This is highly not recommended as can easily create a bottleneck.\n"
      "  /d (enable debug output)\t\t\t Enable debug output to an attached debugger.\n"
      "  /i (Timeout in Milliseconds ex. /i 30000)\t Timeout until a running operation is aborted and the device is unmounted.\n"
      "  /x (network unmount)\t\t\t\t Allows unmounting network drive from file explorer.\n"
      "  /e Enable Driver Logs\t\t\t\t Forward kernel logs to userland (requires an elevated administrator or SeLoadDriverPrivilege).\n\n"
      "Examples:\n"
      "\tmemfs.exe \t\t\t# Mount as a local filesystem into a drive of letter M:\\.\n"
      "\tmemfs.exe /l P:\t\t\t# Mount as a local filesystem into a drive of letter P:\\.\n"
      "\tmemfs.exe /l C:\\mount\\dokan\t# Mount into NTFS folder C:\\mount\\dokan.\n"
      "\tmemfs.exe /l M: /n \\myfs\\myfs1\t# Mount into a network drive M:\\ with UNC \\\\myfs\\myfs1.\n\n"
      "Unmount the drive with CTRL + C in the console or alternatively via \"dokanctl /u MountPoint\".\n");
  // clang-format on
}

bool parse_timeout_ms(const std::wstring& value, ULONG* out) {
  if (value.empty() || std::iswdigit(value.front()) == 0) {
    return false;
  }
  try {
    size_t pos = 0;
    const unsigned long parsed = std::stoul(value, &pos);
    if (pos != value.size()) {
      return false;
    }
    *out = static_cast<ULONG>(parsed);
    return true;
  } catch (const std::invalid_argument&) {
    return false;
  } catch (const std::out_of_range&) {
    return false;
  }
}

bool is_valid_path_arg(const std::wstring& value) {
  return !value.empty() && value.size() < MAX_PATH;
}

bool apply_flag_with_value(std::wstring_view arg, const std::wstring& value,
                           memfs::memfs_config* config) {
  if (arg == L"/i") {
    return parse_timeout_ms(value, &config->timeout);
  }
  if (arg == L"/l") {
    if (!is_valid_path_arg(value)) {
      return false;
    }
    config->mount_point = value;
    return true;
  }
  if (arg == L"/n") {
    if (!is_valid_path_arg(value)) {
      return false;
    }
    config->network_drive = true;
    config->unc_name = value;
    return true;
  }
  return false;
}

parse_result parse_args(ULONG argc, PWCHAR argv[],
                        memfs::memfs_config* config) {
  for (ULONG i = 1; i < argc; ++i) {
    const std::wstring_view arg = argv[i];
    if (arg == L"/h") {
      show_usage();
      return parse_result::kHelp;
    }
    if (arg == L"/m") {
      config->removable_drive = true;
    } else if (arg == L"/b") {
      config->case_sensitive = true;
    } else if (arg == L"/c") {
      config->current_session = true;
    } else if (arg == L"/d") {
      config->debug_log = true;
    } else if (arg == L"/x") {
      config->enable_network_unmount = true;
    } else if (arg == L"/e") {
      config->dispatch_driver_logs = true;
    } else if (arg == L"/t") {
      config->single_thread = true;
    } else if (arg == L"/i" || arg == L"/l" || arg == L"/n") {
      if (i + 1 >= argc) {
        show_usage();
        return parse_result::kError;
      }
      const std::wstring extra_arg = argv[++i];
      if (!apply_flag_with_value(arg, extra_arg, config)) {
        show_usage();
        return parse_result::kError;
      }
    } else {
      show_usage();
      return parse_result::kError;
    }
  }
  return parse_result::kRun;
}

std::mutex g_memfs_mutex;
memfs::memfs* g_active_memfs = nullptr;

BOOL WINAPI ctrl_handler(DWORD dw_ctrl_type) {
  switch (dw_ctrl_type) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_LOGOFF_EVENT:
    case CTRL_SHUTDOWN_EVENT: {
      SetConsoleCtrlHandler(ctrl_handler, FALSE);
      std::lock_guard<std::mutex> lock(g_memfs_mutex);
      if (g_active_memfs != nullptr) {
        g_active_memfs->stop();
      }
      return TRUE;
    }
    default:
      return FALSE;
  }
}

// Publishes the started memfs instance to ctrl_handler and serializes any
// in-flight handler call before fs teardown and DokanShutdown().
struct active_mount_guard {
  explicit active_mount_guard(memfs::memfs* target) {
    {
      std::lock_guard<std::mutex> lock(g_memfs_mutex);
      g_active_memfs = target;
    }
    if (!SetConsoleCtrlHandler(ctrl_handler, TRUE)) {
      spdlog::error("Control Handler is not set: {}", GetLastError());
    }
  }

  ~active_mount_guard() {
    SetConsoleCtrlHandler(ctrl_handler, FALSE);
    std::lock_guard<std::mutex> lock(g_memfs_mutex);
    g_active_memfs = nullptr;
  }

  active_mount_guard(const active_mount_guard&) = delete;
  active_mount_guard& operator=(const active_mount_guard&) = delete;
};

}  // namespace

int __cdecl wmain(ULONG argc, PWCHAR argv[]) {
  try {
    memfs::memfs_config config;
    const parse_result parsed = parse_args(argc, argv, &config);
    if (parsed == parse_result::kHelp) {
      return 0;
    }
    if (parsed == parse_result::kError) {
      return 1;
    }

    dokan_runtime_guard dokan_runtime;
    {
      memfs::memfs fs(std::move(config));
      fs.start();
      active_mount_guard mount_guard(&fs);
      fs.wait();
    }
    const int shutdown_status = dokan_runtime.shutdown();
    if (shutdown_status != DOKAN_SUCCESS) {
      spdlog::error("DokanShutdown failed (status {}, error {})",
                    shutdown_status, GetLastError());
      return 1;
    }
  } catch (const std::exception& ex) {
    spdlog::error("dokan_memfs failure: {}", ex.what());
    return 1;
  }
  return 0;
}
