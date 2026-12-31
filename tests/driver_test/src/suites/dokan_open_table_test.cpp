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

#include "harness/dokan_headers.h"

#include "dokan/dokan_open_table.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/status.h"
#include "harness/async_io.h"
#include "harness/controllable_fs.h"
#include "harness/gate.h"
#include "harness/scoped_mount.h"
#include "harness/test_config.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace dokan_driver_test {
namespace {

using fstest::core::FormatWin32Error;
using fstest::core::kShareAll;
using fstest::core::UniqueHandle;

constexpr size_t kShardCount = DOKAN_OPEN_TABLE_SHARD_COUNT;
constexpr size_t kShardMask = kShardCount - 1u;
constexpr size_t kBucketsPerShard = DOKAN_OPEN_TABLE_BUCKETS_PER_SHARD;
constexpr size_t kTotalBuckets = kShardCount * kBucketsPerShard;

class ScopedOpenTable {
 public:
  ScopedOpenTable() : initialized_(DokanOpenTableInit(&table_) != FALSE) {}
  ~ScopedOpenTable() { DokanOpenTableDestroy(&table_, nullptr); }

  ScopedOpenTable(const ScopedOpenTable &) = delete;
  ScopedOpenTable &operator=(const ScopedOpenTable &) = delete;

  bool initialized() const noexcept { return initialized_; }
  PDOKAN_OPEN_TABLE get() noexcept { return &table_; }

 private:
  DOKAN_OPEN_TABLE table_{};
  bool initialized_ = false;
};

size_t ShardOf(ULONG64 open_id) noexcept {
  return static_cast<size_t>(open_id & kShardMask);
}

ULONG64 SeqOf(ULONG64 open_id) noexcept {
  return open_id >> DOKAN_OPEN_TABLE_SHARD_BITS;
}

// Aims the next single-threaded DokanOpenTableInsert at `shard_index`.
void AimNextInsertAtShard(PDOKAN_OPEN_TABLE table,
                          size_t shard_index) noexcept {
  const ULONG prev =
      static_cast<ULONG>((shard_index + kShardMask) & kShardMask);
  table->NextShard = static_cast<LONG>(prev);
}

PDOKAN_OPEN_ENTRY EntryFromLink(PLIST_ENTRY link) noexcept {
  static_assert(std::is_standard_layout_v<DOKAN_OPEN_ENTRY>);
  static_assert(offsetof(DOKAN_OPEN_ENTRY, BucketEntry) == 0);
  return reinterpret_cast<PDOKAN_OPEN_ENTRY>(link);
}

TEST(DokanOpenTableSuite, InitDestroyAndNullInputsAreSafe) {
  DokanOpenEntryInit(nullptr);
  EXPECT_EQ(DokanOpenTableInit(nullptr), FALSE);
  EXPECT_EQ(DokanOpenEntryRelease(nullptr), FALSE);

  DokanOpenTableDestroy(nullptr, nullptr);
  LIST_ENTRY orphans{};
  DokanOpenTableDestroy(nullptr, &orphans);
  EXPECT_NE(IsListEmpty(&orphans), FALSE);

  DOKAN_OPEN_TABLE uninit{};
  DOKAN_OPEN_ENTRY entry{};
  DokanOpenEntryInit(&entry);
  EXPECT_EQ(DokanOpenTableInsert(&uninit, &entry), 0u);
  EXPECT_EQ(DokanOpenTableInsert(nullptr, &entry), 0u);
  const ULONG64 sample_id = (1ULL << DOKAN_OPEN_TABLE_SHARD_BITS) | 3ULL;
  EXPECT_EQ(DokanOpenTableAcquire(&uninit, sample_id), nullptr);
  EXPECT_EQ(DokanOpenTableAcquire(nullptr, sample_id), nullptr);
  EXPECT_EQ(DokanOpenTableTakeForClose(&uninit, sample_id, 1u), nullptr);
  EXPECT_EQ(DokanOpenTableTakeForClose(nullptr, sample_id, 1u), nullptr);

  orphans = {};
  DokanOpenTableDestroy(&uninit, &orphans);
  EXPECT_NE(IsListEmpty(&orphans), FALSE);
  EXPECT_EQ(uninit.Shards, nullptr);

  DOKAN_OPEN_TABLE table{};
  ASSERT_NE(DokanOpenTableInit(&table), FALSE);
  EXPECT_NE(table.Shards, nullptr);
  EXPECT_EQ(DokanOpenTableInsert(&table, nullptr), 0u);

  // Zero and every seq == 0 identifier are invalid.
  for (ULONG64 bad_id = 0; bad_id < kShardCount; ++bad_id) {
    EXPECT_EQ(DokanOpenTableAcquire(&table, bad_id), nullptr);
    EXPECT_EQ(DokanOpenTableTakeForClose(&table, bad_id, 7u), nullptr);
  }
  EXPECT_EQ(DokanOpenTableAcquire(&table, sample_id), nullptr);
  EXPECT_EQ(DokanOpenTableTakeForClose(&table, sample_id, 7u), nullptr);

  DokanOpenTableDestroy(&table, nullptr);
  EXPECT_EQ(table.Shards, nullptr);
  EXPECT_EQ(table.NextShard, 0);
  // Second destroy is a no-op.
  DokanOpenTableDestroy(&table, &orphans);
  EXPECT_NE(IsListEmpty(&orphans), FALSE);
}

TEST(DokanOpenTableSuite, InsertSpreadsAcrossShardsAndHandlesBucketCollisions) {
  constexpr size_t kCount = kTotalBuckets * 2u + 17u;
  // Declare entry storage before ScopedOpenTable so unwind on a fatal assertion
  // unlinks entries before freeing their backing storage.
  std::vector<DOKAN_OPEN_ENTRY> entries(kCount);
  ScopedOpenTable table;
  ASSERT_TRUE(table.initialized());

  std::vector<ULONG64> ids(kCount, 0);
  std::unordered_set<ULONG64> seen;
  seen.reserve(kCount);
  std::array<size_t, kShardCount> shard_counts{};

  for (size_t i = 0; i < kCount; ++i) {
    DokanOpenEntryInit(&entries[i]);
    const ULONG64 id = DokanOpenTableInsert(table.get(), &entries[i]);
    ASSERT_NE(id, 0u);
    ASSERT_GE(SeqOf(id), 1u);
    ASSERT_TRUE(seen.insert(id).second);
    ids[i] = id;
    ++shard_counts[ShardOf(id)];
  }

  for (size_t s = 0; s < kShardCount; ++s) {
    EXPECT_GE(shard_counts[s], kBucketsPerShard * 2u) << "shard=" << s;
    EXPECT_LE(shard_counts[s], kBucketsPerShard * 2u + 1u) << "shard=" << s;
  }

  for (size_t i = kCount; i > 0; --i) {
    const size_t idx = i - 1u;
    PDOKAN_OPEN_ENTRY got = DokanOpenTableAcquire(table.get(), ids[idx]);
    ASSERT_EQ(got, &entries[idx]);
    EXPECT_EQ(DokanOpenEntryRelease(got), FALSE);
  }

  for (size_t i = 0; i < kCount; ++i) {
    const ULONG pid = 1000u + static_cast<ULONG>(i);
    PDOKAN_OPEN_ENTRY taken =
        DokanOpenTableTakeForClose(table.get(), ids[i], pid);
    ASSERT_EQ(taken, &entries[i]);
    EXPECT_NE(IsListEmpty(&taken->BucketEntry), FALSE);
    ASSERT_NE(DokanOpenEntryRelease(taken), FALSE);
    EXPECT_NE(taken->ClosePending, FALSE);
    EXPECT_EQ(taken->CloseProcessId, pid);
    EXPECT_EQ(DokanOpenTableAcquire(table.get(), ids[i]), nullptr);
  }
}

TEST(DokanOpenTableSuite,
     DeferredCloseBlocksNewAcquireAndDeliversCloseStateToLastReleaser) {
  DOKAN_OPEN_ENTRY entry{};
  DokanOpenEntryInit(&entry);
  ScopedOpenTable table;
  ASSERT_TRUE(table.initialized());

  const ULONG64 id = DokanOpenTableInsert(table.get(), &entry);
  ASSERT_NE(id, 0u);

  PDOKAN_OPEN_ENTRY r1 = DokanOpenTableAcquire(table.get(), id);
  PDOKAN_OPEN_ENTRY r2 = DokanOpenTableAcquire(table.get(), id);
  ASSERT_EQ(r1, &entry);
  ASSERT_EQ(r2, &entry);

  PDOKAN_OPEN_ENTRY closing =
      DokanOpenTableTakeForClose(table.get(), id, 4242u);
  ASSERT_EQ(closing, &entry);
  EXPECT_NE(IsListEmpty(&entry.BucketEntry), FALSE);

  // Duplicate close and late acquire must both fail while earlier refs remain.
  EXPECT_EQ(DokanOpenTableTakeForClose(table.get(), id, 9999u), nullptr);
  EXPECT_EQ(DokanOpenTableAcquire(table.get(), id), nullptr);

  EXPECT_EQ(DokanOpenEntryRelease(closing), FALSE);
  EXPECT_EQ(DokanOpenTableAcquire(table.get(), id), nullptr);
  EXPECT_EQ(DokanOpenEntryRelease(r1), FALSE);
  ASSERT_NE(DokanOpenEntryRelease(r2), FALSE);

  EXPECT_NE(entry.ClosePending, FALSE);
  EXPECT_EQ(entry.CloseProcessId, 4242u);
}

TEST(DokanOpenTableSuite, RecycledEntryAddressGetsNewOpenIdAndRejectsStaleId) {
  DOKAN_OPEN_ENTRY entry{};
  DokanOpenEntryInit(&entry);
  ScopedOpenTable table;
  ASSERT_TRUE(table.initialized());

  const ULONG64 id1 = DokanOpenTableInsert(table.get(), &entry);
  ASSERT_NE(id1, 0u);
  const size_t shard_idx = ShardOf(id1);
  ASSERT_EQ(SeqOf(id1), 1u);

  ASSERT_EQ(DokanOpenTableTakeForClose(table.get(), id1, 11u), &entry);
  ASSERT_NE(DokanOpenEntryRelease(&entry), FALSE);

  // Reuse the exact same entry address in the exact same shard and bucket.
  DokanOpenEntryInit(&entry);
  AimNextInsertAtShard(table.get(), shard_idx);
  table.get()->Shards[shard_idx].NextSeq = kBucketsPerShard;
  const ULONG64 id2 = DokanOpenTableInsert(table.get(), &entry);
  ASSERT_NE(id2, 0u);
  EXPECT_NE(id2, id1);
  EXPECT_EQ(ShardOf(id2), shard_idx);
  EXPECT_EQ(SeqOf(id2) % kBucketsPerShard, SeqOf(id1) % kBucketsPerShard);

  EXPECT_EQ(DokanOpenTableAcquire(table.get(), id1), nullptr);
  EXPECT_EQ(DokanOpenTableTakeForClose(table.get(), id1, 22u), nullptr);

  ASSERT_EQ(DokanOpenTableAcquire(table.get(), id2), &entry);
  EXPECT_EQ(DokanOpenEntryRelease(&entry), FALSE);
  ASSERT_EQ(DokanOpenTableTakeForClose(table.get(), id2, 33u), &entry);
  ASSERT_NE(DokanOpenEntryRelease(&entry), FALSE);
  EXPECT_EQ(entry.CloseProcessId, 33u);

  // Wrapping the 32-bit NextShard counter past LONG_MAX selects shard 0.
  DokanOpenEntryInit(&entry);
  table.get()->NextShard = LONG_MAX;
  const ULONG64 id3 = DokanOpenTableInsert(table.get(), &entry);
  ASSERT_NE(id3, 0u);
  EXPECT_EQ(ShardOf(id3), 0u);
  ASSERT_EQ(DokanOpenTableTakeForClose(table.get(), id3, 44u), &entry);
  ASSERT_NE(DokanOpenEntryRelease(&entry), FALSE);
}

TEST(DokanOpenTableSuite, SequenceWrapSkipsZeroAndLiveEntries) {
  constexpr size_t kShard = 5u;
  DOKAN_OPEN_ENTRY e1{};
  DOKAN_OPEN_ENTRY e2{};
  DOKAN_OPEN_ENTRY e_max{};
  DOKAN_OPEN_ENTRY e_wrap{};
  DOKAN_OPEN_ENTRY e_reuse{};
  DOKAN_OPEN_ENTRY e_after{};
  for (PDOKAN_OPEN_ENTRY e : {&e1, &e2, &e_max, &e_wrap, &e_reuse, &e_after}) {
    DokanOpenEntryInit(e);
  }
  ScopedOpenTable table;
  ASSERT_TRUE(table.initialized());

  AimNextInsertAtShard(table.get(), kShard);
  const ULONG64 id1 = DokanOpenTableInsert(table.get(), &e1);
  AimNextInsertAtShard(table.get(), kShard);
  const ULONG64 id2 = DokanOpenTableInsert(table.get(), &e2);
  ASSERT_EQ(SeqOf(id1), 1u);
  ASSERT_EQ(SeqOf(id2), 2u);

  table.get()->Shards[kShard].NextSeq = DOKAN_OPEN_TABLE_MAX_SEQ - 1ULL;
  AimNextInsertAtShard(table.get(), kShard);
  const ULONG64 id_max = DokanOpenTableInsert(table.get(), &e_max);
  EXPECT_EQ(SeqOf(id_max), DOKAN_OPEN_TABLE_MAX_SEQ);
  EXPECT_EQ(table.get()->Shards[kShard].Wrapped, FALSE);

  // Next insert wraps past MAX_SEQ, skips 0, and skips live seq 1 and seq 2.
  AimNextInsertAtShard(table.get(), kShard);
  const ULONG64 id_wrap = DokanOpenTableInsert(table.get(), &e_wrap);
  EXPECT_NE(table.get()->Shards[kShard].Wrapped, FALSE);
  EXPECT_EQ(ShardOf(id_wrap), kShard);
  EXPECT_EQ(SeqOf(id_wrap), 3u);

  for (const auto &[id, expected] :
       std::array<std::pair<ULONG64, PDOKAN_OPEN_ENTRY>, 4>{
           {{id1, &e1}, {id2, &e2}, {id_max, &e_max}, {id_wrap, &e_wrap}}}) {
    ASSERT_EQ(DokanOpenTableAcquire(table.get(), id), expected);
    EXPECT_EQ(DokanOpenEntryRelease(expected), FALSE);
  }

  // Closing seq 1 makes it eligible on a subsequent wrap; seq 2 and 3 remain.
  ASSERT_EQ(DokanOpenTableTakeForClose(table.get(), id1, 1u), &e1);
  ASSERT_NE(DokanOpenEntryRelease(&e1), FALSE);

  table.get()->Shards[kShard].NextSeq = DOKAN_OPEN_TABLE_MAX_SEQ;
  AimNextInsertAtShard(table.get(), kShard);
  const ULONG64 id_reuse = DokanOpenTableInsert(table.get(), &e_reuse);
  EXPECT_EQ(SeqOf(id_reuse), 1u);

  AimNextInsertAtShard(table.get(), kShard);
  const ULONG64 id_after = DokanOpenTableInsert(table.get(), &e_after);
  EXPECT_EQ(SeqOf(id_after), 4u);

  for (const auto &[id, expected] :
       std::array<std::pair<ULONG64, PDOKAN_OPEN_ENTRY>, 5>{
           {{id2, &e2},
            {id_max, &e_max},
            {id_wrap, &e_wrap},
            {id_reuse, &e_reuse},
            {id_after, &e_after}}}) {
    ASSERT_EQ(DokanOpenTableTakeForClose(table.get(), id, 2u), expected);
    ASSERT_NE(DokanOpenEntryRelease(expected), FALSE);
  }
}

TEST(DokanOpenTableSuite, DestroyDrainsOrphansAndSupportsNullOutList) {
  constexpr size_t kTotal = 130u;
  constexpr size_t kClosed = 30u;
  std::vector<DOKAN_OPEN_ENTRY> entries(kTotal);
  std::unordered_set<PDOKAN_OPEN_ENTRY> expected_orphans;

  ScopedOpenTable table;
  ASSERT_TRUE(table.initialized());
  for (size_t i = 0; i < kTotal; ++i) {
    DokanOpenEntryInit(&entries[i]);
    const ULONG64 id = DokanOpenTableInsert(table.get(), &entries[i]);
    ASSERT_NE(id, 0u);
    if (i < kClosed) {
      ASSERT_EQ(DokanOpenTableTakeForClose(table.get(), id, 55u), &entries[i]);
      ASSERT_NE(DokanOpenEntryRelease(&entries[i]), FALSE);
    } else {
      expected_orphans.insert(&entries[i]);
    }
  }

  LIST_ENTRY orphans{};
  DokanOpenTableDestroy(table.get(), &orphans);
  EXPECT_EQ(table.get()->Shards, nullptr);

  size_t drained = 0;
  while (!IsListEmpty(&orphans)) {
    PLIST_ENTRY link = RemoveHeadList(&orphans);
    InitializeListHead(link);
    PDOKAN_OPEN_ENTRY entry = EntryFromLink(link);
    EXPECT_EQ(expected_orphans.erase(entry), 1u);
    EXPECT_NE(DokanOpenEntryRelease(entry), FALSE);
    EXPECT_EQ(entry->ClosePending, FALSE);
    ++drained;
  }
  EXPECT_EQ(drained, kTotal - kClosed);
  EXPECT_TRUE(expected_orphans.empty());

  // OutOrphans == nullptr still detaches each entry's BucketEntry in place.
  ScopedOpenTable null_list_table;
  ASSERT_TRUE(null_list_table.initialized());
  constexpr size_t kNullListCount = 10u;
  for (size_t i = 0; i < kNullListCount; ++i) {
    DokanOpenEntryInit(&entries[i]);
    ASSERT_NE(DokanOpenTableInsert(null_list_table.get(), &entries[i]), 0u);
  }
  DokanOpenTableDestroy(null_list_table.get(), nullptr);
  EXPECT_EQ(null_list_table.get()->Shards, nullptr);
  for (size_t i = 0; i < kNullListCount; ++i) {
    EXPECT_NE(IsListEmpty(&entries[i].BucketEntry), FALSE);
  }
}

TEST(DokanOpenTableSuite, ConcurrentTakeForCloseHasSingleWinner) {
  constexpr size_t kEntries = 200u;
  constexpr size_t kThreads = 4u;
  std::vector<DOKAN_OPEN_ENTRY> entries(kEntries);
  ScopedOpenTable table;
  ASSERT_TRUE(table.initialized());

  std::vector<ULONG64> ids(kEntries, 0);
  std::array<std::atomic<int>, kEntries> winners{};
  std::array<std::atomic<ULONG>, kEntries> winner_pid{};

  for (size_t i = 0; i < kEntries; ++i) {
    DokanOpenEntryInit(&entries[i]);
    ids[i] = DokanOpenTableInsert(table.get(), &entries[i]);
    ASSERT_NE(ids[i], 0u);
  }

  auto start_barrier =
      std::make_shared<SyncBarrier>(static_cast<int>(kThreads));
  std::atomic<size_t> bad_state{0};
  std::vector<std::thread> threads;
  threads.reserve(kThreads);

  for (size_t t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t]() {
      const ULONG pid = 5000u + static_cast<ULONG>(t);
      if (!start_barrier->ArriveAndWait()) {
        return;
      }
      for (size_t i = 0; i < kEntries; ++i) {
        PDOKAN_OPEN_ENTRY taken =
            DokanOpenTableTakeForClose(table.get(), ids[i], pid);
        if (taken == nullptr) {
          continue;
        }
        winners[i].fetch_add(1, std::memory_order_relaxed);
        winner_pid[i].store(pid, std::memory_order_relaxed);
        if (taken != &entries[i] || DokanOpenEntryRelease(taken) == FALSE ||
            taken->ClosePending == FALSE || taken->CloseProcessId != pid) {
          bad_state.fetch_add(1u, std::memory_order_relaxed);
        }
      }
    });
  }

  for (auto &th : threads) {
    th.join();
  }

  EXPECT_EQ(bad_state.load(), 0u);
  for (size_t i = 0; i < kEntries; ++i) {
    EXPECT_EQ(winners[i].load(), 1) << "i=" << i;
    EXPECT_NE(winner_pid[i].load(), 0u) << "i=" << i;
  }
}

struct PooledSlot {
  DOKAN_OPEN_ENTRY entry{};
  std::atomic<uint64_t> generation{0};
  std::atomic<ULONG64> live_open_id{0};
  std::atomic<ULONG> expected_close_pid{0};
  std::atomic<bool> in_use{false};
};

PooledSlot *SlotFromEntry(PDOKAN_OPEN_ENTRY entry) noexcept {
  static_assert(std::is_standard_layout_v<PooledSlot>);
  static_assert(offsetof(PooledSlot, entry) == 0);
  return reinterpret_cast<PooledSlot *>(entry);
}

void YieldOrWaitMs() noexcept {
  if (::SwitchToThread() == FALSE) {
    WaitBoundedMs(1);
  }
}

struct PoolStressState {
  static constexpr size_t kPoolSize = 16u;
  static constexpr size_t kOwners = 4u;
  static constexpr size_t kSlotsPerOwner = 16u;
  static constexpr size_t kRingSize = kOwners * kSlotsPerOwner;

  std::array<PooledSlot, kPoolSize> slots{};
  // Declared after `slots` so ~ScopedOpenTable() unlinks before slots unwind.
  ScopedOpenTable table;
  std::mutex pool_mu;
  std::condition_variable pool_cv;
  std::vector<PooledSlot *> free_list;
  bool aborted = false;

  std::array<std::atomic<ULONG64>, kRingSize> published{};
  std::array<std::atomic<ULONG64>, kRingSize> stale{};

  std::atomic<uint64_t> next_gen{0};
  std::atomic<size_t> readers_ready{0};
  std::atomic<bool> stop{false};
  std::atomic<size_t> finalized{0};
  std::atomic<size_t> acquired{0};
  std::atomic<size_t> stale_hits{0};
  std::atomic<size_t> violations{0};

  PoolStressState() {
    free_list.reserve(kPoolSize);
    for (auto &slot : slots) {
      DokanOpenEntryInit(&slot.entry);
      free_list.push_back(&slot);
    }
  }

  void Abort() {
    {
      std::lock_guard<std::mutex> lock(pool_mu);
      aborted = true;
    }
    pool_cv.notify_all();
  }

  PooledSlot *PopSlot(DWORD timeout_ms) {
    std::unique_lock<std::mutex> lock(pool_mu);
    const bool ready =
        pool_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                         [this]() { return !free_list.empty() || aborted; });
    if (!ready || aborted || free_list.empty()) {
      if (!aborted) {
        aborted = true;
        violations.fetch_add(1u, std::memory_order_relaxed);
      }
      lock.unlock();
      pool_cv.notify_all();
      return nullptr;
    }
    PooledSlot *slot = free_list.back();
    free_list.pop_back();
    return slot;
  }

  void FinalizeSlot(PooledSlot *slot) {
    const ULONG expected_pid =
        slot->expected_close_pid.load(std::memory_order_acquire);
    const bool was_in_use =
        slot->in_use.exchange(false, std::memory_order_acq_rel);
    if (!was_in_use) {
      violations.fetch_add(1u, std::memory_order_relaxed);
      return;
    }
    if (slot->entry.ClosePending == FALSE ||
        slot->entry.CloseProcessId != expected_pid ||
        IsListEmpty(&slot->entry.BucketEntry) == FALSE) {
      violations.fetch_add(1u, std::memory_order_relaxed);
    }
    slot->live_open_id.store(0, std::memory_order_release);
    slot->generation.store(0, std::memory_order_release);
    slot->expected_close_pid.store(0, std::memory_order_release);
    DokanOpenEntryInit(&slot->entry);
    finalized.fetch_add(1u, std::memory_order_relaxed);

    {
      std::lock_guard<std::mutex> lock(pool_mu);
      free_list.push_back(slot);
    }
    pool_cv.notify_one();
  }
};

void ProbeStaleId(PoolStressState *state, ULONG64 id, ULONG pid) {
  if (id == 0) {
    return;
  }
  PDOKAN_OPEN_ENTRY acq = DokanOpenTableAcquire(state->table.get(), id);
  if (acq != nullptr) {
    state->stale_hits.fetch_add(1u, std::memory_order_relaxed);
    if (DokanOpenEntryRelease(acq) != FALSE) {
      state->FinalizeSlot(SlotFromEntry(acq));
    }
  }
  PDOKAN_OPEN_ENTRY taken =
      DokanOpenTableTakeForClose(state->table.get(), id, pid);
  if (taken != nullptr) {
    state->stale_hits.fetch_add(1u, std::memory_order_relaxed);
    if (DokanOpenEntryRelease(taken) != FALSE) {
      state->FinalizeSlot(SlotFromEntry(taken));
    }
  }
}

void RunPoolOwner(PoolStressState *state, size_t owner_idx, size_t opens,
                  DWORD timeout_ms) {
  const size_t slice_base = owner_idx * PoolStressState::kSlotsPerOwner;
  for (size_t i = 0; i < opens; ++i) {
    PooledSlot *slot = state->PopSlot(timeout_ms);
    if (slot == nullptr) {
      return;
    }
    const uint64_t gen =
        state->next_gen.fetch_add(1u, std::memory_order_relaxed) + 1u;
    const ULONG pid = 0x10000u + static_cast<ULONG>(gen);
    slot->generation.store(gen, std::memory_order_release);
    slot->expected_close_pid.store(pid, std::memory_order_release);
    slot->in_use.store(true, std::memory_order_release);

    const ULONG64 id = DokanOpenTableInsert(state->table.get(), &slot->entry);
    if (id == 0) {
      state->violations.fetch_add(1u, std::memory_order_relaxed);
      state->Abort();
      return;
    }
    slot->live_open_id.store(id, std::memory_order_release);
    // Disjoint per-owner slices prevent sibling owners from evicting owner 0's
    // held entry while it waits for the first reader hit.
    const size_t ring_idx = slice_base + (i % PoolStressState::kSlotsPerOwner);
    state->published[ring_idx].store(id, std::memory_order_release);

    if (owner_idx == 0 && i == 0) {
      const auto deadline = std::chrono::steady_clock::now() +
                            std::chrono::milliseconds(timeout_ms);
      while (state->acquired.load(std::memory_order_acquire) == 0 &&
             std::chrono::steady_clock::now() < deadline) {
        YieldOrWaitMs();
      }
    } else {
      ::SwitchToThread();
    }

    PDOKAN_OPEN_ENTRY taken =
        DokanOpenTableTakeForClose(state->table.get(), id, pid);
    if (taken != &slot->entry) {
      state->violations.fetch_add(1u, std::memory_order_relaxed);
      if (taken != nullptr && DokanOpenEntryRelease(taken) != FALSE) {
        state->FinalizeSlot(SlotFromEntry(taken));
      }
      state->Abort();
      return;
    }
    // Once TakeForClose returns, no subsequent lookup may ever succeed.
    state->stale[ring_idx].store(id, std::memory_order_release);
    ProbeStaleId(state, id, 0xDEADu);
    if (DokanOpenEntryRelease(taken) != FALSE) {
      state->FinalizeSlot(slot);
    }
  }
}

void ProbePublishedId(PoolStressState *state, ULONG64 id) {
  if (id == 0) {
    return;
  }
  PDOKAN_OPEN_ENTRY entry = DokanOpenTableAcquire(state->table.get(), id);
  if (entry == nullptr) {
    return;
  }
  PooledSlot *slot = SlotFromEntry(entry);
  const bool alive = slot->in_use.load(std::memory_order_acquire);
  const ULONG64 live_id = slot->live_open_id.load(std::memory_order_acquire);
  const uint64_t gen_before = slot->generation.load(std::memory_order_acquire);
  ::YieldProcessor();
  const uint64_t gen_after = slot->generation.load(std::memory_order_acquire);
  if (!alive || entry->OpenId != id || live_id != id || gen_before == 0 ||
      gen_before != gen_after) {
    state->violations.fetch_add(1u, std::memory_order_relaxed);
  }
  state->acquired.fetch_add(1u, std::memory_order_release);
  if (DokanOpenEntryRelease(entry) != FALSE) {
    state->FinalizeSlot(slot);
  }
}

void RunPoolReader(PoolStressState *state, size_t seed) {
  state->readers_ready.fetch_add(1u, std::memory_order_release);
  size_t cursor = seed;
  while (!state->stop.load(std::memory_order_acquire)) {
    const size_t idx = cursor % PoolStressState::kRingSize;
    ++cursor;
    ProbePublishedId(state,
                     state->published[idx].load(std::memory_order_acquire));
    ProbeStaleId(state, state->stale[idx].load(std::memory_order_acquire),
                 0xBADu);
  }
}

TEST(DokanOpenTableSuite, ConcurrentInsertAcquireCloseAndPoolReuse) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  constexpr size_t kReaders = 4u;
  constexpr size_t kOpensPerOwner = 400u;
  PoolStressState state;
  ASSERT_TRUE(state.table.initialized());

  std::vector<std::thread> readers;
  readers.reserve(kReaders);
  for (size_t r = 0; r < kReaders; ++r) {
    readers.emplace_back(RunPoolReader, &state, r * 17u);
  }
  while (state.readers_ready.load(std::memory_order_acquire) < kReaders) {
    YieldOrWaitMs();
  }

  std::vector<std::thread> owners;
  owners.reserve(PoolStressState::kOwners);
  for (size_t o = 0; o < PoolStressState::kOwners; ++o) {
    owners.emplace_back(RunPoolOwner, &state, o, kOpensPerOwner, timeout_ms);
  }
  for (auto &th : owners) {
    th.join();
  }

  state.stop.store(true, std::memory_order_release);
  for (auto &th : readers) {
    th.join();
  }

  EXPECT_EQ(state.violations.load(), 0u);
  EXPECT_EQ(state.stale_hits.load(), 0u);
  EXPECT_EQ(state.finalized.load(), PoolStressState::kOwners * kOpensPerOwner);
  EXPECT_EQ(state.free_list.size(), PoolStressState::kPoolSize);
  EXPECT_GT(state.acquired.load(), 0u);
}

constexpr ULONG64 kTrackedContextTag = 1ULL << 62;

struct OpenRecord {
  ULONG64 node_id = 0;
  int active = 0;
  bool closed = false;
};

struct OpenTrackerState {
  DOKAN_OPERATIONS orig_ops{};
  DWORD self_pid = 0;
  std::wstring target_key;
  std::atomic<bool> armed{false};
  std::atomic<bool> unmounted{false};
  std::atomic<int> zero_ctx_vol_info_calls{0};

  std::mutex mu;
  std::condition_variable cv;
  std::shared_ptr<CallbackGate> read_gate;
  bool park_next_read = false;
  ULONG64 parked_token = 0;
  uint64_t tracked_reads = 0;
  uint64_t next_seq = 0;
  std::unordered_map<ULONG64, OpenRecord> records;
  uint64_t opened = 0;
  uint64_t closed = 0;
  uint64_t post_close_callbacks = 0;
  uint64_t close_while_active = 0;
  uint64_t close_after_unmounted = 0;
  uint64_t double_closes = 0;
  uint64_t unknown_contexts = 0;

  bool IsTokenClosedLocked(ULONG64 token) const {
    const auto it = records.find(token);
    return it != records.end() && it->second.closed;
  }
};

std::shared_ptr<OpenTrackerState> TrackerFromInfo(const DOKAN_FILE_INFO *info) {
  return std::static_pointer_cast<OpenTrackerState>(
      ControllableFs::UserDataFromInfo(info));
}

bool IsCreateSuccess(NTSTATUS status, ULONG disposition) noexcept {
  if (status >= 0) {
    return true;
  }
  return status == STATUS_OBJECT_NAME_COLLISION &&
         (disposition == FILE_OPEN_IF || disposition == FILE_SUPERSEDE ||
          disposition == FILE_OVERWRITE_IF);
}

class ScopedTrackedOp {
 public:
  ScopedTrackedOp(OpenTrackerState *state, const DOKAN_FILE_INFO *info)
      : state_(state), forwarded_(info) {
    if (state_ == nullptr || info == nullptr ||
        (info->Context & kTrackedContextTag) == 0) {
      return;
    }
    std::lock_guard<std::mutex> lock(state_->mu);
    auto it = state_->records.find(info->Context);
    if (it == state_->records.end()) {
      ++state_->unknown_contexts;
      unknown_ = true;
      return;
    }
    if (it->second.closed) {
      ++state_->post_close_callbacks;
    }
    ++it->second.active;
    token_ = info->Context;
    inner_ = *info;
    inner_.Context = it->second.node_id;
    forwarded_ = &inner_;
    tracked_ = true;
  }

  ~ScopedTrackedOp() {
    if (!tracked_) {
      return;
    }
    std::lock_guard<std::mutex> lock(state_->mu);
    auto it = state_->records.find(token_);
    if (it != state_->records.end()) {
      --it->second.active;
    }
  }

  ScopedTrackedOp(const ScopedTrackedOp &) = delete;
  ScopedTrackedOp &operator=(const ScopedTrackedOp &) = delete;

  bool tracked() const noexcept { return tracked_; }
  bool unknown() const noexcept { return unknown_; }
  const DOKAN_FILE_INFO *info() const noexcept { return forwarded_; }

 private:
  OpenTrackerState *state_ = nullptr;
  const DOKAN_FILE_INFO *forwarded_ = nullptr;
  DOKAN_FILE_INFO inner_{};
  ULONG64 token_ = 0;
  bool tracked_ = false;
  bool unknown_ = false;
};

NTSTATUS DOKAN_CALLBACK TrackCreate(
    LPCWSTR file_name, PDOKAN_IO_SECURITY_CONTEXT security_context,
    ACCESS_MASK desired_access, ULONG file_attributes, ULONG share_access,
    ULONG create_disposition, ULONG create_options, PDOKAN_FILE_INFO info) {
  auto state = TrackerFromInfo(info);
  const NTSTATUS status = state->orig_ops.ZwCreateFile(
      file_name, security_context, desired_access, file_attributes,
      share_access, create_disposition, create_options, info);
  if (!IsCreateSuccess(status, create_disposition) ||
      !state->armed.load(std::memory_order_acquire) ||
      info->ProcessId != state->self_pid ||
      (create_options & FILE_NO_INTERMEDIATE_BUFFERING) == 0 ||
      state->target_key.empty() ||
      ControllableFs::NormalizeKey(file_name) != state->target_key) {
    return status;
  }

  std::lock_guard<std::mutex> lock(state->mu);
  const ULONG64 token = kTrackedContextTag | (++state->next_seq);
  state->records.emplace(token, OpenRecord{info->Context, 0, false});
  ++state->opened;
  info->Context = token;
  return status;
}

void DOKAN_CALLBACK TrackCleanup(LPCWSTR file_name,
                                 const DOKAN_FILE_INFO *info) {
  auto state = TrackerFromInfo(info);
  ScopedTrackedOp guard(state.get(), info);
  if (!guard.unknown()) {
    state->orig_ops.Cleanup(file_name, guard.info());
  }
}

void DOKAN_CALLBACK TrackClose(LPCWSTR file_name, const DOKAN_FILE_INFO *info) {
  auto state = TrackerFromInfo(info);
  if (state == nullptr) {
    return;
  }
  if ((info->Context & kTrackedContextTag) == 0) {
    state->orig_ops.CloseFile(file_name, info);
    return;
  }

  DOKAN_FILE_INFO inner = *info;
  {
    std::lock_guard<std::mutex> lock(state->mu);
    auto it = state->records.find(info->Context);
    if (it == state->records.end()) {
      ++state->unknown_contexts;
      return;
    }
    if (it->second.closed) {
      ++state->double_closes;
      return;
    }
    if (it->second.active != 0) {
      ++state->close_while_active;
    }
    if (state->unmounted.load(std::memory_order_acquire)) {
      ++state->close_after_unmounted;
    }
    it->second.closed = true;
    inner.Context = it->second.node_id;
  }

  state->orig_ops.CloseFile(file_name, &inner);

  {
    std::lock_guard<std::mutex> lock(state->mu);
    ++state->closed;
  }
  state->cv.notify_all();
}

NTSTATUS DOKAN_CALLBACK TrackRead(LPCWSTR file_name, LPVOID buffer,
                                  DWORD buffer_length, LPDWORD read_length,
                                  LONGLONG offset,
                                  const DOKAN_FILE_INFO *info) {
  auto state = TrackerFromInfo(info);
  ScopedTrackedOp guard(state.get(), info);
  if (guard.unknown()) {
    return STATUS_INVALID_HANDLE;
  }
  if (guard.tracked()) {
    std::shared_ptr<CallbackGate> gate;
    bool notify = false;
    {
      std::lock_guard<std::mutex> lock(state->mu);
      ++state->tracked_reads;
      notify = state->tracked_reads <= 16u;
      if (state->park_next_read && info->PagingIo == 0 && info->Nocache != 0) {
        state->park_next_read = false;
        state->parked_token = info->Context;
        gate = state->read_gate;
      }
    }
    if (notify) {
      state->cv.notify_all();
    }
    if (gate != nullptr) {
      gate->Enter();
    } else if ((info->Context & 3u) == 0) {
      ::SwitchToThread();
    }
  }
  return state->orig_ops.ReadFile(file_name, buffer, buffer_length, read_length,
                                  offset, guard.info());
}

NTSTATUS DOKAN_CALLBACK TrackGetFileInfo(LPCWSTR file_name,
                                         PDOKAN_FILE_INFORMATION buffer,
                                         const DOKAN_FILE_INFO *info) {
  auto state = TrackerFromInfo(info);
  ScopedTrackedOp guard(state.get(), info);
  if (guard.unknown()) {
    return STATUS_INVALID_HANDLE;
  }
  return state->orig_ops.GetFileInformation(file_name, buffer, guard.info());
}

NTSTATUS DOKAN_CALLBACK TrackGetFileSecurity(
    LPCWSTR file_name, PSECURITY_INFORMATION security_info,
    PSECURITY_DESCRIPTOR security_descriptor, ULONG buffer_length,
    PULONG length_needed, const DOKAN_FILE_INFO *info) {
  auto state = TrackerFromInfo(info);
  ScopedTrackedOp guard(state.get(), info);
  if (guard.unknown()) {
    return STATUS_INVALID_HANDLE;
  }
  return state->orig_ops.GetFileSecurity(file_name, security_info,
                                         security_descriptor, buffer_length,
                                         length_needed, guard.info());
}

NTSTATUS DOKAN_CALLBACK TrackGetVolumeInfo(
    LPWSTR volume_name, DWORD volume_name_size, LPDWORD volume_serial,
    LPDWORD max_component, LPDWORD fs_flags, LPWSTR fs_name, DWORD fs_name_size,
    const DOKAN_FILE_INFO *info) {
  auto state = TrackerFromInfo(info);
  if (state == nullptr) {
    return STATUS_INVALID_PARAMETER;
  }
  if (state->armed.load(std::memory_order_acquire) &&
      info->ProcessId == state->self_pid && info->Context == 0) {
    state->zero_ctx_vol_info_calls.fetch_add(1, std::memory_order_release);
  }
  ScopedTrackedOp guard(state.get(), info);
  if (guard.unknown()) {
    return STATUS_INVALID_HANDLE;
  }
  return state->orig_ops.GetVolumeInformation(
      volume_name, volume_name_size, volume_serial, max_component, fs_flags,
      fs_name, fs_name_size, guard.info());
}

NTSTATUS DOKAN_CALLBACK TrackUnmounted(const DOKAN_FILE_INFO *info) {
  auto state = TrackerFromInfo(info);
  state->unmounted.store(true, std::memory_order_release);
  return state->orig_ops.Unmounted(info);
}

void InstallOpenTracker(const std::shared_ptr<OpenTrackerState> &state,
                        DOKAN_OPERATIONS *ops) {
  state->orig_ops = *ops;
  ops->ZwCreateFile = &TrackCreate;
  ops->Cleanup = &TrackCleanup;
  ops->CloseFile = &TrackClose;
  ops->ReadFile = &TrackRead;
  ops->GetFileInformation = &TrackGetFileInfo;
  ops->GetFileSecurity = &TrackGetFileSecurity;
  ops->GetVolumeInformation = &TrackGetVolumeInfo;
  ops->Unmounted = &TrackUnmounted;
}

constexpr size_t kReadsPerOpen = 4u;
constexpr DWORD kReadBytes = 4096u;
using AsyncRequestPool =
    std::array<std::unique_ptr<AsyncRequest>, kReadsPerOpen>;

bool InitAsyncRequestPool(AsyncRequestPool *pool) {
  for (auto &slot : *pool) {
    slot = std::make_unique<AsyncRequest>(kReadBytes);
    if (!slot->valid()) {
      return false;
    }
  }
  return true;
}

void ReclaimCompletedRequests(
    std::array<AsyncRequestGuard, kReadsPerOpen> *guards,
    AsyncRequestPool *pool) {
  for (size_t j = 0; j < kReadsPerOpen; ++j) {
    if ((*guards)[j].req != nullptr && !(*guards)[j].req->pending) {
      (*pool)[j] = std::move((*guards)[j].req);
      (*guards)[j].handle = INVALID_HANDLE_VALUE;
    }
  }
}

void VerifyGatedCanceledReadDefersClose(
    const std::shared_ptr<ControllableFs> &fs,
    const std::shared_ptr<OpenTrackerState> &state, const std::wstring &path,
    DWORD timeout_ms) {
  auto read_gate = CallbackGate::Create(ClampGateSafetyTimeoutMs(timeout_ms));
  ASSERT_TRUE(read_gate->valid());
  fs->TrackGate(read_gate);

  UniqueHandle handle(::CreateFileW(
      path.c_str(), GENERIC_READ, kShareAll, nullptr, OPEN_EXISTING,
      FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING, nullptr));
  ASSERT_TRUE(handle.valid()) << FormatWin32Error(::GetLastError());

  // Arm after CreateFileW completes so any post-create filter read cannot
  // consume the one-shot gate before our overlapped ReadFile runs.
  {
    std::lock_guard<std::mutex> lock(state->mu);
    state->read_gate = read_gate;
    state->parked_token = 0;
    state->park_next_read = true;
  }

  AsyncRequestGuard rd{handle.get(),
                       std::make_unique<AsyncRequest>(kReadBytes, 0)};
  GateReleaseGuard gate_guard{read_gate};
  ASSERT_TRUE(rd.req->valid());

  ::SetLastError(ERROR_SUCCESS);
  const BOOL ok = ::ReadFile(handle.get(), rd.req->buf.ptr, kReadBytes, nullptr,
                             &rd.req->ov);
  const DWORD start_err = ::GetLastError();
  ASSERT_EQ(ok, FALSE) << "Expected gated ReadFile to pend";
  ASSERT_EQ(start_err, static_cast<DWORD>(ERROR_IO_PENDING))
      << FormatWin32Error(start_err);
  rd.req->pending = true;

  ASSERT_TRUE(read_gate->WaitForEntries(1, timeout_ms));
  ULONG64 gated_token = 0;
  {
    std::lock_guard<std::mutex> lock(state->mu);
    gated_token = state->parked_token;
  }
  ASSERT_NE(gated_token, 0u);

  ASSERT_NE(::CancelIoEx(handle.get(), &rd.req->ov), FALSE)
      << FormatWin32Error(::GetLastError());
  DWORD rd_err = ERROR_SUCCESS;
  DWORD rd_bytes = kReadBytes;
  ASSERT_TRUE(WaitOverlappedError(handle.get(), rd.req.get(), timeout_ms,
                                  &rd_err, &rd_bytes));
  EXPECT_EQ(rd_err, static_cast<DWORD>(ERROR_OPERATION_ABORTED));
  EXPECT_EQ(rd_bytes, 0u);

  rd.handle = INVALID_HANDLE_VALUE;
  handle.reset();

  // CloseFile must stay deferred while the canceled ReadFile remains parked.
  {
    std::unique_lock<std::mutex> lock(state->mu);
    const bool closed_early = state->cv.wait_for(
        lock, std::chrono::milliseconds(GetTestConfig().negative_wait_ms),
        [&]() { return state->IsTokenClosedLocked(gated_token); });
    EXPECT_FALSE(closed_early);
  }

  read_gate->ReleaseAll();
  ASSERT_TRUE(read_gate->WaitForDrain(timeout_ms));
  EXPECT_EQ(read_gate->SafetyTimeoutCount(), 0);

  {
    std::unique_lock<std::mutex> lock(state->mu);
    const bool closed_after = state->cv.wait_for(
        lock, std::chrono::milliseconds(timeout_ms),
        [&]() { return state->IsTokenClosedLocked(gated_token); });
    ASSERT_TRUE(closed_after);
    EXPECT_EQ(state->close_while_active, 0u);
    EXPECT_EQ(state->double_closes, 0u);
    state->park_next_read = false;
    state->read_gate.reset();
  }
}

struct CancelCloseState {
  std::wstring path;
  int rounds = 0;
  DWORD timeout_ms = 0;
  std::shared_ptr<std::atomic<bool>> stop =
      std::make_shared<std::atomic<bool>>(false);
  std::atomic<int> open_errors{0};
  std::atomic<int> io_errors{0};
};

bool RunCancelCloseRound(CancelCloseState *worker_state,
                         AsyncRequestPool *pool) {
  UniqueHandle handle(::CreateFileW(
      worker_state->path.c_str(), GENERIC_READ, kShareAll, nullptr,
      OPEN_EXISTING, FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING, nullptr));
  if (!handle.valid()) {
    worker_state->open_errors.fetch_add(1, std::memory_order_relaxed);
    return true;
  }

  // Declared after `handle` so any timed-out request cancels/drains (or is
  // safely abandoned) before CloseHandle runs.
  std::array<AsyncRequestGuard, kReadsPerOpen> guards;
  for (size_t j = 0; j < kReadsPerOpen; ++j) {
    guards[j].handle = handle.get();
    guards[j].req = std::move((*pool)[j]);
    guards[j].req->Reset(static_cast<uint64_t>(j) * kReadBytes);
    const BOOL ok = ::ReadFile(handle.get(), guards[j].req->buf.ptr, kReadBytes,
                               nullptr, &guards[j].req->ov);
    if (ok != FALSE) {
      continue;
    }
    if (::GetLastError() == ERROR_IO_PENDING) {
      guards[j].req->pending = true;
    } else {
      worker_state->io_errors.fetch_add(1, std::memory_order_relaxed);
    }
  }

  ::CancelIoEx(handle.get(), nullptr);

  bool timed_out = false;
  for (size_t j = 0; j < kReadsPerOpen; ++j) {
    if (!guards[j].req->pending) {
      continue;
    }
    DWORD err = ERROR_SUCCESS;
    if (!WaitOverlappedError(handle.get(), guards[j].req.get(),
                             worker_state->timeout_ms, &err)) {
      worker_state->io_errors.fetch_add(1, std::memory_order_relaxed);
      timed_out = true;
    } else if (err != ERROR_SUCCESS && err != ERROR_OPERATION_ABORTED) {
      worker_state->io_errors.fetch_add(1, std::memory_order_relaxed);
    }
  }

  ReclaimCompletedRequests(&guards, pool);
  return !timed_out;
}

void RunCancelCloseWorker(const std::shared_ptr<CancelCloseState> &state) {
  AsyncRequestPool pool;
  if (!InitAsyncRequestPool(&pool)) {
    state->io_errors.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  for (int r = 0; r < state->rounds; ++r) {
    if (state->stop->load(std::memory_order_acquire) ||
        !RunCancelCloseRound(state.get(), &pool)) {
      return;
    }
  }
}

struct FanOutState {
  std::wstring path;
  DWORD timeout_ms = 0;
  std::atomic<bool> unmount_started{false};
  std::shared_ptr<std::atomic<bool>> stop =
      std::make_shared<std::atomic<bool>>(false);
  BoundedErrorLog errors;
};

bool RunFanOutReadBurst(HANDLE handle, FanOutState *state,
                        AsyncRequestPool *pool) {
  std::array<AsyncRequestGuard, kReadsPerOpen> guards;
  bool keep_going = true;
  for (size_t j = 0; j < kReadsPerOpen; ++j) {
    guards[j].handle = handle;
    guards[j].req = std::move((*pool)[j]);
    guards[j].req->Reset(static_cast<uint64_t>(j) * kReadBytes);
    const BOOL ok = ::ReadFile(handle, guards[j].req->buf.ptr, kReadBytes,
                               nullptr, &guards[j].req->ov);
    if (ok != FALSE) {
      continue;
    }
    const DWORD err = ::GetLastError();
    if (err == ERROR_IO_PENDING) {
      guards[j].req->pending = true;
    } else {
      if (!IsExpectedUnmountIoError(err, UnmountRaceOp::kRead,
                                    state->unmount_started)) {
        state->errors.Add("ReadFile start failed: " + FormatWin32Error(err));
      }
      keep_going = false;
    }
  }

  for (size_t j = 0; j < kReadsPerOpen; ++j) {
    if (!guards[j].req->pending) {
      continue;
    }
    DWORD err = ERROR_SUCCESS;
    if (!WaitOverlappedError(handle, guards[j].req.get(), state->timeout_ms,
                             &err)) {
      state->errors.Add("ReadFile wait timed out");
      keep_going = false;
    } else if (err != ERROR_SUCCESS) {
      if (!IsExpectedUnmountIoError(err, UnmountRaceOp::kRead,
                                    state->unmount_started)) {
        state->errors.Add("ReadFile failed: " + FormatWin32Error(err));
      }
      keep_going = false;
    }
  }

  ReclaimCompletedRequests(&guards, pool);
  return keep_going;
}

void RunFanOutWorker(const std::shared_ptr<FanOutState> &state) {
  AsyncRequestPool pool;
  if (!InitAsyncRequestPool(&pool)) {
    state->errors.Add("Failed to allocate AsyncRequest pool");
    return;
  }
  constexpr int kBurstsPerHandle = 8;
  while (!state->stop->load(std::memory_order_acquire)) {
    UniqueHandle handle(::CreateFileW(
        state->path.c_str(), GENERIC_READ, kShareAll, nullptr, OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING, nullptr));
    if (!handle.valid()) {
      const DWORD err = ::GetLastError();
      if (!state->unmount_started.load(std::memory_order_acquire)) {
        state->errors.Add("CreateFileW failed: " + FormatWin32Error(err));
      }
      return;
    }
    for (int b = 0; b < kBurstsPerHandle; ++b) {
      if (state->stop->load(std::memory_order_acquire) ||
          !RunFanOutReadBurst(handle.get(), state.get(), &pool)) {
        return;
      }
    }
  }
}

TEST(DokanOpenTableSuite, VolumeHandleQueryWithoutCcbSucceeds) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  constexpr wchar_t kLabel[] = L"OpenIdVolLbl";

  auto fs = ControllableFs::Create(kLabel);
  auto state = std::make_shared<OpenTrackerState>();
  state->self_pid = ::GetCurrentProcessId();
  fs->SetUserData(state);

  MountConfig cfg;
  cfg.customize_ops = [state](DOKAN_OPERATIONS *ops) {
    InstallOpenTracker(state, ops);
  };

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring vol_path = mount.VolumeDevicePath();
  // Include FILE_READ_DATA so the I/O Manager traverses the VPB to
  // Vcb->DeviceObject (leaving FsContext2 == NULL) instead of opening
  // Dcb->DeviceObject directly via FO_DIRECT_DEVICE_OPEN.
  UniqueHandle vol_handle(::CreateFileW(
      vol_path.c_str(), FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      kShareAll, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  ASSERT_TRUE(vol_handle.valid()) << FormatWin32Error(::GetLastError());

  state->armed.store(true, std::memory_order_release);
  WCHAR vol_name[64]{};
  WCHAR fs_name[64]{};
  DWORD serial = 0;
  DWORD max_comp = 0;
  DWORD fs_flags = 0;
  ASSERT_NE(::GetVolumeInformationByHandleW(
                vol_handle.get(), vol_name,
                static_cast<DWORD>(std::size(vol_name)), &serial, &max_comp,
                &fs_flags, fs_name, static_cast<DWORD>(std::size(fs_name))),
            FALSE)
      << FormatWin32Error(::GetLastError());
  state->armed.store(false, std::memory_order_release);

  EXPECT_STREQ(vol_name, kLabel);
  EXPECT_GE(state->zero_ctx_vol_info_calls.load(std::memory_order_acquire), 1);

  vol_handle.reset();
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

TEST(DokanOpenTableSuite,
     BatchedCancelReadAndCloseReopenNeverDispatchesAfterClose) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD join_timeout_ms = ClampGateSafetyTimeoutMs(timeout_ms);
  constexpr int kWorkers = 4;
  const int rounds = std::clamp(GetTestConfig().iterations, 16, 100);

  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\race.bin", std::vector<uint8_t>(64u * 1024u, 0x5Au));

  auto state = std::make_shared<OpenTrackerState>();
  state->self_pid = ::GetCurrentProcessId();
  state->target_key = ControllableFs::NormalizeKey(L"\\race.bin");
  fs->SetUserData(state);

  MountConfig cfg;
  cfg.extra_options = DOKAN_OPTION_ALLOW_IPC_BATCHING;
  cfg.single_thread = false;
  cfg.customize_ops = [state](DOKAN_OPERATIONS *ops) {
    InstallOpenTracker(state, ops);
  };

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring path = mount.Path(L"race.bin");
  state->armed.store(true, std::memory_order_release);

  // Deterministic phase: cancel a parked read, close the handle, and confirm
  // CloseFile is deferred until the parked callback exits.
  ASSERT_NO_FATAL_FAILURE(
      VerifyGatedCanceledReadDefersClose(fs, state, path, timeout_ms));

  auto worker_state = std::make_shared<CancelCloseState>();
  worker_state->path = path;
  worker_state->rounds = rounds;
  worker_state->timeout_ms = timeout_ms;

  {
    std::vector<ScopedWorker> workers;
    workers.reserve(kWorkers);
    StopFlagGuard stop_guard(worker_state->stop);
    for (int w = 0; w < kWorkers; ++w) {
      workers.emplace_back(timeout_ms);
      ASSERT_TRUE(workers.back().Start(
          [worker_state]() { RunCancelCloseWorker(worker_state); }));
    }
    for (auto &worker : workers) {
      EXPECT_TRUE(worker.Join(join_timeout_ms));
    }
  }
  state->armed.store(false, std::memory_order_release);

  bool all_closed = false;
  {
    std::unique_lock<std::mutex> lock(state->mu);
    all_closed = state->cv.wait_for(
        lock, std::chrono::milliseconds(timeout_ms),
        [&state]() { return state->closed == state->opened; });
  }

  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;

  EXPECT_EQ(worker_state->open_errors.load(), 0);
  EXPECT_EQ(worker_state->io_errors.load(), 0);
  std::lock_guard<std::mutex> lock(state->mu);
  EXPECT_GE(state->opened, static_cast<uint64_t>(kWorkers * rounds + 1));
  EXPECT_TRUE(all_closed) << "opened=" << state->opened
                          << " closed=" << state->closed;
  EXPECT_EQ(state->closed, state->opened);
  EXPECT_EQ(state->post_close_callbacks, 0u);
  EXPECT_EQ(state->close_while_active, 0u);
  EXPECT_EQ(state->double_closes, 0u);
  EXPECT_EQ(state->unknown_contexts, 0u);
}

TEST(DokanOpenTableSuite, UnmountWithOpenHandleDrainsWithoutCallingCloseFile) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;

  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\orphan.bin", std::vector<uint8_t>(4096u, 0x33u));

  auto state = std::make_shared<OpenTrackerState>();
  state->self_pid = ::GetCurrentProcessId();
  state->target_key = ControllableFs::NormalizeKey(L"\\orphan.bin");
  fs->SetUserData(state);

  MountConfig cfg;
  // Single pull thread prevents a sibling thread's in-flight DispatchClose for
  // any secondary filter open from racing OnDeviceIoCtlFailed -> Unmounted.
  cfg.single_thread = true;
  cfg.customize_ops = [state](DOKAN_OPERATIONS *ops) {
    InstallOpenTracker(state, ops);
  };

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  const std::wstring path = mount.Path(L"orphan.bin");
  state->armed.store(true, std::memory_order_release);
  UniqueHandle held(::CreateFileW(path.c_str(), GENERIC_READ, kShareAll,
                                  nullptr, OPEN_EXISTING,
                                  FILE_FLAG_NO_BUFFERING, nullptr));
  state->armed.store(false, std::memory_order_release);
  ASSERT_TRUE(held.valid()) << FormatWin32Error(::GetLastError());

  // Keep `held` open across Unmount so DeleteDokanInstance drains its live
  // OpenTable entry without delivering CloseFile after Unmounted.
  ASSERT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
  held.reset();

  EXPECT_EQ(fs->UnmountedCount(), 1);
  EXPECT_TRUE(state->unmounted.load(std::memory_order_acquire));
  std::lock_guard<std::mutex> lock(state->mu);
  EXPECT_GE(state->opened, 1u);
  EXPECT_LT(state->closed, state->opened);
  EXPECT_EQ(state->close_after_unmounted, 0u);
  EXPECT_EQ(state->double_closes, 0u);
  EXPECT_EQ(state->unknown_contexts, 0u);
}

TEST(DokanOpenTableSuite, UnmountDuringBatchedReadFanOutCompletesCleanly) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  const DWORD join_timeout_ms = ClampGateSafetyTimeoutMs(timeout_ms);
  constexpr int kWorkers = 4;

  auto fs = ControllableFs::Create();
  fs->SeedFile(L"\\fanout.bin", std::vector<uint8_t>(64u * 1024u, 0x77u));

  auto state = std::make_shared<OpenTrackerState>();
  state->self_pid = ::GetCurrentProcessId();
  state->target_key = ControllableFs::NormalizeKey(L"\\fanout.bin");
  fs->SetUserData(state);

  MountConfig cfg;
  cfg.extra_options = DOKAN_OPTION_ALLOW_IPC_BATCHING;
  cfg.single_thread = false;
  cfg.customize_ops = [state](DOKAN_OPERATIONS *ops) {
    InstallOpenTracker(state, ops);
  };

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, cfg, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  auto fanout = std::make_shared<FanOutState>();
  fanout->path = mount.Path(L"fanout.bin");
  fanout->timeout_ms = timeout_ms;

  state->armed.store(true, std::memory_order_release);
  {
    std::vector<ScopedWorker> workers;
    workers.reserve(kWorkers);
    StopFlagGuard stop_guard(fanout->stop);
    for (int w = 0; w < kWorkers; ++w) {
      workers.emplace_back(timeout_ms);
      ASSERT_TRUE(
          workers.back().Start([fanout]() { RunFanOutWorker(fanout); }));
    }

    bool saw_reads = false;
    {
      std::unique_lock<std::mutex> lock(state->mu);
      saw_reads =
          state->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                             [&state]() { return state->tracked_reads >= 8u; });
    }
    EXPECT_TRUE(saw_reads);

    fanout->unmount_started.store(true, std::memory_order_release);
    EXPECT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
    fanout->stop->store(true, std::memory_order_release);

    for (auto &worker : workers) {
      EXPECT_TRUE(worker.Join(join_timeout_ms));
    }
  }
  state->armed.store(false, std::memory_order_release);

  for (const std::string &msg : fanout->errors.Snapshot()) {
    ADD_FAILURE() << msg;
  }
  EXPECT_EQ(fs->UnmountedCount(), 1);
  std::lock_guard<std::mutex> lock(state->mu);
  EXPECT_EQ(state->post_close_callbacks, 0u);
  EXPECT_EQ(state->close_while_active, 0u);
  EXPECT_EQ(state->double_closes, 0u);
  EXPECT_EQ(state->unknown_contexts, 0u);
}

TEST(DokanOpenTableSuite,
     TakeForOrphanValidatesSerialLeavesMismatchIntactAndDefersRelease) {
  DOKAN_OPEN_TABLE uninit{};
  const ULONG64 sample_id = (1ULL << DOKAN_OPEN_TABLE_SHARD_BITS) | 3ULL;
  EXPECT_EQ(DokanOpenTableTakeForOrphan(nullptr, sample_id, 42u), nullptr);
  EXPECT_EQ(DokanOpenTableTakeForOrphan(&uninit, sample_id, 42u), nullptr);

  // DokanOpenEntryInit clears CreateSerialNumber and OrphanCleanupPending.
  DOKAN_OPEN_ENTRY entry{};
  entry.CreateSerialNumber = 999u;
  entry.OrphanCleanupPending = TRUE;
  DokanOpenEntryInit(&entry);
  EXPECT_EQ(entry.CreateSerialNumber, 0u);
  EXPECT_EQ(entry.OrphanCleanupPending, FALSE);

  ScopedOpenTable table;
  ASSERT_TRUE(table.initialized());

  // ExpectedCreateSerial == 0 is always rejected, even when the entry itself
  // has CreateSerialNumber == 0.
  DOKAN_OPEN_ENTRY zero_serial_entry{};
  DokanOpenEntryInit(&zero_serial_entry);
  const ULONG64 zero_serial_id =
      DokanOpenTableInsert(table.get(), &zero_serial_entry);
  ASSERT_NE(zero_serial_id, 0u);
  EXPECT_EQ(DokanOpenTableTakeForOrphan(table.get(), zero_serial_id, 0u),
            nullptr);
  EXPECT_EQ(DokanOpenTableTakeForOrphan(table.get(), 0u, 1u), nullptr);
  EXPECT_EQ(DokanOpenTableTakeForOrphan(table.get(), 3u, 1u), nullptr);
  EXPECT_EQ(DokanOpenTableTakeForOrphan(table.get(), sample_id + 64u, 1u),
            nullptr);
  PDOKAN_OPEN_ENTRY closed_zero =
      DokanOpenTableTakeForClose(table.get(), zero_serial_id, 321u);
  ASSERT_EQ(closed_zero, &zero_serial_entry);
  EXPECT_EQ(zero_serial_entry.OrphanCleanupPending, FALSE);
  EXPECT_EQ(zero_serial_entry.CloseProcessId, 321u);
  // TakeForOrphan after TakeForClose returns NULL without clobbering fields.
  EXPECT_EQ(DokanOpenTableTakeForOrphan(table.get(), zero_serial_id, 1u),
            nullptr);
  EXPECT_EQ(zero_serial_entry.OrphanCleanupPending, FALSE);
  EXPECT_EQ(zero_serial_entry.CloseProcessId, 321u);
  EXPECT_EQ(DokanOpenEntryRelease(closed_zero), TRUE);

  // Insert preserves CreateSerialNumber while clearing stale close/orphan
  // flags.
  constexpr ULONG64 kSerial = 0x100000000000002AULL;
  entry.CreateSerialNumber = kSerial;
  entry.OrphanCleanupPending = TRUE;
  entry.ClosePending = TRUE;
  entry.CloseProcessId = 888u;
  const ULONG64 open_id = DokanOpenTableInsert(table.get(), &entry);
  ASSERT_NE(open_id, 0u);
  EXPECT_EQ(entry.CreateSerialNumber, kSerial);
  EXPECT_EQ(entry.OrphanCleanupPending, FALSE);
  EXPECT_EQ(entry.ClosePending, FALSE);
  EXPECT_EQ(entry.CloseProcessId, 0u);

  // Zero or mismatched serial leaves the live entry linked and unmodified.
  for (const ULONG64 wrong : {0ULL, kSerial - 1u, kSerial + 1u, UINT64_MAX}) {
    EXPECT_EQ(DokanOpenTableTakeForOrphan(table.get(), open_id, wrong),
              nullptr);
  }
  EXPECT_EQ(entry.RefCount, 1);
  EXPECT_EQ(entry.ClosePending, FALSE);
  EXPECT_EQ(entry.OrphanCleanupPending, FALSE);

  // An already-admitted Acquire defers final release past TakeForOrphan.
  PDOKAN_OPEN_ENTRY in_flight = DokanOpenTableAcquire(table.get(), open_id);
  ASSERT_EQ(in_flight, &entry);
  EXPECT_EQ(entry.RefCount, 2);

  PDOKAN_OPEN_ENTRY taken =
      DokanOpenTableTakeForOrphan(table.get(), open_id, kSerial);
  ASSERT_EQ(taken, &entry);
  EXPECT_NE(IsListEmpty(&entry.BucketEntry), FALSE);
  EXPECT_EQ(entry.ClosePending, TRUE);
  EXPECT_EQ(entry.OrphanCleanupPending, TRUE);
  EXPECT_EQ(entry.CloseProcessId, 0u);

  EXPECT_EQ(DokanOpenTableTakeForOrphan(table.get(), open_id, kSerial),
            nullptr);
  EXPECT_EQ(DokanOpenTableTakeForClose(table.get(), open_id, 555u), nullptr);
  EXPECT_EQ(DokanOpenTableAcquire(table.get(), open_id), nullptr);

  EXPECT_EQ(DokanOpenEntryRelease(taken), FALSE);
  EXPECT_EQ(DokanOpenEntryRelease(in_flight), TRUE);

  // Also verify TakeForOrphan after TakeForClose when CreateSerialNumber
  // matches.
  DOKAN_OPEN_ENTRY close_first{};
  DokanOpenEntryInit(&close_first);
  close_first.CreateSerialNumber = kSerial;
  const ULONG64 close_first_id =
      DokanOpenTableInsert(table.get(), &close_first);
  ASSERT_NE(close_first_id, 0u);
  ASSERT_EQ(DokanOpenTableTakeForClose(table.get(), close_first_id, 654u),
            &close_first);
  EXPECT_EQ(DokanOpenTableTakeForOrphan(table.get(), close_first_id, kSerial),
            nullptr);
  EXPECT_EQ(close_first.OrphanCleanupPending, FALSE);
  EXPECT_EQ(close_first.CloseProcessId, 654u);
  EXPECT_EQ(DokanOpenEntryRelease(&close_first), TRUE);
}

constexpr int kOrphanRaceWorkers = 6;
constexpr ULONG kOrphanRaceClosePid = 777u;

struct OrphanRaceRoundState {
  std::mutex mu;
  std::condition_variable cv;
  int round = 0;
  int done = 0;
  bool stop = false;
  ULONG64 open_id = 0;
  ULONG64 serial = 0;
  std::atomic<int> orphan_wins{0};
  std::atomic<int> close_wins{0};
  std::atomic<int> wrong_wins{0};
  std::atomic<int> final_releases{0};
  std::atomic<int> ready{0};
};

struct OrphanRaceJoinGuard {
  OrphanRaceRoundState *state;
  std::vector<std::thread> *workers;
  ~OrphanRaceJoinGuard() {
    {
      std::lock_guard<std::mutex> lock(state->mu);
      state->stop = true;
    }
    state->cv.notify_all();
    for (auto &t : *workers) {
      if (t.joinable()) {
        t.join();
      }
    }
  }
};

void RunOrphanRaceRole(PDOKAN_OPEN_TABLE table, OrphanRaceRoundState *rs,
                       int role, ULONG64 id, ULONG64 serial) {
  PDOKAN_OPEN_ENTRY got = nullptr;
  std::atomic<int> *win_counter = nullptr;
  if (role == 0 || role == 1) {
    got = DokanOpenTableTakeForOrphan(table, id, serial);
    win_counter = &rs->orphan_wins;
  } else if (role == 2) {
    got = DokanOpenTableTakeForClose(table, id, kOrphanRaceClosePid);
    win_counter = &rs->close_wins;
  } else if (role == 3) {
    got = DokanOpenTableTakeForOrphan(table, id, serial + 1u);
    win_counter = &rs->wrong_wins;
  } else {
    got = DokanOpenTableAcquire(table, id);
  }
  if (got == nullptr) {
    return;
  }
  if (win_counter != nullptr) {
    win_counter->fetch_add(1, std::memory_order_relaxed);
  }
  if (DokanOpenEntryRelease(got) != FALSE) {
    rs->final_releases.fetch_add(1, std::memory_order_relaxed);
  }
}

void RunOrphanRaceWorker(PDOKAN_OPEN_TABLE table, OrphanRaceRoundState *rs,
                         int role) {
  int seen = 0;
  while (true) {
    ULONG64 id = 0;
    ULONG64 serial = 0;
    {
      std::unique_lock<std::mutex> lock(rs->mu);
      rs->cv.wait(lock, [rs, seen]() { return rs->stop || rs->round > seen; });
      if (rs->stop) {
        return;
      }
      seen = rs->round;
      id = rs->open_id;
      serial = rs->serial;
    }
    rs->ready.fetch_add(1, std::memory_order_acq_rel);
    while (rs->ready.load(std::memory_order_acquire) < kOrphanRaceWorkers) {
      std::this_thread::yield();
    }
    RunOrphanRaceRole(table, rs, role, id, serial);
    std::lock_guard<std::mutex> lock(rs->mu);
    if (++rs->done == kOrphanRaceWorkers) {
      rs->cv.notify_all();
    }
  }
}

TEST(DokanOpenTableSuite,
     TakeForOrphanConcurrentWithTakeForCloseAndAcquireHasSingleWinner) {
  constexpr int kRounds = 128;

  ScopedOpenTable table;
  ASSERT_TRUE(table.initialized());

  OrphanRaceRoundState rs;
  std::vector<std::thread> threads;
  threads.reserve(kOrphanRaceWorkers);
  OrphanRaceJoinGuard join_guard{&rs, &threads};
  for (int role = 0; role < kOrphanRaceWorkers; ++role) {
    threads.emplace_back(RunOrphanRaceWorker, table.get(), &rs, role);
  }

  DOKAN_OPEN_ENTRY entry{};
  for (int r = 1; r <= kRounds; ++r) {
    DokanOpenEntryInit(&entry);
    const ULONG64 serial = 1000ULL + static_cast<ULONG64>(r);
    entry.CreateSerialNumber = serial;
    const ULONG64 id = DokanOpenTableInsert(table.get(), &entry);
    ASSERT_NE(id, 0u);
    rs.orphan_wins.store(0, std::memory_order_relaxed);
    rs.close_wins.store(0, std::memory_order_relaxed);
    rs.wrong_wins.store(0, std::memory_order_relaxed);
    rs.final_releases.store(0, std::memory_order_relaxed);
    rs.ready.store(0, std::memory_order_release);
    {
      std::lock_guard<std::mutex> lock(rs.mu);
      rs.open_id = id;
      rs.serial = serial;
      rs.done = 0;
      rs.round = r;
    }
    rs.cv.notify_all();
    {
      std::unique_lock<std::mutex> lock(rs.mu);
      rs.cv.wait(lock, [&rs]() { return rs.done == kOrphanRaceWorkers; });
    }
    const int o = rs.orphan_wins.load(std::memory_order_relaxed);
    const int c = rs.close_wins.load(std::memory_order_relaxed);
    EXPECT_EQ(o + c, 1) << "round=" << r;
    EXPECT_EQ(rs.wrong_wins.load(std::memory_order_relaxed), 0)
        << "round=" << r;
    EXPECT_EQ(rs.final_releases.load(std::memory_order_relaxed), 1)
        << "round=" << r;
    EXPECT_EQ(entry.ClosePending, TRUE);
    EXPECT_EQ(entry.OrphanCleanupPending != FALSE, o == 1);
    EXPECT_EQ(entry.CloseProcessId, c == 1 ? kOrphanRaceClosePid : 0u);
  }
}

}  // namespace
}  // namespace dokan_driver_test
