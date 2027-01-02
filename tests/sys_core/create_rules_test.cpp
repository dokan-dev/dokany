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
FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

You should have received a copy of the GNU Lesser General Public License along
with this program. If not, see <http://www.gnu.org/licenses/>.
*/

#include "create_rules.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <ios>

namespace {

constexpr uint32_t kAllDispositions[] = {
    DOKAN_CORE_FILE_SUPERSEDE,
    DOKAN_CORE_FILE_OPEN,
    DOKAN_CORE_FILE_CREATE,
    DOKAN_CORE_FILE_OPEN_IF,
    DOKAN_CORE_FILE_OVERWRITE,
    DOKAN_CORE_FILE_OVERWRITE_IF,
    6u,
    0xFFu,
};

uint32_t ExpectedVolumeOpenStatus(uint32_t disp, uint32_t opts,
                                  bool open_target_dir) {
  if (disp > DOKAN_CORE_FILE_OVERWRITE_IF || open_target_dir) {
    return DOKAN_CORE_STATUS_INVALID_PARAMETER;
  }
  if (disp != DOKAN_CORE_FILE_OPEN && disp != DOKAN_CORE_FILE_OPEN_IF) {
    return DOKAN_CORE_STATUS_ACCESS_DENIED;
  }
  if ((opts & DOKAN_CORE_FILE_DIRECTORY_FILE) != 0u) {
    return DOKAN_CORE_STATUS_NOT_A_DIRECTORY;
  }
  if ((opts & DOKAN_CORE_FILE_DELETE_ON_CLOSE) != 0u) {
    return DOKAN_CORE_STATUS_INVALID_PARAMETER;
  }
  return DOKAN_CORE_STATUS_SUCCESS;
}

uint32_t ExpectedCreatePolicyStatus(bool is_read_only, uint32_t disp,
                                    uint32_t opts, uint32_t attrs,
                                    bool open_target_dir) {
  if (disp > DOKAN_CORE_FILE_OVERWRITE_IF) {
    return DOKAN_CORE_STATUS_INVALID_PARAMETER;
  }
  const bool is_write_disp =
      disp == DOKAN_CORE_FILE_SUPERSEDE || disp == DOKAN_CORE_FILE_CREATE ||
      disp == DOKAN_CORE_FILE_OVERWRITE || disp == DOKAN_CORE_FILE_OVERWRITE_IF;
  if (is_read_only &&
      (is_write_disp || (opts & DOKAN_CORE_FILE_DELETE_ON_CLOSE) != 0u)) {
    return DOKAN_CORE_STATUS_MEDIA_WRITE_PROTECTED;
  }
  const bool is_temp_dir_create =
      !open_target_dir && (opts & DOKAN_CORE_FILE_DIRECTORY_FILE) != 0u &&
      (attrs & DOKAN_CORE_FILE_ATTRIBUTE_TEMPORARY) != 0u &&
      (disp == DOKAN_CORE_FILE_CREATE || disp == DOKAN_CORE_FILE_OPEN_IF);
  if (is_temp_dir_create) {
    return DOKAN_CORE_STATUS_INVALID_PARAMETER;
  }
  return DOKAN_CORE_STATUS_SUCCESS;
}

void CheckCreatePolicyForDispAndOptions(bool is_read_only, uint32_t disp,
                                        uint32_t opts) {
  constexpr uint32_t kAttrMasks[] = {
      0u,
      0x00000080u,  // FILE_ATTRIBUTE_NORMAL
      DOKAN_CORE_FILE_ATTRIBUTE_TEMPORARY,
      DOKAN_CORE_FILE_ATTRIBUTE_TEMPORARY | 0x00000080u,
  };
  for (uint32_t attrs : kAttrMasks) {
    for (bool open_target_dir : {false, true}) {
      EXPECT_EQ(DokanCoreValidateCreatePolicy(is_read_only, disp, opts, attrs,
                                              open_target_dir),
                ExpectedCreatePolicyStatus(is_read_only, disp, opts, attrs,
                                           open_target_dir));
    }
  }
}

bool IsExpectedSuccessCreateInfo(bool is_read_only, uint32_t disp,
                                 bool open_target_dir, uint64_t info) {
  if (disp > DOKAN_CORE_FILE_OVERWRITE_IF) {
    return false;
  }
  if (open_target_dir) {
    return info == DOKAN_CORE_FILE_EXISTS ||
           info == DOKAN_CORE_FILE_DOES_NOT_EXIST;
  }
  const uint32_t eff = (is_read_only && disp == DOKAN_CORE_FILE_OPEN_IF)
                           ? DOKAN_CORE_FILE_OPEN
                           : disp;
  switch (eff) {
    case DOKAN_CORE_FILE_OPEN:
      return info == DOKAN_CORE_FILE_OPENED;
    case DOKAN_CORE_FILE_CREATE:
      return info == DOKAN_CORE_FILE_CREATED;
    case DOKAN_CORE_FILE_OPEN_IF:
      return info == DOKAN_CORE_FILE_OPENED || info == DOKAN_CORE_FILE_CREATED;
    case DOKAN_CORE_FILE_OVERWRITE:
      return info == DOKAN_CORE_FILE_OVERWRITTEN;
    case DOKAN_CORE_FILE_OVERWRITE_IF:
      return info == DOKAN_CORE_FILE_OVERWRITTEN ||
             info == DOKAN_CORE_FILE_CREATED;
    case DOKAN_CORE_FILE_SUPERSEDE:
      return info == DOKAN_CORE_FILE_SUPERSEDED ||
             info == DOKAN_CORE_FILE_CREATED;
    default:
      return false;
  }
}

uint64_t ExpectedFailureCreateInfo(uint32_t status, uint64_t info) {
  if (status == DOKAN_CORE_STATUS_OBJECT_NAME_COLLISION) {
    return (info == DOKAN_CORE_FILE_EXISTS) ? info : 0u;
  }
  return (info == DOKAN_CORE_FILE_DOES_NOT_EXIST) ? info : 0u;
}

void CheckNormalizeReplyCase(bool is_read_only, uint32_t disp,
                             bool open_target_dir, uint32_t st,
                             uint64_t reply_info) {
  uint32_t out_status = 0xDEADBEEFu;
  uint64_t out_info = 0xCAFEBABEull;
  ASSERT_TRUE(DokanCoreNormalizeCreateReply(st, reply_info, is_read_only, disp,
                                            open_target_dir, &out_status,
                                            &out_info));

  uint32_t expected_status = st;
  uint64_t expected_info = reply_info;
  if (st == DOKAN_CORE_STATUS_SUCCESS) {
    if (!IsExpectedSuccessCreateInfo(is_read_only, disp, open_target_dir,
                                     reply_info)) {
      expected_status = DOKAN_CORE_STATUS_INVALID_PARAMETER;
      expected_info = 0u;
    }
  } else if ((st & 0x80000000u) == 0u) {
    expected_status = DOKAN_CORE_STATUS_INVALID_PARAMETER;
    expected_info = 0u;
  } else {
    if (is_read_only && disp == DOKAN_CORE_FILE_OPEN_IF && !open_target_dir &&
        st == DOKAN_CORE_STATUS_OBJECT_NAME_NOT_FOUND) {
      expected_status = DOKAN_CORE_STATUS_MEDIA_WRITE_PROTECTED;
    }
    expected_info = ExpectedFailureCreateInfo(expected_status, reply_info);
  }
  EXPECT_EQ(out_status, expected_status)
      << "ro=" << is_read_only << " disp=0x" << std::hex << disp
      << " target_dir=" << open_target_dir << " st=0x" << st << " info=0x"
      << reply_info;
  EXPECT_EQ(out_info, expected_info)
      << "ro=" << is_read_only << " disp=0x" << std::hex << disp
      << " target_dir=" << open_target_dir << " st=0x" << st << " info=0x"
      << reply_info;
}

void CheckNormalizeReplyAllInfos(bool is_read_only, uint32_t disp,
                                 uint32_t st) {
  constexpr uint64_t kInfos[] = {
      DOKAN_CORE_FILE_SUPERSEDED,
      DOKAN_CORE_FILE_OPENED,
      DOKAN_CORE_FILE_CREATED,
      DOKAN_CORE_FILE_OVERWRITTEN,
      DOKAN_CORE_FILE_EXISTS,
      DOKAN_CORE_FILE_DOES_NOT_EXIST,
      6u,
      7u,
      0x12345678u,
      UINT32_MAX,
      0x100000001ull,
      0x100000004ull,
      0x100000005ull,
      UINT64_MAX,
  };
  for (uint64_t info : kInfos) {
    CheckNormalizeReplyCase(is_read_only, disp, false, st, info);
    CheckNormalizeReplyCase(is_read_only, disp, true, st, info);
  }
}

bool ExpectedCreateReplyDirectoryValid(uint32_t disp, bool want_dir,
                                       bool want_non_dir, bool open_target_dir,
                                       bool fcb_is_dir, bool fcb_known_file,
                                       bool reply_is_dir) {
  if (disp > DOKAN_CORE_FILE_OVERWRITE_IF) {
    return false;
  }
  const bool conflicts_with_file = fcb_known_file && (reply_is_dir || want_dir);
  const bool conflicts_with_dir = fcb_is_dir && !reply_is_dir;
  const bool bad_target_dir = open_target_dir && !reply_is_dir;
  const bool is_destructive = disp == DOKAN_CORE_FILE_SUPERSEDE ||
                              disp == DOKAN_CORE_FILE_OVERWRITE ||
                              disp == DOKAN_CORE_FILE_OVERWRITE_IF;
  const bool bad_destructive_dir =
      !open_target_dir && reply_is_dir && is_destructive;
  const bool bad_options = !open_target_dir && ((want_dir && !reply_is_dir) ||
                                                (want_non_dir && reply_is_dir));
  return !conflicts_with_file && !conflicts_with_dir && !bad_target_dir &&
         !bad_destructive_dir && !bad_options;
}

TEST(CreateRulesTest, ValidateVolumeOpenPinnedRows) {
  EXPECT_EQ(DokanCoreValidateVolumeOpen(DOKAN_CORE_FILE_OPEN, 0u, false),
            DOKAN_CORE_STATUS_SUCCESS);
  EXPECT_EQ(DokanCoreValidateVolumeOpen(DOKAN_CORE_FILE_OPEN_IF, 0u, false),
            DOKAN_CORE_STATUS_SUCCESS);
  EXPECT_EQ(DokanCoreValidateVolumeOpen(DOKAN_CORE_FILE_SUPERSEDE, 0u, false),
            DOKAN_CORE_STATUS_ACCESS_DENIED);
  EXPECT_EQ(DokanCoreValidateVolumeOpen(DOKAN_CORE_FILE_CREATE, 0u, false),
            DOKAN_CORE_STATUS_ACCESS_DENIED);
  EXPECT_EQ(DokanCoreValidateVolumeOpen(DOKAN_CORE_FILE_OVERWRITE, 0u, false),
            DOKAN_CORE_STATUS_ACCESS_DENIED);
  EXPECT_EQ(
      DokanCoreValidateVolumeOpen(DOKAN_CORE_FILE_OVERWRITE_IF, 0u, false),
      DOKAN_CORE_STATUS_ACCESS_DENIED);
  // Destructive disposition takes precedence over directory / delete-on-close.
  EXPECT_EQ(DokanCoreValidateVolumeOpen(DOKAN_CORE_FILE_CREATE,
                                        DOKAN_CORE_FILE_DIRECTORY_FILE, false),
            DOKAN_CORE_STATUS_ACCESS_DENIED);
  EXPECT_EQ(DokanCoreValidateVolumeOpen(DOKAN_CORE_FILE_CREATE,
                                        DOKAN_CORE_FILE_DELETE_ON_CLOSE, false),
            DOKAN_CORE_STATUS_ACCESS_DENIED);
  EXPECT_EQ(DokanCoreValidateVolumeOpen(DOKAN_CORE_FILE_OPEN,
                                        DOKAN_CORE_FILE_DIRECTORY_FILE, false),
            DOKAN_CORE_STATUS_NOT_A_DIRECTORY);
  EXPECT_EQ(DokanCoreValidateVolumeOpen(DOKAN_CORE_FILE_OPEN,
                                        DOKAN_CORE_FILE_DELETE_ON_CLOSE, false),
            DOKAN_CORE_STATUS_INVALID_PARAMETER);
  EXPECT_EQ(DokanCoreValidateVolumeOpen(DOKAN_CORE_FILE_OPEN, 0u, true),
            DOKAN_CORE_STATUS_INVALID_PARAMETER);
  EXPECT_EQ(DokanCoreValidateVolumeOpen(6u, 0u, false),
            DOKAN_CORE_STATUS_INVALID_PARAMETER);
}

TEST(CreateRulesTest, ValidateVolumeOpenFullTruthTable) {
  constexpr uint32_t kOptionMasks[] = {
      0u,
      0x00000020u,  // FILE_SYNCHRONOUS_IO_NONALERT
      DOKAN_CORE_FILE_DIRECTORY_FILE,
      DOKAN_CORE_FILE_DELETE_ON_CLOSE,
      DOKAN_CORE_FILE_DIRECTORY_FILE | DOKAN_CORE_FILE_DELETE_ON_CLOSE,
  };

  for (uint32_t disp : kAllDispositions) {
    for (uint32_t opts : kOptionMasks) {
      for (bool open_target_dir : {false, true}) {
        SCOPED_TRACE(::testing::Message()
                     << "disp=" << disp << " opts=0x" << std::hex << opts
                     << " target_dir=" << open_target_dir);
        EXPECT_EQ(DokanCoreValidateVolumeOpen(disp, opts, open_target_dir),
                  ExpectedVolumeOpenStatus(disp, opts, open_target_dir));
      }
    }
  }
}

TEST(CreateRulesTest, ValidateCreatePolicyPinnedRows) {
  EXPECT_EQ(DokanCoreValidateCreatePolicy(false, DOKAN_CORE_FILE_CREATE, 0u, 0u,
                                          false),
            DOKAN_CORE_STATUS_SUCCESS);
  EXPECT_EQ(DokanCoreValidateCreatePolicy(true, DOKAN_CORE_FILE_CREATE, 0u, 0u,
                                          false),
            DOKAN_CORE_STATUS_MEDIA_WRITE_PROTECTED);
  EXPECT_EQ(DokanCoreValidateCreatePolicy(true, DOKAN_CORE_FILE_OPEN_IF, 0u, 0u,
                                          false),
            DOKAN_CORE_STATUS_SUCCESS);
  EXPECT_EQ(
      DokanCoreValidateCreatePolicy(true, DOKAN_CORE_FILE_OPEN,
                                    DOKAN_CORE_FILE_DELETE_ON_CLOSE, 0u, false),
      DOKAN_CORE_STATUS_MEDIA_WRITE_PROTECTED);
  EXPECT_EQ(DokanCoreValidateCreatePolicy(
                false, DOKAN_CORE_FILE_CREATE, DOKAN_CORE_FILE_DIRECTORY_FILE,
                DOKAN_CORE_FILE_ATTRIBUTE_TEMPORARY, false),
            DOKAN_CORE_STATUS_INVALID_PARAMETER);
  EXPECT_EQ(DokanCoreValidateCreatePolicy(
                false, DOKAN_CORE_FILE_OPEN, DOKAN_CORE_FILE_DIRECTORY_FILE,
                DOKAN_CORE_FILE_ATTRIBUTE_TEMPORARY, false),
            DOKAN_CORE_STATUS_SUCCESS);
  EXPECT_EQ(DokanCoreValidateCreatePolicy(
                false, DOKAN_CORE_FILE_CREATE, DOKAN_CORE_FILE_DIRECTORY_FILE,
                DOKAN_CORE_FILE_ATTRIBUTE_TEMPORARY, true),
            DOKAN_CORE_STATUS_SUCCESS);
  EXPECT_EQ(DokanCoreValidateCreatePolicy(false, 6u, 0u, 0u, false),
            DOKAN_CORE_STATUS_INVALID_PARAMETER);
}

TEST(CreateRulesTest, ValidateCreatePolicyFullTruthTable) {
  constexpr uint32_t kOptionMasks[] = {
      0u,
      DOKAN_CORE_FILE_DIRECTORY_FILE,
      DOKAN_CORE_FILE_DELETE_ON_CLOSE,
      DOKAN_CORE_FILE_DIRECTORY_FILE | DOKAN_CORE_FILE_DELETE_ON_CLOSE,
  };

  for (bool is_read_only : {false, true}) {
    for (uint32_t disp : kAllDispositions) {
      for (uint32_t opts : kOptionMasks) {
        CheckCreatePolicyForDispAndOptions(is_read_only, disp, opts);
      }
    }
  }
}

TEST(CreateRulesTest, EffectiveCreateOptionsDowngradesReadOnlyOpenIf) {
  constexpr uint32_t kLowOpts = 0x00ABCDEFu;
  for (bool is_read_only : {false, true}) {
    for (uint32_t disp : kAllDispositions) {
      for (bool open_target_dir : {false, true}) {
        const uint32_t raw = (disp << 24u) | kLowOpts;
        const uint32_t got =
            DokanCoreEffectiveCreateOptions(is_read_only, raw, open_target_dir);
        const uint32_t expected =
            (is_read_only && !open_target_dir &&
             disp == DOKAN_CORE_FILE_OPEN_IF)
                ? ((DOKAN_CORE_FILE_OPEN << 24u) | kLowOpts)
                : raw;
        EXPECT_EQ(got, expected);
      }
    }
  }
}

TEST(CreateRulesTest, ShouldMarkDeleteOnCloseTruthTable) {
  for (bool has_doc : {false, true}) {
    for (bool open_target_dir : {false, true}) {
      for (bool is_volume_root : {false, true}) {
        const uint32_t opts =
            has_doc ? (DOKAN_CORE_FILE_DELETE_ON_CLOSE | 0x20u) : 0x20u;
        const bool expected = has_doc && !open_target_dir && !is_volume_root;
        EXPECT_EQ(DokanCoreShouldMarkDeleteOnClose(opts, open_target_dir,
                                                   is_volume_root),
                  expected);
      }
    }
  }
}

TEST(CreateRulesTest, NormalizeCreateReplyPinnedRows) {
  uint32_t st = 0u;
  uint64_t info = 0u;
  ASSERT_TRUE(DokanCoreNormalizeCreateReply(
      DOKAN_CORE_STATUS_OBJECT_NAME_NOT_FOUND, 0u, true,
      DOKAN_CORE_FILE_OPEN_IF, false, &st, &info));
  EXPECT_EQ(st, DOKAN_CORE_STATUS_MEDIA_WRITE_PROTECTED);
  EXPECT_EQ(info, 0u);

  // Non-missing errors stay untouched on read-only FILE_OPEN_IF, while
  // unexpected !NT_SUCCESS Information values are clamped to 0.
  ASSERT_TRUE(DokanCoreNormalizeCreateReply(DOKAN_CORE_STATUS_NOT_A_DIRECTORY,
                                            7u, true, DOKAN_CORE_FILE_OPEN_IF,
                                            false, &st, &info));
  EXPECT_EQ(st, DOKAN_CORE_STATUS_NOT_A_DIRECTORY);
  EXPECT_EQ(info, 0u);

  ASSERT_TRUE(DokanCoreNormalizeCreateReply(DOKAN_CORE_STATUS_ACCESS_DENIED, 3u,
                                            true, DOKAN_CORE_FILE_OPEN_IF,
                                            false, &st, &info));
  EXPECT_EQ(st, DOKAN_CORE_STATUS_ACCESS_DENIED);
  EXPECT_EQ(info, 0u);

  // !NT_SUCCESS preserves FILE_EXISTS only on STATUS_OBJECT_NAME_COLLISION and
  // FILE_DOES_NOT_EXIST on all other failure statuses (matching
  // dokan/create.c).
  ASSERT_TRUE(DokanCoreNormalizeCreateReply(
      DOKAN_CORE_STATUS_OBJECT_NAME_COLLISION, DOKAN_CORE_FILE_EXISTS, false,
      DOKAN_CORE_FILE_CREATE, false, &st, &info));
  EXPECT_EQ(st, DOKAN_CORE_STATUS_OBJECT_NAME_COLLISION);
  EXPECT_EQ(info, DOKAN_CORE_FILE_EXISTS);

  ASSERT_TRUE(DokanCoreNormalizeCreateReply(
      DOKAN_CORE_STATUS_OBJECT_NAME_COLLISION, DOKAN_CORE_FILE_DOES_NOT_EXIST,
      false, DOKAN_CORE_FILE_CREATE, false, &st, &info));
  EXPECT_EQ(st, DOKAN_CORE_STATUS_OBJECT_NAME_COLLISION);
  EXPECT_EQ(info, 0u);

  ASSERT_TRUE(DokanCoreNormalizeCreateReply(
      DOKAN_CORE_STATUS_ACCESS_DENIED, DOKAN_CORE_FILE_EXISTS, false,
      DOKAN_CORE_FILE_OPEN, false, &st, &info));
  EXPECT_EQ(st, DOKAN_CORE_STATUS_ACCESS_DENIED);
  EXPECT_EQ(info, 0u);

  ASSERT_TRUE(DokanCoreNormalizeCreateReply(
      DOKAN_CORE_STATUS_OBJECT_NAME_NOT_FOUND, DOKAN_CORE_FILE_DOES_NOT_EXIST,
      true, DOKAN_CORE_FILE_OPEN_IF, false, &st, &info));
  EXPECT_EQ(st, DOKAN_CORE_STATUS_MEDIA_WRITE_PROTECTED);
  EXPECT_EQ(info, DOKAN_CORE_FILE_DOES_NOT_EXIST);

  // Literal per-disposition STATUS_SUCCESS rows (independent of the truth-table
  // oracle) pinning every allowed Information value and one rejected value.
  struct PinnedSuccessRow {
    uint32_t disp;
    uint64_t info;
    bool ok;
  };
  constexpr PinnedSuccessRow kPinnedSuccess[] = {
      {DOKAN_CORE_FILE_OPEN, DOKAN_CORE_FILE_OPENED, true},
      {DOKAN_CORE_FILE_OPEN, DOKAN_CORE_FILE_CREATED, false},
      {DOKAN_CORE_FILE_CREATE, DOKAN_CORE_FILE_CREATED, true},
      {DOKAN_CORE_FILE_CREATE, DOKAN_CORE_FILE_OPENED, false},
      {DOKAN_CORE_FILE_OPEN_IF, DOKAN_CORE_FILE_OPENED, true},
      {DOKAN_CORE_FILE_OPEN_IF, DOKAN_CORE_FILE_CREATED, true},
      {DOKAN_CORE_FILE_OPEN_IF, DOKAN_CORE_FILE_OVERWRITTEN, false},
      {DOKAN_CORE_FILE_OVERWRITE, DOKAN_CORE_FILE_OVERWRITTEN, true},
      {DOKAN_CORE_FILE_OVERWRITE, DOKAN_CORE_FILE_CREATED, false},
      {DOKAN_CORE_FILE_OVERWRITE_IF, DOKAN_CORE_FILE_OVERWRITTEN, true},
      {DOKAN_CORE_FILE_OVERWRITE_IF, DOKAN_CORE_FILE_CREATED, true},
      {DOKAN_CORE_FILE_OVERWRITE_IF, DOKAN_CORE_FILE_SUPERSEDED, false},
      {DOKAN_CORE_FILE_SUPERSEDE, DOKAN_CORE_FILE_SUPERSEDED, true},
      {DOKAN_CORE_FILE_SUPERSEDE, DOKAN_CORE_FILE_CREATED, true},
      {DOKAN_CORE_FILE_SUPERSEDE, DOKAN_CORE_FILE_OVERWRITTEN, false},
  };
  for (const PinnedSuccessRow &row : kPinnedSuccess) {
    ASSERT_TRUE(DokanCoreNormalizeCreateReply(DOKAN_CORE_STATUS_SUCCESS,
                                              row.info, false, row.disp, false,
                                              &st, &info));
    EXPECT_EQ(st, row.ok ? DOKAN_CORE_STATUS_SUCCESS
                         : DOKAN_CORE_STATUS_INVALID_PARAMETER);
    EXPECT_EQ(info, row.ok ? row.info : 0u);
  }

  // Read-only FILE_OPEN_IF is downgraded to FILE_OPEN at dispatch, so
  // FILE_OPENED succeeds and FILE_CREATED is rejected.
  ASSERT_TRUE(DokanCoreNormalizeCreateReply(
      DOKAN_CORE_STATUS_SUCCESS, DOKAN_CORE_FILE_OPENED, true,
      DOKAN_CORE_FILE_OPEN_IF, false, &st, &info));
  EXPECT_EQ(st, DOKAN_CORE_STATUS_SUCCESS);
  EXPECT_EQ(info, DOKAN_CORE_FILE_OPENED);

  ASSERT_TRUE(DokanCoreNormalizeCreateReply(
      DOKAN_CORE_STATUS_SUCCESS, DOKAN_CORE_FILE_CREATED, true,
      DOKAN_CORE_FILE_OPEN_IF, false, &st, &info));
  EXPECT_EQ(st, DOKAN_CORE_STATUS_INVALID_PARAMETER);
  EXPECT_EQ(info, 0u);

  // SL_OPEN_TARGET_DIRECTORY accepts only FILE_EXISTS and FILE_DOES_NOT_EXIST
  // on STATUS_SUCCESS (and rejects out-of-range dispositions).
  ASSERT_TRUE(DokanCoreNormalizeCreateReply(
      DOKAN_CORE_STATUS_SUCCESS, DOKAN_CORE_FILE_EXISTS, false,
      DOKAN_CORE_FILE_OPEN, true, &st, &info));
  EXPECT_EQ(st, DOKAN_CORE_STATUS_SUCCESS);
  EXPECT_EQ(info, DOKAN_CORE_FILE_EXISTS);

  ASSERT_TRUE(DokanCoreNormalizeCreateReply(
      DOKAN_CORE_STATUS_SUCCESS, DOKAN_CORE_FILE_DOES_NOT_EXIST, true,
      DOKAN_CORE_FILE_OPEN_IF, true, &st, &info));
  EXPECT_EQ(st, DOKAN_CORE_STATUS_SUCCESS);
  EXPECT_EQ(info, DOKAN_CORE_FILE_DOES_NOT_EXIST);

  ASSERT_TRUE(DokanCoreNormalizeCreateReply(
      DOKAN_CORE_STATUS_SUCCESS, DOKAN_CORE_FILE_OPENED, false,
      DOKAN_CORE_FILE_OPEN, true, &st, &info));
  EXPECT_EQ(st, DOKAN_CORE_STATUS_INVALID_PARAMETER);
  EXPECT_EQ(info, 0u);

  ASSERT_TRUE(DokanCoreNormalizeCreateReply(DOKAN_CORE_STATUS_SUCCESS,
                                            DOKAN_CORE_FILE_EXISTS, false,
                                            0x101u, true, &st, &info));
  EXPECT_EQ(st, DOKAN_CORE_STATUS_INVALID_PARAMETER);
  EXPECT_EQ(info, 0u);

  // High 32 bits set on reply_info are rejected without truncation.
  ASSERT_TRUE(DokanCoreNormalizeCreateReply(
      DOKAN_CORE_STATUS_SUCCESS, 0x100000001ull, false, DOKAN_CORE_FILE_OPEN,
      false, &st, &info));
  EXPECT_EQ(st, DOKAN_CORE_STATUS_INVALID_PARAMETER);
  EXPECT_EQ(info, 0u);

  // SL_OPEN_TARGET_DIRECTORY does not rewrite OBJECT_NAME_NOT_FOUND.
  ASSERT_TRUE(DokanCoreNormalizeCreateReply(
      DOKAN_CORE_STATUS_OBJECT_NAME_NOT_FOUND, 0u, true,
      DOKAN_CORE_FILE_OPEN_IF, true, &st, &info));
  EXPECT_EQ(st, DOKAN_CORE_STATUS_OBJECT_NAME_NOT_FOUND);
  EXPECT_EQ(info, 0u);

  // Non-zero NT_SUCCESS status normalizes to INVALID_PARAMETER with info=0,
  // even when reply_info is FILE_DOES_NOT_EXIST.
  ASSERT_TRUE(DokanCoreNormalizeCreateReply(
      0x00000103u, DOKAN_CORE_FILE_DOES_NOT_EXIST, false, DOKAN_CORE_FILE_OPEN,
      false, &st, &info));
  EXPECT_EQ(st, DOKAN_CORE_STATUS_INVALID_PARAMETER);
  EXPECT_EQ(info, 0u);
}

TEST(CreateRulesTest, NormalizeCreateReplyNullOutputsAndTruthTable) {
  uint32_t out_status = 0u;
  uint64_t out_info = 0u;
  EXPECT_FALSE(DokanCoreNormalizeCreateReply(DOKAN_CORE_STATUS_SUCCESS, 1u,
                                             false, DOKAN_CORE_FILE_OPEN, false,
                                             nullptr, &out_info));
  EXPECT_FALSE(DokanCoreNormalizeCreateReply(DOKAN_CORE_STATUS_SUCCESS, 1u,
                                             false, DOKAN_CORE_FILE_OPEN, false,
                                             &out_status, nullptr));

  constexpr uint32_t kStatusPending = 0x00000103u;
  constexpr uint32_t kStatusReparse = 0x00000104u;
  constexpr uint32_t kStatusOplockBreakInProgress = 0x00000108u;
  constexpr uint32_t kStatusMaxSuccess = 0x7FFFFFFFu;
  constexpr uint32_t kStatusBufferOverflow = 0x80000005u;
  constexpr uint32_t kStatusAccessDenied = 0xC0000022u;
  constexpr uint32_t kStatusObjectPathNotFound = 0xC000003Au;
  constexpr uint32_t kStatusFileIsADirectory = 0xC00000BAu;

  constexpr uint32_t kStatuses[] = {
      DOKAN_CORE_STATUS_SUCCESS,
      kStatusPending,
      kStatusReparse,
      kStatusOplockBreakInProgress,
      kStatusMaxSuccess,
      kStatusBufferOverflow,
      kStatusAccessDenied,
      DOKAN_CORE_STATUS_OBJECT_NAME_NOT_FOUND,
      DOKAN_CORE_STATUS_OBJECT_NAME_COLLISION,
      kStatusObjectPathNotFound,
      kStatusFileIsADirectory,
      DOKAN_CORE_STATUS_NOT_A_DIRECTORY,
      DOKAN_CORE_STATUS_MEDIA_WRITE_PROTECTED,
  };
  constexpr uint32_t kDispositions[] = {
      DOKAN_CORE_FILE_SUPERSEDE,
      DOKAN_CORE_FILE_OPEN,
      DOKAN_CORE_FILE_CREATE,
      DOKAN_CORE_FILE_OPEN_IF,
      DOKAN_CORE_FILE_OVERWRITE,
      DOKAN_CORE_FILE_OVERWRITE_IF,
      6u,
      0xFFu,
      0x101u,
  };

  for (bool is_read_only : {false, true}) {
    for (uint32_t disp : kDispositions) {
      for (uint32_t st : kStatuses) {
        CheckNormalizeReplyAllInfos(is_read_only, disp, st);
      }
    }
  }
}

TEST(CreateRulesTest, ValidateCreateReplyDirectoryTruthTable) {
  // Include unrelated option bits and packed disposition bytes in bits 24..31
  // (0 == FILE_SUPERSEDE and FILE_OVERWRITE) to confirm only
  // FILE_DIRECTORY_FILE and FILE_NON_DIRECTORY_FILE are read from
  // create_options, while effective_disposition is taken from its own argument.
  constexpr uint32_t kBaseOptions[] = {
      0u,
      (DOKAN_CORE_FILE_OVERWRITE << 24u) | 0x00000020u |
          DOKAN_CORE_FILE_DELETE_ON_CLOSE,
  };
  constexpr uint32_t kDispositions[] = {
      DOKAN_CORE_FILE_SUPERSEDE,
      DOKAN_CORE_FILE_OPEN,
      DOKAN_CORE_FILE_CREATE,
      DOKAN_CORE_FILE_OPEN_IF,
      DOKAN_CORE_FILE_OVERWRITE,
      DOKAN_CORE_FILE_OVERWRITE_IF,
      6u,
      0xFFu,
      0x101u,
  };
  for (uint32_t base : kBaseOptions) {
    for (uint32_t disp : kDispositions) {
      for (uint32_t mask = 0u; mask < 64u; ++mask) {
        const bool want_dir = (mask & (1u << 0)) != 0u;
        const bool want_non_dir = (mask & (1u << 1)) != 0u;
        const bool open_target_dir = (mask & (1u << 2)) != 0u;
        const bool fcb_is_dir = (mask & (1u << 3)) != 0u;
        const bool fcb_known_file = (mask & (1u << 4)) != 0u;
        const bool reply_is_dir = (mask & (1u << 5)) != 0u;
        const uint32_t opts =
            base | (want_dir ? DOKAN_CORE_FILE_DIRECTORY_FILE : 0u) |
            (want_non_dir ? DOKAN_CORE_FILE_NON_DIRECTORY_FILE : 0u);
        SCOPED_TRACE(::testing::Message()
                     << "base=0x" << std::hex << base << " disp=0x" << disp
                     << " mask=0x" << mask);
        EXPECT_EQ(DokanCoreValidateCreateReplyDirectory(
                      opts, disp, open_target_dir, fcb_is_dir, fcb_known_file,
                      reply_is_dir),
                  ExpectedCreateReplyDirectoryValid(
                      disp, want_dir, want_non_dir, open_target_dir, fcb_is_dir,
                      fcb_known_file, reply_is_dir));
      }
    }
  }
}

TEST(CreateRulesTest, IsAttributeOnlyAccessAllBitsAndCombinations) {
  EXPECT_EQ(DOKAN_CORE_ATTRIBUTE_ONLY_ACCESS_MASK, 0x00100180u);
  EXPECT_FALSE(DokanCoreIsAttributeOnlyAccess(0u, false));
  EXPECT_FALSE(DokanCoreIsAttributeOnlyAccess(0u, true));

  for (uint32_t bit = 0u; bit < 32u; ++bit) {
    const uint32_t mask = 1u << bit;
    const bool expected = mask == DOKAN_CORE_FILE_READ_ATTRIBUTES ||
                          mask == DOKAN_CORE_FILE_WRITE_ATTRIBUTES ||
                          mask == DOKAN_CORE_SYNCHRONIZE;
    SCOPED_TRACE(::testing::Message()
                 << "bit=" << bit << " mask=0x" << std::hex << mask);
    EXPECT_EQ(DokanCoreIsAttributeOnlyAccess(mask, false), expected);
    EXPECT_FALSE(DokanCoreIsAttributeOnlyAccess(mask, true));
    EXPECT_EQ(DokanCoreIsAttributeOnlyAccess(
                  mask | DOKAN_CORE_ATTRIBUTE_ONLY_ACCESS_MASK, false),
              expected);
  }

  constexpr uint32_t kAllowedCombos[] = {
      DOKAN_CORE_FILE_READ_ATTRIBUTES | DOKAN_CORE_FILE_WRITE_ATTRIBUTES,
      DOKAN_CORE_FILE_READ_ATTRIBUTES | DOKAN_CORE_SYNCHRONIZE,
      DOKAN_CORE_FILE_WRITE_ATTRIBUTES | DOKAN_CORE_SYNCHRONIZE,
      DOKAN_CORE_ATTRIBUTE_ONLY_ACCESS_MASK,
  };
  for (uint32_t mask : kAllowedCombos) {
    EXPECT_TRUE(DokanCoreIsAttributeOnlyAccess(mask, false));
    EXPECT_FALSE(DokanCoreIsAttributeOnlyAccess(mask, true));
  }

  // READ_CONTROL, FILE_READ_EA, DELETE, ACCESS_SYSTEM_SECURITY,
  // MAXIMUM_ALLOWED, and GENERIC_READ must stay excluded.
  constexpr uint32_t kRejectedCombos[] = {
      0x00120080u, 0x00100088u, 0x00110080u,
      0x01100080u, 0x02100080u, 0x80000000u,
  };
  for (uint32_t mask : kRejectedCombos) {
    EXPECT_FALSE(DokanCoreIsAttributeOnlyAccess(mask, false));
  }
}

TEST(CreateRulesTest, ExclusiveOplockOpenCountTruthTable) {
  // Single handle (data or attribute-only) sees OpenCount == 1.
  EXPECT_EQ(DokanCoreExclusiveOplockOpenCount(1u, 0u, false, true), 1u);
  EXPECT_EQ(DokanCoreExclusiveOplockOpenCount(1u, 1u, true, true), 1u);
  EXPECT_EQ(DokanCoreExclusiveOplockOpenCount(1u, 1u, true, false), 1u);

  // Data handle + attribute-only peer: data requester sees 1 on modern and 2 on
  // legacy; attribute-only requester still counts itself and sees 2.
  EXPECT_EQ(DokanCoreExclusiveOplockOpenCount(2u, 1u, false, true), 1u);
  EXPECT_EQ(DokanCoreExclusiveOplockOpenCount(2u, 1u, false, false), 2u);
  EXPECT_EQ(DokanCoreExclusiveOplockOpenCount(2u, 1u, true, true), 2u);
  EXPECT_EQ(DokanCoreExclusiveOplockOpenCount(2u, 1u, true, false), 2u);

  // Two attribute-only handles: modern sees 1 (peer excluded, self counted),
  // legacy sees 2.
  EXPECT_EQ(DokanCoreExclusiveOplockOpenCount(2u, 2u, true, true), 1u);
  EXPECT_EQ(DokanCoreExclusiveOplockOpenCount(2u, 2u, true, false), 2u);

  // Multiple peers: 1 data + 2 attr-only, and 2 data + 1 attr-only.
  EXPECT_EQ(DokanCoreExclusiveOplockOpenCount(3u, 2u, false, true), 1u);
  EXPECT_EQ(DokanCoreExclusiveOplockOpenCount(3u, 2u, true, true), 2u);
  EXPECT_EQ(DokanCoreExclusiveOplockOpenCount(3u, 2u, false, false), 3u);
  EXPECT_EQ(DokanCoreExclusiveOplockOpenCount(3u, 1u, false, true), 2u);
  EXPECT_EQ(DokanCoreExclusiveOplockOpenCount(3u, 1u, true, true), 3u);

  // Zero-open and inconsistent inputs fall back to total_open_or_pending
  // without subtraction (so any total >= 2 denies an exclusive oplock).
  EXPECT_EQ(DokanCoreExclusiveOplockOpenCount(0u, 0u, false, true), 0u);
  EXPECT_EQ(DokanCoreExclusiveOplockOpenCount(1u, 1u, false, true), 1u);
  EXPECT_EQ(DokanCoreExclusiveOplockOpenCount(2u, 2u, false, true), 2u);
  EXPECT_EQ(DokanCoreExclusiveOplockOpenCount(2u, 5u, true, true), 2u);
  EXPECT_EQ(DokanCoreExclusiveOplockOpenCount(2u, 5u, false, true), 2u);
  EXPECT_EQ(DokanCoreExclusiveOplockOpenCount(2u, 0u, true, true), 2u);
  EXPECT_EQ(DokanCoreExclusiveOplockOpenCount(0u, 0u, true, true), 0u);
  EXPECT_EQ(DokanCoreExclusiveOplockOpenCount(0u, 1u, false, true), 0u);
}

TEST(CreateRulesTest, ValidateCreateReplyFlagsAndSizes) {
  // All valid flag combinations succeed when reserved0 == 0 and sizes match
  // HAS_SIZES semantics.
  for (uint32_t flags = 0u; flags <= DOKAN_CORE_CREATE_REPLY_VALID_FLAGS;
       ++flags) {
    SCOPED_TRACE(::testing::Message() << "flags=0x" << std::hex << flags);
    const bool has_sizes = (flags & DOKAN_CORE_CREATE_REPLY_HAS_SIZES) != 0u;
    EXPECT_TRUE(DokanCoreValidateCreateReplyFlags(flags, 0u, true, 0, 0));
    EXPECT_EQ(DokanCoreValidateCreateReplyFlags(flags, 0u, true, 128, 512),
              has_sizes);
    EXPECT_EQ(DokanCoreValidateCreateReplyFlags(flags, 0u, true, INT64_MAX,
                                                INT64_MAX),
              has_sizes);
    // Sparse / un-clamped alloc < eof is accepted at validation (clamped in
    // the FCB header only).
    EXPECT_EQ(DokanCoreValidateCreateReplyFlags(flags, 0u, true, 10000, 4096),
              has_sizes);
    EXPECT_EQ(DokanCoreValidateCreateReplyFlags(flags, 0u, true, 1, 0),
              has_sizes);
    EXPECT_EQ(DokanCoreValidateCreateReplyFlags(flags, 0u, true, 0, 1),
              has_sizes);
    EXPECT_FALSE(DokanCoreValidateCreateReplyFlags(flags, 0u, true, -1, 0));
    EXPECT_FALSE(DokanCoreValidateCreateReplyFlags(flags, 0u, true, 0, -1));
    EXPECT_FALSE(
        DokanCoreValidateCreateReplyFlags(flags, 0u, true, INT64_MIN, 0));
    EXPECT_FALSE(
        DokanCoreValidateCreateReplyFlags(flags, 0u, true, 0, INT64_MIN));

    // Failure replies ignore EndOfFile/AllocationSize when flags and reserved0
    // are valid, matching Write and SetFile reply validators.
    EXPECT_TRUE(DokanCoreValidateCreateReplyFlags(flags, 0u, false, -1, -1));
    EXPECT_TRUE(DokanCoreValidateCreateReplyFlags(flags, 0u, false, 42, 99));

    // Non-zero Reserved0 is rejected on both success and failure replies.
    EXPECT_FALSE(DokanCoreValidateCreateReplyFlags(flags, 1u, true, 0, 0));
    EXPECT_FALSE(DokanCoreValidateCreateReplyFlags(flags, 1u, false, 0, 0));
    EXPECT_FALSE(
        DokanCoreValidateCreateReplyFlags(flags, 0x80000000u, true, 0, 0));
    EXPECT_FALSE(
        DokanCoreValidateCreateReplyFlags(flags, 0x80000000u, false, 0, 0));
  }

  // Every unknown flag bit is rejected on both success and failure replies.
  for (uint32_t bit = 0u; bit < 32u; ++bit) {
    const uint32_t mask = 1u << bit;
    if ((mask & DOKAN_CORE_CREATE_REPLY_VALID_FLAGS) != 0u) {
      continue;
    }
    SCOPED_TRACE(::testing::Message() << "unknown_bit=" << bit);
    EXPECT_FALSE(DokanCoreValidateCreateReplyFlags(mask, 0u, true, 0, 0));
    EXPECT_FALSE(DokanCoreValidateCreateReplyFlags(mask, 0u, false, 0, 0));
    EXPECT_FALSE(DokanCoreValidateCreateReplyFlags(
        mask | DOKAN_CORE_CREATE_REPLY_HAS_SIZES, 0u, true, 0, 0));
  }
}

TEST(CreateRulesTest, ValidateCreateGrantedAccessFlagClearAndRequireToggle) {
  constexpr uint32_t kFileReadData = 0x00000001u;
  constexpr uint32_t kFileGenericRead = 0x00120089u;
  constexpr uint32_t kMax = DOKAN_CORE_MAXIMUM_ALLOWED;

  // Flag clear with granted == 0 on explicit open always passes.
  EXPECT_EQ(
      DokanCoreValidateCreateGrantedAccess(false, 0u, kFileReadData, 0u, false),
      DOKAN_CORE_STATUS_SUCCESS);
  EXPECT_EQ(
      DokanCoreValidateCreateGrantedAccess(false, 0u, kFileReadData, 0u, true),
      DOKAN_CORE_STATUS_SUCCESS);

  // Flag clear with granted == 0 on MAXIMUM_ALLOWED depends on
  // require_on_max_allowed.
  EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(false, 0u, kMax, 0u, false),
            DOKAN_CORE_STATUS_SUCCESS);
  EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(false, 0u, kMax, 0u, true),
            DOKAN_CORE_STATUS_INVALID_PARAMETER);
  EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(
                false, 0u, kMax | kFileReadData, kFileReadData, true),
            DOKAN_CORE_STATUS_INVALID_PARAMETER);
  EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(false, 0u, kMax, kFileReadData,
                                                 true),
            DOKAN_CORE_STATUS_INVALID_PARAMETER);
  EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(
                false, 0u, kMax | DOKAN_CORE_ACCESS_SYSTEM_SECURITY, 0u, true),
            DOKAN_CORE_STATUS_INVALID_PARAMETER);
  // MAXIMUM_ALLOWED in prev alone (already resolved from remaining) does not
  // require HAS_GRANTED_ACCESS.
  EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(false, 0u, kFileReadData, kMax,
                                                 true),
            DOKAN_CORE_STATUS_SUCCESS);
  EXPECT_EQ(
      DokanCoreValidateCreateGrantedAccess(false, 0u, 0u, kFileReadData, true),
      DOKAN_CORE_STATUS_SUCCESS);

  // Non-zero granted with flag clear is always rejected.
  EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(false, kFileReadData,
                                                 kFileReadData, 0u, false),
            DOKAN_CORE_STATUS_INVALID_PARAMETER);
  EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(false, kFileReadData,
                                                 kFileReadData, 0u, true),
            DOKAN_CORE_STATUS_INVALID_PARAMETER);
  EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(false, kFileGenericRead, kMax,
                                                 0u, false),
            DOKAN_CORE_STATUS_INVALID_PARAMETER);
  EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(false, kFileGenericRead, kMax,
                                                 0u, true),
            DOKAN_CORE_STATUS_INVALID_PARAMETER);
}

TEST(CreateRulesTest, ValidateCreateGrantedAccessRejectsNonMaximumAllowed) {
  constexpr uint32_t kFileReadData = 0x00000001u;
  for (bool require : {false, true}) {
    EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(
                  true, DOKAN_CORE_FILE_ALL_ACCESS, kFileReadData, 0u, require),
              DOKAN_CORE_STATUS_INVALID_PARAMETER);
    EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(true, kFileReadData,
                                                   kFileReadData, 0u, require),
              DOKAN_CORE_STATUS_INVALID_PARAMETER);
    EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(true, 0u, 0u, kFileReadData,
                                                   require),
              DOKAN_CORE_STATUS_INVALID_PARAMETER);
    // MAXIMUM_ALLOWED in prev (not remaining) does not enable
    // HAS_GRANTED_ACCESS.
    EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(
                  true, kFileReadData, kFileReadData,
                  DOKAN_CORE_MAXIMUM_ALLOWED, require),
              DOKAN_CORE_STATUS_INVALID_PARAMETER);
  }
}

TEST(CreateRulesTest, ValidateCreateGrantedAccessAll32BitsAndSacl) {
  constexpr uint32_t kMax = DOKAN_CORE_MAXIMUM_ALLOWED;
  constexpr uint32_t kSacl = DOKAN_CORE_ACCESS_SYSTEM_SECURITY;
  constexpr uint32_t kFileReadData = 0x00000001u;

  for (uint32_t bit = 0u; bit < 32u; ++bit) {
    const uint32_t mask = 1u << bit;
    const bool in_file_all = (mask & DOKAN_CORE_FILE_ALL_ACCESS) != 0u;
    SCOPED_TRACE(::testing::Message()
                 << "bit=" << bit << " mask=0x" << std::hex << mask);
    const uint32_t expected = in_file_all ? DOKAN_CORE_STATUS_SUCCESS
                                          : DOKAN_CORE_STATUS_INVALID_PARAMETER;
    EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(true, mask, kMax, 0u, false),
              expected);
    EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(true, mask | kFileReadData,
                                                   kMax, 0u, true),
              expected);
  }

  // Explicit checks for MAXIMUM_ALLOWED and all GENERIC_* bits.
  for (uint32_t bad :
       {DOKAN_CORE_MAXIMUM_ALLOWED, DOKAN_CORE_GENERIC_ALL,
        DOKAN_CORE_GENERIC_EXECUTE, DOKAN_CORE_GENERIC_WRITE,
        DOKAN_CORE_GENERIC_READ, DOKAN_CORE_GENERIC_ACCESS_MASK}) {
    EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(true, bad, kMax, 0u, false),
              DOKAN_CORE_STATUS_INVALID_PARAMETER);
    EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(true, bad, kMax, 0u, true),
              DOKAN_CORE_STATUS_INVALID_PARAMETER);
  }

  // Full FILE_ALL_ACCESS is permitted on MAXIMUM_ALLOWED.
  EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(
                true, DOKAN_CORE_FILE_ALL_ACCESS, kMax, 0u, true),
            DOKAN_CORE_STATUS_SUCCESS);

  // ACCESS_SYSTEM_SECURITY is rejected when unrequested, and allowed when
  // present in remaining or prev.
  EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(true, kSacl, kMax, 0u, false),
            DOKAN_CORE_STATUS_INVALID_PARAMETER);
  EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(true, kFileReadData | kSacl,
                                                 kMax | kSacl, 0u, false),
            DOKAN_CORE_STATUS_SUCCESS);
  EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(true, kFileReadData | kSacl,
                                                 kMax, kSacl, false),
            DOKAN_CORE_STATUS_SUCCESS);
  EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(true, kFileReadData, kMax,
                                                 kSacl, false),
            DOKAN_CORE_STATUS_SUCCESS);
  // Missing ACCESS_SYSTEM_SECURITY when explicitly in remaining (not prev).
  EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(true, kFileReadData,
                                                 kMax | kSacl, 0u, false),
            DOKAN_CORE_STATUS_ACCESS_DENIED);
  // Out-of-mask bits fail STATUS_INVALID_PARAMETER even when required bits are
  // also missing.
  EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(true, DOKAN_CORE_GENERIC_READ,
                                                 kMax | kSacl, 0u, false),
            DOKAN_CORE_STATUS_INVALID_PARAMETER);
}

TEST(CreateRulesTest, ValidateCreateGrantedAccessMixedAndZeroMasks) {
  constexpr uint32_t kMax = DOKAN_CORE_MAXIMUM_ALLOWED;
  constexpr uint32_t kFileReadData = 0x00000001u;
  constexpr uint32_t kFileWriteData = 0x00000002u;
  constexpr uint32_t kFileGenericRead = 0x00120089u;

  // Mixed MAXIMUM_ALLOWED | FILE_WRITE_DATA requires FILE_WRITE_DATA in
  // granted | prev.
  for (bool require : {false, true}) {
    EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(
                  true, kFileGenericRead, kMax | kFileWriteData, 0u, require),
              DOKAN_CORE_STATUS_ACCESS_DENIED);
    EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(
                  true, kFileGenericRead | kFileWriteData,
                  kMax | kFileWriteData, 0u, require),
              DOKAN_CORE_STATUS_SUCCESS);
    EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(true, kFileGenericRead,
                                                   kMax | kFileWriteData,
                                                   kFileWriteData, require),
              DOKAN_CORE_STATUS_SUCCESS);
    EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(
                  true, 0u, kMax | kFileWriteData, kFileWriteData, require),
              DOKAN_CORE_STATUS_SUCCESS);
    EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(true, 0u, kMax,
                                                   kFileReadData, require),
              DOKAN_CORE_STATUS_SUCCESS);
    EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(
                  true, 0u, kMax | kFileWriteData, kFileReadData, require),
              DOKAN_CORE_STATUS_ACCESS_DENIED);
  }
  EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(
                true, kFileGenericRead, kMax | kFileReadData, 0u, true),
            DOKAN_CORE_STATUS_SUCCESS);

  // Zero granted fails STATUS_ACCESS_DENIED when prev == 0.
  EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(true, 0u, kMax, 0u, false),
            DOKAN_CORE_STATUS_ACCESS_DENIED);
  EXPECT_EQ(DokanCoreValidateCreateGrantedAccess(true, 0u, kMax, 0u, true),
            DOKAN_CORE_STATUS_ACCESS_DENIED);
}

}  // namespace
