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

#include "path_rules.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace {

std::vector<uint16_t> ToUtf16(std::u16string_view s) {
  std::vector<uint16_t> out;
  out.reserve(s.size());
  for (char16_t ch : s) {
    out.push_back(static_cast<uint16_t>(ch));
  }
  return out;
}

TEST(PathRulesTest, StartsWithUtf16Boundaries) {
  const auto str = ToUtf16(u"\\DosDevices\\G:");
  const auto prefix = ToUtf16(u"\\DosDevices\\");
  const auto wrong_case = ToUtf16(u"\\dosdevices\\");
  const size_t str_bytes = str.size() * sizeof(uint16_t);
  const size_t prefix_bytes = prefix.size() * sizeof(uint16_t);
  const size_t wrong_case_bytes = wrong_case.size() * sizeof(uint16_t);

  EXPECT_TRUE(DokanCoreStartsWithUtf16(str.data(), str_bytes, prefix.data(),
                                       prefix_bytes));
  EXPECT_TRUE(
      DokanCoreStartsWithUtf16(str.data(), str_bytes, str.data(), str_bytes));
  EXPECT_FALSE(DokanCoreStartsWithUtf16(str.data(), str_bytes,
                                        wrong_case.data(), wrong_case_bytes));
  EXPECT_FALSE(DokanCoreStartsWithUtf16(prefix.data(), prefix_bytes, str.data(),
                                        str_bytes));

  // Odd byte lengths are rejected cleanly (including 1-byte prefix vs empty).
  EXPECT_FALSE(DokanCoreStartsWithUtf16(str.data(), str_bytes - 1u,
                                        prefix.data(), prefix_bytes));
  EXPECT_FALSE(DokanCoreStartsWithUtf16(str.data(), str_bytes, prefix.data(),
                                        prefix_bytes - 1u));
  EXPECT_FALSE(DokanCoreStartsWithUtf16(str.data(), 0u, prefix.data(), 1u));
  EXPECT_FALSE(DokanCoreStartsWithUtf16(str.data(), 1u, nullptr, 0u));

  // Empty prefix matches any even-length string (including NULL with 0 bytes);
  // NULL non-empty prefix or string fails closed.
  EXPECT_TRUE(DokanCoreStartsWithUtf16(nullptr, 0u, nullptr, 0u));
  EXPECT_TRUE(DokanCoreStartsWithUtf16(str.data(), str_bytes, nullptr, 0u));
  EXPECT_FALSE(DokanCoreStartsWithUtf16(str.data(), str_bytes, nullptr, 2u));
  EXPECT_FALSE(DokanCoreStartsWithUtf16(nullptr, 0u, prefix.data(), 2u));
}

TEST(PathRulesTest, IsMountPointDriveLetterExactAndNullTerminated) {
  const auto no_nul = ToUtf16(u"\\DosDevices\\M:");
  EXPECT_TRUE(DokanCoreIsMountPointDriveLetter(
      no_nul.data(), no_nul.size() * sizeof(uint16_t)));

  auto with_nul = ToUtf16(u"\\DosDevices\\M:");
  with_nul.push_back(0);
  EXPECT_TRUE(DokanCoreIsMountPointDriveLetter(
      with_nul.data(), with_nul.size() * sizeof(uint16_t)));

  // Lowercase ASCII drive letter is accepted both non-terminated and
  // NUL-terminated.
  const auto lower_no_nul = ToUtf16(u"\\DosDevices\\m:");
  EXPECT_TRUE(DokanCoreIsMountPointDriveLetter(
      lower_no_nul.data(), lower_no_nul.size() * sizeof(uint16_t)));
  auto lower_with_nul = ToUtf16(u"\\DosDevices\\m:");
  lower_with_nul.push_back(0);
  EXPECT_TRUE(DokanCoreIsMountPointDriveLetter(
      lower_with_nul.data(), lower_with_nul.size() * sizeof(uint16_t)));

  // Trailing non-NUL character (e.g. `\DosDevices\M:\`) or extra NUL
  // (32 bytes) is rejected.
  const auto with_slash = ToUtf16(u"\\DosDevices\\M:\\");
  EXPECT_FALSE(DokanCoreIsMountPointDriveLetter(
      with_slash.data(), with_slash.size() * sizeof(uint16_t)));
  auto with_two_nuls = with_nul;
  with_two_nuls.push_back(0);
  EXPECT_FALSE(DokanCoreIsMountPointDriveLetter(
      with_two_nuls.data(), with_two_nuls.size() * sizeof(uint16_t)));

  // Empty, too-short, directory mount, missing colon, odd byte length, wrong
  // prefix, and NULL are rejected.
  EXPECT_FALSE(DokanCoreIsMountPointDriveLetter(no_nul.data(), 0u));
  EXPECT_FALSE(DokanCoreIsMountPointDriveLetter(no_nul.data(), 2u));
  EXPECT_FALSE(DokanCoreIsMountPointDriveLetter(no_nul.data(), 26u));
  const auto dir_mount = ToUtf16(u"\\DosDevices\\C:\\mnt");
  EXPECT_FALSE(DokanCoreIsMountPointDriveLetter(
      dir_mount.data(), dir_mount.size() * sizeof(uint16_t)));
  const auto no_colon = ToUtf16(u"\\DosDevices\\MX");
  EXPECT_FALSE(DokanCoreIsMountPointDriveLetter(
      no_colon.data(), no_colon.size() * sizeof(uint16_t)));
  const auto wrong_prefix = ToUtf16(u"\\dosdevices\\M:");
  EXPECT_FALSE(DokanCoreIsMountPointDriveLetter(
      wrong_prefix.data(), wrong_prefix.size() * sizeof(uint16_t)));
  EXPECT_FALSE(DokanCoreIsMountPointDriveLetter(
      no_nul.data(), no_nul.size() * sizeof(uint16_t) - 1u));
  EXPECT_FALSE(DokanCoreIsMountPointDriveLetter(nullptr, 28));
}

TEST(PathRulesTest, SearchUtf16CharFindsFirstOrMinusOne) {
  const auto path = ToUtf16(u"\\dir\\file:stream:extra");
  EXPECT_EQ(DokanCoreSearchUtf16Char(path.data(), path.size() * 2u, u':'), 9);
  EXPECT_EQ(DokanCoreSearchUtf16Char(path.data(), path.size() * 2u, u'\\'), 0);
  EXPECT_EQ(DokanCoreSearchUtf16Char(path.data(), path.size() * 2u, u'Z'), -1);
  // Trailing odd byte is ignored safely.
  EXPECT_EQ(DokanCoreSearchUtf16Char(path.data(), 19u, u':'), -1);
  EXPECT_EQ(DokanCoreSearchUtf16Char(path.data(), 20u, u':'), 9);
  EXPECT_EQ(DokanCoreSearchUtf16Char(nullptr, 20u, u':'), -1);

  // Zero-length, single odd byte, and last-code-unit boundaries.
  EXPECT_EQ(DokanCoreSearchUtf16Char(path.data(), 0u, u'\\'), -1);
  EXPECT_EQ(DokanCoreSearchUtf16Char(nullptr, 0u, u'\\'), -1);
  EXPECT_EQ(DokanCoreSearchUtf16Char(path.data(), 1u, u'\\'), -1);
  const auto tail = ToUtf16(u"\\dir\\file:xyz");
  const size_t tail_bytes = tail.size() * sizeof(uint16_t);
  EXPECT_EQ(DokanCoreSearchUtf16Char(tail.data(), tail_bytes, u'z'),
            static_cast<int32_t>(tail.size() - 1u));
  EXPECT_EQ(DokanCoreSearchUtf16Char(tail.data(), tail_bytes - 1u, u'z'), -1);

  // Embedded NUL does not terminate the length-bounded search and can itself
  // be matched.
  auto embedded_nul = ToUtf16(u"ab");
  embedded_nul.push_back(0u);
  embedded_nul.push_back(static_cast<uint16_t>(u'z'));
  const size_t emb_bytes = embedded_nul.size() * sizeof(uint16_t);
  EXPECT_EQ(DokanCoreSearchUtf16Char(embedded_nul.data(), emb_bytes, 0u), 2);
  EXPECT_EQ(DokanCoreSearchUtf16Char(embedded_nul.data(), emb_bytes, u'z'), 3);
}

TEST(PathRulesTest, HasUncBoundaryAndServerPrefix) {
  auto has_boundary = [](std::u16string_view p, std::u16string_view pref) {
    const auto pv = ToUtf16(p);
    const auto fv = ToUtf16(pref);
    return DokanCoreHasUncBoundary(pv.empty() ? nullptr : pv.data(), pv.size(),
                                   fv.empty() ? nullptr : fv.data(), fv.size());
  };

  EXPECT_FALSE(DokanCoreHasUncBoundary(nullptr, 0u, nullptr, 0u));
  EXPECT_FALSE(has_boundary(u"\\server\\docs", u""));
  EXPECT_FALSE(has_boundary(u"", u"\\server\\docs"));
  EXPECT_FALSE(has_boundary(u"\\server\\do", u"\\server\\docs"));

  // Exact match and backslash-delimited suffix satisfy the boundary.
  EXPECT_TRUE(has_boundary(u"\\server\\docs", u"\\server\\docs"));
  EXPECT_TRUE(has_boundary(u"\\server\\docs\\", u"\\server\\docs"));
  EXPECT_TRUE(has_boundary(u"\\server\\docs\\file.txt", u"\\server\\docs"));
  EXPECT_TRUE(has_boundary(u"\\server\\docs\\file.txt", u"\\server\\docs\\"));
  EXPECT_TRUE(has_boundary(u"\\foo", u"\\"));

  // Non-boundary continuations (sibling share, sibling server, colon stream).
  EXPECT_FALSE(has_boundary(u"\\server\\docs-2", u"\\server\\docs"));
  EXPECT_FALSE(has_boundary(u"\\server\\docs-2\\file.txt", u"\\server\\docs"));
  EXPECT_FALSE(has_boundary(u"\\server-2\\docs", u"\\server"));
  EXPECT_FALSE(has_boundary(u"\\server\\docs:stream", u"\\server\\docs"));
  EXPECT_TRUE(has_boundary(u"\\server\\docs-2", u"\\server"));
  EXPECT_TRUE(has_boundary(u"\\server\\do", u"\\server"));
  EXPECT_TRUE(has_boundary(u"\\server", u"\\server"));

  auto server_len = [](std::u16string_view unc) {
    const auto uv = ToUtf16(unc);
    return DokanCoreFindUncServerPrefixChars(uv.empty() ? nullptr : uv.data(),
                                             uv.size());
  };

  EXPECT_EQ(DokanCoreFindUncServerPrefixChars(nullptr, 4u), 0u);
  EXPECT_EQ(server_len(u""), 0u);
  EXPECT_EQ(server_len(u"\\"), 0u);
  EXPECT_EQ(server_len(u"\\\\"), 0u);
  EXPECT_EQ(server_len(u"\\\\server\\docs"), 0u);
  EXPECT_EQ(server_len(u"server\\docs"), 0u);
  EXPECT_EQ(server_len(u"\\server"), 0u);
  EXPECT_EQ(server_len(u"\\server\\"), 7u);
  EXPECT_EQ(server_len(u"\\server\\docs"), 7u);
  EXPECT_EQ(server_len(u"\\server\\docs\\"), 7u);
}

TEST(PathRulesTest, UncStripLengthPreservesLeadingBackslash) {
  auto effective_len = [](std::u16string_view unc) {
    const auto uv = ToUtf16(unc);
    return DokanCoreEffectiveUncChars(uv.empty() ? nullptr : uv.data(),
                                      uv.size());
  };
  EXPECT_EQ(DokanCoreEffectiveUncChars(nullptr, 4u), 0u);
  EXPECT_EQ(effective_len(u""), 0u);
  EXPECT_EQ(effective_len(u"\\"), 0u);
  EXPECT_EQ(effective_len(u"\\\\"), 0u);
  EXPECT_EQ(effective_len(u"\\\\\\"), 0u);
  EXPECT_EQ(effective_len(u"\\server\\docs"), 12u);
  EXPECT_EQ(effective_len(u"\\server\\docs\\"), 12u);
  EXPECT_EQ(effective_len(u"\\server\\docs\\\\"), 12u);

  auto strip_len = [](std::u16string_view p, std::u16string_view unc) {
    const auto pv = ToUtf16(p);
    const auto uv = ToUtf16(unc);
    return DokanCoreUncStripLengthChars(
        pv.empty() ? nullptr : pv.data(), pv.size(),
        uv.empty() ? nullptr : uv.data(), uv.size());
  };

  EXPECT_EQ(strip_len(u"\\server\\docs-2\\a.txt", u"\\server\\docs"), 0u);
  EXPECT_EQ(strip_len(u"\\server\\docs-2\\a.txt", u"\\server\\docs\\"), 0u);
  EXPECT_EQ(strip_len(u"\\server\\do", u"\\server\\docs"), 0u);
  EXPECT_EQ(strip_len(u"\\server\\docs", u"\\server\\docs"), 12u);
  EXPECT_EQ(strip_len(u"\\server\\docs\\a.txt", u"\\server\\docs"), 12u);

  // Trailing-backslash UNC trims to the share boundary so share-root opens
  // match cleanly and child paths preserve their leading backslash.
  EXPECT_EQ(strip_len(u"\\server\\docs", u"\\server\\docs\\"), 12u);
  EXPECT_EQ(strip_len(u"\\server\\docs\\", u"\\server\\docs\\"), 12u);
  EXPECT_EQ(strip_len(u"\\server\\docs\\a.txt", u"\\server\\docs\\"), 12u);
  EXPECT_EQ(strip_len(u"\\server\\docs\\a.txt", u"\\server\\docs\\\\"), 12u);

  // All-backslash UNC prefixes never match or strip any path.
  EXPECT_EQ(strip_len(u"\\a.txt", u"\\"), 0u);
  EXPECT_EQ(strip_len(u"\\", u"\\"), 0u);
  EXPECT_EQ(strip_len(u"\\victim\\share\\a.txt", u"\\\\"), 0u);
  EXPECT_EQ(strip_len(u"\\victim\\share\\a.txt", u"\\\\\\"), 0u);
}

}  // namespace
