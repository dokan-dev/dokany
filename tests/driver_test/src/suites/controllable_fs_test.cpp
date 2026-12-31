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

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

namespace dokan_driver_test {
namespace {

TEST(ControllableFsSuite,
     PostCreateFiresOnAllSuccessfulCreatesIncludingCollisionOpens) {
  auto fs = ControllableFs::Create(L"PostCreateVol");
  fs->SeedFile(L"\\existing.txt", std::vector<uint8_t>{'x'});

  DOKAN_OPERATIONS ops = fs->BuildOperations();
  ASSERT_NE(ops.ZwCreateFile, nullptr);
  ASSERT_NE(ops.Cleanup, nullptr);
  ASSERT_NE(ops.CloseFile, nullptr);

  DOKAN_OPTIONS opts{};
  opts.StructSize = sizeof(opts);
  opts.GlobalContext = static_cast<ULONG64>(reinterpret_cast<uintptr_t>(&fs));

  int post_calls = 0;
  NTSTATUS seen_status = STATUS_UNSUCCESSFUL;
  uint64_t seen_context = 0;
  std::wstring seen_path;
  fs->SetHook(FsOp::kPostCreate, [&](const OpContext &ctx, NTSTATUS *st) {
    ++post_calls;
    seen_path = ctx.normalized_path;
    if (ctx.file_info != nullptr) {
      seen_context = ctx.file_info->Context;
    }
    if (st != nullptr) {
      seen_status = *st;
      *st = STATUS_ACCESS_DENIED;
    }
    return true;
  });
  ScopedClearHooks clear_hooks(fs);

  struct CreateCase {
    const char *label;
    const wchar_t *path;
    const wchar_t *expected_normalized_path;
    ULONG disposition;
    ULONG create_options;
    NTSTATUS expected_status;
    bool expect_post_create;
  };
  const CreateCase cases[] = {
      {"open_if_existing", L"\\existing.txt", L"\\EXISTING.TXT", FILE_OPEN_IF,
       0u, STATUS_OBJECT_NAME_COLLISION, true},
      {"overwrite_if_existing", L"\\existing.txt", L"\\EXISTING.TXT",
       FILE_OVERWRITE_IF, 0u, STATUS_OBJECT_NAME_COLLISION, true},
      {"supersede_existing", L"\\existing.txt", L"\\EXISTING.TXT",
       FILE_SUPERSEDE, 0u, STATUS_OBJECT_NAME_COLLISION, true},
      {"open_existing", L"\\existing.txt", L"\\EXISTING.TXT", FILE_OPEN, 0u,
       STATUS_SUCCESS, true},
      {"create_new", L"\\created.txt", L"\\CREATED.TXT", FILE_CREATE, 0u,
       STATUS_SUCCESS, true},
      {"create_existing_collision", L"\\existing.txt", L"\\EXISTING.TXT",
       FILE_CREATE, 0u, STATUS_OBJECT_NAME_COLLISION, false},
      {"open_missing", L"\\missing.txt", L"\\MISSING.TXT", FILE_OPEN, 0u,
       STATUS_OBJECT_NAME_NOT_FOUND, false},
      {"open_if_existing_want_dir", L"\\existing.txt", L"\\EXISTING.TXT",
       FILE_OPEN_IF, FILE_DIRECTORY_FILE, STATUS_NOT_A_DIRECTORY, false},
      {"open_if_missing_parent", L"\\no_parent\\child.txt",
       L"\\NO_PARENT\\CHILD.TXT", FILE_OPEN_IF, 0u,
       STATUS_OBJECT_PATH_NOT_FOUND, false},
      {"open_missing_parent", L"\\no_parent\\child.txt",
       L"\\NO_PARENT\\CHILD.TXT", FILE_OPEN, 0u, STATUS_OBJECT_PATH_NOT_FOUND,
       false},
  };

  for (const CreateCase &tc : cases) {
    SCOPED_TRACE(tc.label);
    post_calls = 0;
    seen_status = STATUS_UNSUCCESSFUL;
    seen_context = 0;
    seen_path.clear();

    DOKAN_FILE_INFO info{};
    info.DokanOptions = &opts;
    const NTSTATUS status =
        ops.ZwCreateFile(tc.path, /*SecurityContext=*/nullptr,
                         GENERIC_READ | GENERIC_WRITE, FILE_ATTRIBUTE_NORMAL,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         tc.disposition, tc.create_options, &info);
    const uint64_t created_context = info.Context;
    if (created_context != 0) {
      ops.Cleanup(tc.path, &info);
      ops.CloseFile(tc.path, &info);
    }

    EXPECT_EQ(status, tc.expected_status);
    if (tc.expect_post_create) {
      EXPECT_NE(created_context, 0u);
      EXPECT_EQ(post_calls, 1);
      EXPECT_EQ(seen_status, tc.expected_status);
      EXPECT_EQ(seen_context, created_context);
      EXPECT_EQ(seen_path, tc.expected_normalized_path);
    } else {
      EXPECT_EQ(created_context, 0u);
      EXPECT_EQ(post_calls, 0);
    }
  }
}

}  // namespace
}  // namespace dokan_driver_test
