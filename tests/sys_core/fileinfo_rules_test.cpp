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

#include "fileinfo_rules.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>

namespace {

constexpr bool kBoolStates[] = {false, true};

DOKAN_CORE_DISPOSITION_DECISION ExpectedDispositionEx(uint32_t flags,
                                                      bool ccb_delete_on_close,
                                                      bool fcb_delete_pending) {
  DOKAN_CORE_DISPOSITION_DECISION expected{};
  expected.status = DOKAN_CORE_STATUS_SUCCESS;
  expected.forward_to_usermode = false;
  expected.clear_ccb_delete_on_close = false;

  const bool want_delete = (flags & DOKAN_CORE_FILE_DISPOSITION_DELETE) != 0u;
  const bool on_close = (flags & DOKAN_CORE_FILE_DISPOSITION_ON_CLOSE) != 0u;
  if (on_close) {
    if (want_delete && !ccb_delete_on_close) {
      expected.status = DOKAN_CORE_STATUS_NOT_SUPPORTED;
    } else if (!want_delete && ccb_delete_on_close) {
      expected.forward_to_usermode = true;
      expected.clear_ccb_delete_on_close = true;
    }
    return expected;
  }

  expected.forward_to_usermode = (want_delete != fcb_delete_pending);
  return expected;
}

uint32_t ExpectedPositionStatus(int64_t offset, bool no_buf, uint32_t sector) {
  if (offset < 0) {
    return DOKAN_CORE_STATUS_INVALID_PARAMETER;
  }
  if (no_buf && sector > 0u &&
      (static_cast<uint64_t>(offset) % static_cast<uint64_t>(sector)) != 0u) {
    return DOKAN_CORE_STATUS_INVALID_PARAMETER;
  }
  return DOKAN_CORE_STATUS_SUCCESS;
}

void ExpectDispositionRejectedAcrossStates(uint32_t flags) {
  SCOPED_TRACE(flags);
  for (bool ccb_doc : kBoolStates) {
    for (bool fcb_dp : kBoolStates) {
      DOKAN_CORE_DISPOSITION_DECISION out{0x12345678u, true, true};
      ASSERT_TRUE(DokanCoreValidateDisposition(/*is_ex=*/true, flags, ccb_doc,
                                               fcb_dp, &out));
      EXPECT_EQ(out.status, DOKAN_CORE_STATUS_NOT_SUPPORTED);
      EXPECT_FALSE(out.forward_to_usermode);
      EXPECT_FALSE(out.clear_ccb_delete_on_close);
    }
  }
}

TEST(FileInfoRulesTest, RenameExFlagsAcceptsAllDefinedMasks) {
  EXPECT_EQ(DOKAN_CORE_VALID_FILE_RENAME_EX_FLAGS, 0x000001FFu);
  for (uint32_t flags = 0u; flags <= DOKAN_CORE_VALID_FILE_RENAME_EX_FLAGS;
       ++flags) {
    SCOPED_TRACE(flags);
    EXPECT_EQ(DokanCoreValidateRenameExFlags(flags), DOKAN_CORE_STATUS_SUCCESS);
  }
}

TEST(FileInfoRulesTest, RenameExFlagsRejectsEveryUndefinedBit) {
  constexpr uint32_t kValidCombos[] = {
      0u,
      DOKAN_CORE_FILE_RENAME_REPLACE_IF_EXISTS,
      DOKAN_CORE_FILE_RENAME_IGNORE_READONLY_ATTRIBUTE |
          DOKAN_CORE_FILE_RENAME_FORCE_RESIZE_SOURCE_SR,
      DOKAN_CORE_VALID_FILE_RENAME_EX_FLAGS,
  };
  for (uint32_t bit = 9u; bit < 32u; ++bit) {
    const uint32_t bad = 1u << bit;
    SCOPED_TRACE(bit);
    for (uint32_t valid : kValidCombos) {
      EXPECT_EQ(DokanCoreValidateRenameExFlags(bad | valid),
                DOKAN_CORE_STATUS_NOT_SUPPORTED);
    }
  }
  EXPECT_EQ(DokanCoreValidateRenameExFlags(UINT32_MAX),
            DOKAN_CORE_STATUS_NOT_SUPPORTED);
}

TEST(FileInfoRulesTest, DispositionRejectsNullOutputPointer) {
  EXPECT_FALSE(DokanCoreValidateDisposition(false, 0u, false, false, nullptr));
  EXPECT_FALSE(DokanCoreValidateDisposition(
      true, DOKAN_CORE_FILE_DISPOSITION_DELETE, true, true, nullptr));
}

TEST(FileInfoRulesTest, LegacyDispositionTreatsAnyNonZeroAsDelete) {
  constexpr uint32_t kLegacyValues[] = {0u, 1u, 2u, 0xFFu, UINT32_MAX};
  for (uint32_t raw : kLegacyValues) {
    SCOPED_TRACE(raw);
    const bool want_delete = (raw != 0u);
    for (bool ccb_doc : kBoolStates) {
      for (bool fcb_dp : kBoolStates) {
        DOKAN_CORE_DISPOSITION_DECISION out{0xDEADBEEFu, true, true};
        ASSERT_TRUE(DokanCoreValidateDisposition(/*is_ex=*/false, raw, ccb_doc,
                                                 fcb_dp, &out));
        EXPECT_EQ(out.status, DOKAN_CORE_STATUS_SUCCESS);
        EXPECT_EQ(out.forward_to_usermode, want_delete != fcb_dp);
        EXPECT_FALSE(out.clear_ccb_delete_on_close);
      }
    }
  }
}

TEST(FileInfoRulesTest, DispositionExExhaustiveDefinedMatrix) {
  EXPECT_EQ(DOKAN_CORE_VALID_FILE_DISPOSITION_EX_FLAGS, 0x0000001Fu);
  for (uint32_t flags = 0u; flags <= DOKAN_CORE_VALID_FILE_DISPOSITION_EX_FLAGS;
       ++flags) {
    SCOPED_TRACE(flags);
    for (bool ccb_doc : kBoolStates) {
      for (bool fcb_dp : kBoolStates) {
        const DOKAN_CORE_DISPOSITION_DECISION expected =
            ExpectedDispositionEx(flags, ccb_doc, fcb_dp);
        DOKAN_CORE_DISPOSITION_DECISION out{0xDEADBEEFu, true, true};
        ASSERT_TRUE(DokanCoreValidateDisposition(/*is_ex=*/true, flags, ccb_doc,
                                                 fcb_dp, &out));
        EXPECT_EQ(out.status, expected.status);
        EXPECT_EQ(out.forward_to_usermode, expected.forward_to_usermode);
        EXPECT_EQ(out.clear_ccb_delete_on_close,
                  expected.clear_ccb_delete_on_close);
      }
    }
  }
}

TEST(FileInfoRulesTest, DispositionExPinnedNtfsRows) {
  struct Row {
    uint32_t flags;
    bool ccb_doc;
    bool fcb_dp;
    uint32_t status;
    bool forward;
    bool clear_doc;
  };
  constexpr uint32_t kDel = DOKAN_CORE_FILE_DISPOSITION_DELETE;
  constexpr uint32_t kPosix = DOKAN_CORE_FILE_DISPOSITION_POSIX_SEMANTICS;
  constexpr uint32_t kOnClose = DOKAN_CORE_FILE_DISPOSITION_ON_CLOSE;
  constexpr uint32_t kIgnRo =
      DOKAN_CORE_FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE;
  constexpr uint32_t kOk = DOKAN_CORE_STATUS_SUCCESS;
  constexpr uint32_t kNotSup = DOKAN_CORE_STATUS_NOT_SUPPORTED;

  constexpr Row kRows[] = {
      {kDel | kOnClose, false, false, kNotSup, false, false},
      {kDel | kOnClose, false, true, kNotSup, false, false},
      {kOnClose, false, false, kOk, false, false},
      {kOnClose, false, true, kOk, false, false},
      {kDel | kOnClose, true, false, kOk, false, false},
      {kDel | kOnClose, true, true, kOk, false, false},
      {kDel | kPosix | kOnClose, true, false, kOk, false, false},
      {kOnClose, true, false, kOk, true, true},
      {kOnClose, true, true, kOk, true, true},
      {kOnClose | kIgnRo, true, false, kOk, true, true},
      {kOnClose | kPosix, true, false, kOk, true, true},
      {kPosix, false, false, kOk, false, false},
      {kIgnRo, false, false, kOk, false, false},
      {kDel, false, false, kOk, true, false},
      {kDel, false, true, kOk, false, false},
      {DOKAN_CORE_FILE_DISPOSITION_DO_NOT_DELETE, false, true, kOk, true,
       false},
      {DOKAN_CORE_FILE_DISPOSITION_DO_NOT_DELETE, true, false, kOk, false,
       false},
  };
  for (size_t i = 0; i < sizeof(kRows) / sizeof(kRows[0]); ++i) {
    SCOPED_TRACE(i);
    const Row &row = kRows[i];
    DOKAN_CORE_DISPOSITION_DECISION out{0xDEADBEEFu, true, true};
    ASSERT_TRUE(DokanCoreValidateDisposition(/*is_ex=*/true, row.flags,
                                             row.ccb_doc, row.fcb_dp, &out));
    EXPECT_EQ(out.status, row.status);
    EXPECT_EQ(out.forward_to_usermode, row.forward);
    EXPECT_EQ(out.clear_ccb_delete_on_close, row.clear_doc);
  }
}

TEST(FileInfoRulesTest, DispositionExRejectsEveryUndefinedBitBeforeState) {
  constexpr uint32_t kValidCombos[] = {
      DOKAN_CORE_FILE_DISPOSITION_DO_NOT_DELETE,
      DOKAN_CORE_FILE_DISPOSITION_DELETE,
      DOKAN_CORE_FILE_DISPOSITION_ON_CLOSE,
      DOKAN_CORE_FILE_DISPOSITION_DELETE | DOKAN_CORE_FILE_DISPOSITION_ON_CLOSE,
      DOKAN_CORE_VALID_FILE_DISPOSITION_EX_FLAGS,
  };
  for (uint32_t bit = 5u; bit < 32u; ++bit) {
    const uint32_t bad = 1u << bit;
    for (uint32_t valid : kValidCombos) {
      ExpectDispositionRejectedAcrossStates(bad | valid);
    }
  }
  ExpectDispositionRejectedAcrossStates(UINT32_MAX);
}

TEST(FileInfoRulesTest, PositionInfoRejectsNegativeAndUnalignedOffsets) {
  constexpr int64_t kOffsets[] = {
      INT64_MIN, -512, -1,   0,    1,         511,
      512,       513,  4095, 4096, INT64_MAX, INT64_MAX - 511,
  };
  constexpr uint32_t kSectorSizes[] = {0u, 1u, 512u, 1536u, 4096u, UINT32_MAX};

  for (int64_t offset : kOffsets) {
    SCOPED_TRACE(offset);
    for (uint32_t sector : kSectorSizes) {
      SCOPED_TRACE(sector);
      for (bool no_buf : kBoolStates) {
        EXPECT_EQ(DokanCoreValidatePositionInfo(offset, no_buf, sector),
                  ExpectedPositionStatus(offset, no_buf, sector));
      }
    }
  }

  // Spot-check non-power-of-two sector size and INT64_MAX-511 alignment.
  EXPECT_EQ(DokanCoreValidatePositionInfo(1536, true, 1536u),
            DOKAN_CORE_STATUS_SUCCESS);
  EXPECT_EQ(DokanCoreValidatePositionInfo(1024, true, 1536u),
            DOKAN_CORE_STATUS_INVALID_PARAMETER);
  EXPECT_EQ(DokanCoreValidatePositionInfo(INT64_MAX - 511, true, 512u),
            DOKAN_CORE_STATUS_SUCCESS);
  EXPECT_EQ(DokanCoreValidatePositionInfo(INT64_MAX, true, 512u),
            DOKAN_CORE_STATUS_INVALID_PARAMETER);
  EXPECT_EQ(DokanCoreValidatePositionInfo(static_cast<int64_t>(UINT32_MAX) * 2,
                                          true, UINT32_MAX),
            DOKAN_CORE_STATUS_SUCCESS);
}

TEST(FileInfoRulesTest, SetFileSizeRejectsOnlyNegativeValues) {
  EXPECT_EQ(DokanCoreValidateSetFileSize(INT64_MIN),
            DOKAN_CORE_STATUS_INVALID_PARAMETER);
  EXPECT_EQ(DokanCoreValidateSetFileSize(-4096),
            DOKAN_CORE_STATUS_INVALID_PARAMETER);
  EXPECT_EQ(DokanCoreValidateSetFileSize(-1),
            DOKAN_CORE_STATUS_INVALID_PARAMETER);
  EXPECT_EQ(DokanCoreValidateSetFileSize(0), DOKAN_CORE_STATUS_SUCCESS);
  EXPECT_EQ(DokanCoreValidateSetFileSize(1), DOKAN_CORE_STATUS_SUCCESS);
  EXPECT_EQ(DokanCoreValidateSetFileSize(4096), DOKAN_CORE_STATUS_SUCCESS);
  EXPECT_EQ(DokanCoreValidateSetFileSize(INT64_MAX), DOKAN_CORE_STATUS_SUCCESS);
}

}  // namespace
