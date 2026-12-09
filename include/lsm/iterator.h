// Iterator: an ordered cursor over key/value pairs.
//
// The interface is deliberately the LevelDB one, because its shape is forced
// by what an LSM tree has to do later. In Phase 4 a single logical scan has to
// merge the memtable with every SSTable at every level, and the natural way to
// write that is a heap of child iterators all exposing exactly this interface,
// wrapped in a MergingIterator that itself exposes it. Getting the interface
// right now means that code is additive rather than a rewrite.
//
// WHY NOT STL ITERATORS:
// An STL iterator must be copyable and cheap, and comparison against end()
// must be trivial. A database cursor holds file handles, decompressed block
// buffers and pinned cache entries; it can fail with an I/O error mid-scan
// (hence status()); and it cannot be copied cheaply. Modelling it as a
// forward iterator would be a lie that the type system would then enforce.
#pragma once

#include "lsm/slice.h"
#include "lsm/status.h"

namespace lsm {

class Iterator {
 public:
  Iterator() = default;
  Iterator(const Iterator&) = delete;
  Iterator& operator=(const Iterator&) = delete;
  virtual ~Iterator() = default;

  // True when the cursor sits on a valid entry. Every accessor below requires
  // Valid(); calling key() on an invalid iterator is undefined behaviour, not
  // an error you can check for. This is the same contract as *v.end().
  virtual bool Valid() const = 0;

  virtual void SeekToFirst() = 0;
  virtual void SeekToLast() = 0;

  // Position at the first key >= target. "Greater than or equal" rather than
  // "equal" is what makes range scans work: Seek("user:") lands you at the
  // start of the prefix whether or not that exact key exists.
  virtual void Seek(const Slice& target) = 0;

  virtual void Next() = 0;
  virtual void Prev() = 0;

  // Valid only until the next mutation of the iterator.
  virtual Slice key() const = 0;
  virtual Slice value() const = 0;

  // A scan can fail partway through. Check this after a loop ends.
  virtual Status status() const = 0;
};

// An iterator that is immediately and permanently invalid, carrying a status.
// Lets a factory report failure without the caller special-casing nullptr.
Iterator* NewEmptyIterator();
Iterator* NewErrorIterator(const Status& status);

}  // namespace lsm
