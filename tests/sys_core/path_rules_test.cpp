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
#include <string>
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

TEST(PathRulesTest, NormalizeMountPointLongPathsPlanAndBoundaries) {
  static_assert(DOKAN_CORE_DOS_DEVICES_PREFIX_CHARS == 12u, "");
  static_assert(DOKAN_CORE_MAX_NUL_TERM_UTF16_CHARS == 32766u, "");
  static_assert(DOKAN_CORE_MAX_NUL_TERM_UTF16_BYTES == 65532u, "");
  static_assert(DOKAN_CORE_MAX_RAW_MOUNT_POINT_CHARS == 32754u, "");
  static_assert(DOKAN_CORE_MAX_RAW_MOUNT_POINT_BYTES == 65508u, "");

  auto make_long_dir = [](size_t total_chars) {
    std::u16string s = u"C:\\";
    s.reserve(total_chars);
    size_t seg_len = 0u;
    while (s.size() + 3u < total_chars) {
      if (seg_len == 80u) {
        s.push_back(u'\\');
        seg_len = 0u;
      } else {
        s.push_back(u'a');
        ++seg_len;
      }
    }
    s.append(u"END");
    return s;
  };

  // Plan rejects NULL out_units, NULL non-empty raw_units, odd byte lengths,
  // malformed short spellings, and embedded NULs while zeroing outputs.
  const auto drv_m = ToUtf16(u"m:\\");
  bool is_drive = true;
  EXPECT_FALSE(DokanCorePlanNormalizeMountPoint(
      drv_m.data(), drv_m.size() * sizeof(uint16_t), true, true, nullptr,
      &is_drive));
  EXPECT_FALSE(is_drive);

  size_t planned = 99u;
  is_drive = true;
  ASSERT_TRUE(DokanCorePlanNormalizeMountPoint(nullptr, 0u, true, true,
                                               &planned, &is_drive));
  EXPECT_EQ(planned, 0u);
  EXPECT_FALSE(is_drive);
  planned = 99u;
  is_drive = true;
  EXPECT_FALSE(DokanCorePlanNormalizeMountPoint(nullptr, 0u, false, true,
                                                &planned, &is_drive));
  EXPECT_EQ(planned, 0u);
  EXPECT_FALSE(is_drive);
  EXPECT_FALSE(DokanCorePlanNormalizeMountPoint(nullptr, 2u, true, true,
                                                &planned, &is_drive));
  EXPECT_FALSE(DokanCorePlanNormalizeMountPoint(drv_m.data(), 3u, true, true,
                                                &planned, &is_drive));

  for (std::u16string_view drv : {u"m", u"M:", u"m:\\"}) {
    const auto rv = ToUtf16(drv);
    planned = 0u;
    is_drive = false;
    ASSERT_TRUE(DokanCorePlanNormalizeMountPoint(
        rv.data(), rv.size() * sizeof(uint16_t), false, true, &planned,
        &is_drive));
    EXPECT_EQ(planned, 14u);
    EXPECT_TRUE(is_drive);
    planned = 0u;
    ASSERT_TRUE(DokanCorePlanNormalizeMountPoint(
        rv.data(), rv.size() * sizeof(uint16_t), false, true, &planned,
        nullptr));
    EXPECT_EQ(planned, 14u);
  }
  for (std::u16string_view bad : {u"1:", u"ab", u"Z/", u"Z:a"}) {
    const auto rv = ToUtf16(bad);
    planned = 7u;
    is_drive = true;
    EXPECT_FALSE(DokanCorePlanNormalizeMountPoint(
        rv.data(), rv.size() * sizeof(uint16_t), true, true, &planned,
        &is_drive));
    EXPECT_EQ(planned, 0u);
    EXPECT_FALSE(is_drive);
  }

  auto long_nul = ToUtf16(make_long_dir(300u));
  long_nul[275u] = 0u;
  EXPECT_FALSE(DokanCorePlanNormalizeMountPoint(
      long_nul.data(), long_nul.size() * sizeof(uint16_t), false, true,
      &planned, &is_drive));

  // Directory mount points beyond legacy 243/260 caps up to exact max (32754
  // raw -> 32766 normalized, 32767 with trailing NUL).
  for (const size_t raw_len :
       {size_t{244u}, size_t{260u}, size_t{300u}, size_t{1024u}, size_t{32750u},
        size_t{DOKAN_CORE_MAX_RAW_MOUNT_POINT_CHARS}}) {
    const std::u16string raw = make_long_dir(raw_len);
    ASSERT_EQ(raw.size(), raw_len);
    const auto rv = ToUtf16(raw);
    const size_t raw_bytes = rv.size() * sizeof(uint16_t);
    const size_t expected_units = DOKAN_CORE_DOS_DEVICES_PREFIX_CHARS + raw_len;

    planned = 0u;
    is_drive = true;
    ASSERT_TRUE(DokanCorePlanNormalizeMountPoint(rv.data(), raw_bytes, false,
                                                 true, &planned, &is_drive));
    EXPECT_EQ(planned, expected_units);
    EXPECT_FALSE(is_drive);

    // Exact off-by-one: capacity == expected_units lacks room for trailing NUL.
    std::vector<uint16_t> too_small(expected_units, 0xBEEFu);
    size_t written = 123u;
    is_drive = true;
    EXPECT_FALSE(DokanCoreNormalizeMountPoint(
        rv.data(), raw_bytes, false, true, too_small.data(), too_small.size(),
        &written, &is_drive));
    EXPECT_EQ(written, 0u);
    EXPECT_FALSE(is_drive);
    EXPECT_EQ(too_small[0], 0u);

    std::vector<uint16_t> exact(expected_units + 1u, 0xBEEFu);
    written = 0u;
    is_drive = true;
    ASSERT_TRUE(DokanCoreNormalizeMountPoint(rv.data(), raw_bytes, false, true,
                                             exact.data(), exact.size(),
                                             &written, &is_drive));
    EXPECT_EQ(written, expected_units);
    EXPECT_FALSE(is_drive);
    EXPECT_EQ(exact[expected_units], 0u);
    const std::u16string expected = std::u16string(u"\\DosDevices\\") + raw;
    EXPECT_EQ(std::u16string(reinterpret_cast<const char16_t *>(exact.data()),
                             written),
              expected);
  }

  // 32755 and 32767 raw code units exceed the NUL-terminated 16-bit cap and
  // fail even with a 65536-unit destination buffer and non-strict syntax.
  std::vector<uint16_t> huge_dest(65536u, 0xBEEFu);
  for (const size_t over_len : {size_t{32755u}, size_t{32767u}}) {
    const auto rv = ToUtf16(make_long_dir(over_len));
    const size_t raw_bytes = rv.size() * sizeof(uint16_t);
    for (const bool strict : {true, false}) {
      planned = 55u;
      is_drive = true;
      EXPECT_FALSE(DokanCorePlanNormalizeMountPoint(
          rv.data(), raw_bytes, false, strict, &planned, &is_drive));
      EXPECT_EQ(planned, 0u);
      EXPECT_FALSE(is_drive);
      huge_dest[0] = 0xBEEFu;
      EXPECT_FALSE(DokanCoreNormalizeMountPoint(
          rv.data(), raw_bytes, false, strict, huge_dest.data(),
          huge_dest.size(), &planned, &is_drive));
      EXPECT_EQ(planned, 0u);
      EXPECT_EQ(huge_dest[0], 0u);
    }
  }

  // Overflow-sized and just-over-cap byte counts fail in O(1) without reading
  // past a tiny input buffer.
  const uint16_t tiny[4] = {u'C', u':', u'\\', u'a'};
  for (const size_t huge_bytes :
       {static_cast<size_t>(DOKAN_CORE_MAX_RAW_MOUNT_POINT_BYTES) + 2u,
        SIZE_MAX - 1u, SIZE_MAX}) {
    planned = 42u;
    is_drive = true;
    EXPECT_FALSE(DokanCorePlanNormalizeMountPoint(tiny, huge_bytes, false,
                                                  false, &planned, &is_drive));
    EXPECT_EQ(planned, 0u);
    EXPECT_FALSE(is_drive);
  }

  // ".." segments (with either '\' or '/') are rejected in long paths under
  // strict_dir_syntax and allowed in non-strict mode.
  for (const size_t raw_len : {size_t{300u}, size_t{32750u}}) {
    for (const std::u16string_view dotdot : {u"\\..\\x", u"/../x"}) {
      std::u16string raw = make_long_dir(raw_len - dotdot.size());
      raw.append(dotdot);
      ASSERT_EQ(raw.size(), raw_len);
      const auto rv = ToUtf16(raw);
      const size_t raw_bytes = rv.size() * sizeof(uint16_t);
      EXPECT_FALSE(DokanCorePlanNormalizeMountPoint(rv.data(), raw_bytes, false,
                                                    true, &planned, &is_drive));
      EXPECT_TRUE(DokanCorePlanNormalizeMountPoint(rv.data(), raw_bytes, false,
                                                   false, &planned, &is_drive));
      EXPECT_EQ(planned, DOKAN_CORE_DOS_DEVICES_PREFIX_CHARS + raw_len);
    }
  }
}

TEST(PathRulesTest, PlanRelativeNameAndUshortBounds) {
  auto plan = [](std::u16string_view base, std::u16string_view leaf,
                 bool *insert_sep, size_t *joined_bytes) {
    const auto bv = ToUtf16(base);
    const auto lv = ToUtf16(leaf);
    return DokanCorePlanRelativeName(
        bv.empty() ? nullptr : bv.data(), bv.size() * sizeof(uint16_t),
        lv.empty() ? nullptr : lv.data(), lv.size() * sizeof(uint16_t),
        insert_sep, joined_bytes);
  };

  bool insert_sep = true;
  size_t joined_bytes = 99u;

  // Root + child, root + :stream (#1472), root + empty.
  ASSERT_TRUE(plan(u"\\", u"child.txt", &insert_sep, &joined_bytes));
  EXPECT_FALSE(insert_sep);
  EXPECT_EQ(joined_bytes, 20u);

  ASSERT_TRUE(plan(u"\\", u":stream", &insert_sep, &joined_bytes));
  EXPECT_FALSE(insert_sep);
  EXPECT_EQ(joined_bytes, 16u);

  ASSERT_TRUE(plan(u"\\", u"", &insert_sep, &joined_bytes));
  EXPECT_FALSE(insert_sep);
  EXPECT_EQ(joined_bytes, 2u);

  // Nested + child, nested with trailing slash + child, nested + :stream.
  ASSERT_TRUE(plan(u"\\dir", u"child", &insert_sep, &joined_bytes));
  EXPECT_TRUE(insert_sep);
  EXPECT_EQ(joined_bytes, 20u);

  ASSERT_TRUE(plan(u"\\dir\\", u"child", &insert_sep, &joined_bytes));
  EXPECT_FALSE(insert_sep);
  EXPECT_EQ(joined_bytes, 20u);

  ASSERT_TRUE(plan(u"\\dir\\file", u":ads", &insert_sep, &joined_bytes));
  EXPECT_FALSE(insert_sep);
  EXPECT_EQ(joined_bytes, 26u);

  ASSERT_TRUE(plan(u"\\dir\\file", u"", &insert_sep, &joined_bytes));
  EXPECT_FALSE(insert_sep);
  EXPECT_EQ(joined_bytes, 18u);

  // Absolute leaf, empty base, NULL pointers, odd lengths fail and zero out.
  insert_sep = true;
  joined_bytes = 42u;
  EXPECT_FALSE(plan(u"\\dir", u"\\abs", &insert_sep, &joined_bytes));
  EXPECT_FALSE(insert_sep);
  EXPECT_EQ(joined_bytes, 0u);

  EXPECT_FALSE(plan(u"", u"child", &insert_sep, &joined_bytes));
  const auto root = ToUtf16(u"\\");
  const auto child = ToUtf16(u"a");
  EXPECT_FALSE(DokanCorePlanRelativeName(nullptr, 2u, child.data(), 2u,
                                         &insert_sep, &joined_bytes));
  EXPECT_FALSE(DokanCorePlanRelativeName(root.data(), 2u, nullptr, 2u,
                                         &insert_sep, &joined_bytes));
  EXPECT_FALSE(DokanCorePlanRelativeName(root.data(), 1u, child.data(), 2u,
                                         &insert_sep, &joined_bytes));
  EXPECT_FALSE(DokanCorePlanRelativeName(root.data(), 2u, child.data(), 1u,
                                         &insert_sep, &joined_bytes));
  EXPECT_FALSE(DokanCorePlanRelativeName(root.data(), 2u, child.data(), 2u,
                                         nullptr, &joined_bytes));
  EXPECT_FALSE(DokanCorePlanRelativeName(root.data(), 2u, child.data(), 2u,
                                         &insert_sep, nullptr));

  // Exact USHORT boundary: 65534 bytes passes; 65536 bytes and 65532 + 4 wrap
  // fail cleanly (no USHORT truncation).
  std::vector<uint16_t> big_base(16384u, static_cast<uint16_t>(u'a'));
  big_base[0] = static_cast<uint16_t>(u'\\');
  // base = 32768 bytes (no trailing slash), leaf = 32764 bytes -> + 2 sep =
  // 65534 bytes (exact max).
  std::vector<uint16_t> leaf_max(16382u, static_cast<uint16_t>(u'b'));
  ASSERT_TRUE(DokanCorePlanRelativeName(
      big_base.data(), big_base.size() * sizeof(uint16_t), leaf_max.data(),
      leaf_max.size() * sizeof(uint16_t), &insert_sep, &joined_bytes));
  EXPECT_TRUE(insert_sep);
  EXPECT_EQ(joined_bytes, 65534u);

  // Adding 1 more UTF-16 code unit (total 65536 bytes) must fail.
  std::vector<uint16_t> leaf_overflow(16383u, static_cast<uint16_t>(u'b'));
  EXPECT_FALSE(DokanCorePlanRelativeName(
      big_base.data(), big_base.size() * sizeof(uint16_t), leaf_overflow.data(),
      leaf_overflow.size() * sizeof(uint16_t), &insert_sep, &joined_bytes));
  EXPECT_FALSE(insert_sep);
  EXPECT_EQ(joined_bytes, 0u);

  // 65532-byte base + 4-byte ":a" stream = 65536 bytes (exact USHORT wrap).
  std::vector<uint16_t> near_max_base(32766u, static_cast<uint16_t>(u'a'));
  near_max_base[0] = static_cast<uint16_t>(u'\\');
  const auto stream_leaf = ToUtf16(u":a");
  EXPECT_FALSE(DokanCorePlanRelativeName(
      near_max_base.data(), near_max_base.size() * sizeof(uint16_t),
      stream_leaf.data(), stream_leaf.size() * sizeof(uint16_t), &insert_sep,
      &joined_bytes));
  EXPECT_EQ(joined_bytes, 0u);

  // 65530-byte base + 4-byte ":a" stream = 65534 bytes (exact max without sep).
  ASSERT_TRUE(DokanCorePlanRelativeName(
      near_max_base.data(), 65530u, stream_leaf.data(),
      stream_leaf.size() * sizeof(uint16_t), &insert_sep, &joined_bytes));
  EXPECT_FALSE(insert_sep);
  EXPECT_EQ(joined_bytes, 65534u);
}

TEST(PathRulesTest, ValidateCreatePathRejectsNulDoubleSlashAndOverlong) {
  auto valid = [](std::u16string_view p) {
    const auto pv = ToUtf16(p);
    return DokanCoreValidateCreatePath(pv.empty() ? nullptr : pv.data(),
                                       pv.size() * sizeof(uint16_t));
  };

  EXPECT_TRUE(valid(u"\\"));
  EXPECT_TRUE(valid(u"\\file.txt"));
  EXPECT_TRUE(valid(u"\\dir\\sub\\file:ads:$DATA"));
  EXPECT_TRUE(valid(u"\\:root_stream"));
  EXPECT_TRUE(valid(u"\\dir\\"));

  // Empty, NULL, odd length, and > 65534 bytes fail.
  EXPECT_FALSE(valid(u""));
  EXPECT_FALSE(DokanCoreValidateCreatePath(nullptr, 2u));
  const auto ok = ToUtf16(u"\\a");
  EXPECT_FALSE(DokanCoreValidateCreatePath(ok.data(), 3u));

  std::vector<uint16_t> max_path(32767u, static_cast<uint16_t>(u'a'));
  max_path[0] = static_cast<uint16_t>(u'\\');
  EXPECT_TRUE(DokanCoreValidateCreatePath(max_path.data(), 65534u));
  max_path.push_back(static_cast<uint16_t>(u'a'));
  EXPECT_FALSE(DokanCoreValidateCreatePath(max_path.data(), 65536u));

  // Embedded NUL at start, middle, and end.
  for (size_t nul_pos : {size_t{0u}, size_t{2u}, size_t{4u}}) {
    auto s = ToUtf16(u"\\abcd");
    s[nul_pos] = 0u;
    EXPECT_FALSE(
        DokanCoreValidateCreatePath(s.data(), s.size() * sizeof(uint16_t)));
  }

  // Consecutive backslashes at start, interior, and trailing.
  EXPECT_FALSE(valid(u"\\\\a"));
  EXPECT_FALSE(valid(u"\\\\"));
  EXPECT_FALSE(valid(u"\\a\\\\b"));
  EXPECT_FALSE(valid(u"\\a\\b\\\\"));
}

TEST(PathRulesTest, TrimDefaultDataStreamCanonicalizesDataSuffixOnly) {
  auto trim = [](std::u16string_view p) {
    const auto pv = ToUtf16(p);
    const size_t bytes = DokanCoreTrimDefaultDataStream(
        pv.empty() ? nullptr : pv.data(), pv.size() * sizeof(uint16_t));
    return std::u16string(reinterpret_cast<const char16_t *>(pv.data()),
                          bytes / sizeof(uint16_t));
  };

  EXPECT_EQ(trim(u"\\file::$DATA"), u"\\file");
  EXPECT_EQ(trim(u"\\dir\\file::$data"), u"\\dir\\file");
  EXPECT_EQ(trim(u"\\::$DATA"), u"\\");
  EXPECT_EQ(trim(u"\\file:ads:$DATA"), u"\\file:ads");
  EXPECT_EQ(trim(u"\\file:ads:$DaTa"), u"\\file:ads");
  EXPECT_EQ(trim(u"\\:root_ads:$DATA"), u"\\:root_ads");

  // Single-colon, non-$DATA, extra colons, empty non-root base, and plain paths
  // are left unchanged.
  EXPECT_EQ(trim(u"\\file"), u"\\file");
  EXPECT_EQ(trim(u"\\file:ads"), u"\\file:ads");
  EXPECT_EQ(trim(u"\\file:$DATA"), u"\\file:$DATA");
  EXPECT_EQ(trim(u"\\:$DATA"), u"\\:$DATA");
  EXPECT_EQ(trim(u"\\file:ads:$INDEX_ALLOCATION"),
            u"\\file:ads:$INDEX_ALLOCATION");
  EXPECT_EQ(trim(u"\\file:ads:$DATA2"), u"\\file:ads:$DATA2");
  EXPECT_EQ(trim(u"\\file:a:b:$DATA"), u"\\file:a:b:$DATA");
  EXPECT_EQ(trim(u"\\dir\\::$DATA"), u"\\dir\\::$DATA");
  EXPECT_EQ(trim(u"\\dir\\:ads:$DATA"), u"\\dir\\:ads:$DATA");
  EXPECT_EQ(trim(u"::$DATA"), u"::$DATA");

  // NULL and odd byte lengths pass through safely.
  EXPECT_EQ(DokanCoreTrimDefaultDataStream(nullptr, 4u), 4u);
  const auto sample = ToUtf16(u"\\a::$DATA");
  EXPECT_EQ(DokanCoreTrimDefaultDataStream(sample.data(), 3u), 3u);
}

TEST(PathRulesTest, ParentSpanHandlesRootTrailingSlashesAndNonAscii) {
  auto parent = [](std::u16string_view p, std::u16string *out) {
    const auto pv = ToUtf16(p);
    size_t parent_bytes = 99u;
    const bool ok =
        DokanCoreParentSpan(pv.empty() ? nullptr : pv.data(),
                            pv.size() * sizeof(uint16_t), &parent_bytes);
    if (ok) {
      out->assign(reinterpret_cast<const char16_t *>(pv.data()),
                  parent_bytes / sizeof(uint16_t));
    } else {
      EXPECT_EQ(parent_bytes, 0u);
      out->clear();
    }
    return ok;
  };

  std::u16string out;
  // Volume root and all-backslash paths have no parent.
  EXPECT_FALSE(parent(u"\\", &out));
  EXPECT_FALSE(parent(u"\\\\", &out));
  EXPECT_FALSE(parent(u"", &out));
  EXPECT_FALSE(parent(u"relative\\child", &out));

  // Direct children of root return "\".
  ASSERT_TRUE(parent(u"\\a", &out));
  EXPECT_EQ(out, u"\\");
  ASSERT_TRUE(parent(u"\\a\\", &out));
  EXPECT_EQ(out, u"\\");

  // Nested paths strip trailing slashes and never leave a trailing slash on the
  // parent.
  ASSERT_TRUE(parent(u"\\a\\b", &out));
  EXPECT_EQ(out, u"\\a");
  ASSERT_TRUE(parent(u"\\a\\b\\", &out));
  EXPECT_EQ(out, u"\\a");
  ASSERT_TRUE(parent(u"\\a\\b\\\\", &out));
  EXPECT_EQ(out, u"\\a");
  ASSERT_TRUE(parent(u"\\a\\\\b", &out));
  EXPECT_EQ(out, u"\\a");
  ASSERT_TRUE(parent(u"\\a\\\\\\b\\\\", &out));
  EXPECT_EQ(out, u"\\a");
  ASSERT_TRUE(parent(u"\\\\b", &out));
  EXPECT_EQ(out, u"\\");
  ASSERT_TRUE(parent(u"\\\\\\b", &out));
  EXPECT_EQ(out, u"\\");
  ASSERT_TRUE(parent(u"\\dir\\sub\\leaf.txt", &out));
  EXPECT_EQ(out, u"\\dir\\sub");

  // Non-ASCII UTF-16 code units.
  ASSERT_TRUE(parent(u"\\caf\u00E9\\\u65E5\u672C\u8A9E\\", &out));
  EXPECT_EQ(out, u"\\caf\u00E9");

  // Odd lengths, NULL pointers, and overlong inputs fail closed.
  size_t pb = 77u;
  const auto p = ToUtf16(u"\\a\\b");
  EXPECT_FALSE(DokanCoreParentSpan(p.data(), 3u, &pb));
  EXPECT_EQ(pb, 0u);
  EXPECT_FALSE(DokanCoreParentSpan(nullptr, 4u, &pb));
  EXPECT_FALSE(DokanCoreParentSpan(p.data(), 8u, nullptr));
  std::vector<uint16_t> overlong(32768u, static_cast<uint16_t>(u'x'));
  overlong[0] = static_cast<uint16_t>(u'\\');
  EXPECT_FALSE(DokanCoreParentSpan(overlong.data(), 65536u, &pb));
  EXPECT_EQ(pb, 0u);
}

TEST(PathRulesTest, IsVolumeRootPathMatchesRootAndIndexAliasesOnly) {
  const auto check = [](std::u16string_view s) {
    const auto buf = ToUtf16(s);
    return DokanCoreIsVolumeRootPath(buf.data(), buf.size() * sizeof(uint16_t));
  };

  EXPECT_TRUE(check(u"\\"));
  EXPECT_TRUE(check(u"\\::$INDEX_ALLOCATION"));
  EXPECT_TRUE(check(u"\\::$index_allocation"));
  EXPECT_TRUE(check(u"\\:$I30:$INDEX_ALLOCATION"));
  EXPECT_TRUE(check(u"\\:$i30:$Index_Allocation"));

  // Named ADS on root must remain deletable (not classified as volume root).
  EXPECT_FALSE(check(u"\\:ads"));
  EXPECT_FALSE(check(u"\\:ads:$DATA"));
  EXPECT_FALSE(check(u"\\::$DATA"));

  // Non-root paths, trailing slash, unrooted forms, and malformed spans.
  EXPECT_FALSE(check(u"\\dir"));
  EXPECT_FALSE(check(u"\\dir::$INDEX_ALLOCATION"));
  EXPECT_FALSE(check(u"\\dir:$I30:$INDEX_ALLOCATION"));
  EXPECT_FALSE(check(u"\\\\"));
  EXPECT_FALSE(check(u"\\::$INDEX_ALLOCATION\\"));
  EXPECT_FALSE(check(u"\\:$I30:$INDEX_ALLOCATION:extra"));
  EXPECT_FALSE(check(u"::$INDEX_ALLOCATION"));
  EXPECT_FALSE(check(u":$I30:$INDEX_ALLOCATION"));
  EXPECT_FALSE(DokanCoreIsVolumeRootPath(nullptr, 0u));
  EXPECT_FALSE(DokanCoreIsVolumeRootPath(nullptr, 2u));
  const auto root = ToUtf16(u"\\");
  EXPECT_FALSE(DokanCoreIsVolumeRootPath(root.data(), 0u));
  EXPECT_FALSE(DokanCoreIsVolumeRootPath(root.data(), 1u));
  const auto alias = ToUtf16(u"\\::$INDEX_ALLOCATION");
  EXPECT_FALSE(DokanCoreIsVolumeRootPath(alias.data(),
                                         alias.size() * sizeof(uint16_t) - 1u));
}

TEST(PathRulesTest, FindLastUtf16CharBoundsClampedAndOffsets) {
  const auto path = ToUtf16(u"\\DosDevices\\Global\\Volume{123}");
  const size_t path_bytes = path.size() * sizeof(uint16_t);

  // Offset at separator (after_match=false) vs after separator (true).
  EXPECT_EQ(DokanCoreFindLastUtf16Char(path.data(), path_bytes, u'\\',
                                       path.size(), false),
            18u);
  EXPECT_EQ(DokanCoreFindLastUtf16Char(path.data(), path_bytes, u'\\',
                                       path.size(), true),
            19u);
  EXPECT_EQ(DokanCoreFindLastUtf16Char(path.data(), path_bytes, u'\\',
                                       path.size() - 1u, false),
            18u);
  EXPECT_EQ(DokanCoreFindLastUtf16Char(path.data(), path_bytes, u'\\',
                                       path.size() - 1u, true),
            19u);

  // start_char beyond char_count (including byte-length confusion values and
  // SIZE_MAX) clamps safely to char_count without out-of-bounds reads.
  EXPECT_EQ(DokanCoreFindLastUtf16Char(path.data(), path_bytes, u'\\',
                                       path_bytes, false),
            18u);
  EXPECT_EQ(DokanCoreFindLastUtf16Char(path.data(), path_bytes, u'\\', SIZE_MAX,
                                       true),
            19u);
  // Match on the very last character when start_char >= char_count.
  EXPECT_EQ(DokanCoreFindLastUtf16Char(path.data(), path_bytes, u'}',
                                       path.size(), false),
            path.size() - 1u);
  EXPECT_EQ(DokanCoreFindLastUtf16Char(path.data(), path_bytes, u'}',
                                       path.size(), true),
            path.size());
  EXPECT_EQ(DokanCoreFindLastUtf16Char(path.data(), path_bytes, u'}',
                                       path.size() - 1u, false),
            0u);

  // Trailing slash skipped when start_char == char_count - 1 (notify offset).
  const auto trailing = ToUtf16(u"\\dir\\");
  EXPECT_EQ(DokanCoreFindLastUtf16Char(trailing.data(),
                                       trailing.size() * sizeof(uint16_t),
                                       u'\\', trailing.size() - 1u, true),
            1u);
  EXPECT_EQ(DokanCoreFindLastUtf16Char(trailing.data(),
                                       trailing.size() * sizeof(uint16_t),
                                       u'\\', trailing.size(), true),
            5u);

  // Match at index 0 distinguishes after_match false (0) vs true (1).
  const auto root_child = ToUtf16(u"\\a");
  EXPECT_EQ(DokanCoreFindLastUtf16Char(root_child.data(),
                                       root_child.size() * sizeof(uint16_t),
                                       u'\\', 2u, false),
            0u);
  EXPECT_EQ(DokanCoreFindLastUtf16Char(root_child.data(),
                                       root_child.size() * sizeof(uint16_t),
                                       u'\\', 2u, true),
            1u);
  EXPECT_EQ(DokanCoreFindLastUtf16Char(root_child.data(),
                                       root_child.size() * sizeof(uint16_t),
                                       u'\\', 1u, true),
            1u);

  // Not found, start_char == 0, empty, NULL, and odd byte lengths return 0.
  EXPECT_EQ(DokanCoreFindLastUtf16Char(path.data(), path_bytes, u'Z',
                                       path.size(), true),
            0u);
  EXPECT_EQ(
      DokanCoreFindLastUtf16Char(path.data(), path_bytes, u'\\', 0u, true), 0u);
  EXPECT_EQ(DokanCoreFindLastUtf16Char(path.data(), 0u, u'\\', 1u, true), 0u);
  EXPECT_EQ(DokanCoreFindLastUtf16Char(nullptr, 0u, u'\\', 1u, true), 0u);
  EXPECT_EQ(DokanCoreFindLastUtf16Char(nullptr, 4u, u'\\', 2u, true), 0u);
  EXPECT_EQ(DokanCoreFindLastUtf16Char(path.data(), path_bytes - 1u, u'\\',
                                       path.size(), true),
            0u);
}

TEST(PathRulesTest, PlanChangePrefixOverflowAndEdgeCases) {
  auto plan = [](std::u16string_view s, std::u16string_view p, bool req,
                 std::u16string_view np, size_t *strip, size_t *res) {
    const auto sv = ToUtf16(s);
    const auto pv = ToUtf16(p);
    const auto npv = ToUtf16(np);
    return DokanCorePlanChangePrefix(
        sv.empty() ? nullptr : sv.data(), sv.size() * sizeof(uint16_t),
        pv.empty() ? nullptr : pv.data(), pv.size() * sizeof(uint16_t), req,
        npv.empty() ? nullptr : npv.data(), npv.size() * sizeof(uint16_t),
        strip, res);
  };

  size_t strip = 99u;
  size_t result = 99u;

  // Standard \DosDevices\ -> \??\ replacement.
  ASSERT_TRUE(plan(u"\\DosDevices\\C:\\mnt", u"\\DosDevices\\", true, u"\\??\\",
                   &strip, &result));
  EXPECT_EQ(strip, 24u);
  EXPECT_EQ(result, 20u);

  // Prefix absent: fails when require_prefix is true, prepends when false.
  strip = 77u;
  result = 77u;
  EXPECT_FALSE(plan(u"\\Device\\Disk", u"\\DosDevices\\", true, u"\\??\\",
                    &strip, &result));
  EXPECT_EQ(strip, 0u);
  EXPECT_EQ(result, 0u);

  ASSERT_TRUE(plan(u"\\Device\\Disk", u"\\DosDevices\\", false, u"\\??\\",
                   &strip, &result));
  EXPECT_EQ(strip, 0u);
  EXPECT_EQ(result, 32u);

  // 0-byte result when entire string is stripped and new_prefix is empty.
  ASSERT_TRUE(
      plan(u"\\DosDevices\\", u"\\DosDevices\\", true, u"", &strip, &result));
  EXPECT_EQ(strip, 24u);
  EXPECT_EQ(result, 0u);

  // Empty prefix with NULL/empty str succeeds; NULL non-empty str fails even
  // when prefix is empty.
  ASSERT_TRUE(DokanCorePlanChangePrefix(nullptr, 0u, nullptr, 0u, true, nullptr,
                                        0u, &strip, &result));
  EXPECT_EQ(strip, 0u);
  EXPECT_EQ(result, 0u);

  const auto np = ToUtf16(u"\\??\\");
  ASSERT_TRUE(DokanCorePlanChangePrefix(nullptr, 0u, nullptr, 0u, true,
                                        np.data(), np.size() * sizeof(uint16_t),
                                        &strip, &result));
  EXPECT_EQ(strip, 0u);
  EXPECT_EQ(result, 8u);

  EXPECT_FALSE(DokanCorePlanChangePrefix(nullptr, 2u, nullptr, 0u, false,
                                         nullptr, 0u, &strip, &result));
  EXPECT_FALSE(DokanCorePlanChangePrefix(np.data(), 8u, nullptr, 2u, false,
                                         nullptr, 0u, &strip, &result));
  EXPECT_FALSE(DokanCorePlanChangePrefix(np.data(), 8u, nullptr, 0u, false,
                                         nullptr, 2u, &strip, &result));

  // Odd lengths and NULL output pointers fail closed.
  EXPECT_FALSE(DokanCorePlanChangePrefix(np.data(), 7u, nullptr, 0u, false,
                                         nullptr, 0u, &strip, &result));
  EXPECT_FALSE(DokanCorePlanChangePrefix(np.data(), 8u, np.data(), 3u, false,
                                         nullptr, 0u, &strip, &result));
  EXPECT_FALSE(DokanCorePlanChangePrefix(np.data(), 8u, nullptr, 0u, false,
                                         np.data(), 3u, &strip, &result));
  EXPECT_FALSE(DokanCorePlanChangePrefix(np.data(), 8u, nullptr, 0u, false,
                                         nullptr, 0u, nullptr, &result));
  EXPECT_FALSE(DokanCorePlanChangePrefix(np.data(), 8u, nullptr, 0u, false,
                                         nullptr, 0u, &strip, nullptr));

  // Exact 65534-byte boundary and USHORT wrap (65536 bytes).
  std::vector<uint16_t> big_str(32766u, static_cast<uint16_t>(u'a'));
  const auto two_chars = ToUtf16(u"XY");
  const auto one_char = ToUtf16(u"Z");
  // 65532 + 2 = 65534 (exact max).
  ASSERT_TRUE(DokanCorePlanChangePrefix(
      big_str.data(), big_str.size() * sizeof(uint16_t), nullptr, 0u, false,
      one_char.data(), one_char.size() * sizeof(uint16_t), &strip, &result));
  EXPECT_EQ(strip, 0u);
  EXPECT_EQ(result, 65534u);

  // 65532 + 4 = 65536 (would wrap USHORT to 0): rejected.
  EXPECT_FALSE(DokanCorePlanChangePrefix(
      big_str.data(), big_str.size() * sizeof(uint16_t), nullptr, 0u, false,
      two_chars.data(), two_chars.size() * sizeof(uint16_t), &strip, &result));
  EXPECT_EQ(strip, 0u);
  EXPECT_EQ(result, 0u);

  // Stripping prefix brings a 65536-byte input down to 65534 bytes cleanly.
  std::vector<uint16_t> over_max(32768u, static_cast<uint16_t>(u'a'));
  over_max[0] = static_cast<uint16_t>(u'X');
  over_max[1] = static_cast<uint16_t>(u'Y');
  ASSERT_TRUE(DokanCorePlanChangePrefix(
      over_max.data(), over_max.size() * sizeof(uint16_t), two_chars.data(),
      two_chars.size() * sizeof(uint16_t), true, one_char.data(),
      one_char.size() * sizeof(uint16_t), &strip, &result));
  EXPECT_EQ(strip, 4u);
  EXPECT_EQ(result, 65534u);
}

TEST(PathRulesTest, PlanSimpleRenameFilesDirsStreamsAndBounds) {
  auto plan = [](std::u16string_view fcb, std::u16string_view leaf,
                 bool use_alt_stream, bool is_dir, std::u16string *out_dest,
                 size_t *out_prefix_bytes = nullptr,
                 size_t *out_leaf_bytes = nullptr) {
    const auto fv = ToUtf16(fcb);
    const auto lv = ToUtf16(leaf);
    size_t prefix_bytes = 99u;
    size_t trimmed_bytes = 99u;
    size_t dest_bytes = 99u;
    const bool ok = DokanCorePlanSimpleRename(
        fv.empty() ? nullptr : fv.data(), fv.size() * sizeof(uint16_t),
        lv.empty() ? nullptr : lv.data(), lv.size() * sizeof(uint16_t),
        use_alt_stream, is_dir, &prefix_bytes, &trimmed_bytes, &dest_bytes);
    if (ok) {
      EXPECT_EQ(prefix_bytes % sizeof(uint16_t), 0u);
      EXPECT_EQ(trimmed_bytes % sizeof(uint16_t), 0u);
      EXPECT_LE(prefix_bytes, fcb.size() * sizeof(uint16_t));
      EXPECT_LE(trimmed_bytes, leaf.size() * sizeof(uint16_t));
      EXPECT_EQ(prefix_bytes + trimmed_bytes, dest_bytes);
      out_dest->assign(fcb.substr(0u, prefix_bytes / sizeof(uint16_t)));
      out_dest->append(leaf.substr(0u, trimmed_bytes / sizeof(uint16_t)));
      if (out_prefix_bytes != nullptr) {
        *out_prefix_bytes = prefix_bytes;
      }
      if (out_leaf_bytes != nullptr) {
        *out_leaf_bytes = trimmed_bytes;
      }
    } else {
      EXPECT_EQ(prefix_bytes, 0u);
      EXPECT_EQ(trimmed_bytes, 0u);
      EXPECT_EQ(dest_bytes, 0u);
      out_dest->clear();
    }
    return ok;
  };

  std::u16string dest;

  // Same-directory file and directory renames.
  ASSERT_TRUE(plan(u"\\old.txt", u"new.txt", false, false, &dest));
  EXPECT_EQ(dest, u"\\new.txt");
  ASSERT_TRUE(plan(u"\\dir\\old.txt", u"new.txt", true, false, &dest));
  EXPECT_EQ(dest, u"\\dir\\new.txt");
  ASSERT_TRUE(plan(u"\\dir\\old.txt", u"...", true, false, &dest));
  EXPECT_EQ(dest, u"\\dir\\...");
  ASSERT_TRUE(plan(u"\\dir\\old.txt", u".dotfile", true, false, &dest));
  EXPECT_EQ(dest, u"\\dir\\.dotfile");

  // Literal '.' and '..' non-stream leaves are rejected, while stream names
  // ':.' and ':..' remain valid.
  EXPECT_FALSE(plan(u"\\dir\\old.txt", u".", true, false, &dest));
  EXPECT_FALSE(plan(u"\\dir\\old.txt", u"..", true, false, &dest));
  EXPECT_FALSE(plan(u"\\dir\\sub", u".\\", true, true, &dest));
  EXPECT_FALSE(plan(u"\\dir\\sub", u"..\\", true, true, &dest));
  ASSERT_TRUE(plan(u"\\dir\\old.txt", u":.", true, false, &dest));
  EXPECT_EQ(dest, u"\\dir\\old.txt:.");
  ASSERT_TRUE(plan(u"\\dir\\old.txt", u":..", true, false, &dest));
  EXPECT_EQ(dest, u"\\dir\\old.txt:..");

  // Single trailing '\' accepted on directories, rejected on regular files;
  // consecutive trailing '\\' rejected even on directories.
  ASSERT_TRUE(plan(u"\\dir\\sub", u"sub2\\", false, true, &dest));
  EXPECT_EQ(dest, u"\\dir\\sub2");
  EXPECT_FALSE(plan(u"\\dir\\file.txt", u"new.txt\\", true, false, &dest));
  EXPECT_FALSE(plan(u"\\dir\\sub", u"sub2\\\\", true, true, &dest));
  EXPECT_FALSE(plan(u"\\dir\\sub", u"\\", true, true, &dest));

  // Backslash inside leaf is always rejected.
  EXPECT_FALSE(plan(u"\\dir\\file.txt", u"a\\b", true, false, &dest));
  EXPECT_FALSE(plan(u"\\dir\\sub", u"a\\b", true, true, &dest));
  EXPECT_FALSE(plan(u"\\dir\\sub", u"\\new", true, true, &dest));

  // Alternate data stream renames: require use_alt_stream, replace from the
  // first ':' in the final component (including explicit :$DATA aliases and
  // root-attached streams).
  ASSERT_TRUE(plan(u"\\dir\\file.txt", u":ads", true, false, &dest));
  EXPECT_EQ(dest, u"\\dir\\file.txt:ads");
  ASSERT_TRUE(plan(u"\\dir\\file.txt:old", u":new", true, false, &dest));
  EXPECT_EQ(dest, u"\\dir\\file.txt:new");
  ASSERT_TRUE(
      plan(u"\\dir\\file.txt:old:$DATA", u"::$DATA", true, false, &dest));
  EXPECT_EQ(dest, u"\\dir\\file.txt::$DATA");
  ASSERT_TRUE(plan(u"\\:root_old", u":root_new", true, false, &dest));
  EXPECT_EQ(dest, u"\\:root_new");
  ASSERT_TRUE(plan(u"\\dir\\sub", u":dir_ads", true, true, &dest));
  EXPECT_EQ(dest, u"\\dir\\sub:dir_ads");

  // ':' rejected when !use_alt_stream, or inside a non-stream leaf, or bare
  // ':' / ':\' / ':ads\'.
  EXPECT_FALSE(plan(u"\\dir\\file.txt", u":ads", false, false, &dest));
  EXPECT_FALSE(plan(u"\\dir\\file.txt", u"other:ads", true, false, &dest));
  EXPECT_FALSE(plan(u"\\dir\\file.txt", u"other:ads", false, false, &dest));
  EXPECT_FALSE(plan(u"\\dir\\file.txt", u":", true, false, &dest));
  EXPECT_FALSE(plan(u"\\dir\\sub", u":", true, true, &dest));
  EXPECT_FALSE(plan(u"\\dir\\file.txt", u":\\", true, false, &dest));
  EXPECT_FALSE(plan(u"\\dir\\sub", u":\\", true, true, &dest));
  EXPECT_FALSE(plan(u"\\dir\\sub", u":ads\\", true, true, &dest));

  // Volume root (including NTFS root index-stream aliases) and
  // non-rooted/malformed FCB names are rejected.
  EXPECT_FALSE(plan(u"\\", u"foo", true, true, &dest));
  EXPECT_FALSE(plan(u"\\", u":ads", true, true, &dest));
  EXPECT_FALSE(plan(u"\\::$INDEX_ALLOCATION", u"foo", true, true, &dest));
  EXPECT_FALSE(plan(u"\\::$index_allocation", u":ads", true, true, &dest));
  EXPECT_FALSE(plan(u"\\:$I30:$INDEX_ALLOCATION", u"foo", true, true, &dest));
  EXPECT_FALSE(plan(u"\\:$i30:$Index_Allocation", u":ads", true, true, &dest));
  EXPECT_FALSE(plan(u"relative", u"new", true, false, &dest));
  EXPECT_FALSE(plan(u"\\a\\\\b", u"new", true, false, &dest));
  EXPECT_FALSE(plan(u"\\dir\\", u":ads", true, true, &dest));

  // Embedded NUL in leaf or FCB, odd lengths, empty, and NULL pointers fail.
  auto nul_leaf = ToUtf16(u"ab");
  nul_leaf[1] = 0u;
  auto nul_fcb = ToUtf16(u"\\ab");
  nul_fcb[2] = 0u;
  const auto fcb_ok = ToUtf16(u"\\a");
  size_t pb = 1u;
  size_t lb = 1u;
  size_t db = 1u;
  EXPECT_FALSE(DokanCorePlanSimpleRename(fcb_ok.data(), 4u, nul_leaf.data(), 4u,
                                         true, false, &pb, &lb, &db));
  EXPECT_EQ(pb, 0u);
  EXPECT_EQ(lb, 0u);
  EXPECT_EQ(db, 0u);
  pb = 1u;
  lb = 1u;
  db = 1u;
  EXPECT_FALSE(DokanCorePlanSimpleRename(nul_fcb.data(), 6u, fcb_ok.data() + 1,
                                         2u, true, false, &pb, &lb, &db));
  EXPECT_EQ(pb, 0u);
  EXPECT_EQ(lb, 0u);
  EXPECT_EQ(db, 0u);
  EXPECT_FALSE(DokanCorePlanSimpleRename(nullptr, 0u, fcb_ok.data() + 1, 2u,
                                         true, false, &pb, &lb, &db));
  EXPECT_FALSE(DokanCorePlanSimpleRename(nullptr, 4u, fcb_ok.data() + 1, 2u,
                                         true, false, &pb, &lb, &db));
  EXPECT_FALSE(DokanCorePlanSimpleRename(fcb_ok.data(), 0u, fcb_ok.data() + 1,
                                         2u, true, false, &pb, &lb, &db));
  EXPECT_FALSE(DokanCorePlanSimpleRename(fcb_ok.data(), 3u, fcb_ok.data() + 1,
                                         2u, true, false, &pb, &lb, &db));
  EXPECT_FALSE(DokanCorePlanSimpleRename(fcb_ok.data(), 4u, fcb_ok.data() + 1,
                                         1u, true, false, &pb, &lb, &db));
  EXPECT_FALSE(DokanCorePlanSimpleRename(fcb_ok.data(), 4u, nullptr, 0u, true,
                                         false, &pb, &lb, &db));
  EXPECT_FALSE(DokanCorePlanSimpleRename(fcb_ok.data(), 4u, nullptr, 2u, true,
                                         false, &pb, &lb, &db));
  EXPECT_FALSE(DokanCorePlanSimpleRename(fcb_ok.data(), 4u, fcb_ok.data() + 1,
                                         2u, true, false, nullptr, &lb, &db));
  EXPECT_FALSE(DokanCorePlanSimpleRename(fcb_ok.data(), 4u, fcb_ok.data() + 1,
                                         2u, true, false, &pb, nullptr, &db));
  EXPECT_FALSE(DokanCorePlanSimpleRename(fcb_ok.data(), 4u, fcb_ok.data() + 1,
                                         2u, true, false, &pb, &lb, nullptr));

  // Exact 65534-byte boundary: prefix 32768 bytes ("\aaa...\") + leaf 32766
  // bytes = 65534 bytes succeeds; + 2 bytes (65536) fails.
  std::vector<uint16_t> long_fcb(16385u, static_cast<uint16_t>(u'a'));
  long_fcb[0] = static_cast<uint16_t>(u'\\');
  long_fcb[16383u] = static_cast<uint16_t>(u'\\');  // prefix = 16384 chars
  std::vector<uint16_t> max_leaf(16383u, static_cast<uint16_t>(u'b'));
  ASSERT_TRUE(DokanCorePlanSimpleRename(
      long_fcb.data(), long_fcb.size() * sizeof(uint16_t), max_leaf.data(),
      max_leaf.size() * sizeof(uint16_t), true, false, &pb, &lb, &db));
  EXPECT_EQ(pb, 32768u);
  EXPECT_EQ(lb, 32766u);
  EXPECT_EQ(db, 65534u);

  max_leaf.push_back(static_cast<uint16_t>(u'b'));
  EXPECT_FALSE(DokanCorePlanSimpleRename(
      long_fcb.data(), long_fcb.size() * sizeof(uint16_t), max_leaf.data(),
      max_leaf.size() * sizeof(uint16_t), true, false, &pb, &lb, &db));
  EXPECT_EQ(pb, 0u);
  EXPECT_EQ(lb, 0u);
  EXPECT_EQ(db, 0u);
}

TEST(PathRulesTest, PlanTargetRenameComposesParentAndLeafSafely) {
  auto plan = [](std::u16string_view parent, std::u16string_view target,
                 std::u16string *out_dest, size_t *out_leaf_off = nullptr,
                 size_t *out_leaf_bytes = nullptr,
                 bool *out_insert_sep = nullptr) {
    const auto pv = ToUtf16(parent);
    const auto tv = ToUtf16(target);
    size_t leaf_off = 99u;
    size_t leaf_bytes = 99u;
    bool insert_sep = true;
    size_t dest_bytes = 99u;
    const bool ok = DokanCorePlanTargetRename(
        pv.empty() ? nullptr : pv.data(), pv.size() * sizeof(uint16_t),
        tv.empty() ? nullptr : tv.data(), tv.size() * sizeof(uint16_t),
        &leaf_off, &leaf_bytes, &insert_sep, &dest_bytes);
    if (ok) {
      EXPECT_EQ(leaf_off % sizeof(uint16_t), 0u);
      EXPECT_EQ(leaf_bytes % sizeof(uint16_t), 0u);
      EXPECT_LE(leaf_off, target.size() * sizeof(uint16_t));
      EXPECT_LE(leaf_bytes, target.size() * sizeof(uint16_t) - leaf_off);
      out_dest->assign(parent);
      if (insert_sep) {
        out_dest->push_back(u'\\');
      }
      out_dest->append(target.substr(leaf_off / sizeof(uint16_t),
                                     leaf_bytes / sizeof(uint16_t)));
      EXPECT_EQ(out_dest->size() * sizeof(uint16_t), dest_bytes);
      if (out_leaf_off != nullptr) {
        *out_leaf_off = leaf_off;
      }
      if (out_leaf_bytes != nullptr) {
        *out_leaf_bytes = leaf_bytes;
      }
      if (out_insert_sep != nullptr) {
        *out_insert_sep = insert_sep;
      }
    } else {
      EXPECT_EQ(leaf_off, 0u);
      EXPECT_EQ(leaf_bytes, 0u);
      EXPECT_FALSE(insert_sep);
      EXPECT_EQ(dest_bytes, 0u);
      out_dest->clear();
    }
    return ok;
  };

  std::u16string dest;
  size_t leaf_off = 0u;
  size_t leaf_bytes = 0u;
  bool insert_sep = false;

  // Root parent '\' with direct child and UNC-prefixed target path.
  ASSERT_TRUE(
      plan(u"\\", u"\\dst.txt", &dest, &leaf_off, &leaf_bytes, &insert_sep));
  EXPECT_EQ(dest, u"\\dst.txt");
  EXPECT_EQ(leaf_off, 2u);
  EXPECT_EQ(leaf_bytes, 14u);
  EXPECT_FALSE(insert_sep);

  ASSERT_TRUE(plan(u"\\", u"\\myfs\\dokan\\dst.txt", &dest, &leaf_off,
                   &leaf_bytes, &insert_sep));
  EXPECT_EQ(dest, u"\\dst.txt");
  EXPECT_EQ(leaf_off, 24u);
  EXPECT_EQ(leaf_bytes, 14u);
  EXPECT_FALSE(insert_sep);

  // Nested parent '\a\b' with qualified, UNC-prefixed, and relative targets.
  ASSERT_TRUE(plan(u"\\a\\b", u"\\a\\b\\dst.txt", &dest, &leaf_off, &leaf_bytes,
                   &insert_sep));
  EXPECT_EQ(dest, u"\\a\\b\\dst.txt");
  EXPECT_TRUE(insert_sep);

  ASSERT_TRUE(plan(u"\\a\\b", u"\\server\\share\\a\\b\\dst.txt", &dest));
  EXPECT_EQ(dest, u"\\a\\b\\dst.txt");

  ASSERT_TRUE(
      plan(u"\\a\\b", u"dst.txt", &dest, &leaf_off, &leaf_bytes, &insert_sep));
  EXPECT_EQ(dest, u"\\a\\b\\dst.txt");
  EXPECT_EQ(leaf_off, 0u);
  EXPECT_EQ(leaf_bytes, 14u);
  EXPECT_TRUE(insert_sep);

  // Multi-segment relative target: parent_dir is the SL_OPEN_TARGET_DIRECTORY
  // FCB name (immediate parent of the final component), not RootDirectory.
  ASSERT_TRUE(plan(u"\\a\\b\\sub", u"sub\\dst.txt", &dest));
  EXPECT_EQ(dest, u"\\a\\b\\sub\\dst.txt");
  // Leading components of target_file_name are discarded without matching
  // parent_dir; only the final component is composed under parent_dir.
  ASSERT_TRUE(plan(u"\\a\\b", u"ignored\\dst.txt", &dest));
  EXPECT_EQ(dest, u"\\a\\b\\dst.txt");
  ASSERT_TRUE(plan(u"\\a\\b", u"\\a\\b\\...", &dest));
  EXPECT_EQ(dest, u"\\a\\b\\...");
  ASSERT_TRUE(plan(u"\\a\\b", u".dotfile", &dest));
  EXPECT_EQ(dest, u"\\a\\b\\.dotfile");

  // Single trailing '\' is stripped unconditionally on qualified and
  // RootDirectory-relative targets (matching NTFS).
  ASSERT_TRUE(plan(u"\\a\\b", u"\\server\\share\\a\\b\\sub\\", &dest));
  EXPECT_EQ(dest, u"\\a\\b\\sub");
  ASSERT_TRUE(plan(u"\\a\\b", u"sub\\", &dest));
  EXPECT_EQ(dest, u"\\a\\b\\sub");
  ASSERT_TRUE(plan(u"\\a\\b", u"\\a\\b\\file.txt\\", &dest));
  EXPECT_EQ(dest, u"\\a\\b\\file.txt");
  ASSERT_TRUE(plan(u"\\a\\b", u"file.txt\\", &dest));
  EXPECT_EQ(dest, u"\\a\\b\\file.txt");

  // Empty final component, literal '.' / '..', double '\\', ':' in leaf, and
  // non-rooted parent fail.
  EXPECT_FALSE(plan(u"\\", u"\\", &dest));
  EXPECT_FALSE(plan(u"\\a\\b", u"", &dest));
  EXPECT_FALSE(plan(u"\\a\\b", u"\\a\\b\\.", &dest));
  EXPECT_FALSE(plan(u"\\a\\b", u"\\a\\b\\..", &dest));
  EXPECT_FALSE(plan(u"\\a\\b", u".\\", &dest));
  EXPECT_FALSE(plan(u"\\a\\b", u"..\\", &dest));
  EXPECT_FALSE(plan(u"\\a\\b", u"\\a\\b\\sub\\\\", &dest));
  EXPECT_FALSE(plan(u"\\a\\b", u"\\a\\\\b\\dst", &dest));
  EXPECT_FALSE(plan(u"\\a\\b", u"\\\\server\\share\\dst", &dest));
  EXPECT_FALSE(plan(u"\\a\\b", u"\\a\\b\\file:dst", &dest));
  EXPECT_FALSE(plan(u"\\a\\b", u"file:dst", &dest));
  EXPECT_FALSE(plan(u"\\a\\b", u":dst", &dest));
  EXPECT_FALSE(plan(u"a\\b", u"dst", &dest));

  // Embedded NUL, odd lengths, NULL output pointers, and > 65534-byte compose
  // fail closed.
  auto nul_target = ToUtf16(u"\\a\\bc");
  nul_target[3] = 0u;
  auto nul_prefix = ToUtf16(u"\\ab\\c");
  nul_prefix[2] = 0u;
  auto nul_parent = ToUtf16(u"\\ab");
  nul_parent[2] = 0u;
  const auto p = ToUtf16(u"\\a");
  const auto t = ToUtf16(u"\\a\\b");
  size_t lo = 1u;
  size_t lb = 1u;
  bool ins = true;
  size_t db = 1u;
  EXPECT_FALSE(DokanCorePlanTargetRename(p.data(), 4u, nul_target.data(), 10u,
                                         &lo, &lb, &ins, &db));
  EXPECT_FALSE(DokanCorePlanTargetRename(p.data(), 4u, nul_prefix.data(), 10u,
                                         &lo, &lb, &ins, &db));
  EXPECT_FALSE(DokanCorePlanTargetRename(nul_parent.data(), 6u, t.data(), 8u,
                                         &lo, &lb, &ins, &db));
  EXPECT_FALSE(DokanCorePlanTargetRename(p.data(), 3u, t.data(), 8u, &lo, &lb,
                                         &ins, &db));
  EXPECT_FALSE(DokanCorePlanTargetRename(p.data(), 4u, t.data(), 7u, &lo, &lb,
                                         &ins, &db));
  EXPECT_FALSE(DokanCorePlanTargetRename(p.data(), 4u, t.data(), 8u, nullptr,
                                         &lb, &ins, &db));
  EXPECT_FALSE(DokanCorePlanTargetRename(p.data(), 4u, t.data(), 8u, &lo,
                                         nullptr, &ins, &db));
  EXPECT_FALSE(DokanCorePlanTargetRename(p.data(), 4u, t.data(), 8u, &lo, &lb,
                                         nullptr, &db));
  EXPECT_FALSE(DokanCorePlanTargetRename(p.data(), 4u, t.data(), 8u, &lo, &lb,
                                         &ins, nullptr));

  // Exact 65534-byte boundary: parent 32768 bytes + sep 2 + leaf 32764 = 65534.
  std::vector<uint16_t> big_parent(16384u, static_cast<uint16_t>(u'a'));
  big_parent[0] = static_cast<uint16_t>(u'\\');
  std::vector<uint16_t> big_leaf(16382u, static_cast<uint16_t>(u'b'));
  ASSERT_TRUE(DokanCorePlanTargetRename(
      big_parent.data(), big_parent.size() * sizeof(uint16_t), big_leaf.data(),
      big_leaf.size() * sizeof(uint16_t), &lo, &lb, &ins, &db));
  EXPECT_EQ(lo, 0u);
  EXPECT_EQ(lb, 32764u);
  EXPECT_TRUE(ins);
  EXPECT_EQ(db, 65534u);

  big_leaf.push_back(static_cast<uint16_t>(u'b'));
  EXPECT_FALSE(DokanCorePlanTargetRename(
      big_parent.data(), big_parent.size() * sizeof(uint16_t), big_leaf.data(),
      big_leaf.size() * sizeof(uint16_t), &lo, &lb, &ins, &db));
  EXPECT_EQ(lo, 0u);
  EXPECT_EQ(lb, 0u);
  EXPECT_FALSE(ins);
  EXPECT_EQ(db, 0u);
}

TEST(PathRulesTest, CalcRenameEventLengthAlignmentOverflowAndMaxFrame) {
  constexpr uint32_t kEventBase = 128u;
  constexpr uint32_t kRenameHeader = 8u;
  constexpr uint32_t kMaxFrame = 32768u;  // EVENT_CONTEXT_MAX_SIZE

  uint32_t len = 99u;

  // Basic alignment: 128 + 8 + 10 + 2 = 148 -> aligned to 152.
  ASSERT_TRUE(DokanCoreCalcRenameEventLength(kEventBase, kRenameHeader, 10u,
                                             kMaxFrame, &len));
  EXPECT_EQ(len, 152u);

  // Already 8-byte aligned: 128 + 8 + 6 + 2 = 144 -> stays 144.
  ASSERT_TRUE(DokanCoreCalcRenameEventLength(kEventBase, kRenameHeader, 6u,
                                             kMaxFrame, &len));
  EXPECT_EQ(len, 144u);

  // Exact EVENT_CONTEXT_MAX_SIZE boundary:
  // 128 + 8 + 32630 + 2 = 32768 (aligned = 32768) passes;
  // 128 + 8 + 32632 + 2 = 32770 (aligned = 32776 > 32768) fails.
  ASSERT_TRUE(DokanCoreCalcRenameEventLength(kEventBase, kRenameHeader, 32630u,
                                             kMaxFrame, &len));
  EXPECT_EQ(len, kMaxFrame);

  // Rounding up to exact boundary: 128 + 8 + 32624 + 2 = 32762 -> 32768.
  ASSERT_TRUE(DokanCoreCalcRenameEventLength(kEventBase, kRenameHeader, 32624u,
                                             kMaxFrame, &len));
  EXPECT_EQ(len, kMaxFrame);

  len = 77u;
  EXPECT_FALSE(DokanCoreCalcRenameEventLength(kEventBase, kRenameHeader, 32632u,
                                              kMaxFrame, &len));
  EXPECT_EQ(len, 0u);

  // Unaligned max_frame_size rejects frames whose 8-byte rounding exceeds max.
  EXPECT_FALSE(DokanCoreCalcRenameEventLength(kEventBase, kRenameHeader, 10u,
                                              150u, &len));
  EXPECT_EQ(len, 0u);

  // Zero/odd/NULL arguments fail closed.
  EXPECT_FALSE(
      DokanCoreCalcRenameEventLength(0u, kRenameHeader, 10u, kMaxFrame, &len));
  EXPECT_FALSE(
      DokanCoreCalcRenameEventLength(kEventBase, 0u, 10u, kMaxFrame, &len));
  EXPECT_FALSE(DokanCoreCalcRenameEventLength(kEventBase, kRenameHeader, 0u,
                                              kMaxFrame, &len));
  EXPECT_FALSE(DokanCoreCalcRenameEventLength(kEventBase, kRenameHeader, 9u,
                                              kMaxFrame, &len));
  EXPECT_FALSE(DokanCoreCalcRenameEventLength(kEventBase, kRenameHeader, 10u,
                                              kMaxFrame, nullptr));

  // UINT32_MAX overflow at every addition and alignment step fails closed.
  EXPECT_FALSE(DokanCoreCalcRenameEventLength(
      kEventBase, kRenameHeader, UINT32_MAX - 1u, UINT32_MAX, &len));
  EXPECT_FALSE(DokanCoreCalcRenameEventLength(kEventBase, UINT32_MAX - 4u, 6u,
                                              UINT32_MAX, &len));
  EXPECT_FALSE(DokanCoreCalcRenameEventLength(UINT32_MAX - 10u, kRenameHeader,
                                              4u, UINT32_MAX, &len));
  // Raw sum = UINT32_MAX - 5u (0xFFFFFFFA), overflows on +7 alignment.
  EXPECT_FALSE(DokanCoreCalcRenameEventLength(
      kEventBase, kRenameHeader,
      UINT32_MAX - 5u - kEventBase - kRenameHeader - 2u, UINT32_MAX, &len));
  // Largest 8-byte aligned value fits when max_frame_size == UINT32_MAX.
  ASSERT_TRUE(DokanCoreCalcRenameEventLength(
      kEventBase, kRenameHeader, 0xFFFFFFF8u - kEventBase - kRenameHeader - 2u,
      UINT32_MAX, &len));
  EXPECT_EQ(len, 0xFFFFFFF8u);
}

}  // namespace
