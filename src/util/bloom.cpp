#include "util/bloom.h"

#include <cmath>
#include <cstring>

#include "util/hash.h"

namespace lsm {
namespace {

uint32_t BloomHash(const Slice& key) {
  // A fixed arbitrary seed. It only has to differ from seeds used elsewhere
  // so that two structures hashing the same keys do not correlate.
  return Hash(key.data(), key.size(), 0xbc9f1d34);
}

}  // namespace

BloomFilterPolicy::BloomFilterPolicy(int bits_per_key)
    : bits_per_key_(static_cast<size_t>(bits_per_key < 1 ? 1 : bits_per_key)) {
  // k = bits_per_key * ln(2), the optimum derived in the header.
  // 0.69 is ln(2) to two places; the extra precision would not change the
  // rounded integer for any sane bits_per_key.
  size_t k = static_cast<size_t>(static_cast<double>(bits_per_key_) * 0.69);
  if (k < 1) k = 1;
  // Cap at 30. Beyond that the filter is slower to probe without being
  // meaningfully more accurate, and a pathological bits_per_key should not be
  // able to make every lookup walk hundreds of bits.
  if (k > 30) k = 30;
  k_ = k;
}

double BloomFilterPolicy::ExpectedFalsePositiveRate() const {
  // p = (1 - e^(-k/bits_per_key))^k, which is (1 - e^(-kn/m))^k with m/n
  // substituted in. Depends only on the ratio, not on the key count.
  const double exponent = -static_cast<double>(k_) / static_cast<double>(bits_per_key_);
  return std::pow(1.0 - std::exp(exponent), static_cast<double>(k_));
}

void BloomFilterPolicy::CreateFilter(const Slice* keys, int n, std::string* dst) const {
  size_t bits = static_cast<size_t>(n) * bits_per_key_;

  // A very small filter has a disproportionately high false positive rate,
  // because the rounding up to a whole byte and the clustering of a handful of
  // keys both hurt. 64 bits is cheap insurance and costs 8 bytes.
  if (bits < 64) bits = 64;

  const size_t bytes = (bits + 7) / 8;
  bits = bytes * 8;  // use the rounding-up slack rather than wasting it

  const size_t init_size = dst->size();
  dst->resize(init_size + bytes, 0);

  // The number of probes is stored in the LAST byte of the filter, not held
  // in the reader's configuration. That is a format decision with a real
  // payoff: a file written with 10 bits per key stays readable by a build
  // configured for 16, because the filter carries the parameter it was built
  // with. Without it, changing the default would silently invalidate every
  // existing file.
  dst->push_back(static_cast<char>(k_));

  char* array = dst->data() + init_size;
  for (int i = 0; i < n; i++) {
    // Double hashing: one hash, then a rotation of it as the stride.
    // Rotating rather than shifting keeps all 32 bits in play, so delta is
    // never zero -- a zero stride would make all k probes hit one bit and
    // collapse the filter's accuracy to that of k = 1.
    uint32_t h = BloomHash(keys[i]);
    const uint32_t delta = (h >> 17) | (h << 15);  // rotate right by 17
    for (size_t j = 0; j < k_; j++) {
      const uint32_t bitpos = h % bits;
      array[bitpos / 8] = static_cast<char>(array[bitpos / 8] |
                                            (1 << (bitpos % 8)));
      h += delta;
    }
  }
}

bool BloomFilterPolicy::KeyMayMatch(const Slice& key, const Slice& bloom_filter) const {
  const size_t len = bloom_filter.size();
  // Under 2 bytes cannot even hold one byte of bits plus the probe count.
  if (len < 2) return false;

  const char* array = bloom_filter.data();
  const size_t bits = (len - 1) * 8;

  // Read k from the filter itself, not from this policy object.
  const size_t k = static_cast<unsigned char>(array[len - 1]);
  if (k > 30) {
    // Reserved for future encodings. Returning TRUE (not false) is the only
    // safe answer: "maybe present" costs a wasted disk read, while "definitely
    // absent" from a filter we cannot interpret would skip a file that holds
    // the key, which is data loss. When in doubt, always say maybe.
    return true;
  }

  uint32_t h = BloomHash(key);
  const uint32_t delta = (h >> 17) | (h << 15);
  for (size_t j = 0; j < k; j++) {
    const uint32_t bitpos = h % bits;
    if ((array[bitpos / 8] & (1 << (bitpos % 8))) == 0) {
      return false;  // definitely absent
    }
    h += delta;
  }
  return true;  // probably present
}

}  // namespace lsm
