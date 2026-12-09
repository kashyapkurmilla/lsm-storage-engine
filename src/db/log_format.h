// log_format.h -- the on-disk layout of the write-ahead log.
//
// This file is the contract. Change anything here and every log file ever
// written by this engine becomes unreadable, so it is the one place in the
// codebase where "I'll clean it up later" is not available.
//
// ============================================================================
// THE LAYOUT
// ============================================================================
// A log file is a sequence of 32 KiB BLOCKS. The last block may be short.
// Each block holds a sequence of PHYSICAL RECORDS, each with a 7-byte header:
//
//     byte:  0    1    2    3    4    5    6    7    8   ...
//          +----+----+----+----+----+----+----+----+----+---
//          |  masked CRC32C    | length  |type| payload ...
//          +----+----+----+----+----+----+----+----+----+---
//            4 bytes, LE        2 b, LE   1 b   `length` bytes
//
//   bytes 0-3  masked CRC32C of (type byte || payload). Little-endian.
//              Masked, not raw -- see crc32c.h for why that matters.
//   bytes 4-5  payload length, little-endian uint16. Two bytes is enough
//              because a payload can never exceed 32768 - 7 = 32761 bytes,
//              which fits in 16 bits with room to spare. Fixed width rather
//              than a varint because the reader must know where the payload
//              ends *before* it can trust anything, and a varint length would
//              itself need validating first.
//   byte  6    record type, one of the enum values below.
//
// ============================================================================
// WHY BLOCKS AT ALL -- the resync property
// ============================================================================
// Nothing forces records into fixed-size containers; a plain stream of
// length-prefixed records would be simpler to write. Blocks exist for exactly
// one reason: RECOVERY FROM CORRUPTION IN THE MIDDLE OF A FILE.
//
// In a pure stream, one corrupted length field leaves the reader with no way
// to find the next record -- it has lost framing and every subsequent byte is
// garbage, so a single bad sector costs you the entire remaining log.
//
// With blocks, record boundaries are known to be at block boundaries at least
// every 32 KiB. A reader that hits a bad checksum can skip to the start of the
// next 32 KiB block and resume with confidence, losing at most one block.
// That is what turns "the log is unreadable" into "we lost 32 KiB".
//
// The cost is fragmentation: a record that does not fit in the space left in
// the current block gets split, which is what kFirstType/kMiddleType/kLastType
// are for. A record of 100 KiB becomes FIRST + MIDDLE + MIDDLE + LAST.
//
// ============================================================================
// WHY 32 KiB
// ============================================================================
// It is a tradeoff between two wastes:
//   - Padding. The leftover under 7 bytes at the end of a block is zero-filled
//     and thrown away. Smaller blocks mean more boundaries, so more padding.
//   - Loss granularity. One corruption event costs a whole block, so larger
//     blocks lose more data per event.
// 32 KiB is also a comfortable multiple of a 4 KiB page, so a block read is
// 8 whole pages and never straddles an extra one needlessly. LevelDB and
// RocksDB both use 32 KiB; there is no deep magic, it is simply a good spot.
//
// ============================================================================
// WHAT A CRASH LOOKS LIKE IN THIS FORMAT
// ============================================================================
// Power is lost halfway through writing a record. Three possible outcomes,
// and the format survives all three:
//
//   1. The header never reached the disk. The file ends at the previous
//      record. The reader sees EOF. Clean.
//   2. The header landed, the payload did not (or landed partially). The
//      reader sees a header whose declared length runs past end of file. At
//      EOF that is treated as a truncated final record, not corruption --
//      the write was never acknowledged, so dropping it is correct.
//   3. Everything landed except some bytes in the middle were never written
//      and read back as zeros. The checksum fails. The reader drops the
//      record and resyncs at the next block.
//
// The invariant that makes this safe: a write is acknowledged to the caller
// ONLY after fsync returns. Anything a crash can destroy was, by definition,
// never acknowledged.
#pragma once

#include <cstddef>

namespace lsm::log {

enum RecordType {
  // Padding / never written deliberately. A reader that sees a type-0 header
  // with length 0 is looking at zero-filled space, which is what the tail of
  // a block and a freshly allocated-but-unwritten region both look like.
  kZeroType = 0,

  // A complete record, entirely inside one block. The common case.
  kFullType = 1,

  // The first fragment of a record that had to be split.
  kFirstType = 2,
  // A middle fragment: this record spans at least three blocks.
  kMiddleType = 3,
  // The final fragment.
  kLastType = 4,
};

static constexpr int kMaxRecordType = kLastType;

static constexpr size_t kBlockSize = 32768;

// 4-byte CRC + 2-byte length + 1-byte type.
static constexpr size_t kHeaderSize = 4 + 2 + 1;

// The most payload that can live in one physical record.
static constexpr size_t kMaxPayloadSize = kBlockSize - kHeaderSize;

}  // namespace lsm::log
