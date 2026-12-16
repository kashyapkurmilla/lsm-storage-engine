// dbformat.h -- internal keys: how a sequence number and an operation type get
// folded into the sort order itself.
//
// ============================================================================
// THE PROBLEM
// ============================================================================
// Phase 1's memtable was a std::map<user_key, Entry>, where Entry carried the
// sequence number and type as separate fields. That works in memory and
// collapses the moment data reaches a file, for two reasons:
//
//   1. An SSTable is a sorted sequence of records. There is nowhere to put a
//      side-table of "and by the way, this key's sequence number is 47". The
//      metadata has to live IN the key, because the key is all the file
//      format has.
//
//   2. A single user key can have many live versions at once -- "x=1 at
//      seq 10", "x=2 at seq 20", "x deleted at seq 30" -- which a map keyed by
//      user key cannot even represent. Compaction needs to see all of them to
//      decide which to discard, and a snapshot read at seq 15 needs to find
//      exactly the one that was current then.
//
// ============================================================================
// THE ENCODING
// ============================================================================
//   internal_key = user_key || PackSequenceAndType(seq, type)
//
//   where the 8-byte tag is a little-endian uint64:
//
//     bits 63..8  sequence number (56 bits, ~7.2e16 writes before wrap)
//     bits  7..0  value type: 0x00 deletion, 0x01 value
//
//   "key" at sequence 47 with a value becomes:
//
//     6b 65 79 | 2f 01 00 00 00 00 00 00
//     <-key-->   <------ tag ---------->
//                 ^  ^
//                 |  '-- 0x01 = kTypeValue, in the LOW byte
//                 '----- 0x2f = 47 = the sequence number, shifted up 8
//
// Why 56 bits and not 64: the type needs a byte, and putting it in the LOW
// byte rather than the high one is deliberate -- see the comparator below. 56
// bits is 72 quadrillion writes; at a million writes a second that is 2,200
// years, so the ceiling is theoretical.
//
// ============================================================================
// THE COMPARATOR -- the single cleverest thing in this file
// ============================================================================
// Internal keys are ordered:
//
//   1. by user_key ASCENDING  (bytewise, so range scans work normally)
//   2. then by sequence number DESCENDING  (NEWEST FIRST)
//   3. then by type descending (value before deletion at equal sequence)
//
// Rule 2 is the one to understand. Sorting newest-first means all versions of
// one key sit together with the most recent at the front:
//
//   ("user:1", seq 30, DEL)    <- newest
//   ("user:1", seq 20, VAL)
//   ("user:1", seq 10, VAL)    <- oldest
//   ("user:2", seq 15, VAL)
//
// Three things fall out of that single decision, and all three would need
// separate machinery otherwise:
//
//   - A POINT LOOKUP is a seek, not a search. To read "user:1" as of now,
//     seek to ("user:1", kMaxSequenceNumber). That sorts before every real
//     entry for that user key, so the iterator lands on the newest one, and
//     the FIRST record you touch is the answer. No scanning past old versions.
//
//   - A SNAPSHOT READ is the same seek with a different number. To read as of
//     sequence 15, seek to ("user:1", 15): you land on the newest entry with
//     seq <= 15, which is exactly the value that was current at that moment.
//     Snapshots cost one integer. That is Phase 4, already paid for here.
//
//   - COMPACTION becomes a linear scan. Walking a merged stream, the first
//     record for each user key is the one to keep and every subsequent one is
//     shadowed. No lookahead, no sorting by sequence, no comparison of
//     timestamps.
//
// The type tiebreaker at rule 3 matters only when a value and a deletion
// somehow share a sequence number, which our writer never produces -- but
// defining it keeps the ordering a strict weak ordering rather than leaving a
// case undefined, and an undefined comparison in a sorted container is the
// kind of bug that corrupts data months later.
#pragma once

#include <cassert>
#include <cstdint>
#include <cstring>
#include <string>

#include "lsm/slice.h"
#include "lsm/write_batch.h"
#include "util/coding.h"

namespace lsm {

using SequenceNumber = uint64_t;

// 56 bits. The top 8 belong to the type byte.
static constexpr SequenceNumber kMaxSequenceNumber = ((0x1ull << 56) - 1);

// When building a lookup key we want it to sort BEFORE every real entry with
// the same user key and sequence. Since the tag is compared descending and the
// type sits in the low byte, the larger type value sorts first -- so we seek
// with kTypeValue, the larger of the two.
static constexpr ValueType kValueTypeForSeek = kTypeValue;

struct ParsedInternalKey {
  Slice user_key;
  SequenceNumber sequence;
  ValueType type;

  ParsedInternalKey() = default;
  ParsedInternalKey(const Slice& u, SequenceNumber seq, ValueType t)
      : user_key(u), sequence(seq), type(t) {}

  std::string DebugString() const;
};

inline uint64_t PackSequenceAndType(uint64_t seq, ValueType t) {
  assert(seq <= kMaxSequenceNumber);
  assert(t <= kTypeValue);
  return (seq << 8) | t;
}

// Appends user_key followed by the 8-byte tag.
inline void AppendInternalKey(std::string* result, const ParsedInternalKey& key) {
  result->append(key.user_key.data(), key.user_key.size());
  PutFixed64(result, PackSequenceAndType(key.sequence, key.type));
}

inline size_t InternalKeyEncodingLength(const Slice& user_key) {
  return user_key.size() + 8;
}

// The user key is everything except the trailing 8 bytes.
inline Slice ExtractUserKey(const Slice& internal_key) {
  assert(internal_key.size() >= 8);
  return Slice(internal_key.data(), internal_key.size() - 8);
}

inline uint64_t ExtractTag(const Slice& internal_key) {
  assert(internal_key.size() >= 8);
  return DecodeFixed64(internal_key.data() + internal_key.size() - 8);
}

inline SequenceNumber ExtractSequence(const Slice& internal_key) {
  return ExtractTag(internal_key) >> 8;
}

inline ValueType ExtractValueType(const Slice& internal_key) {
  return static_cast<ValueType>(ExtractTag(internal_key) & 0xff);
}

// Returns false on a malformed key: too short to hold a tag, or carrying a
// type byte we do not recognise. Recovery and the SSTable reader both call
// this on bytes that came off disk, so it must never trust its input.
bool ParseInternalKey(const Slice& internal_key, ParsedInternalKey* result);

// Orders internal keys as described at the top of this file.
class InternalKeyComparator {
 public:
  int Compare(const Slice& a, const Slice& b) const;
  int Compare(const ParsedInternalKey& a, const ParsedInternalKey& b) const;
  const char* Name() const { return "lsm.InternalKeyComparator"; }
};

// A key for looking up a user key as of a particular sequence number.
//
// It exists because two different consumers want two different framings of
// the same bytes and we refuse to encode twice on the read path:
//   - the memtable's skip list stores length-prefixed internal keys, so it
//     wants  varint32(internal_key_size) || internal_key
//   - an SSTable lookup wants the bare internal key
// LookupKey builds both views over one buffer.
//
// Short keys use a stack buffer, so a point lookup of a typical key does no
// heap allocation at all -- which matters because this sits on the hottest
// path in the engine.
class LookupKey {
 public:
  LookupKey(const Slice& user_key, SequenceNumber sequence);
  ~LookupKey();

  LookupKey(const LookupKey&) = delete;
  LookupKey& operator=(const LookupKey&) = delete;

  // varint32(internal_key_size) followed by the internal key.
  Slice memtable_key() const { return Slice(start_, static_cast<size_t>(end_ - start_)); }

  // Just the internal key.
  Slice internal_key() const { return Slice(kstart_, static_cast<size_t>(end_ - kstart_)); }

  Slice user_key() const { return Slice(kstart_, static_cast<size_t>(end_ - kstart_ - 8)); }

 private:
  //   start_          kstart_                        end_
  //   |               |                              |
  //   v               v                              v
  //   [varint32 len] [user_key .................... ][8-byte tag]
  const char* start_;
  const char* kstart_;
  const char* end_;
  char space_[200];  // avoids malloc for the common case
};

inline LookupKey::~LookupKey() {
  if (start_ != space_) delete[] start_;
}

}  // namespace lsm
