// memtable.h -- the in-memory half of the LSM tree.
//
// ============================================================================
// PHASE 1 NOTE, READ THIS FIRST
// ============================================================================
// This is deliberately a std::map, not a skip list, and it is deliberately
// not the final design. Phase 1's job is durability: prove that the log and
// recovery are correct. Putting a hand-written concurrent skip list on the
// critical path at the same time would mean that when the crash test fails we
// would not know which of the two was wrong.
//
// Phase 2 replaces the internals with a skip list over encoded internal keys
// (user_key + 8-byte packed sequence/type) and makes the memtable immutable on
// flush. The *interface* here is already shaped for that, so the swap is
// contained to this one pair of files.
//
// WHY A SORTED STRUCTURE AND NOT A HASH TABLE:
// A hash table would be faster for point lookups, and that is genuinely what
// most of the workload is. We sort anyway for two reasons that outrank it:
//   1. The flush to an SSTable must produce a SORTED file, because the whole
//      read path downstream (binary search inside a block, a block index,
//      merging N files) depends on sortedness. Sorting at flush time would
//      mean a sort of the entire memtable while holding up writes.
//   2. Range scans. Seek("user:1000") and walk forward is impossible on a
//      hash table at any price.
// This is a recurring shape in storage design: you pay on the cheap path to
// make the expensive path possible.
#pragma once

#include <cstdint>
#include <map>
#include <string>

#include "lsm/iterator.h"
#include "lsm/slice.h"
#include "lsm/status.h"
#include "lsm/write_batch.h"

namespace lsm {

class MemTable {
 public:
  MemTable() = default;
  MemTable(const MemTable&) = delete;
  MemTable& operator=(const MemTable&) = delete;

  // Insert or shadow. `seq` decides who wins when the same key is written
  // twice: a smaller sequence number never overwrites a larger one. During
  // normal operation sequence numbers only increase, so this is a safety net;
  // during recovery it is what makes replaying a log idempotent.
  void Add(uint64_t seq, ValueType type, const Slice& key, const Slice& value);

  // Returns true if the key was found in this memtable, in which case *s is
  // OK (value written to *value) or NotFound (a tombstone was found).
  //
  // The distinction between "not in this memtable" (return false) and "found a
  // tombstone" (return true, NotFound) is the crux of the LSM read path. In
  // Phase 2 a false return means "keep looking in the SSTables", while a
  // tombstone means "STOP, this key is deleted" -- continuing the search
  // would find the older value the tombstone exists to hide.
  bool Get(const Slice& key, std::string* value, Status* s) const;

  // Rough memory footprint, used later to decide when to flush.
  size_t ApproximateMemoryUsage() const { return memory_usage_; }

  size_t NumEntries() const { return table_.size(); }

  // An ordered iterator that skips tombstones.
  //
  // PHASE 1 LIMITATION, stated plainly: this snapshots by copying the live
  // entries, because a std::map cannot be iterated safely while another
  // thread mutates it. That is O(n) memory per iterator and unacceptable at
  // real sizes. Phase 4 fixes it properly with a reference-counted immutable
  // memtable and sequence-number-based visibility, at which point no copy is
  // needed at all.
  Iterator* NewIterator() const;

 private:
  struct Entry {
    uint64_t seq;
    ValueType type;
    std::string value;  // empty for a tombstone
  };

  // std::map is a red-black tree: ordered, O(log n), stable iterators. Slice
  // comparison would be nicer than std::string keys but would require the map
  // to own the bytes anyway, so we store the keys.
  std::map<std::string, Entry, std::less<>> table_;
  size_t memory_usage_ = 0;
};

}  // namespace lsm
