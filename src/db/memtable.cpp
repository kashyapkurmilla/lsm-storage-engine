#include "db/memtable.h"

#include <cstring>

#include "util/coding.h"

namespace lsm {
namespace {

// Decodes a varint32 length prefix at `data` and returns the bytes after it.
Slice GetLengthPrefixedSlice(const char* data) {
  uint32_t len = 0;
  // A varint32 is at most 5 bytes, so the limit is a safe upper bound here --
  // these bytes were written by us and are known well-formed.
  const char* p = GetVarint32Ptr(data, data + 5, &len);
  return Slice(p, len);
}

}  // namespace

MemTable::MemTable(const InternalKeyComparator& comparator)
    : comparator_(comparator), table_(comparator_, &arena_) {}

MemTable::~MemTable() { assert(refs_ == 0); }

int MemTable::KeyComparator::operator()(const char* aptr, const char* bptr) const {
  const Slice a = GetLengthPrefixedSlice(aptr);
  const Slice b = GetLengthPrefixedSlice(bptr);
  return comparator.Compare(a, b);
}

void MemTable::Add(SequenceNumber seq, ValueType type, const Slice& key,
                   const Slice& value) {
  const size_t key_size = key.size();
  const size_t val_size = value.size();
  const size_t internal_key_size = key_size + 8;

  const size_t encoded_len = VarintLength(internal_key_size) + internal_key_size +
                             VarintLength(val_size) + val_size;

  char* buf = arena_.Allocate(encoded_len);
  char* p = EncodeVarint32(buf, static_cast<uint32_t>(internal_key_size));
  std::memcpy(p, key.data(), key_size);
  p += key_size;
  EncodeFixed64(p, PackSequenceAndType(seq, type));
  p += 8;
  p = EncodeVarint32(p, static_cast<uint32_t>(val_size));
  std::memcpy(p, value.data(), val_size);
  assert(p + val_size == buf + encoded_len);

  // A tombstone still writes a zero-length value, so the layout is uniform
  // and the decoder needs no special case.
  table_.Insert(buf);
  num_entries_++;
}

bool MemTable::Get(const LookupKey& key, std::string* value, Status* s) {
  const Slice memkey = key.memtable_key();
  Table::Iterator iter(&table_);

  // THE WHOLE POINT OF THE INTERNAL KEY ORDERING, IN ONE LINE.
  //
  // memkey encodes (user_key, sequence, kValueTypeForSeek). Because equal user
  // keys sort by DESCENDING sequence, this seek lands on the newest entry for
  // this user key whose sequence is <= the one we asked for. Not "somewhere
  // among the versions" -- exactly the one that was current at that sequence.
  // So the very first entry we examine is the answer, and there is no scan.
  iter.Seek(memkey.data());

  if (iter.Valid()) {
    // entry: varint32 klength | user_key | tag(8) | varint32 vlength | value
    const char* entry = iter.key();
    uint32_t key_length = 0;
    const char* key_ptr = GetVarint32Ptr(entry, entry + 5, &key_length);

    // The seek only guarantees "at or after"; it may have landed on a
    // DIFFERENT user key entirely (the next one in sort order) if this
    // memtable holds nothing for ours. Checking the user key is what turns
    // "at or after" back into "exactly this key or not here".
    if (Slice(key_ptr, key_length - 8) == key.user_key()) {
      const uint64_t tag = DecodeFixed64(key_ptr + key_length - 8);
      switch (static_cast<ValueType>(tag & 0xff)) {
        case kTypeValue: {
          const Slice v = GetLengthPrefixedSlice(key_ptr + key_length);
          value->assign(v.data(), v.size());
          *s = Status::OK();
          return true;
        }
        case kTypeDeletion:
          // Found a tombstone. The key is absent AS OF this sequence, and the
          // caller must not look in older files -- that is the entire job of
          // the tombstone.
          *s = Status::NotFound("deleted", key.user_key());
          return true;
      }
    }
  }
  return false;  // nothing here for this user key; keep looking
}

// Exposes the skip list through the engine's Iterator interface, yielding
// INTERNAL keys. Deliberately does no filtering: compaction needs to see every
// version and every tombstone, and the user-facing view is a separate layer
// (db_iter.cpp) rather than a special case in here.
class MemTableIterator final : public Iterator {
 public:
  explicit MemTableIterator(MemTable::Table* table) : iter_(table) {}

  MemTableIterator(const MemTableIterator&) = delete;
  MemTableIterator& operator=(const MemTableIterator&) = delete;

  bool Valid() const override { return iter_.Valid(); }

  void Seek(const Slice& k) override {
    // The skip list compares length-prefixed entries, so a bare internal key
    // has to be re-framed with its length before it can be used as a seek
    // target. tmp_ is reused across calls to keep this allocation-free after
    // the first seek.
    tmp_.clear();
    PutVarint32(&tmp_, static_cast<uint32_t>(k.size()));
    tmp_.append(k.data(), k.size());
    iter_.Seek(tmp_.data());
  }

  void SeekToFirst() override { iter_.SeekToFirst(); }
  void SeekToLast() override { iter_.SeekToLast(); }
  void Next() override { iter_.Next(); }
  void Prev() override { iter_.Prev(); }

  Slice key() const override { return GetLengthPrefixedSlice(iter_.key()); }

  Slice value() const override {
    const Slice internal_key = GetLengthPrefixedSlice(iter_.key());
    // The value's length prefix sits immediately after the internal key.
    return GetLengthPrefixedSlice(internal_key.data() + internal_key.size());
  }

  Status status() const override { return Status::OK(); }

 private:
  MemTable::Table::Iterator iter_;
  std::string tmp_;
};

namespace {

class EmptyIterator final : public Iterator {
 public:
  explicit EmptyIterator(Status s) : status_(std::move(s)) {}
  bool Valid() const override { return false; }
  void SeekToFirst() override {}
  void SeekToLast() override {}
  void Seek(const Slice&) override {}
  void Next() override {}
  void Prev() override {}
  Slice key() const override { return Slice(); }
  Slice value() const override { return Slice(); }
  Status status() const override { return status_; }

 private:
  Status status_;
};

}  // namespace

Iterator* MemTable::NewIterator() { return new MemTableIterator(&table_); }

Iterator* NewEmptyIterator() { return new EmptyIterator(Status::OK()); }
Iterator* NewErrorIterator(const Status& status) { return new EmptyIterator(status); }

}  // namespace lsm
