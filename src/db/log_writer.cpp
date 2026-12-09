#include "db/log_writer.h"

#include <cassert>
#include <cstring>

#include "util/coding.h"
#include "util/crc32c.h"

namespace lsm::log {

Writer::Writer(WritableFile* file) : file_(file), block_offset_(0) {}

Writer::Writer(WritableFile* file, uint64_t dest_length)
    : file_(file), block_offset_(static_cast<size_t>(dest_length % kBlockSize)) {}

Status Writer::AddRecord(const Slice& slice) {
  const char* ptr = slice.data();
  size_t left = slice.size();

  Status s;
  bool begin = true;

  // do/while rather than while: a zero-length record must still emit one
  // physical record, or it would vanish and the reader's record count would
  // not match the writer's.
  do {
    const size_t leftover = kBlockSize - block_offset_;

    if (leftover < kHeaderSize) {
      // Not enough room for even a header. Zero-fill the remainder so the
      // reader sees padding it can recognise, and start a new block.
      //
      // The zeros matter: a reader finding a 7-byte all-zero header would
      // compute a masked CRC of 0, which unmasks to a value that cannot match
      // the checksum of a zero-length type-0 payload. So padding is
      // unambiguously padding and can never be mistaken for a real record.
      if (leftover > 0) {
        static_assert(kHeaderSize == 7, "padding literal assumes a 7-byte header");
        s = file_->Append(Slice("\x00\x00\x00\x00\x00\x00", leftover));
        if (!s.ok()) return s;
      }
      block_offset_ = 0;
    }

    // Invariant from here on: at least kHeaderSize bytes remain in the block.
    const size_t avail = kBlockSize - block_offset_ - kHeaderSize;
    const size_t fragment_length = (left < avail) ? left : avail;

    const bool end = (left == fragment_length);
    RecordType type;
    if (begin && end) {
      type = kFullType;
    } else if (begin) {
      type = kFirstType;
    } else if (end) {
      type = kLastType;
    } else {
      type = kMiddleType;
    }

    s = EmitPhysicalRecord(type, ptr, fragment_length);
    if (!s.ok()) return s;

    ptr += fragment_length;
    left -= fragment_length;
    begin = false;
  } while (left > 0);

  return s;
}

Status Writer::EmitPhysicalRecord(RecordType type, const char* ptr, size_t length) {
  // uint16 length field -- enforced by construction above, asserted here so a
  // future change to kBlockSize cannot silently truncate it.
  assert(length <= 0xffff);
  assert(block_offset_ + kHeaderSize + length <= kBlockSize);

  char buf[kHeaderSize];
  buf[4] = static_cast<char>(length & 0xff);
  buf[5] = static_cast<char>(length >> 8);
  buf[6] = static_cast<char>(type);

  // Checksum covers the TYPE BYTE as well as the payload, not just the
  // payload. That is deliberate: without it, a bit flip that changed FIRST
  // into FULL would pass the checksum and the reader would hand a truncated
  // fragment to the caller as if it were a whole record.
  //
  // The length field is NOT covered, because the reader must use the length
  // to know how many bytes to feed into the checksum in the first place --
  // a chicken-and-egg problem. A corrupted length is caught indirectly: the
  // wrong number of bytes gets checksummed and the comparison fails.
  uint32_t crc = crc32c::Extend(0, buf + 6, 1);
  crc = crc32c::Extend(crc, ptr, length);
  EncodeFixed32(buf, crc32c::Mask(crc));

  Status s = file_->Append(Slice(buf, kHeaderSize));
  if (s.ok()) {
    s = file_->Append(Slice(ptr, length));
  }
  // Advance even on failure: the file may have taken some bytes, and
  // pretending otherwise would put the block grid out of step with reality.
  block_offset_ += kHeaderSize + length;
  return s;
}

Status Writer::Flush() { return file_->Flush(); }

Status Writer::Sync() { return file_->Sync(); }

}  // namespace lsm::log
