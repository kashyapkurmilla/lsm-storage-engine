#pragma once

#include <cstdint>
#include <string>

#include "db/log_format.h"
#include "lsm/slice.h"
#include "lsm/status.h"
#include "util/env.h"

namespace lsm::log {

// Reads logical records back out of a log file, reassembling fragments and
// dropping anything whose checksum does not hold.
//
// THE CENTRAL DESIGN QUESTION FOR A LOG READER:
// what do you do when a record is bad? Three options, and the choice shapes
// the whole recovery story:
//   (a) Refuse to open the database. Safe and useless: one bad sector in a
//       log you were going to discard anyway bricks the database.
//   (b) Skip the bad record and keep going. What we do -- report it to the
//       Reporter so it is visible, resync at the next block, carry on.
//   (c) Stop at the first bad record and ignore the rest of the file. Also
//       defensible, and what some engines do, on the theory that records
//       after a gap may depend on the ones in it.
//
// We choose (b) with loud reporting. For a write-ahead log specifically, (b)
// is right because a crash most often damages only the tail, and the tail was
// never acknowledged. Note the honest consequence: if corruption lands in the
// middle of a log, recovery can produce a state that skips some writes while
// keeping later ones. That is strictly better than losing the whole log, and
// the Reporter is how the operator finds out it happened.
class Reader {
 public:
  class Reporter {
   public:
    virtual ~Reporter() = default;
    // `bytes` is roughly how much data was dropped.
    virtual void Corruption(size_t bytes, const Status& status) = 0;
  };

  // `file` and `reporter` must outlive the Reader. `reporter` may be null.
  // `checksum` false skips verification -- only useful for benchmarking the
  // cost of the checks, never in production.
  Reader(SequentialFile* file, Reporter* reporter, bool checksum);

  Reader(const Reader&) = delete;
  Reader& operator=(const Reader&) = delete;

  // Reads the next logical record. Returns false at end of file.
  //
  // On success *record points either into the Reader's internal block buffer
  // (for an unfragmented record -- zero copy) or into *scratch (for a
  // reassembled one). Either way it is invalidated by the next call, which is
  // why the caller must copy anything it intends to keep.
  bool ReadRecord(Slice* record, std::string* scratch);

  // File offset of the first byte of the last record returned.
  uint64_t LastRecordOffset() const { return last_record_offset_; }

 private:
  // Pseudo-types returned by ReadPhysicalRecord in addition to the real ones.
  enum {
    kEof = kMaxRecordType + 1,
    // A record was dropped. The caller should abandon any partial record it
    // was assembling and try again from the next physical record.
    kBadRecord = kMaxRecordType + 2,
  };

  unsigned int ReadPhysicalRecord(Slice* result);
  void ReportCorruption(size_t bytes, const char* reason);
  void ReportDrop(size_t bytes, const Status& reason);

  SequentialFile* const file_;
  Reporter* const reporter_;
  const bool checksum_;

  // One block of raw file bytes. Declared BEFORE backing_store_ because member
  // initialisation follows declaration order, and backing_store_ is
  // initialised from this one's data() pointer. Get the order wrong and you
  // read from a string that has not been constructed yet -- the kind of bug
  // that works in a debug build and corrupts memory with -O2.
  std::string owned_backing_;
  char* const backing_store_;

  // A view into the unconsumed tail of backing_store_.
  Slice buffer_;
  bool eof_ = false;

  uint64_t last_record_offset_ = 0;
  // File offset just past the end of backing_store_'s contents. Combined with
  // buffer_.size() this gives the offset of any byte we are looking at.
  uint64_t end_of_buffer_offset_ = 0;
};

}  // namespace lsm::log
