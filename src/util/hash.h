// hash.h -- a fast non-cryptographic hash, used by the bloom filter.
//
// This is a MurmurHash-style mixer. It is NOT cryptographic and must never be
// used where an adversary chooses the keys -- it is trivially collidable on
// purpose, in exchange for being a few instructions per 4 bytes.
//
// What a bloom filter actually needs from a hash is only that it spreads keys
// close to uniformly across the output range, so that the bits it sets are
// close to independent. Avalanche properties and collision resistance are
// irrelevant here; speed is not, because this runs once per key per filter
// probe and sits directly on the read path.
#pragma once

#include <cstddef>
#include <cstdint>

#include "lsm/slice.h"

namespace lsm {

uint32_t Hash(const char* data, size_t n, uint32_t seed);

inline uint32_t Hash(const Slice& s, uint32_t seed) {
  return Hash(s.data(), s.size(), seed);
}

}  // namespace lsm
