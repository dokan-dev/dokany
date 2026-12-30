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

void CheckNormalizeReplyCase(bool is_read_only, uint32_t disp,
                             bool open_target_dir, uint32_t st) {
  constexpr uint64_t kSentinelInfo = 5u;
  uint32_t out_status = 0xDEADBEEFu;
  uint64_t out_info = 0xCAFEBABEull;
  ASSERT_TRUE(DokanCoreNormalizeCreateReply(st, kSentinelInfo, is_read_only,
                                            disp, open_target_dir, &out_status,
                                            &out_info));

  uint32_t expected_status = st;
  uint64_t expected_info = kSentinelInfo;
  if (is_read_only && disp == DOKAN_CORE_FILE_OPEN_IF && !open_target_dir &&
      st == DOKAN_CORE_STATUS_OBJECT_NAME_NOT_FOUND) {
    expected_status = DOKAN_CORE_STATUS_MEDIA_WRITE_PROTECTED;
  } else if ((st & 0x80000000u) == 0u && st != DOKAN_CORE_STATUS_SUCCESS) {
    expected_status = DOKAN_CORE_STATUS_INVALID_PARAMETER;
    expected_info = 0u;
  }
  EXPECT_EQ(out_status, expected_status);
  EXPECT_EQ(out_info, expected_info);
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

  // Non-missing errors stay untouched on read-only FILE_OPEN_IF.
  ASSERT_TRUE(DokanCoreNormalizeCreateReply(DOKAN_CORE_STATUS_NOT_A_DIRECTORY,
                                            7u, true, DOKAN_CORE_FILE_OPEN_IF,
                                            false, &st, &info));
  EXPECT_EQ(st, DOKAN_CORE_STATUS_NOT_A_DIRECTORY);
  EXPECT_EQ(info, 7u);

  ASSERT_TRUE(DokanCoreNormalizeCreateReply(DOKAN_CORE_STATUS_ACCESS_DENIED, 3u,
                                            true, DOKAN_CORE_FILE_OPEN_IF,
                                            false, &st, &info));
  EXPECT_EQ(st, DOKAN_CORE_STATUS_ACCESS_DENIED);
  EXPECT_EQ(info, 3u);

  // SL_OPEN_TARGET_DIRECTORY does not rewrite OBJECT_NAME_NOT_FOUND.
  ASSERT_TRUE(DokanCoreNormalizeCreateReply(
      DOKAN_CORE_STATUS_OBJECT_NAME_NOT_FOUND, 0u, true,
      DOKAN_CORE_FILE_OPEN_IF, true, &st, &info));
  EXPECT_EQ(st, DOKAN_CORE_STATUS_OBJECT_NAME_NOT_FOUND);

  // Non-zero NT_SUCCESS status normalizes to INVALID_PARAMETER with info=0.
  ASSERT_TRUE(DokanCoreNormalizeCreateReply(
      0x00000103u, 1u, false, DOKAN_CORE_FILE_OPEN, false, &st, &info));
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
  constexpr uint32_t kStatusBufferOverflow = 0x80000005u;
  constexpr uint32_t kStatusAccessDenied = 0xC0000022u;
  constexpr uint32_t kStatusObjectPathNotFound = 0xC000003Au;
  constexpr uint32_t kStatusFileIsADirectory = 0xC00000BAu;

  constexpr uint32_t kStatuses[] = {
      DOKAN_CORE_STATUS_SUCCESS,
      kStatusPending,
      kStatusReparse,
      kStatusOplockBreakInProgress,
      kStatusBufferOverflow,
      kStatusAccessDenied,
      DOKAN_CORE_STATUS_OBJECT_NAME_NOT_FOUND,
      kStatusObjectPathNotFound,
      kStatusFileIsADirectory,
      DOKAN_CORE_STATUS_NOT_A_DIRECTORY,
  };

  for (bool is_read_only : {false, true}) {
    for (uint32_t disp : kAllDispositions) {
      for (uint32_t st : kStatuses) {
        CheckNormalizeReplyCase(is_read_only, disp, false, st);
        CheckNormalizeReplyCase(is_read_only, disp, true, st);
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

}  // namespace
