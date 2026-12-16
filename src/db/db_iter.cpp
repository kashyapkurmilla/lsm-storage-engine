#include "db/db_iter.h"

#include <string>

#include "lsm/slice.h"
#include "util/coding.h"

namespace lsm {
namespace {

class DBIter final : public Iterator {
 public:
  DBIter(Iterator* iter, SequenceNumber s) : iter_(iter), sequence_(s) {}

  ~DBIter() override { delete iter_; }

  DBIter(const DBIter&) = delete;
  DBIter& operator=(const DBIter&) = delete;

  bool Valid() const override { return valid_; }

  Slice key() const override {
    assert(valid_);
    // Forward: the underlying iterator is parked on the entry we are showing,
    // so the user key can be read straight out of it with no copy. Reverse:
    // the underlying iterator has already moved past it, so we must serve the
    // copy we saved. That asymmetry is the price of backward iteration over a
    // structure with no backward pointers.
    return (direction_ == kForward) ? ExtractUserKey(iter_->key()) : Slice(saved_key_);
  }

  Slice value() const override {
    assert(valid_);
    return (direction_ == kForward) ? iter_->value() : Slice(saved_value_);
  }

  Status status() const override {
    return status_.ok() ? iter_->status() : status_;
  }

  void SeekToFirst() override {
    direction_ = kForward;
    ClearSavedValue();
    iter_->SeekToFirst();
    if (iter_->Valid()) {
      FindNextUserEntry(false, &saved_key_);
    } else {
      valid_ = false;
    }
  }

  void SeekToLast() override {
    direction_ = kReverse;
    ClearSavedValue();
    iter_->SeekToLast();
    FindPrevUserEntry();
  }

  void Seek(const Slice& target) override {
    direction_ = kForward;
    ClearSavedValue();
    saved_key_.clear();
    // Build (target, sequence_, kValueTypeForSeek): because equal user keys
    // sort by descending sequence, this lands on the newest visible version of
    // `target`, or on the next user key if there is none.
    AppendInternalKey(&saved_key_,
                      ParsedInternalKey(target, sequence_, kValueTypeForSeek));
    iter_->Seek(saved_key_);
    if (iter_->Valid()) {
      FindNextUserEntry(false, &saved_key_);
    } else {
      valid_ = false;
    }
  }

  void Next() override {
    assert(valid_);

    if (direction_ == kReverse) {
      // Turning around. In reverse the underlying iterator sits BEFORE the
      // entry we are showing, so stepping forward requires first walking back
      // up to our own position.
      direction_ = kForward;
      if (!iter_->Valid()) {
        iter_->SeekToFirst();
      } else {
        iter_->Next();
      }
      if (!iter_->Valid()) {
        valid_ = false;
        saved_key_.clear();
        return;
      }
      // saved_key_ already holds the user key we are showing; fall through so
      // FindNextUserEntry skips the rest of its versions.
    } else {
      // Remember the key we are leaving so its older versions get skipped.
      saved_key_.assign(ExtractUserKey(iter_->key()).ToString());
      iter_->Next();
      if (!iter_->Valid()) {
        valid_ = false;
        saved_key_.clear();
        return;
      }
    }
    FindNextUserEntry(true, &saved_key_);
  }

  void Prev() override {
    assert(valid_);

    if (direction_ == kForward) {
      // Turning around the other way. The underlying iterator is parked on the
      // entry we are showing; step back past ALL of that user key's versions
      // to reach the previous distinct user key.
      saved_key_.assign(ExtractUserKey(iter_->key()).ToString());
      while (true) {
        iter_->Prev();
        if (!iter_->Valid()) {
          valid_ = false;
          saved_key_.clear();
          ClearSavedValue();
          return;
        }
        // Stop as soon as the user key changes: that is the previous
        // distinct key, and FindPrevUserEntry will then walk back through its
        // versions to find the newest visible one.
        if (ExtractUserKey(iter_->key()).compare(Slice(saved_key_)) < 0) break;
      }
      direction_ = kReverse;
    }
    FindPrevUserEntry();
  }

 private:
  enum Direction { kForward, kReverse };

  bool ParseKey(ParsedInternalKey* ikey) {
    if (!ParseInternalKey(iter_->key(), ikey)) {
      status_ = Status::Corruption("corrupted internal key in DBIter");
      return false;
    }
    return true;
  }

  void ClearSavedValue() {
    // Release the buffer if it grew large; otherwise keep the capacity so
    // ordinary iteration does not reallocate on every step.
    if (saved_value_.capacity() > 1048576) {
      std::string empty;
      saved_value_.swap(empty);
    } else {
      saved_value_.clear();
    }
  }

  // Advances until parked on the newest visible entry of a user key that is
  // not shadowed. `skipping` means "we are mid-way through a user key whose
  // answer we already gave or suppressed"; `*skip` is that user key.
  void FindNextUserEntry(bool skipping, std::string* skip) {
    assert(iter_->Valid());
    assert(direction_ == kForward);
    do {
      ParsedInternalKey ikey;
      if (ParseKey(&ikey) && ikey.sequence <= sequence_) {
        switch (ikey.type) {
          case kTypeDeletion:
            // Rule 3. Record the key and skip everything older for it. We do
            // NOT emit anything, and we must not simply continue, or the
            // shadowed value below would surface.
            skip->assign(ikey.user_key.data(), ikey.user_key.size());
            skipping = true;
            break;
          case kTypeValue:
            if (skipping && ikey.user_key.compare(Slice(*skip)) <= 0) {
              break;  // an older version of a key already dealt with
            }
            valid_ = true;
            saved_key_.clear();
            return;
        }
      }
      iter_->Next();
    } while (iter_->Valid());
    saved_key_.clear();
    valid_ = false;
  }

  // Walks backwards to the newest visible entry of the previous user key.
  //
  // Backwards is harder than forwards, and this is why: going forward, the
  // first entry of a user key is the newest, so you can answer immediately.
  // Going backward you meet the OLDEST first and cannot know whether a newer
  // one exists until you step past the key entirely. So this loop keeps
  // overwriting a candidate and only commits when the user key changes.
  void FindPrevUserEntry() {
    assert(direction_ == kReverse);

    ValueType value_type = kTypeDeletion;
    if (iter_->Valid()) {
      do {
        ParsedInternalKey ikey;
        if (ParseKey(&ikey) && ikey.sequence <= sequence_) {
          if ((value_type != kTypeDeletion) &&
              ikey.user_key.compare(Slice(saved_key_)) < 0) {
            // Crossed into an earlier user key, so the candidate we are
            // holding was the newest visible version of the one before it.
            break;
          }
          value_type = ikey.type;
          if (value_type == kTypeDeletion) {
            saved_key_.clear();
            ClearSavedValue();
          } else {
            const Slice raw_value = iter_->value();
            saved_key_.assign(ikey.user_key.data(), ikey.user_key.size());
            saved_value_.assign(raw_value.data(), raw_value.size());
          }
        }
        iter_->Prev();
      } while (iter_->Valid());
    }

    if (value_type == kTypeDeletion) {
      // Ran out of entries, or the newest visible version was a tombstone.
      valid_ = false;
      saved_key_.clear();
      ClearSavedValue();
      direction_ = kForward;
    } else {
      valid_ = true;
    }
  }

  Iterator* const iter_;
  const SequenceNumber sequence_;

  Status status_;
  std::string saved_key_;    // in reverse: the user key being shown
  std::string saved_value_;  // in reverse: the value being shown
  Direction direction_ = kForward;
  bool valid_ = false;
};

}  // namespace

Iterator* NewDBIterator(Iterator* internal_iter, SequenceNumber sequence) {
  return new DBIter(internal_iter, sequence);
}

}  // namespace lsm
