#include "db/skiplist.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <random>
#include <set>
#include <thread>
#include <vector>

#include "testing.h"
#include "util/arena.h"

namespace lsm {
namespace {

using Key = uint64_t;

struct TestComparator {
  int operator()(const Key& a, const Key& b) const {
    if (a < b) return -1;
    if (a > b) return +1;
    return 0;
  }
};

using TestList = SkipList<Key, TestComparator>;

}  // namespace

LSM_TEST(EmptyList) {
  Arena arena;
  TestList list(TestComparator(), &arena);
  ASSERT_FALSE(list.Contains(10));

  TestList::Iterator iter(&list);
  ASSERT_FALSE(iter.Valid());
  iter.SeekToFirst();
  ASSERT_FALSE(iter.Valid());
  iter.Seek(100);
  ASSERT_FALSE(iter.Valid());
  iter.SeekToLast();
  ASSERT_FALSE(iter.Valid());
}

LSM_TEST(InsertAndContains) {
  Arena arena;
  TestList list(TestComparator(), &arena);
  for (Key k : {3u, 1u, 4u, 1u + 10u, 5u, 9u, 2u, 6u}) {
    list.Insert(k);
  }
  for (Key k : {3u, 1u, 4u, 11u, 5u, 9u, 2u, 6u}) {
    ASSERT_TRUE(list.Contains(k));
  }
  for (Key k : {0u, 7u, 8u, 10u, 100u}) {
    ASSERT_FALSE(list.Contains(k));
  }
}

LSM_TEST(IterationIsSorted) {
  Arena arena;
  TestList list(TestComparator(), &arena);
  // Inserted in a scrambled order; must come out ascending.
  std::mt19937_64 rng(42);
  std::set<Key> expected;
  while (expected.size() < 2000) expected.insert(rng() % 100000);
  // Insert in a scrambled order so that sortedness demonstrably comes from the
  // structure rather than from the insertion order.
  std::vector<Key> shuffled(expected.begin(), expected.end());
  std::shuffle(shuffled.begin(), shuffled.end(), rng);
  for (Key k : shuffled) list.Insert(k);

  std::vector<Key> got;
  TestList::Iterator iter(&list);
  for (iter.SeekToFirst(); iter.Valid(); iter.Next()) {
    got.push_back(iter.key());
  }
  ASSERT_EQ(got.size(), expected.size());
  ASSERT_TRUE(std::is_sorted(got.begin(), got.end()));
  ASSERT_TRUE(std::vector<Key>(expected.begin(), expected.end()) == got);
}

LSM_TEST(SeekFindsFirstKeyAtOrAfterTarget) {
  Arena arena;
  TestList list(TestComparator(), &arena);
  for (Key k = 0; k < 1000; k += 10) list.Insert(k);  // 0, 10, 20, ... 990

  TestList::Iterator iter(&list);

  iter.Seek(0);
  ASSERT_TRUE(iter.Valid());
  ASSERT_EQ(iter.key(), 0u);

  iter.Seek(500);
  ASSERT_TRUE(iter.Valid());
  ASSERT_EQ(iter.key(), 500u);

  // Not present: must land on the next one up. This "at or after" behaviour is
  // what makes range scans possible.
  iter.Seek(505);
  ASSERT_TRUE(iter.Valid());
  ASSERT_EQ(iter.key(), 510u);

  iter.Seek(1000);
  ASSERT_FALSE(iter.Valid());
}

LSM_TEST(BackwardIterationMatchesForward) {
  Arena arena;
  TestList list(TestComparator(), &arena);
  for (Key k = 1; k <= 500; k++) list.Insert(k * 3);

  std::vector<Key> forward;
  TestList::Iterator iter(&list);
  for (iter.SeekToFirst(); iter.Valid(); iter.Next()) forward.push_back(iter.key());

  std::vector<Key> backward;
  for (iter.SeekToLast(); iter.Valid(); iter.Prev()) backward.push_back(iter.key());
  std::reverse(backward.begin(), backward.end());

  ASSERT_EQ(backward.size(), forward.size());
  ASSERT_TRUE(backward == forward);
}

LSM_TEST(HeightGrowsWithSizeButStaysBounded) {
  Arena arena;
  TestList list(TestComparator(), &arena);
  ASSERT_EQ(list.MaxHeight(), 1);
  for (Key k = 0; k < 50000; k++) list.Insert(k);
  // With branching factor 4, 50k keys wants about log4(50000) ~= 7.8 levels.
  // The exact value is random, so assert a generous band rather than a number:
  // a tight assertion on a probabilistic structure is a flaky test.
  ASSERT_TRUE(list.MaxHeight() >= 5);
  ASSERT_TRUE(list.MaxHeight() <= 12);  // kMaxHeight
}

LSM_TEST(ArenaMemoryIsProportionalToKeyCount) {
  Arena arena;
  TestList list(TestComparator(), &arena);
  const size_t before = arena.MemoryUsage();
  for (Key k = 0; k < 10000; k++) list.Insert(k);
  const size_t after = arena.MemoryUsage();
  ASSERT_TRUE(after > before);
  // Expected node: 8-byte key plus ~1.33 forward pointers on average, so well
  // under 64 bytes each including block slack.
  ASSERT_TRUE((after - before) < 10000 * 64);
}

LSM_TEST(MatchesStdSetOnRandomOperations) {
  // Differential test: the skip list must agree with a known-correct ordered
  // container on membership and on ordered traversal, for random data.
  Arena arena;
  TestList list(TestComparator(), &arena);
  std::set<Key> reference;
  std::mt19937_64 rng(2026);

  for (int i = 0; i < 20000; i++) {
    const Key k = rng() % 5000;
    // The skip list forbids duplicates, so only insert what is genuinely new.
    if (reference.insert(k).second) {
      list.Insert(k);
    }
    ASSERT_TRUE(list.Contains(k));
  }
  for (Key k = 0; k < 5000; k++) {
    ASSERT_EQ(list.Contains(k), reference.count(k) == 1);
  }

  std::vector<Key> got;
  TestList::Iterator iter(&list);
  for (iter.SeekToFirst(); iter.Valid(); iter.Next()) got.push_back(iter.key());
  ASSERT_TRUE(got == std::vector<Key>(reference.begin(), reference.end()));
}

LSM_TEST(ConcurrentReadsDuringWrites) {
  // THE test this structure exists to pass.
  //
  // One writer inserts 0..N while four readers hammer the list with no locks
  // at all. The invariant checked is the strong one: after the writer
  // publishes progress with a RELEASE store, any reader that observes that
  // progress with an ACQUIRE load must be able to find every key up to it.
  //
  // If the release/acquire pairing in SkipList::Insert were wrong, a reader
  // could observe the published counter while the node's key bytes or its own
  // forward pointers were still invisible, and Contains() would return false
  // for a key the writer has already finished inserting. On x86 the hardware
  // hides that and this test passes regardless -- which is precisely why CI
  // runs it under ThreadSanitizer, where the annotation itself is checked, and
  // on macOS arm64, where the hardware does not hide it.
  constexpr Key kCount = 50000;
  Arena arena;
  TestList list(TestComparator(), &arena);

  std::atomic<Key> published{0};   // keys strictly below this are fully inserted
  std::atomic<bool> done{false};
  std::atomic<int> failures{0};
  std::atomic<uint64_t> reads{0};

  std::thread writer([&]() {
    for (Key k = 0; k < kCount; k++) {
      list.Insert(k);
      published.store(k + 1, std::memory_order_release);
    }
    done.store(true, std::memory_order_release);
  });

  std::vector<std::thread> readers;
  for (int r = 0; r < 4; r++) {
    readers.emplace_back([&, r]() {
      std::mt19937_64 rng(static_cast<uint64_t>(r) + 1);
      while (!done.load(std::memory_order_acquire)) {
        const Key limit = published.load(std::memory_order_acquire);
        if (limit == 0) continue;

        // Every key the writer has published must be findable.
        const Key k = rng() % limit;
        if (!list.Contains(k)) failures.fetch_add(1, std::memory_order_relaxed);

        // A forward scan must stay sorted even while nodes are being spliced
        // in around it.
        TestList::Iterator iter(&list);
        iter.Seek(k);
        Key prev = 0;
        bool first = true;
        for (int steps = 0; iter.Valid() && steps < 32; steps++, iter.Next()) {
          if (!first && iter.key() <= prev) {
            failures.fetch_add(1, std::memory_order_relaxed);
          }
          prev = iter.key();
          first = false;
        }
        reads.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }

  writer.join();
  for (auto& t : readers) t.join();

  ASSERT_EQ(failures.load(), 0);
  // Make sure the readers actually ran rather than the writer finishing first
  // and the whole test silently proving nothing.
  ASSERT_TRUE(reads.load() > 100);

  for (Key k = 0; k < kCount; k++) ASSERT_TRUE(list.Contains(k));
}

}  // namespace lsm

LSM_TEST_MAIN("test_skiplist")
