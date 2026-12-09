// WriteBatch encoding. One batch == one log record == one atomic unit.
//
// ============================================================================
// BYTE LAYOUT
// ============================================================================
//   offset  size      field
//   ------  --------  ---------------------------------------------------
//     0      8        sequence number of the first op, LE uint64
//     8      4        operation count, LE uint32
//    12      ...      operations, back to back
//
//   each operation:
//     1 byte     tag: 0x00 = deletion, 0x01 = value
//     varint32   key length
//     N bytes    key
//     varint32   value length    } only present when tag == 0x01
//     M bytes    value           }
//
// WHY THE HEADER IS FIXED-WIDTH AND THE BODY IS NOT:
// The sequence number and count are read on every single recovery, by code
// that wants to look at byte 8 without decoding bytes 0-7 first. Fixed width
// makes that a constant-offset load. The keys and values are streamed in
// order, and their lengths are usually small, so varints save real space
// there -- 1 byte instead of 4 for any key under 128 bytes.
//
// WHY THE SEQUENCE NUMBER IS STORED ONCE, NOT PER OPERATION:
// Within a batch, operation i gets sequence Sequence() + i. Storing 8 bytes
// per op would be pure waste. The consequence is that sequence numbers are
// consumed in contiguous runs, which is also what makes a snapshot (Phase 4)
// expressible as a single integer: "show me everything with seq <= S".
//
// WHY A DELETION CARRIES NO VALUE:
// A tombstone's entire content is its key and its sequence number. "This key
// was removed as of sequence S." Nothing else is needed, and in a
// delete-heavy workload the saving is the difference between a 20-byte record
// and a 1-KB one.
#include "lsm/write_batch.h"

#include <cassert>

#include "util/coding.h"

namespace lsm {

WriteBatch::WriteBatch() { Clear(); }

void WriteBatch::Clear() {
  rep_.clear();
  // Reserve the header with zeros; SetSequence and the count updates patch it
  // in place rather than shifting the body.
  rep_.resize(kHeaderSize, '\0');
}

uint32_t WriteBatch::Count() const {
  assert(rep_.size() >= kHeaderSize);
  return DecodeFixed32(rep_.data() + 8);
}

uint64_t WriteBatch::Sequence() const {
  assert(rep_.size() >= kHeaderSize);
  return DecodeFixed64(rep_.data());
}

void WriteBatch::SetSequence(uint64_t seq) {
  assert(rep_.size() >= kHeaderSize);
  EncodeFixed64(rep_.data(), seq);
}

namespace {
void SetCount(std::string* rep, uint32_t n) {
  EncodeFixed32(rep->data() + 8, n);
}
}  // namespace

void WriteBatch::Put(const Slice& key, const Slice& value) {
  SetCount(&rep_, Count() + 1);
  rep_.push_back(static_cast<char>(kTypeValue));
  PutLengthPrefixedSlice(&rep_, key);
  PutLengthPrefixedSlice(&rep_, value);
}

void WriteBatch::Delete(const Slice& key) {
  SetCount(&rep_, Count() + 1);
  rep_.push_back(static_cast<char>(kTypeDeletion));
  PutLengthPrefixedSlice(&rep_, key);
}

Status WriteBatch::SetContents(const Slice& contents) {
  if (contents.size() < kHeaderSize) {
    return Status::Corruption("WriteBatch record shorter than its header");
  }
  rep_.assign(contents.data(), contents.size());
  return Status::OK();
}

Status WriteBatch::Iterate(Handler* handler) const {
  Slice input(rep_);
  if (input.size() < kHeaderSize) {
    return Status::Corruption("malformed WriteBatch: smaller than header");
  }

  uint64_t seq = Sequence();
  input.remove_prefix(kHeaderSize);

  Slice key, value;
  uint32_t found = 0;
  while (!input.empty()) {
    found++;
    const char tag = input[0];
    input.remove_prefix(1);
    switch (tag) {
      case kTypeValue:
        if (GetLengthPrefixedSlice(&input, &key) &&
            GetLengthPrefixedSlice(&input, &value)) {
          handler->Put(seq, key, value);
        } else {
          return Status::Corruption("bad WriteBatch Put entry");
        }
        break;
      case kTypeDeletion:
        if (GetLengthPrefixedSlice(&input, &key)) {
          handler->Delete(seq, key);
        } else {
          return Status::Corruption("bad WriteBatch Delete entry");
        }
        break;
      default:
        return Status::Corruption("unknown WriteBatch operation tag");
    }
    seq++;
  }

  // The count in the header is redundant with the number of operations we
  // just walked, and that redundancy is the point: it is a structural check
  // that survives a corruption the CRC somehow missed, and it catches an
  // encoder bug immediately rather than at recovery time weeks later.
  if (found != Count()) {
    return Status::Corruption("WriteBatch operation count does not match header");
  }
  return Status::OK();
}

}  // namespace lsm
