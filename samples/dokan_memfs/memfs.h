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

#ifndef MEMFS_H_
#define MEMFS_H_

#include <dokan/dokan.h>

#include "filenodes.h"

#include <memory>
#include <mutex>
#include <string>

namespace memfs {

struct memfs_config {
  std::wstring mount_point = L"M:\\";
  std::wstring unc_name;
  bool single_thread = false;
  bool network_drive = false;
  bool removable_drive = false;
  bool current_session = false;
  bool case_sensitive = false;
  bool debug_log = false;
  bool enable_network_unmount = false;
  bool dispatch_driver_logs = false;
  ULONG timeout = 0;
};

class memfs {
 public:
  explicit memfs(memfs_config config = {});
  ~memfs();
  memfs(const memfs&) = delete;
  memfs& operator=(const memfs&) = delete;

  // Start the memory filesystem, wait for unmount, or request unmount.
  void start();
  void wait();
  void stop();

  fs_filenodes* tree() const { return tree_.get(); }
  void set_mounted_point(LPCWSTR mount_point);

 private:
  memfs_config config_;
  DOKAN_HANDLE instance_ = nullptr;
  // DokanCreateFileSystem retains raw pointers to dokan_options_ and
  // dokan_operations_ until DokanCloseHandle(instance_) completes.
  std::unique_ptr<DOKAN_OPTIONS> dokan_options_;
  DOKAN_OPERATIONS dokan_operations_{};
  std::unique_ptr<fs_filenodes> tree_;
  mutable std::mutex mount_point_mutex_;
  std::wstring active_mount_point_;
};

}  // namespace memfs

#endif  // MEMFS_H_
