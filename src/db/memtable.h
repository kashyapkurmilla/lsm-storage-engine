// memtable.h -- the in-memory half of the LSM tree, now on a skip list.
//
// WHAT CHANGED FROM PHASE 1 AND WHY
// Phase 1 used std::map<user_key, Entry> with the sequence number in a side
// field. That is unrepresentable on disk and cannot hold several versions of
// one key, so it is replaced here by a skip list over INTERNAL keys
// (see dbformat.h). The interface barely moved; the semantics did:
//
//   - A key may now appear many times, once per version, newest first.
//   - Nothing is ever overwritten. An update inserts a new entry that sorts
//     ahead of the old one. This is what the SSTable format needs, and it is
//     what makes a snapshot a single integer.
//   - Reads are lock-free and safe concurrently with a writer.
//
// ENTRY LAYOUT IN THE ARENA
// One contiguous allocation per entry, so a node and its payload share cache
// lines and there is one allocation instead of three:
//
//   varint32  internal_key_size   (= user_key size + 8)
//   bytes     user_key
//   uint64    tag  (sequence << 8 | type), little-endian
//   varint32  value_size          (0 for a tombstone)
//   bytes     value               (absent for a tombstone)
//
// The skip-list "key" is a `const char*` pointing at the first byte of that
// block. The comparator decodes the length prefix to find the internal key.
// Storing a pointer rather than a Slice keeps a node at 8 bytes plus its
// forward pointers.
//
// REFERENCE COUNTING
// A memtable outlives the DBImpl's pointer to it: when it fills up it becomes
// immutable, a background thread writes it to an SSTable, and only then can it
// be freed -- while readers that started before the swap are still walking it.
// Ref/Unref is how that handoff stays safe. The flush itself arrives with the
// SSTable writer; the counting is here now so the ownership model does not
// change underneath it later.
#pragma once

#include <cstdint>
#include <string>

#include "db/dbformat.h"
#include "db/skiplist.h"
#include "lsm/iterator.h"
#include "lsm/slice.h"
#include "lsm/status.h"
#include "lsm/write_batch.h"
#include "util/arena.h"

namespace lsm {

// Defined in memtable.cpp. Declared here so the friend declaration below
// names THIS class: a friend declaration for a class in an anonymous
// namespace refers to a different, unrelated type, and the access it grants
// goes to that one instead -- a mistake the compiler reports only as a
// puzzling "is private" error at the use site.
class MemTableIterator;

class MemTable {
 public:
  explicit MemTable(const InternalKeyComparator& comparator);

  MemTable(const MemTable&) = delete;
  MemTable& operator=(const MemTable&) = delete;

  void Ref() { ++refs_; }
  void Unref() {
    --refs_;
    assert(refs_ >= 0);
    if (refs_ <= 0) delete this;
  }

  // Bytes held by the arena. This is what decides when to flush, and unlike a
  // guess at per-node overhead it is exact.
  size_t ApproximateMemoryUsage() const { return arena_.MemoryUsage(); }

  // Number of entries, versions and tombstones included -- NOT the number of
  // live keys. Conflating the two is how you end up confused about where a
  // deleted key went.
  size_t NumEntries() const { return num_entries_; }

  // Insert one version. The caller guarantees `seq` has never been used
  // before, which is what makes every internal key distinct and lets the skip
  // list forbid duplicates.
  void Add(SequenceNumber seq, ValueType type, const Slice& key, const Slice& value);

  // Looks up key.user_key() as of key.sequence().
  //
  // Returns false if this memtable has nothing for that user key at or below
  // that sequence -- meaning "keep searching the SSTables". Returns true when
  // the answer is here, with *s either OK (value written) or NotFound (a
  // tombstone was found, and the search must STOP: continuing would find the
  // older value the tombstone exists to hide).
  bool Get(const LookupKey& key, std::string* value, Status* s);

  // Iterates INTERNAL keys in internal order: user key ascending, then
  // sequence descending. Every version and every tombstone is visible. Wrap
  // it in NewDBIterator to get the user-facing view.
  //
  // The returned iterator points into this memtable's arena, so the caller
  // must hold a reference for the iterator's lifetime.
  Iterator* NewIterator();

 private:
  ~MemTable();  // private: use Unref()

  // Compares two length-prefixed entries by their internal keys.
  struct KeyComparator {
    const InternalKeyComparator comparator;
    explicit KeyComparator(const InternalKeyComparator& c) : comparator(c) {}
    int operator()(const char* a, const char* b) const;
  };

  using Table = SkipList<const char*, KeyComparator>;

  friend class MemTableIterator;

  KeyComparator comparator_;
  int refs_ = 0;
  // Declared before table_: the skip list allocates its head node from the
  // arena during construction, so the arena must already exist.
  Arena arena_;
  Table table_;
  size_t num_entries_ = 0;
};

}  // namespace lsm
