// skiplist.h -- Pugh's probabilistic ordered structure, and the reason the
// memtable is not a balanced tree.
//
// ============================================================================
// WHAT A SKIP LIST IS
// ============================================================================
// Start with a sorted singly-linked list. Lookup is O(n) because you must walk
// every node. Now add a second list on top containing roughly every 4th node,
// a third containing every 16th, and so on. Searching starts at the top,
// moves right while the next key is smaller than the target, and drops down a
// level when it is not:
//
//   level 3  HEAD ------------------------------------------> 51 --------> NIL
//   level 2  HEAD ----------> 17 ----------------------------> 51 -------> NIL
//   level 1  HEAD ----> 9 --> 17 ------> 25 ------------------> 51 -------> NIL
//   level 0  HEAD -> 6 -> 9 -> 17 -> 19 -> 25 -> 26 -> 31 -> 42 -> 51 ---> NIL
//
// Searching for 26: at level 3, 51 > 26 so drop. At level 2, 17 < 26 so move
// right; next is 51 > 26 so drop. At level 1, 25 < 26 so move right; next is
// 51 so drop. At level 0, 26 found. Four nodes touched instead of seven, and
// the gap widens fast with size.
//
// Each node's height is chosen RANDOMLY at insert: height 1 with probability
// 3/4, height 2 with probability 3/16, and so on with a branching factor of 4.
// Nothing is ever rebalanced. Expected search cost is O(log n), and the
// probability of a bad layout is vanishingly small -- for a million keys, the
// chance of a search costing more than 3x the expected is well under one in a
// billion. The structure is correct for ANY heights; only speed is
// probabilistic. That is a much weaker thing to have to trust than it sounds.
//
// ============================================================================
// WHY A SKIP LIST AND NOT A RED-BLACK TREE OR A B-TREE
// ============================================================================
// Both give O(log n) with a worst-case guarantee rather than an expected one,
// and a B-tree has better cache behaviour. The deciding factor is
// CONCURRENCY, and it is the whole reason this file exists:
//
//   A balanced tree maintains its invariant by ROTATING -- physically moving
//   nodes and repointing parents. A reader walking the tree during a rotation
//   can be standing on a node that is being relocated. Making that safe needs
//   locks, or hazard pointers, or RCU.
//
//   A skip list never moves a node. An insert only ever (a) allocates a new
//   node and (b) splices it in by publishing a pointer. A reader following the
//   old pointers sees a consistent, if slightly stale, list; a reader
//   following the new one sees the new node. Both are correct. No reader ever
//   observes a node mid-move, because nodes do not move.
//
// So this implementation gives us:
//   - ONE writer at a time, serialised externally (the database mutex).
//   - ANY NUMBER of concurrent readers, with NO locking at all, safe to run
//     during an insert.
//
// That property is what lets Phase 3's background compaction thread read a
// memtable while the foreground is still writing to it.
//
// ============================================================================
// THE MEMORY ORDERING, WHICH IS THE PART THAT IS EASY TO GET WRONG
// ============================================================================
// Insert does this, in this order:
//   1. Allocate the node and fill in its key.          (private, unobservable)
//   2. Point the new node's next pointers at its successors.   (NoBarrier_)
//   3. Point its predecessors' next pointers at it.      (RELEASE store)
//
// Step 3 is a release store, and every reader load is an acquire load. The
// pairing guarantees that a reader which observes the new pointer also
// observes everything written before it -- the node's key and its own next
// pointers. Without it, a reader on a weakly-ordered CPU (ARM, POWER) could
// see the pointer published while the key bytes it points at are still only
// in the writer's store buffer, and read garbage.
//
// Step 2 does NOT need a barrier, because those stores are to a node no reader
// can reach yet; the release in step 3 is what makes them visible, and
// ordering them individually would be paying twice.
//
// On x86 the acquire and release are free -- the hardware already orders
// loads and stores this way, and the annotations only stop the COMPILER from
// reordering. On ARM they emit real instructions. Writing it correctly costs
// nothing on x86 and is the difference between working and not on Apple
// Silicon, which is why `ConcurrentReadsDuringWrites` exists in the tests and
// runs under ThreadSanitizer in CI.
#pragma once

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <new>

#include "util/arena.h"

namespace lsm {

// Key must be cheap to copy (ours is a `const char*` into the arena).
// Comparator must provide: int operator()(const Key& a, const Key& b) const.
template <typename Key, class Comparator>
class SkipList {
 private:
  struct Node;

 public:
  // `arena` must outlive the list; nodes are allocated from it.
  explicit SkipList(Comparator cmp, Arena* arena);

  SkipList(const SkipList&) = delete;
  SkipList& operator=(const SkipList&) = delete;

  // REQUIRES: nothing equal to `key` is already in the list.
  // REQUIRES: no other thread is calling Insert concurrently.
  // Readers may run concurrently with this.
  void Insert(const Key& key);

  bool Contains(const Key& key) const;

  // Current height of the list. Diagnostics and tests.
  int MaxHeight() const { return max_height_.load(std::memory_order_relaxed); }

  // Safe to use concurrently with Insert; may or may not see concurrent
  // insertions, which is exactly the "slightly stale but consistent" property
  // described above.
  class Iterator {
   public:
    explicit Iterator(const SkipList* list);

    bool Valid() const { return node_ != nullptr; }
    const Key& key() const {
      assert(Valid());
      return node_->key;
    }
    void Next();
    void Prev();
    // First node with key >= target.
    void Seek(const Key& target);
    void SeekToFirst();
    void SeekToLast();

   private:
    const SkipList* list_;
    Node* node_;
  };

 private:
  // 12 levels with a branching factor of 4 addresses 4^12 = 16.7 million keys
  // before the top level stops helping. A memtable is flushed long before
  // that, so this is comfortable headroom rather than a limit.
  enum { kMaxHeight = 12 };
  static constexpr unsigned int kBranching = 4;

  Node* NewNode(const Key& key, int height);
  int RandomHeight();

  bool Equal(const Key& a, const Key& b) const { return compare_(a, b) == 0; }

  // True if `key` sorts after everything up to and including n.
  bool KeyIsAfterNode(const Key& key, Node* n) const;

  // First node with key >= `key`. If prev is non-null, prev[i] is filled with
  // the last node at level i that sorts before `key` -- which is exactly the
  // set of predecessors an insert needs to splice between.
  Node* FindGreaterOrEqual(const Key& key, Node** prev) const;

  Node* FindLessThan(const Key& key) const;
  Node* FindLast() const;

  Comparator const compare_;
  Arena* const arena_;
  Node* const head_;

  // Only modified by Insert. Read by readers without synchronisation, which
  // is safe because a stale (too small) value merely makes a search start
  // lower down and do a little more work -- never produce a wrong answer.
  std::atomic<int> max_height_;

  uint32_t rnd_;  // xorshift state; only the writer touches it
};

// ---------------------------------------------------------------------- Node

template <typename Key, class Comparator>
struct SkipList<Key, Comparator>::Node {
  explicit Node(const Key& k) : key(k) {}

  Key const key;

  Node* Next(int n) {
    assert(n >= 0);
    // Acquire: pairs with the release in SetNext. Everything the writer did
    // before publishing this pointer is visible to us after this load.
    return next_[n].load(std::memory_order_acquire);
  }
  void SetNext(int n, Node* x) {
    assert(n >= 0);
    next_[n].store(x, std::memory_order_release);
  }

  // For stores to a node not yet reachable by any reader. Relaxed is correct
  // there and saves a barrier per level on every insert.
  Node* NoBarrier_Next(int n) {
    assert(n >= 0);
    return next_[n].load(std::memory_order_relaxed);
  }
  void NoBarrier_SetNext(int n, Node* x) {
    assert(n >= 0);
    next_[n].store(x, std::memory_order_relaxed);
  }

  // Flexible array member, C++-style: the node is allocated with enough
  // trailing space for `height` pointers. Declaring [1] and over-allocating is
  // the portable spelling; a true [] member is a C extension.
  //
  // Public because the enclosing SkipList has to placement-new each atomic in
  // NewNode. A nested class can reach its enclosing class's members, but NOT
  // the other way round -- the enclosing class is not automatically a friend.
  // Node is itself private to SkipList, so nothing outside can see this.
  std::atomic<Node*> next_[1];
};

template <typename Key, class Comparator>
typename SkipList<Key, Comparator>::Node* SkipList<Key, Comparator>::NewNode(
    const Key& key, int height) {
  char* const node_memory = arena_->AllocateAligned(
      sizeof(Node) + sizeof(std::atomic<Node*>) * (static_cast<size_t>(height) - 1));
  Node* n = new (node_memory) Node(key);
  // The constructor only initialises next_[0]'s storage; the rest is raw
  // memory. Placement-new each atomic so it is a live object before anyone
  // loads it -- reading an atomic whose lifetime has not begun is UB, and
  // under TSan it reports as a race on uninitialised memory.
  for (int i = 0; i < height; i++) {
    new (&n->next_[i]) std::atomic<Node*>(nullptr);
  }
  return n;
}

// ------------------------------------------------------------------ Iterator

template <typename Key, class Comparator>
inline SkipList<Key, Comparator>::Iterator::Iterator(const SkipList* list)
    : list_(list), node_(nullptr) {}

template <typename Key, class Comparator>
inline void SkipList<Key, Comparator>::Iterator::Next() {
  assert(Valid());
  node_ = node_->Next(0);
}

template <typename Key, class Comparator>
inline void SkipList<Key, Comparator>::Iterator::Prev() {
  // There are no backward pointers -- storing them would double the pointer
  // cost of every node and complicate the concurrency, to speed up an
  // operation that almost nothing does. Instead we search for the predecessor,
  // which is the same O(log n) as any other search.
  assert(Valid());
  node_ = list_->FindLessThan(node_->key);
  if (node_ == list_->head_) node_ = nullptr;
}

template <typename Key, class Comparator>
inline void SkipList<Key, Comparator>::Iterator::Seek(const Key& target) {
  node_ = list_->FindGreaterOrEqual(target, nullptr);
}

template <typename Key, class Comparator>
inline void SkipList<Key, Comparator>::Iterator::SeekToFirst() {
  node_ = list_->head_->Next(0);
}

template <typename Key, class Comparator>
inline void SkipList<Key, Comparator>::Iterator::SeekToLast() {
  node_ = list_->FindLast();
  if (node_ == list_->head_) node_ = nullptr;
}

// -------------------------------------------------------------------- search

template <typename Key, class Comparator>
int SkipList<Key, Comparator>::RandomHeight() {
  // xorshift32: three shifts and three XORs, no multiply, no division. The
  // quality needed here is low -- we want roughly 1-in-4, not cryptographic
  // uniformity -- and this is on the insert path.
  rnd_ ^= rnd_ << 13;
  rnd_ ^= rnd_ >> 17;
  rnd_ ^= rnd_ << 5;

  int height = 1;
  // kBranching is a power of two, so the modulo is a mask and the loop costs
  // almost nothing. Expected height is 1/(1 - 1/4) = 4/3, so the average node
  // carries barely more than one pointer.
  while (height < kMaxHeight && ((rnd_ % kBranching) == 0)) {
    height++;
    rnd_ ^= rnd_ << 13;
    rnd_ ^= rnd_ >> 17;
    rnd_ ^= rnd_ << 5;
  }
  assert(height > 0 && height <= kMaxHeight);
  return height;
}

template <typename Key, class Comparator>
bool SkipList<Key, Comparator>::KeyIsAfterNode(const Key& key, Node* n) const {
  // nullptr is treated as a sentinel past every key, so a search that runs
  // off the end of a level drops down rather than dereferencing null.
  return (n != nullptr) && (compare_(n->key, key) < 0);
}

template <typename Key, class Comparator>
typename SkipList<Key, Comparator>::Node*
SkipList<Key, Comparator>::FindGreaterOrEqual(const Key& key, Node** prev) const {
  Node* x = head_;
  int level = MaxHeight() - 1;
  while (true) {
    Node* next = x->Next(level);
    if (KeyIsAfterNode(key, next)) {
      x = next;  // keep going right on this level
    } else {
      if (prev != nullptr) prev[level] = x;
      if (level == 0) return next;
      level--;  // drop down
    }
  }
}

template <typename Key, class Comparator>
typename SkipList<Key, Comparator>::Node*
SkipList<Key, Comparator>::FindLessThan(const Key& key) const {
  Node* x = head_;
  int level = MaxHeight() - 1;
  while (true) {
    assert(x == head_ || compare_(x->key, key) < 0);
    Node* next = x->Next(level);
    if (next == nullptr || compare_(next->key, key) >= 0) {
      if (level == 0) return x;
      level--;
    } else {
      x = next;
    }
  }
}

template <typename Key, class Comparator>
typename SkipList<Key, Comparator>::Node* SkipList<Key, Comparator>::FindLast() const {
  Node* x = head_;
  int level = MaxHeight() - 1;
  while (true) {
    Node* next = x->Next(level);
    if (next == nullptr) {
      if (level == 0) return x;
      level--;
    } else {
      x = next;
    }
  }
}

// -------------------------------------------------------------- construction

template <typename Key, class Comparator>
SkipList<Key, Comparator>::SkipList(Comparator cmp, Arena* arena)
    : compare_(cmp),
      arena_(arena),
      head_(NewNode(Key() /* unused sentinel key */, kMaxHeight)),
      max_height_(1),
      rnd_(0x2545F491u) {
  // The head node always has the maximum height so a search can start at any
  // level without a bounds check.
  for (int i = 0; i < kMaxHeight; i++) {
    head_->SetNext(i, nullptr);
  }
}

template <typename Key, class Comparator>
void SkipList<Key, Comparator>::Insert(const Key& key) {
  Node* prev[kMaxHeight];
  Node* x = FindGreaterOrEqual(key, prev);

  // Duplicate keys are forbidden. The memtable never produces one, because
  // every internal key carries a distinct sequence number -- so this assert
  // is really checking that sequence numbers are unique, which is a much more
  // interesting invariant than it looks.
  assert(x == nullptr || !Equal(key, x->key));
  (void)x;

  const int height = RandomHeight();
  if (height > MaxHeight()) {
    for (int i = MaxHeight(); i < height; i++) {
      prev[i] = head_;
    }
    // Raising max_height_ with a relaxed store is safe even though a
    // concurrent reader may see either the old or the new value. If it sees
    // the old one it starts lower and still finds everything, because the new
    // node is also linked at level 0. If it sees the new one, head_'s pointer
    // at that level is either still null (fine, it drops down) or already
    // points at our node (fine, that is published with a release below).
    max_height_.store(height, std::memory_order_relaxed);
  }

  Node* node = NewNode(key, height);
  for (int i = 0; i < height; i++) {
    // No barrier: nobody can reach `node` yet.
    node->NoBarrier_SetNext(i, prev[i]->NoBarrier_Next(i));
    // Release: this is the publication. Everything above becomes visible to
    // any reader that observes this pointer.
    prev[i]->SetNext(i, node);
  }
}

template <typename Key, class Comparator>
bool SkipList<Key, Comparator>::Contains(const Key& key) const {
  Node* x = FindGreaterOrEqual(key, nullptr);
  return x != nullptr && Equal(key, x->key);
}

}  // namespace lsm
