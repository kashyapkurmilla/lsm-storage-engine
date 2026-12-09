// lsm_hexdump -- prints a write-ahead log file annotated field by field.
//
// This tool exists for learning and for debugging format bugs, which in a
// storage engine are the hardest kind. When recovery drops a record you want
// to look at the actual bytes and see why, not reason about what they should
// have been.
//
// Usage: lsm_hexdump <log_file> [--max-records N] [--no-hex]
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "db/log_format.h"
#include "lsm/slice.h"
#include "lsm/write_batch.h"
#include "util/coding.h"
#include "util/crc32c.h"
#include "util/env.h"

namespace {

const char* TypeName(unsigned int t) {
  switch (t) {
    case lsm::log::kZeroType:   return "ZERO";
    case lsm::log::kFullType:   return "FULL";
    case lsm::log::kFirstType:  return "FIRST";
    case lsm::log::kMiddleType: return "MIDDLE";
    case lsm::log::kLastType:   return "LAST";
    default:                    return "?????";
  }
}

// Classic hexdump: offset, 16 bytes of hex, then the printable rendering.
void HexDump(const char* data, size_t n, uint64_t base_offset, const char* indent,
             size_t max_bytes) {
  const size_t limit = (n < max_bytes) ? n : max_bytes;
  for (size_t i = 0; i < limit; i += 16) {
    std::printf("%s%08llx  ", indent, static_cast<unsigned long long>(base_offset + i));
    for (size_t j = 0; j < 16; j++) {
      if (i + j < limit) {
        std::printf("%02x ", static_cast<unsigned char>(data[i + j]));
      } else {
        std::printf("   ");
      }
      if (j == 7) std::printf(" ");
    }
    std::printf(" |");
    for (size_t j = 0; j < 16 && i + j < limit; j++) {
      const unsigned char c = static_cast<unsigned char>(data[i + j]);
      std::printf("%c", (c >= 32 && c < 127) ? c : '.');
    }
    std::printf("|\n");
  }
  if (limit < n) {
    std::printf("%s... %zu more bytes\n", indent, n - limit);
  }
}

// Decodes a WriteBatch payload and prints its operations. This is the layer
// above the log: the log does not know or care what is inside a record, which
// is exactly why the two are separate files in this codebase.
void DumpBatch(const lsm::Slice& payload) {
  if (payload.size() < 12) {
    std::printf("      payload is too short to be a WriteBatch\n");
    return;
  }
  const uint64_t seq = lsm::DecodeFixed64(payload.data());
  const uint32_t count = lsm::DecodeFixed32(payload.data() + 8);
  std::printf("      WriteBatch header: sequence=%llu count=%u\n",
              static_cast<unsigned long long>(seq), count);

  lsm::Slice in(payload.data() + 12, payload.size() - 12);
  uint32_t shown = 0;
  uint64_t s = seq;
  while (!in.empty() && shown < 8) {
    const unsigned char tag = static_cast<unsigned char>(in[0]);
    in.remove_prefix(1);
    lsm::Slice key, value;
    if (tag == lsm::kTypeValue) {
      if (!lsm::GetLengthPrefixedSlice(&in, &key) ||
          !lsm::GetLengthPrefixedSlice(&in, &value)) {
        std::printf("      [malformed PUT entry]\n");
        return;
      }
      std::printf("        seq=%-6llu PUT    key=%-28s value=%zu bytes\n",
                  static_cast<unsigned long long>(s),
                  ("\"" + key.ToString() + "\"").c_str(), value.size());
    } else if (tag == lsm::kTypeDeletion) {
      if (!lsm::GetLengthPrefixedSlice(&in, &key)) {
        std::printf("      [malformed DELETE entry]\n");
        return;
      }
      std::printf("        seq=%-6llu DELETE key=%-28s (tombstone)\n",
                  static_cast<unsigned long long>(s),
                  ("\"" + key.ToString() + "\"").c_str());
    } else {
      std::printf("        [unknown tag 0x%02x]\n", tag);
      return;
    }
    s++;
    shown++;
  }
  if (!in.empty()) {
    std::printf("        ... %u more operations\n", count - shown);
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr,
                 "usage: %s <log_file> [--max-records N] [--no-hex]\n"
                 "\nPrints a write-ahead log annotated field by field.\n",
                 argv[0]);
    return 2;
  }
  const std::string path = argv[1];
  long max_records = 20;
  bool show_hex = true;
  for (int i = 2; i < argc; i++) {
    if (std::strcmp(argv[i], "--max-records") == 0 && i + 1 < argc) {
      max_records = std::atol(argv[++i]);
    } else if (std::strcmp(argv[i], "--no-hex") == 0) {
      show_hex = false;
    }
  }

  // Read the whole file. Fine for a diagnostic tool; a log is bounded by the
  // flush threshold in any real configuration.
  std::unique_ptr<lsm::SequentialFile> file;
  lsm::Status s = lsm::SequentialFile::Open(path, &file);
  if (!s.ok()) {
    std::fprintf(stderr, "%s\n", s.ToString().c_str());
    return 1;
  }
  std::string contents;
  {
    std::vector<char> buf(1 << 16);
    while (true) {
      lsm::Slice chunk;
      s = file->Read(buf.size(), &chunk, buf.data());
      if (!s.ok()) {
        std::fprintf(stderr, "%s\n", s.ToString().c_str());
        return 1;
      }
      if (chunk.empty()) break;
      contents.append(chunk.data(), chunk.size());
    }
  }

  std::printf("file:        %s\n", path.c_str());
  std::printf("size:        %zu bytes\n", contents.size());
  std::printf("block size:  %zu bytes -> %zu block(s)\n", lsm::log::kBlockSize,
              (contents.size() + lsm::log::kBlockSize - 1) / lsm::log::kBlockSize);
  std::printf("header size: %zu bytes (4 crc + 2 length + 1 type)\n\n",
              lsm::log::kHeaderSize);

  long records = 0;
  uint64_t offset = 0;
  size_t block_index = 0;

  while (offset < contents.size() && records < max_records) {
    const uint64_t block_start = static_cast<uint64_t>(block_index) * lsm::log::kBlockSize;
    const uint64_t block_end =
        std::min<uint64_t>(block_start + lsm::log::kBlockSize, contents.size());

    std::printf("== BLOCK %zu  [0x%08llx .. 0x%08llx)\n", block_index,
                static_cast<unsigned long long>(block_start),
                static_cast<unsigned long long>(block_end));

    offset = block_start;
    while (offset + lsm::log::kHeaderSize <= block_end && records < max_records) {
      const char* header = contents.data() + offset;
      const uint32_t stored_masked = lsm::DecodeFixed32(header);
      const uint32_t length = static_cast<uint32_t>(static_cast<unsigned char>(header[4])) |
                              (static_cast<uint32_t>(static_cast<unsigned char>(header[5])) << 8);
      const unsigned int type = static_cast<unsigned char>(header[6]);

      if (type == lsm::log::kZeroType && length == 0) {
        std::printf("   0x%08llx  PADDING: %llu zero byte(s) to the end of the block\n",
                    static_cast<unsigned long long>(offset),
                    static_cast<unsigned long long>(block_end - offset));
        break;
      }

      std::printf("   0x%08llx  header\n", static_cast<unsigned long long>(offset));
      std::printf("      +0  crc32c (masked) = 0x%08x", stored_masked);

      if (offset + lsm::log::kHeaderSize + length <= block_end) {
        const uint32_t expect = lsm::crc32c::Unmask(stored_masked);
        const uint32_t actual = lsm::crc32c::Value(header + 6, 1 + length);
        std::printf("  -> unmasked 0x%08x, recomputed 0x%08x  [%s]\n", expect, actual,
                    (expect == actual) ? "OK" : "MISMATCH -- record would be DROPPED");
      } else {
        std::printf("  (payload runs past the block/file end: TRUNCATED)\n");
      }
      std::printf("      +4  length = %u bytes\n", length);
      std::printf("      +6  type   = %u (%s)\n", type, TypeName(type));

      if (offset + lsm::log::kHeaderSize + length > block_end) {
        std::printf("      payload incomplete -- this is what a crash mid-write looks like\n\n");
        offset = block_end;
        break;
      }

      const lsm::Slice payload(header + lsm::log::kHeaderSize, length);
      if (type == lsm::log::kFullType || type == lsm::log::kFirstType) {
        DumpBatch(payload);
      } else {
        std::printf("      (continuation fragment: not a batch header)\n");
      }
      if (show_hex) {
        HexDump(payload.data(), payload.size(),
                offset + lsm::log::kHeaderSize, "      ", 64);
      }
      std::printf("\n");

      offset += lsm::log::kHeaderSize + length;
      records++;
    }

    block_index++;
    if (block_start + lsm::log::kBlockSize >= contents.size()) break;
  }

  if (records >= max_records) {
    std::printf("(stopped after %ld records; use --max-records to see more)\n", max_records);
  }
  return 0;
}
