#include "util/hash.h"

#include "util/coding.h"

namespace lsm {

uint32_t Hash(const char* data, size_t n, uint32_t seed) {
  // Similar to Murmur hash.
  constexpr uint32_t m = 0xc6a4a793;
  constexpr uint32_t r = 24;
  const char* limit = data + n;

  // Seeding with the length means two keys of different lengths that share a
  // prefix start from different states, instead of only diverging where they
  // differ.
  uint32_t h = seed ^ (static_cast<uint32_t>(n) * m);

  // Four bytes at a time. DecodeFixed32 rather than a cast, for the alignment
  // and strict-aliasing reasons set out in coding.h -- keys are arbitrary
  // offsets into a buffer and are almost never 4-byte aligned.
  while (data + 4 <= limit) {
    const uint32_t w = DecodeFixed32(data);
    data += 4;
    h += w;
    h *= m;
    h ^= (h >> 16);
  }

  // Tail. The fallthroughs are deliberate: each case folds in one more byte
  // and then continues into the next, so 3 bytes does all three additions.
  switch (limit - data) {
    case 3:
      h += static_cast<uint32_t>(static_cast<unsigned char>(data[2])) << 16;
      [[fallthrough]];
    case 2:
      h += static_cast<uint32_t>(static_cast<unsigned char>(data[1])) << 8;
      [[fallthrough]];
    case 1:
      h += static_cast<uint32_t>(static_cast<unsigned char>(data[0]));
      h *= m;
      h ^= (h >> r);
      break;
    default:
      break;
  }
  return h;
}

}  // namespace lsm
