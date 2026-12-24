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

#include <windows.h>

#include "dokan/dokan_filename.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cwchar>
#include <string>
#include <thread>
#include <vector>

namespace dokan_driver_test {
namespace {

WCHAR NTAPI TestUpcaseWchar(WCHAR ch) {
  if (ch >= L'a' && ch <= L'z') {
    return static_cast<WCHAR>(ch - L'a' + L'A');
  }
  if (ch == L'\x00E9') {
    return L'\x00C9';
  }
  return ch;
}

class ScopedFilenameTable {
 public:
  ScopedFilenameTable(BOOL case_sensitive, DOKAN_UPCASE_WCHAR_FN upcase_fn,
                      BOOL use_alt_stream = FALSE) {
    DokanFilenameTableInit(&table_, case_sensitive, use_alt_stream, upcase_fn);
  }
  ~ScopedFilenameTable() { DokanFilenameTableDestroy(&table_); }

  ScopedFilenameTable(const ScopedFilenameTable &) = delete;
  ScopedFilenameTable &operator=(const ScopedFilenameTable &) = delete;

  PDOKAN_FILENAME_TABLE get() noexcept { return &table_; }

 private:
  DOKAN_FILENAME_TABLE table_{};
};

PDOKAN_FILENAME_SLOT AttachPath(PDOKAN_FILENAME_TABLE table, LPCWSTR path) {
  PDOKAN_FILENAME_SLOT prepared = DokanFilenameTablePrepare(table, path);
  EXPECT_NE(prepared, nullptr);
  if (prepared == nullptr) {
    return nullptr;
  }
  PDOKAN_FILENAME_SLOT slot = DokanFilenameTableCommit(table, prepared);
  EXPECT_NE(slot, nullptr);
  return slot;
}

std::wstring SnapshotPath(PDOKAN_FILENAME_TABLE table,
                          PDOKAN_FILENAME_SLOT slot) {
  PDOKAN_SHARED_FILENAME shared = DokanFilenameTableAcquire(table, slot);
  EXPECT_NE(shared, nullptr);
  if (shared == nullptr) {
    return {};
  }
  EXPECT_EQ(std::wcslen(shared->Buffer), shared->Length);
  std::wstring copy(shared->Buffer, shared->Length);
  DokanFilenameStringRelease(shared);
  return copy;
}

TEST(DokanFilenameTableSuite,
     SiblingAttachSharesSlotAndPinnedRefSurvivesRenameAndDetach) {
  ScopedFilenameTable table(/*case_sensitive=*/FALSE, TestUpcaseWchar);
  PDOKAN_FILENAME_SLOT s1 = AttachPath(table.get(), L"\\file.txt");
  PDOKAN_FILENAME_SLOT s2 = AttachPath(table.get(), L"\\file.txt");
  ASSERT_NE(s1, nullptr);
  EXPECT_EQ(s1, s2);

  PDOKAN_SHARED_FILENAME pinned1 = DokanFilenameTableAcquire(table.get(), s1);
  PDOKAN_SHARED_FILENAME pinned2 = DokanFilenameTableAcquire(table.get(), s2);
  ASSERT_NE(pinned1, nullptr);
  EXPECT_EQ(pinned1, pinned2);
  EXPECT_STREQ(pinned1->Buffer, L"\\file.txt");
  EXPECT_EQ(pinned1->Length, 9u);

  EXPECT_NE(DokanFilenameTableRename(table.get(), s1, L"\\renamed.txt"), FALSE);
  EXPECT_STREQ(pinned1->Buffer, L"\\file.txt");
  EXPECT_EQ(SnapshotPath(table.get(), s1), L"\\renamed.txt");
  EXPECT_EQ(SnapshotPath(table.get(), s2), L"\\renamed.txt");

  DokanFilenameTableDetach(table.get(), &s1);
  EXPECT_EQ(s1, nullptr);
  EXPECT_EQ(SnapshotPath(table.get(), s2), L"\\renamed.txt");

  DokanFilenameTableDetach(table.get(), &s2);
  EXPECT_EQ(s2, nullptr);
  EXPECT_STREQ(pinned1->Buffer, L"\\file.txt");
  EXPECT_STREQ(pinned2->Buffer, L"\\file.txt");

  DokanFilenameStringRelease(pinned1);
  DokanFilenameStringRelease(pinned2);
}

TEST(DokanFilenameTableSuite, CaseInsensitiveAndCustomUpcaseFolding) {
  ScopedFilenameTable custom(/*case_sensitive=*/FALSE, TestUpcaseWchar);
  PDOKAN_FILENAME_SLOT lower = AttachPath(custom.get(), L"\\caf\x00E9.txt");
  PDOKAN_FILENAME_SLOT upper = AttachPath(custom.get(), L"\\CAF\x00C9.TXT");
  ASSERT_NE(lower, nullptr);
  EXPECT_EQ(lower, upper);
  EXPECT_EQ(SnapshotPath(custom.get(), lower), L"\\caf\x00E9.txt");
  DokanFilenameTableDetach(custom.get(), &lower);
  DokanFilenameTableDetach(custom.get(), &upper);

  ScopedFilenameTable ascii_only(/*case_sensitive=*/FALSE, nullptr);
  PDOKAN_FILENAME_SLOT a1 = AttachPath(ascii_only.get(), L"\\AbC.txt");
  PDOKAN_FILENAME_SLOT a2 = AttachPath(ascii_only.get(), L"\\abc.TXT");
  PDOKAN_FILENAME_SLOT u1 = AttachPath(ascii_only.get(), L"\\caf\x00E9.txt");
  PDOKAN_FILENAME_SLOT u2 = AttachPath(ascii_only.get(), L"\\caf\x00C9.txt");
  EXPECT_EQ(a1, a2);
  EXPECT_NE(u1, u2);
  DokanFilenameTableDetach(ascii_only.get(), &a1);
  DokanFilenameTableDetach(ascii_only.get(), &a2);
  DokanFilenameTableDetach(ascii_only.get(), &u1);
  DokanFilenameTableDetach(ascii_only.get(), &u2);
}

TEST(DokanFilenameTableSuite, CaseSensitiveDistinguishesCasing) {
  ScopedFilenameTable table(/*case_sensitive=*/TRUE, TestUpcaseWchar);

  PDOKAN_FILENAME_SLOT mixed = AttachPath(table.get(), L"\\File.txt");
  PDOKAN_FILENAME_SLOT lower = AttachPath(table.get(), L"\\file.txt");
  ASSERT_NE(mixed, nullptr);
  ASSERT_NE(lower, nullptr);
  EXPECT_NE(mixed, lower);

  EXPECT_NE(DokanFilenameTableRename(table.get(), mixed, L"\\Other.txt"),
            FALSE);
  EXPECT_EQ(SnapshotPath(table.get(), mixed), L"\\Other.txt");
  EXPECT_EQ(SnapshotPath(table.get(), lower), L"\\file.txt");

  DokanFilenameTableDetach(table.get(), &mixed);
  DokanFilenameTableDetach(table.get(), &lower);
}

TEST(DokanFilenameTableSuite, CaseOnlyRenameUpdatesCasingWithoutReplacing) {
  ScopedFilenameTable table(/*case_sensitive=*/FALSE, TestUpcaseWchar);
  PDOKAN_FILENAME_SLOT dir = AttachPath(table.get(), L"\\dir");
  PDOKAN_FILENAME_SLOT child = AttachPath(table.get(), L"\\dir\\item.txt");
  ASSERT_NE(dir, nullptr);
  ASSERT_NE(child, nullptr);

  EXPECT_NE(DokanFilenameTableRename(table.get(), dir, L"\\DIR"), FALSE);
  EXPECT_EQ(SnapshotPath(table.get(), dir), L"\\DIR");
  EXPECT_EQ(SnapshotPath(table.get(), child), L"\\DIR\\item.txt");

  PDOKAN_FILENAME_SLOT sibling = AttachPath(table.get(), L"\\Dir");
  EXPECT_EQ(sibling, dir);

  EXPECT_NE(DokanFilenameTableRename(table.get(), dir, L"\\dir2"), FALSE);
  EXPECT_EQ(SnapshotPath(table.get(), sibling), L"\\dir2");
  EXPECT_EQ(SnapshotPath(table.get(), child), L"\\dir2\\item.txt");

  DokanFilenameTableDetach(table.get(), &sibling);
  DokanFilenameTableDetach(table.get(), &child);
  DokanFilenameTableDetach(table.get(), &dir);
}

TEST(DokanFilenameTableSuite, TargetCollisionDetachesDisplacedSlot) {
  ScopedFilenameTable table(/*case_sensitive=*/FALSE, TestUpcaseWchar);
  PDOKAN_FILENAME_SLOT src = AttachPath(table.get(), L"\\src.txt");
  PDOKAN_FILENAME_SLOT dst = AttachPath(table.get(), L"\\dst.txt");
  ASSERT_NE(src, nullptr);
  ASSERT_NE(dst, nullptr);
  EXPECT_NE(src, dst);

  EXPECT_NE(DokanFilenameTableRename(table.get(), src, L"\\dst.txt"), FALSE);
  EXPECT_EQ(SnapshotPath(table.get(), src), L"\\dst.txt");
  EXPECT_EQ(SnapshotPath(table.get(), dst), L"\\dst.txt");

  EXPECT_NE(DokanFilenameTableRename(table.get(), src, L"\\final.txt"), FALSE);
  EXPECT_EQ(SnapshotPath(table.get(), src), L"\\final.txt");
  EXPECT_EQ(SnapshotPath(table.get(), dst), L"\\dst.txt");

  PDOKAN_FILENAME_SLOT fresh = AttachPath(table.get(), L"\\dst.txt");
  EXPECT_NE(fresh, dst);
  EXPECT_NE(fresh, src);

  DokanFilenameTableDetach(table.get(), &fresh);
  DokanFilenameTableDetach(table.get(), &dst);
  DokanFilenameTableDetach(table.get(), &src);
}

TEST(DokanFilenameTableSuite, DirectoryRenameUpdatesDescendantsAndStreamsOnly) {
  ScopedFilenameTable table(/*case_sensitive=*/FALSE, TestUpcaseWchar);
  PDOKAN_FILENAME_SLOT dir = AttachPath(table.get(), L"\\dir");
  PDOKAN_FILENAME_SLOT child = AttachPath(table.get(), L"\\dir\\a.txt");
  PDOKAN_FILENAME_SLOT nested = AttachPath(table.get(), L"\\dir\\sub\\b.txt");
  PDOKAN_FILENAME_SLOT ads = AttachPath(table.get(), L"\\dir\\f:ads");
  PDOKAN_FILENAME_SLOT sibling = AttachPath(table.get(), L"\\dir2\\f");

  EXPECT_NE(DokanFilenameTableRename(table.get(), dir, L"\\renamed"), FALSE);
  EXPECT_EQ(SnapshotPath(table.get(), dir), L"\\renamed");
  EXPECT_EQ(SnapshotPath(table.get(), child), L"\\renamed\\a.txt");
  EXPECT_EQ(SnapshotPath(table.get(), nested), L"\\renamed\\sub\\b.txt");
  EXPECT_EQ(SnapshotPath(table.get(), ads), L"\\renamed\\f:ads");
  EXPECT_EQ(SnapshotPath(table.get(), sibling), L"\\dir2\\f");

  PDOKAN_FILENAME_SLOT nested_sib =
      AttachPath(table.get(), L"\\renamed\\sub\\b.txt");
  EXPECT_EQ(nested_sib, nested);

  // Exact same UTF-16 path is a clean no-op.
  EXPECT_NE(DokanFilenameTableRename(table.get(), dir, L"\\renamed"), FALSE);
  EXPECT_EQ(SnapshotPath(table.get(), dir), L"\\renamed");

  DokanFilenameTableDetach(table.get(), &nested_sib);
  DokanFilenameTableDetach(table.get(), &sibling);
  DokanFilenameTableDetach(table.get(), &ads);
  DokanFilenameTableDetach(table.get(), &nested);
  DokanFilenameTableDetach(table.get(), &child);
  DokanFilenameTableDetach(table.get(), &dir);
}

TEST(DokanFilenameTableSuite, BaseFileAndStreamRenameSemantics) {
  ScopedFilenameTable table(/*case_sensitive=*/FALSE, TestUpcaseWchar);
  PDOKAN_FILENAME_SLOT base = AttachPath(table.get(), L"\\file.txt");
  PDOKAN_FILENAME_SLOT stream = AttachPath(table.get(), L"\\file.txt:old");

  EXPECT_NE(DokanFilenameTableRename(table.get(), stream, L"\\file.txt:new"),
            FALSE);
  EXPECT_EQ(SnapshotPath(table.get(), base), L"\\file.txt");
  EXPECT_EQ(SnapshotPath(table.get(), stream), L"\\file.txt:new");

  EXPECT_NE(DokanFilenameTableRename(table.get(), base, L"\\moved.txt"), FALSE);
  EXPECT_EQ(SnapshotPath(table.get(), base), L"\\moved.txt");
  EXPECT_EQ(SnapshotPath(table.get(), stream), L"\\moved.txt:new");

  DokanFilenameTableDetach(table.get(), &stream);
  DokanFilenameTableDetach(table.get(), &base);
}

TEST(DokanFilenameTableSuite, DefaultStreamRenameLeavesSiblingStreamsIntact) {
  ScopedFilenameTable table(/*case_sensitive=*/FALSE, TestUpcaseWchar);
  PDOKAN_FILENAME_SLOT base = AttachPath(table.get(), L"\\file.txt");
  PDOKAN_FILENAME_SLOT other = AttachPath(table.get(), L"\\file.txt:other");
  PDOKAN_FILENAME_SLOT target = AttachPath(table.get(), L"\\file.txt:moved");

  EXPECT_NE(DokanFilenameTableRename(table.get(), base, L"\\file.txt:moved"),
            FALSE);
  EXPECT_EQ(SnapshotPath(table.get(), base), L"\\file.txt:moved");
  EXPECT_EQ(SnapshotPath(table.get(), other), L"\\file.txt:other");
  // Displaced target keeps its snapshot and is removed from active lookup.
  EXPECT_EQ(SnapshotPath(table.get(), target), L"\\file.txt:moved");
  PDOKAN_FILENAME_SLOT reopened = AttachPath(table.get(), L"\\file.txt:moved");
  EXPECT_EQ(reopened, base);
  EXPECT_NE(reopened, target);

  DokanFilenameTableDetach(table.get(), &reopened);
  DokanFilenameTableDetach(table.get(), &target);
  DokanFilenameTableDetach(table.get(), &other);
  DokanFilenameTableDetach(table.get(), &base);
}

TEST(DokanFilenameTableSuite, StreamRenameWithTypeSuffixAvoidsDuplication) {
  // With UseAltStream disabled, :$DATA is kept literally as a separate slot and
  // renaming \file.txt:old -> \file.txt:new:$DATA folds without duplicating.
  ScopedFilenameTable table(/*case_sensitive=*/FALSE, TestUpcaseWchar,
                            /*use_alt_stream=*/FALSE);
  PDOKAN_FILENAME_SLOT stream = AttachPath(table.get(), L"\\file.txt:old");
  PDOKAN_FILENAME_SLOT typed = AttachPath(table.get(), L"\\file.txt:old:$DATA");
  EXPECT_NE(stream, typed);

  EXPECT_NE(
      DokanFilenameTableRename(table.get(), stream, L"\\file.txt:new:$DATA"),
      FALSE);
  EXPECT_EQ(SnapshotPath(table.get(), stream), L"\\file.txt:new:$DATA");
  EXPECT_EQ(SnapshotPath(table.get(), typed), L"\\file.txt:new:$DATA");
  PDOKAN_FILENAME_SLOT reopened =
      AttachPath(table.get(), L"\\file.txt:new:$DATA");
  EXPECT_EQ(reopened, stream);
  EXPECT_NE(reopened, typed);

  DokanFilenameTableDetach(table.get(), &reopened);
  DokanFilenameTableDetach(table.get(), &typed);
  DokanFilenameTableDetach(table.get(), &stream);
}

TEST(DokanFilenameTableSuite,
     AltStreamCanonicalizesDataAliasesAcrossReverseAndDoubleRenames) {
  ScopedFilenameTable table(/*case_sensitive=*/FALSE, TestUpcaseWchar,
                            /*use_alt_stream=*/TRUE);
  PDOKAN_FILENAME_SLOT stream = AttachPath(table.get(), L"\\a:s");
  PDOKAN_FILENAME_SLOT typed = AttachPath(table.get(), L"\\a:s:$DATA");
  PDOKAN_FILENAME_SLOT lower_typed = AttachPath(table.get(), L"\\a:s:$data");
  ASSERT_NE(stream, nullptr);
  EXPECT_EQ(stream, typed);
  EXPECT_EQ(stream, lower_typed);
  EXPECT_EQ(SnapshotPath(table.get(), typed), L"\\a:s");

  // Reverse-direction rename through the :$DATA handle updates the untyped
  // sibling and keeps it active across a second rename (including a typed
  // target).
  EXPECT_NE(DokanFilenameTableRename(table.get(), typed, L"\\a:t"), FALSE);
  EXPECT_EQ(SnapshotPath(table.get(), stream), L"\\a:t");
  EXPECT_EQ(SnapshotPath(table.get(), typed), L"\\a:t");

  EXPECT_NE(DokanFilenameTableRename(table.get(), stream, L"\\a:u:$DATA"),
            FALSE);
  EXPECT_EQ(SnapshotPath(table.get(), stream), L"\\a:u");
  EXPECT_EQ(SnapshotPath(table.get(), typed), L"\\a:u");
  EXPECT_EQ(SnapshotPath(table.get(), lower_typed), L"\\a:u");

  PDOKAN_FILENAME_SLOT reopened = AttachPath(table.get(), L"\\a:u:$Data");
  EXPECT_EQ(reopened, stream);
  EXPECT_EQ(reopened, typed);

  // Self-rename to the :$DATA alias is a clean no-op.
  EXPECT_NE(DokanFilenameTableRename(table.get(), typed, L"\\a:u:$DATA"),
            FALSE);
  EXPECT_EQ(SnapshotPath(table.get(), stream), L"\\a:u");

  DokanFilenameTableDetach(table.get(), &reopened);
  DokanFilenameTableDetach(table.get(), &lower_typed);
  DokanFilenameTableDetach(table.get(), &typed);
  DokanFilenameTableDetach(table.get(), &stream);
}

TEST(DokanFilenameTableSuite,
     AltStreamDefaultDataAliasAndRootCanonicalization) {
  ScopedFilenameTable table(/*case_sensitive=*/FALSE, TestUpcaseWchar,
                            /*use_alt_stream=*/TRUE);
  PDOKAN_FILENAME_SLOT base = AttachPath(table.get(), L"\\a");
  PDOKAN_FILENAME_SLOT def_alias = AttachPath(table.get(), L"\\a::$DATA");
  PDOKAN_FILENAME_SLOT other = AttachPath(table.get(), L"\\a:other");
  ASSERT_NE(base, nullptr);
  EXPECT_EQ(base, def_alias);
  EXPECT_NE(base, other);
  EXPECT_EQ(SnapshotPath(table.get(), def_alias), L"\\a");

  // Moving the file via the ::$DATA handle relocates \a and sibling \a:other.
  EXPECT_NE(DokanFilenameTableRename(table.get(), def_alias, L"\\b"), FALSE);
  EXPECT_EQ(SnapshotPath(table.get(), base), L"\\b");
  EXPECT_EQ(SnapshotPath(table.get(), def_alias), L"\\b");
  EXPECT_EQ(SnapshotPath(table.get(), other), L"\\b:other");

  // Moving the default stream to a named stream via the ::$DATA handle leaves
  // sibling \b:other untouched.
  EXPECT_NE(DokanFilenameTableRename(table.get(), def_alias, L"\\b:moved"),
            FALSE);
  EXPECT_EQ(SnapshotPath(table.get(), base), L"\\b:moved");
  EXPECT_EQ(SnapshotPath(table.get(), other), L"\\b:other");

  // Moving a named stream back onto ::$DATA displaces only \b, keeping sibling
  // \b:other active for a subsequent file rename.
  PDOKAN_FILENAME_SLOT new_def = AttachPath(table.get(), L"\\b");
  EXPECT_NE(new_def, base);
  EXPECT_NE(DokanFilenameTableRename(table.get(), base, L"\\b::$DATA"), FALSE);
  EXPECT_EQ(SnapshotPath(table.get(), base), L"\\b");
  EXPECT_EQ(SnapshotPath(table.get(), new_def), L"\\b");
  EXPECT_EQ(SnapshotPath(table.get(), other), L"\\b:other");
  EXPECT_NE(DokanFilenameTableRename(table.get(), base, L"\\c"), FALSE);
  EXPECT_EQ(SnapshotPath(table.get(), base), L"\\c");
  EXPECT_EQ(SnapshotPath(table.get(), new_def), L"\\b");
  EXPECT_EQ(SnapshotPath(table.get(), other), L"\\c:other");

  // Volume-root ::$DATA folds to \ and cannot be a rename source or target;
  // root named streams still trim :$DATA.
  PDOKAN_FILENAME_SLOT root = AttachPath(table.get(), L"\\");
  PDOKAN_FILENAME_SLOT root_def = AttachPath(table.get(), L"\\::$DATA");
  PDOKAN_FILENAME_SLOT root_ads = AttachPath(table.get(), L"\\:s:$DATA");
  EXPECT_EQ(root, root_def);
  EXPECT_EQ(SnapshotPath(table.get(), root_def), L"\\");
  EXPECT_EQ(SnapshotPath(table.get(), root_ads), L"\\:s");
  EXPECT_EQ(DokanFilenameTableRename(table.get(), root_def, L"\\x"), FALSE);
  EXPECT_EQ(DokanFilenameTableRename(table.get(), base, L"\\::$DATA"), FALSE);
  EXPECT_EQ(SnapshotPath(table.get(), base), L"\\c");

  // Non-$DATA stream types and case-sensitive stream names remain distinct,
  // while :$DATA suffix folding stays case-insensitive.
  ScopedFilenameTable cs(/*case_sensitive=*/TRUE, TestUpcaseWchar,
                         /*use_alt_stream=*/TRUE);
  PDOKAN_FILENAME_SLOT cs_lower = AttachPath(cs.get(), L"\\f:s");
  PDOKAN_FILENAME_SLOT cs_typed = AttachPath(cs.get(), L"\\f:s:$data");
  PDOKAN_FILENAME_SLOT cs_upper = AttachPath(cs.get(), L"\\f:S");
  PDOKAN_FILENAME_SLOT cs_idx =
      AttachPath(cs.get(), L"\\d:$I30:$INDEX_ALLOCATION");
  EXPECT_EQ(cs_lower, cs_typed);
  EXPECT_NE(cs_lower, cs_upper);
  EXPECT_EQ(SnapshotPath(cs.get(), cs_idx), L"\\d:$I30:$INDEX_ALLOCATION");

  DokanFilenameTableDetach(cs.get(), &cs_idx);
  DokanFilenameTableDetach(cs.get(), &cs_upper);
  DokanFilenameTableDetach(cs.get(), &cs_typed);
  DokanFilenameTableDetach(cs.get(), &cs_lower);
  DokanFilenameTableDetach(table.get(), &root_ads);
  DokanFilenameTableDetach(table.get(), &root_def);
  DokanFilenameTableDetach(table.get(), &root);
  DokanFilenameTableDetach(table.get(), &new_def);
  DokanFilenameTableDetach(table.get(), &other);
  DokanFilenameTableDetach(table.get(), &def_alias);
  DokanFilenameTableDetach(table.get(), &base);
}

TEST(DokanFilenameTableSuite, AltStreamRenameLeavesNonDataStreamTypeIntact) {
  ScopedFilenameTable table(/*case_sensitive=*/FALSE, TestUpcaseWchar,
                            /*use_alt_stream=*/TRUE);
  PDOKAN_FILENAME_SLOT dir = AttachPath(table.get(), L"\\d");
  PDOKAN_FILENAME_SLOT data = AttachPath(table.get(), L"\\d:$I30:$DATA");
  PDOKAN_FILENAME_SLOT idx =
      AttachPath(table.get(), L"\\d:$I30:$INDEX_ALLOCATION");
  ASSERT_NE(dir, nullptr);
  ASSERT_NE(data, nullptr);
  ASSERT_NE(idx, nullptr);
  EXPECT_NE(data, idx);
  EXPECT_EQ(SnapshotPath(table.get(), data), L"\\d:$I30");

  // Renaming \d:$I30:$DATA -> \d:foo must not rewrite \d:$I30:$INDEX_ALLOCATION
  // into \d:foo:$INDEX_ALLOCATION.
  EXPECT_NE(DokanFilenameTableRename(table.get(), data, L"\\d:foo"), FALSE);
  EXPECT_EQ(SnapshotPath(table.get(), data), L"\\d:foo");
  EXPECT_EQ(SnapshotPath(table.get(), idx), L"\\d:$I30:$INDEX_ALLOCATION");
  PDOKAN_FILENAME_SLOT idx_check1 =
      AttachPath(table.get(), L"\\d:$I30:$INDEX_ALLOCATION");
  EXPECT_EQ(idx_check1, idx);

  // Renaming \d:foo -> \d:$I30:$DATA must not displace
  // \d:$I30:$INDEX_ALLOCATION, even when replacing an existing \d:$I30 slot.
  PDOKAN_FILENAME_SLOT old_i30 = AttachPath(table.get(), L"\\d:$I30");
  EXPECT_NE(old_i30, data);
  EXPECT_NE(DokanFilenameTableRename(table.get(), data, L"\\d:$I30:$DATA"),
            FALSE);
  EXPECT_EQ(SnapshotPath(table.get(), data), L"\\d:$I30");
  EXPECT_EQ(SnapshotPath(table.get(), idx), L"\\d:$I30:$INDEX_ALLOCATION");
  PDOKAN_FILENAME_SLOT idx_check2 =
      AttachPath(table.get(), L"\\d:$I30:$INDEX_ALLOCATION");
  EXPECT_EQ(idx_check2, idx);
  PDOKAN_FILENAME_SLOT data_check = AttachPath(table.get(), L"\\d:$I30:$DATA");
  EXPECT_EQ(data_check, data);
  EXPECT_NE(data_check, old_i30);

  // Renaming the directory itself still relocates both active stream slots,
  // while leaving the displaced old_i30 slot behind.
  EXPECT_NE(DokanFilenameTableRename(table.get(), dir, L"\\d2"), FALSE);
  EXPECT_EQ(SnapshotPath(table.get(), dir), L"\\d2");
  EXPECT_EQ(SnapshotPath(table.get(), data), L"\\d2:$I30");
  EXPECT_EQ(SnapshotPath(table.get(), idx), L"\\d2:$I30:$INDEX_ALLOCATION");
  EXPECT_EQ(SnapshotPath(table.get(), old_i30), L"\\d:$I30");

  // Default-to-named stream rename (\f -> \f:$I30) also displaces only the
  // exact target slot, not a sibling non-$DATA stream type.
  PDOKAN_FILENAME_SLOT file = AttachPath(table.get(), L"\\f");
  PDOKAN_FILENAME_SLOT file_other_type =
      AttachPath(table.get(), L"\\f:$I30:$INDEX_ALLOCATION");
  EXPECT_NE(DokanFilenameTableRename(table.get(), file, L"\\f:$I30:$DATA"),
            FALSE);
  EXPECT_EQ(SnapshotPath(table.get(), file), L"\\f:$I30");
  PDOKAN_FILENAME_SLOT file_other_check =
      AttachPath(table.get(), L"\\f:$I30:$INDEX_ALLOCATION");
  EXPECT_EQ(file_other_check, file_other_type);

  DokanFilenameTableDetach(table.get(), &file_other_check);
  DokanFilenameTableDetach(table.get(), &file_other_type);
  DokanFilenameTableDetach(table.get(), &file);
  DokanFilenameTableDetach(table.get(), &data_check);
  DokanFilenameTableDetach(table.get(), &idx_check2);
  DokanFilenameTableDetach(table.get(), &old_i30);
  DokanFilenameTableDetach(table.get(), &idx_check1);
  DokanFilenameTableDetach(table.get(), &idx);
  DokanFilenameTableDetach(table.get(), &data);
  DokanFilenameTableDetach(table.get(), &dir);
}

TEST(DokanFilenameTableSuite, ReplacingRenameDisplacesTargetStreams) {
  for (bool open_dst_base : {true, false}) {
    ScopedFilenameTable table(/*case_sensitive=*/FALSE, TestUpcaseWchar);
    PDOKAN_FILENAME_SLOT src = AttachPath(table.get(), L"\\src.txt");
    PDOKAN_FILENAME_SLOT dst =
        open_dst_base ? AttachPath(table.get(), L"\\dst.txt") : nullptr;
    PDOKAN_FILENAME_SLOT dst_ads = AttachPath(table.get(), L"\\dst.txt:ads");

    EXPECT_NE(DokanFilenameTableRename(table.get(), src, L"\\dst.txt"), FALSE);
    EXPECT_EQ(SnapshotPath(table.get(), src), L"\\dst.txt");
    EXPECT_EQ(SnapshotPath(table.get(), dst_ads), L"\\dst.txt:ads");

    PDOKAN_FILENAME_SLOT new_ads = AttachPath(table.get(), L"\\dst.txt:ads");
    EXPECT_NE(new_ads, dst_ads);

    EXPECT_NE(DokanFilenameTableRename(table.get(), src, L"\\final.txt"),
              FALSE);
    EXPECT_EQ(SnapshotPath(table.get(), new_ads), L"\\final.txt:ads");
    EXPECT_EQ(SnapshotPath(table.get(), dst_ads), L"\\dst.txt:ads");

    DokanFilenameTableDetach(table.get(), &new_ads);
    DokanFilenameTableDetach(table.get(), &dst_ads);
    if (dst != nullptr) {
      DokanFilenameTableDetach(table.get(), &dst);
    }
    DokanFilenameTableDetach(table.get(), &src);
  }
}

TEST(DokanFilenameTableSuite, NormalizationAndInvalidInputs) {
  ScopedFilenameTable table(/*case_sensitive=*/FALSE, TestUpcaseWchar);
  EXPECT_EQ(DokanFilenameTablePrepare(nullptr, L"\\a"), nullptr);
  EXPECT_EQ(DokanFilenameTablePrepare(table.get(), nullptr), nullptr);
  EXPECT_EQ(DokanFilenameTablePrepare(table.get(), L""), nullptr);
  EXPECT_EQ(DokanFilenameTableAcquire(table.get(), nullptr), nullptr);
  EXPECT_EQ(DokanFilenameTableAcquire(nullptr, nullptr), nullptr);

  PDOKAN_FILENAME_SLOT alpha = AttachPath(table.get(), L"\\\\\\alpha\\\\");
  PDOKAN_FILENAME_SLOT alpha_norm = AttachPath(table.get(), L"\\alpha");
  EXPECT_EQ(alpha, alpha_norm);
  EXPECT_EQ(SnapshotPath(table.get(), alpha), L"\\alpha");

  PDOKAN_FILENAME_SLOT root_multi = AttachPath(table.get(), L"\\\\\\");
  PDOKAN_FILENAME_SLOT root = AttachPath(table.get(), L"\\");
  EXPECT_EQ(root_multi, root);
  EXPECT_EQ(SnapshotPath(table.get(), root), L"\\");

  EXPECT_EQ(DokanFilenameTableRename(table.get(), root, L"\\x"), FALSE);
  EXPECT_EQ(SnapshotPath(table.get(), root), L"\\");
  EXPECT_EQ(DokanFilenameTableRename(table.get(), alpha, nullptr), FALSE);
  EXPECT_EQ(DokanFilenameTableRename(table.get(), alpha, L""), FALSE);
  EXPECT_EQ(DokanFilenameTableRename(table.get(), alpha, L"\\"), FALSE);
  EXPECT_EQ(DokanFilenameTableRename(table.get(), alpha, L"\\\\"), FALSE);
  EXPECT_EQ(SnapshotPath(table.get(), root), L"\\");
  EXPECT_EQ(DokanFilenameTableRename(nullptr, alpha, L"\\beta"), FALSE);
  EXPECT_EQ(DokanFilenameTableRename(table.get(), nullptr, L"\\beta"), FALSE);
  EXPECT_EQ(SnapshotPath(table.get(), alpha), L"\\alpha");

  EXPECT_NE(DokanFilenameTableRename(table.get(), alpha, L"\\\\beta\\\\"),
            FALSE);
  EXPECT_EQ(SnapshotPath(table.get(), alpha), L"\\beta");

  DokanFilenameTableDetach(table.get(), &root);
  DokanFilenameTableDetach(table.get(), &root_multi);
  DokanFilenameTableDetach(table.get(), &alpha_norm);
  DokanFilenameTableDetach(table.get(), &alpha);
}

TEST(DokanFilenameTableSuite, PrepareDiscardAndDestroyUnclosedSlots) {
  DOKAN_FILENAME_TABLE table{};
  DokanFilenameTableInit(&table, /*CaseSensitive=*/FALSE,
                         /*UseAltStream=*/FALSE, TestUpcaseWchar);

  DokanFilenameTableDiscard(nullptr);
  DokanFilenameStringRelease(nullptr);
  PDOKAN_FILENAME_SLOT prepared =
      DokanFilenameTablePrepare(&table, L"\\uncommitted.txt");
  ASSERT_NE(prepared, nullptr);
  DokanFilenameTableDiscard(prepared);

  PDOKAN_FILENAME_SLOT leaked1 = AttachPath(&table, L"\\uncommitted.txt");
  PDOKAN_FILENAME_SLOT leaked2 = AttachPath(&table, L"\\still_open.txt");
  ASSERT_NE(leaked1, nullptr);
  ASSERT_NE(leaked2, nullptr);
  EXPECT_NE(leaked1, leaked2);

  DokanFilenameTableDestroy(&table);
  DokanFilenameTableDestroy(&table);
}

TEST(DokanFilenameTableSuite, ConcurrentRenameAcquireAndChurn) {
  ScopedFilenameTable table(/*case_sensitive=*/FALSE, TestUpcaseWchar);
  PDOKAN_FILENAME_SLOT dir = AttachPath(table.get(), L"\\live");
  PDOKAN_FILENAME_SLOT child = AttachPath(table.get(), L"\\live\\data.bin");
  ASSERT_NE(dir, nullptr);
  ASSERT_NE(child, nullptr);

  std::atomic<bool> stop{false};
  std::atomic<int> invalid_reads{0};
  std::vector<std::thread> workers;

  for (int i = 0; i < 2; ++i) {
    workers.emplace_back([&table, dir, child, &stop, &invalid_reads]() {
      while (!stop.load(std::memory_order_acquire)) {
        PDOKAN_SHARED_FILENAME d = DokanFilenameTableAcquire(table.get(), dir);
        PDOKAN_SHARED_FILENAME c =
            DokanFilenameTableAcquire(table.get(), child);
        if (d == nullptr || c == nullptr ||
            std::wcslen(d->Buffer) != d->Length ||
            std::wcslen(c->Buffer) != c->Length) {
          invalid_reads.fetch_add(1, std::memory_order_relaxed);
        } else {
          std::wstring ds(d->Buffer, d->Length);
          std::wstring cs(c->Buffer, c->Length);
          if ((ds != L"\\live" && ds != L"\\alt") ||
              (cs != L"\\live\\data.bin" && cs != L"\\alt\\data.bin")) {
            invalid_reads.fetch_add(1, std::memory_order_relaxed);
          }
        }
        DokanFilenameStringRelease(c);
        DokanFilenameStringRelease(d);
      }
    });
  }

  for (int i = 0; i < 2; ++i) {
    workers.emplace_back([&table, &stop, &invalid_reads, i]() {
      LPCWSTR target = (i == 0) ? L"\\live\\data.bin" : L"\\alt\\data.bin";
      while (!stop.load(std::memory_order_acquire)) {
        PDOKAN_FILENAME_SLOT prep =
            DokanFilenameTablePrepare(table.get(), target);
        if (prep == nullptr) {
          invalid_reads.fetch_add(1, std::memory_order_relaxed);
          continue;
        }
        PDOKAN_FILENAME_SLOT slot = DokanFilenameTableCommit(table.get(), prep);
        PDOKAN_SHARED_FILENAME s = DokanFilenameTableAcquire(table.get(), slot);
        if (s == nullptr || std::wcslen(s->Buffer) != s->Length) {
          invalid_reads.fetch_add(1, std::memory_order_relaxed);
        }
        DokanFilenameStringRelease(s);
        DokanFilenameTableDetach(table.get(), &slot);

        PDOKAN_FILENAME_SLOT discarded =
            DokanFilenameTablePrepare(table.get(), L"\\discard.tmp");
        DokanFilenameTableDiscard(discarded);
      }
    });
  }

  for (int iter = 0; iter < 400; ++iter) {
    LPCWSTR next = (iter % 2 == 0) ? L"\\alt" : L"\\live";
    EXPECT_NE(DokanFilenameTableRename(table.get(), dir, next), FALSE);
  }
  stop.store(true, std::memory_order_release);
  for (std::thread &worker : workers) {
    worker.join();
  }

  EXPECT_EQ(invalid_reads.load(std::memory_order_acquire), 0);
  DokanFilenameTableDetach(table.get(), &child);
  DokanFilenameTableDetach(table.get(), &dir);
}

}  // namespace
}  // namespace dokan_driver_test
