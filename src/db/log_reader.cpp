#include "db/log_reader.h"

#include <cstdio>

#include "util/coding.h"
#include "util/crc32c.h"

namespace lsm::log {

Reader::Reader(SequentialFile* file, Reporter* reporter, bool checksum)
    : file_(file),
      reporter_(reporter),
      checksum_(checksum),
      owned_backing_(kBlockSize, '\0'),
      backing_store_(owned_backing_.data()) {}

void Reader::ReportCorruption(size_t bytes, const char* reason) {
  ReportDrop(bytes, Status::Corruption(reason));
}

void Reader::ReportDrop(size_t bytes, const Status& reason) {
  if (reporter_ != nullptr) {
    reporter_->Corruption(bytes, reason);
  }
}

bool Reader::ReadRecord(Slice* record, std::string* scratch) {
  scratch->clear();
  record->clear();

  // True once we have seen a FIRST fragment and are waiting for a LAST.
  bool in_fragmented_record = false;
  uint64_t prospective_record_offset = 0;

  Slice fragment;
  while (true) {
    const unsigned int record_type = ReadPhysicalRecord(&fragment);

    // Offset of the header of the fragment we just read. end_of_buffer_offset_
    // is just past the block in memory; subtracting what is still unconsumed,
    // the header, and the payload walks back to the header's first byte.
    const uint64_t physical_record_offset =
        end_of_buffer_offset_ - buffer_.size() - kHeaderSize - fragment.size();

    switch (record_type) {
      case kFullType:
        if (in_fragmented_record) {
          // A FIRST with no LAST, followed by a FULL. The writer never emits
          // this; it means the LAST fragment was lost. Drop the partial.
          ReportCorruption(scratch->size(), "partial record without end(1)");
        }
        scratch->clear();
        *record = fragment;              // zero copy: points into the block
        last_record_offset_ = physical_record_offset;
        return true;

      case kFirstType:
        if (in_fragmented_record) {
          ReportCorruption(scratch->size(), "partial record without end(2)");
        }
        prospective_record_offset = physical_record_offset;
        scratch->assign(fragment.data(), fragment.size());
        in_fragmented_record = true;
        break;

      case kMiddleType:
        if (!in_fragmented_record) {
          // A MIDDLE with no FIRST: we resynced into the middle of a split
          // record, usually right after dropping a corrupt block.
          ReportCorruption(fragment.size(), "missing start of fragmented record(1)");
        } else {
          scratch->append(fragment.data(), fragment.size());
        }
        break;

      case kLastType:
        if (!in_fragmented_record) {
          ReportCorruption(fragment.size(), "missing start of fragmented record(2)");
        } else {
          scratch->append(fragment.data(), fragment.size());
          *record = Slice(*scratch);     // reassembled: points into scratch
          last_record_offset_ = prospective_record_offset;
          return true;
        }
        break;

      case kEof:
        if (in_fragmented_record) {
          // The file ends mid-record. This is the normal shape of a crash
          // during a large write: the FIRST fragment made it to disk, the
          // LAST did not. Silently drop it -- it was never acknowledged, so
          // reporting corruption here would cry wolf on every crash.
          scratch->clear();
        }
        return false;

      case kBadRecord:
        if (in_fragmented_record) {
          ReportCorruption(scratch->size(), "error in middle of record");
          in_fragmented_record = false;
          scratch->clear();
        }
        break;

      default: {
        char buf[48];
        std::snprintf(buf, sizeof(buf), "unknown record type %u", record_type);
        ReportCorruption(
            fragment.size() + (in_fragmented_record ? scratch->size() : 0), buf);
        in_fragmented_record = false;
        scratch->clear();
        break;
      }
    }
  }
}

unsigned int Reader::ReadPhysicalRecord(Slice* result) {
  while (true) {
    if (buffer_.size() < kHeaderSize) {
      // Fewer than 7 bytes left in the block: this is padding, or we have not
      // read a block yet. Either way, fetch the next block. Note that this
      // silently discards the padding bytes, which is exactly right.
      if (!eof_) {
        buffer_.clear();
        Status s = file_->Read(kBlockSize, &buffer_, backing_store_);
        end_of_buffer_offset_ += buffer_.size();
        if (!s.ok()) {
          buffer_.clear();
          ReportDrop(kBlockSize, s);
          eof_ = true;
          return kEof;
        }
        if (buffer_.size() < kBlockSize) {
          // A short read means we reached the end of the file. There may
          // still be whole records in what we got, so do not return yet.
          eof_ = true;
        }
        continue;
      }
      buffer_.clear();
      return kEof;
    }

    const char* header = buffer_.data();
    const uint32_t a = static_cast<uint8_t>(header[4]);
    const uint32_t b = static_cast<uint8_t>(header[5]);
    const unsigned int type = static_cast<uint8_t>(header[6]);
    const uint32_t length = a | (b << 8);

    if (kHeaderSize + length > buffer_.size()) {
      const size_t drop_size = buffer_.size();
      buffer_.clear();
      if (!eof_) {
        // A length that overruns a block we read in full means the length
        // field itself is corrupt. Drop the block and resync.
        ReportCorruption(drop_size, "bad record length");
        return kBadRecord;
      }
      // At end of file this is the expected signature of a crash partway
      // through a write: header on disk, payload not. Not corruption.
      return kEof;
    }

    if (type == kZeroType && length == 0) {
      // Zero-filled region. Discard the rest of the block and move on without
      // reporting -- preallocated or padded space looks exactly like this.
      buffer_.clear();
      return kBadRecord;
    }

    if (checksum_) {
      const uint32_t expected = crc32c::Unmask(DecodeFixed32(header));
      // Checksum covers the type byte (header[6]) and the payload: 1 + length.
      const uint32_t actual = crc32c::Value(header + 6, 1 + length);
      if (actual != expected) {
        // Drop the entire remaining block, not just this record. A bad
        // checksum means we cannot trust the length field either, so we have
        // no idea where the next record starts -- but we DO know the next
        // block starts at a record boundary. This is the resync.
        const size_t drop_size = buffer_.size();
        buffer_.clear();
        ReportCorruption(drop_size, "checksum mismatch");
        return kBadRecord;
      }
    }

    buffer_.remove_prefix(kHeaderSize + length);
    *result = Slice(header + kHeaderSize, length);
    return type;
  }
}

}  // namespace lsm::log
