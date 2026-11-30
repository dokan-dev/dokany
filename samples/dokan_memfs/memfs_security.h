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

#ifndef MEMFS_SECURITY_H_
#define MEMFS_SECURITY_H_

#include <dokan/dokan.h>

#include <memory>

namespace memfs {

// Self-relative Win32 security descriptor wrapper.
// Callers must hold the owning filenode::node_mutex.
struct security_descriptor {
  std::unique_ptr<BYTE[]> data;
  DWORD size = 0;

  security_descriptor() = default;
  security_descriptor(const security_descriptor&) = delete;
  security_descriptor& operator=(const security_descriptor&) = delete;

  void assign(PSECURITY_DESCRIPTOR source);

  NTSTATUS query(SECURITY_INFORMATION security_information,
                 PSECURITY_DESCRIPTOR out_buffer, ULONG buffer_length,
                 PULONG length_needed) const;

  NTSTATUS update(SECURITY_INFORMATION security_information,
                  PSECURITY_DESCRIPTOR modification);
};

// Initializes the volume root security descriptor from the current process
// token (owner from TokenUser, primary group from TokenPrimaryGroup, and
// Authenticated Users full-control DACL).
void init_root_security_descriptor(security_descriptor* root_sd);

}  // namespace memfs

#endif  // MEMFS_SECURITY_H_
