#pragma once

#include "db/dbformat.h"
#include "lsm/iterator.h"

namespace lsm {

// Wraps an iterator over INTERNAL keys and presents the user-facing view:
// one entry per live user key, as of `sequence`.
//
// WHAT IT HAS TO DO, AND WHY IT IS NOT A FILTER
// The underlying stream holds every version of every key, newest first:
//
//   ("a", 30, VAL) ("a", 20, VAL) ("a", 10, VAL) ("b", 25, DEL) ("b", 5, VAL)
//
// For a reader at sequence 100, the correct output is `a` (value from seq 30)
// and nothing else -- `b` is deleted. Getting there needs three rules, and
// only the first is a simple filter:
//
//   1. SKIP entries newer than the snapshot. seq > sequence_ is invisible.
//   2. For each user key, take the FIRST surviving entry and skip every later
//      one. They are older versions, shadowed by definition.
//   3. If that first entry is a tombstone, emit nothing AND skip the rest of
//      that user key. This is the rule that cannot be expressed as a filter:
//      the tombstone's job is to suppress records that come after it, so
//      dropping the tombstone alone would resurrect the value beneath it.
//
// Rule 3 is also why the memtable iterator deliberately exposes tombstones
// rather than hiding them -- by the time they reach here they still have work
// to do.
//
// `sequence` makes a snapshot read trivial: pass a smaller number and the
// iterator reconstructs the database as it was at that moment. Phase 4 adds
// the API to obtain one; the mechanism is already here.
//
// Takes ownership of `internal_iter`.
Iterator* NewDBIterator(Iterator* internal_iter, SequenceNumber sequence);

}  // namespace lsm
