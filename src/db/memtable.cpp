#include "db/memtable.h"

#include <algorithm>
#include <utility>
#include <vector>

namespace lsm {

void MemTable::Add(uint64_t seq, ValueType type, const Slice& key,
                   const Slice& value) {
  const std::string k = key.ToString();
  auto it = table_.find(k);
  if (it != table_.end()) {
    // Last writer wins, where "last" means highest sequence number rather
    // than "most recently called". See the header for why.
    if (it->second.seq > seq) return;
    memory_usage_ -= it->second.value.size();
    it->second.seq = seq;
    it->second.type = type;
    it->second.value = (type == kTypeValue) ? value.ToString() : std::string();
    memory_usage_ += it->second.value.size();
    return;
  }
  Entry e;
  e.seq = seq;
  e.type = type;
  if (type == kTypeValue) e.value = value.ToString();
  // Rough accounting: the bytes plus a guess at per-node tree overhead
  // (three pointers, a colour bit, two std::string headers).
  memory_usage_ += k.size() + e.value.size() + 80;
  table_.emplace(std::move(k), std::move(e));
}

bool MemTable::Get(const Slice& key, std::string* value, Status* s) const {
  auto it = table_.find(key.ToStringView());
  if (it == table_.end()) {
    return false;  // not here; a real LSM would now check the SSTables
  }
  if (it->second.type == kTypeDeletion) {
    *s = Status::NotFound("deleted", key);
    return true;  // found a tombstone: the answer IS "absent". Stop looking.
  }
  value->assign(it->second.value);
  *s = Status::OK();
  return true;
}

namespace {

// Iterator over a snapshot copy. See the caveat in memtable.h.
class MemTableSnapshotIterator final : public Iterator {
 public:
  explicit MemTableSnapshotIterator(std::vector<std::pair<std::string, std::string>> entries)
      : entries_(std::move(entries)) {}

  bool Valid() const override { return pos_ < entries_.size(); }

  void SeekToFirst() override { pos_ = 0; }

  void SeekToLast() override {
    pos_ = entries_.empty() ? 0 : entries_.size() - 1;
  }

  void Seek(const Slice& target) override {
    // First key >= target. std::lower_bound on a sorted vector, which is what
    // makes this O(log n) rather than a scan.
    const std::string t = target.ToString();
    auto it = std::lower_bound(
        entries_.begin(), entries_.end(), t,
        [](const std::pair<std::string, std::string>& e, const std::string& key) {
          return e.first < key;
        });
    pos_ = static_cast<size_t>(it - entries_.begin());
  }

  void Next() override { pos_++; }

  void Prev() override {
    if (pos_ == 0) {
      pos_ = entries_.size();  // walked off the front: become invalid
    } else {
      pos_--;
    }
  }

  Slice key() const override { return Slice(entries_[pos_].first); }
  Slice value() const override { return Slice(entries_[pos_].second); }
  Status status() const override { return Status::OK(); }

 private:
  std::vector<std::pair<std::string, std::string>> entries_;
  size_t pos_ = 0;
};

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

Iterator* MemTable::NewIterator() const {
  std::vector<std::pair<std::string, std::string>> entries;
  entries.reserve(table_.size());
  for (const auto& [k, e] : table_) {
    // Tombstones are filtered here, so the caller never sees a deleted key.
    // In Phase 4's merging iterator this filtering has to move outward,
    // because a tombstone in the memtable must suppress a live value in an
    // SSTable -- it cannot simply be skipped.
    if (e.type == kTypeDeletion) continue;
    entries.emplace_back(k, e.value);
  }
  return new MemTableSnapshotIterator(std::move(entries));
}

Iterator* NewEmptyIterator() { return new EmptyIterator(Status::OK()); }
Iterator* NewErrorIterator(const Status& status) { return new EmptyIterator(status); }

}  // namespace lsm
