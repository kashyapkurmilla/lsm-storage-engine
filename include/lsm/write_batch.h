// WriteBatch: a set of mutations that the engine applies atomically.
//
// WHY A BATCH IS THE REAL UNIT OF WRITING:
// Put() and Delete() on the DB look like the primitives, but internally each
// one builds a single-operation batch. The batch is the primitive, for three
// reasons:
//
//   1. ATOMICITY. One batch becomes one log record. A log record either passes
//      its CRC check during recovery or it does not. So "these five mutations
//      all happened or none did" comes out of the format for free -- there is
//      no partial-batch state that recovery could land in.
//
//   2. AMORTISED fsync. fsync is a device round trip, and it costs the same
//      whether you are flushing 100 bytes or 100 KB. Batching 1,000 puts into
//      one record turns 1,000 round trips into one. This is the single biggest
//      write-throughput lever in the engine.
//
//   3. ONE SERIALISATION. The bytes we hand to the log are the same bytes we
//      iterate to update the memtable. No second encoding pass.
//
// The batch owns a std::string that IS the on-disk representation -- not a
// vector of structs that gets serialised later. Appending to a batch appends
// to that string. See docs/01-wal-format.md for the byte layout.
#pragma once

#include <cstdint>
#include <string>

#include "lsm/slice.h"
#include "lsm/status.h"

namespace lsm {

// Marks what a record in the log and the memtable means. One byte on disk.
enum ValueType : unsigned char {
  // A deletion. There is no value; the record's job is to shadow any older
  // record for the same key. This is a *tombstone*, and it is the idea that
  // makes an append-only engine able to delete at all: you cannot go back and
  // erase the old bytes, so you write something newer on top that says "gone".
  kTypeDeletion = 0x0,
  kTypeValue = 0x1,
};

class WriteBatch {
 public:
  WriteBatch();

  void Put(const Slice& key, const Slice& value);
  void Delete(const Slice& key);
  void Clear();

  // Number of operations in the batch.
  uint32_t Count() const;

  // Sequence number assigned to the FIRST operation in this batch. Subsequent
  // operations get seq+1, seq+2, ... This is what makes "which write wins"
  // answerable, and in Phase 4 it is what makes snapshots possible.
  uint64_t Sequence() const;
  void SetSequence(uint64_t seq);

  // Total size of the encoded batch, header included.
  size_t ByteSize() const { return rep_.size(); }

  // The exact bytes that go into one log record.
  Slice Contents() const { return Slice(rep_); }

  // Rebuild a batch from bytes read back out of the log.
  Status SetContents(const Slice& contents);

  // Visitor over the operations in the batch. Recovery and the normal write
  // path both walk a batch this way, so there is exactly one piece of code
  // that understands the encoding.
  class Handler {
   public:
    virtual ~Handler() = default;
    virtual void Put(uint64_t seq, const Slice& key, const Slice& value) = 0;
    virtual void Delete(uint64_t seq, const Slice& key) = 0;
  };
  Status Iterate(Handler* handler) const;

 private:
  // Header is 12 bytes: 8-byte sequence number, then 4-byte operation count,
  // both little-endian. Operations follow immediately.
  static constexpr size_t kHeaderSize = 12;

  std::string rep_;
};

}  // namespace lsm
