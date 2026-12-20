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

TEST(PathRulesTest, NormalizeMountPointDriveLettersStrictDirsAndCapacity) {
  auto normalize = [](std::u16string_view raw, bool allow_empty,
                      bool strict_dir_syntax, size_t capacity,
                      std::u16string *out_str, bool *out_is_drive) {
    const auto rv = ToUtf16(raw);
    std::vector<uint16_t> dest(capacity, 0xBEEFu);
    size_t out_units = 99u;
    bool is_drive = true;
    const bool ok = DokanCoreNormalizeMountPoint(
        rv.empty() ? nullptr : rv.data(), rv.size() * sizeof(uint16_t),
        allow_empty, strict_dir_syntax, capacity == 0u ? nullptr : dest.data(),
        capacity, &out_units, &is_drive);
    if (ok) {
      EXPECT_LT(out_units, capacity);
      EXPECT_EQ(dest[out_units], 0u);
      out_str->assign(reinterpret_cast<const char16_t *>(dest.data()),
                      out_units);
    } else {
      EXPECT_EQ(out_units, 0u);
      EXPECT_FALSE(is_drive);
      if (capacity > 0u) {
        EXPECT_EQ(dest[0], 0u);
      }
      out_str->clear();
    }
    *out_is_drive = is_drive;
    return ok;
  };

  std::u16string out;
  bool is_drive = false;

  // Empty input obeys allow_empty and never dereferences NULL.
  ASSERT_TRUE(normalize(u"", true, true, 32u, &out, &is_drive));
  EXPECT_EQ(out, u"");
  EXPECT_FALSE(is_drive);
  EXPECT_FALSE(normalize(u"", false, true, 32u, &out, &is_drive));

  // NULL/zero destination capacity and NULL non-empty raw fail closed.
  uint16_t small_dest[32] = {1u};
  size_t units = 7u;
  is_drive = true;
  EXPECT_FALSE(DokanCoreNormalizeMountPoint(nullptr, 2u, true, true, small_dest,
                                            32u, &units, &is_drive));
  EXPECT_EQ(units, 0u);
  EXPECT_FALSE(is_drive);
  EXPECT_EQ(small_dest[0], 0u);
  EXPECT_FALSE(normalize(u"M:", true, true, 0u, &out, &is_drive));

  // Valid short drive-letter spellings normalize to \DosDevices\<UPPER(X)>:.
  for (std::u16string_view drv : {u"m", u"M", u"m:", u"M:", u"m:\\", u"M:\\"}) {
    ASSERT_TRUE(normalize(drv, false, true, 32u, &out, &is_drive));
    EXPECT_EQ(out, u"\\DosDevices\\M:");
    EXPECT_TRUE(is_drive);
  }

  // Exact capacity off-by-one for drive letters: 14 units + NUL = 15.
  EXPECT_FALSE(normalize(u"m:", false, true, 14u, &out, &is_drive));
  ASSERT_TRUE(normalize(u"m:", false, true, 15u, &out, &is_drive));
  EXPECT_EQ(out, u"\\DosDevices\\M:");
  EXPECT_TRUE(is_drive);

  // Malformed short spellings (< 4 chars) are always rejected.
  for (std::u16string_view bad :
       {u"1", u"1:", u"ab", u"Z/", u"Z:a", u"XYZ", u"::", u"\\"}) {
    EXPECT_FALSE(normalize(bad, true, true, 32u, &out, &is_drive));
  }

  // Odd byte lengths and embedded NULs fail closed.
  const auto odd_src = ToUtf16(u"M:");
  EXPECT_FALSE(DokanCoreNormalizeMountPoint(
      odd_src.data(), 3u, true, true, small_dest, 32u, &units, &is_drive));
  auto emb_nul = ToUtf16(u"C:\\dir");
  emb_nul[3] = 0u;
  EXPECT_FALSE(DokanCoreNormalizeMountPoint(
      emb_nul.data(), emb_nul.size() * sizeof(uint16_t), true, true, small_dest,
      32u, &units, &is_drive));

  // Valid directory mount points under strict_dir_syntax.
  ASSERT_TRUE(normalize(u"C:\\dir", false, true, 64u, &out, &is_drive));
  EXPECT_EQ(out, u"\\DosDevices\\C:\\dir");
  EXPECT_FALSE(is_drive);
  ASSERT_TRUE(normalize(u"c:\\a..b\\sub\\", false, true, 64u, &out, &is_drive));
  EXPECT_EQ(out, u"\\DosDevices\\c:\\a..b\\sub\\");
  EXPECT_FALSE(is_drive);
  ASSERT_TRUE(normalize(u"C:\\...\\sub", false, true, 64u, &out, &is_drive));
  EXPECT_EQ(out, u"\\DosDevices\\C:\\...\\sub");
  EXPECT_FALSE(is_drive);

  // Exact capacity off-by-one for "C:\dir": 12 + 6 + 1 = 19 units.
  EXPECT_FALSE(normalize(u"C:\\dir", false, true, 18u, &out, &is_drive));
  ASSERT_TRUE(normalize(u"C:\\dir", false, true, 19u, &out, &is_drive));
  EXPECT_EQ(out, u"\\DosDevices\\C:\\dir");

  // Strict directory syntax rejects namespace escapes, leading slashes,
  // empty subpaths, and ".." segments.
  for (std::u16string_view bad_dir :
       {u"Global\\C:", u"\\Device\\X", u"\\??\\C:\\dir", u"C:\\\\", u"C:\\..",
        u"C:\\..\\foo", u"C:\\foo\\..", u"C:\\foo\\..\\bar", u"C:\\foo/../bar",
        u"1:\\dir", u"relative\\dir"}) {
    EXPECT_FALSE(normalize(bad_dir, false, true, 64u, &out, &is_drive));
  }

  // Non-strict mode still prefixes length >= 4 inputs without directory syntax
  // validation while enforcing capacity and embedded-NUL checks.
  ASSERT_TRUE(normalize(u"Global\\C:", false, false, 64u, &out, &is_drive));
  EXPECT_EQ(out, u"\\DosDevices\\Global\\C:");
  EXPECT_FALSE(is_drive);
}

}  // namespace
