// bloom.h -- the structure that stops the read path from being hopeless.
//
// ============================================================================
// THE PROBLEM IT SOLVES
// ============================================================================
// In an LSM tree a key can be in the memtable or in ANY sorted file on disk.
// With 20 files, a naive `get` for a key that does not exist reads 20 files
// before it can say "not found" -- and "not found" is a very common answer in
// real workloads (every INSERT that must check uniqueness, every cache miss,
// every lookup of a key that was never written).
//
// A bloom filter answers one question extremely cheaply:
//
//     "Is this key DEFINITELY NOT in this file?"
//
// When the answer is yes, the file is skipped without a single disk read. At
// 10 bits per key the filter is about 1.25 bytes per key -- a 1 GB SSTable
// holding 10 million keys needs roughly 12 MB of filter, which lives in memory
// comfortably. Twenty files become one or two reads instead of twenty.
//
// ============================================================================
// HOW IT WORKS
// ============================================================================
// An array of m bits, all zero. To insert a key, hash it k different ways and
// set those k bits. To query, hash the same k ways and check them: if ANY is
// zero the key was definitely never inserted; if all are one, it is probably
// present.
//
//   insert("cat")  -> bits 3, 11, 20      m = 24, k = 3
//   insert("dog")  -> bits 7, 11, 22
//
//   0 0 0 1 0 0 0 1 0 0 0 1 0 0 0 0 0 0 0 0 1 0 1 0
//         ^     ^     ^                   ^   ^
//        cat   dog  both                 cat dog
//
//   query("cow") -> bits 3, 7, 22 -> all set -> "maybe"   <- FALSE POSITIVE
//   query("emu") -> bits 1, 9, 15 -> bit 1 clear -> "NO"  <- certain
//
// ============================================================================
// THE ASYMMETRY THAT MAKES IT SAFE
// ============================================================================
// FALSE POSITIVES ARE POSSIBLE. FALSE NEGATIVES ARE NOT.
//
// This is not a tuning detail, it is the correctness argument. A false
// positive costs one wasted disk read: we open the file, search it, find
// nothing, and move on. The answer is still right. A false negative would
// mean skipping a file that genuinely holds the key, and the engine would
// report "not found" for data it is storing -- silent data loss.
//
// The structure cannot produce a false negative, because insertion only ever
// sets bits and never clears them. If a key was inserted, its k bits are set,
// and nothing can unset them. That is why a bloom filter is safe to put on
// the read path of a storage engine at all.
//
// It is also why DELETION IS IMPOSSIBLE. Clearing a key's bits could clear a
// bit another key relies on, creating exactly the false negative we cannot
// tolerate. An LSM tree does not need deletion anyway: filters are built once
// per immutable file and discarded with it.
//
// ============================================================================
// THE MATH, AND WHERE 10 BITS PER KEY COMES FROM
// ============================================================================
// With n keys in m bits and k hash functions, the probability a particular bit
// is still zero after all insertions is (1 - 1/m)^(kn) ~= e^(-kn/m). So the
// probability that all k probed bits are set -- the false positive rate -- is
//
//     p ~= (1 - e^(-kn/m))^k
//
// Differentiating with respect to k gives the optimum:
//
//     k_opt = (m/n) * ln 2 ~= 0.693 * bits_per_key
//
// and substituting it back gives p ~= 0.6185^(m/n). So:
//
//     bits/key |  k  | false positive rate | bytes per 1M keys
//     ---------|-----|---------------------|------------------
//          4   |  2  |        14.7%        |      500 KB
//          8   |  5  |         2.1%        |      1.0 MB
//         10   |  6  |         0.82%       |      1.25 MB     <- our default
//         16   | 11  |         0.05%       |      2.0 MB
//         20   | 13  |         0.01%       |      2.5 MB
//
// Ten is the usual default because the curve is knee-shaped there: going
// 4 -> 10 buys an 18x reduction in false positives for 6 bits, while going
// 10 -> 16 buys 16x for another 6 bits but the absolute saving (0.82% -> 0.05%)
// no longer changes how many disk reads you do. Past that point you are
// spending memory to avoid reads you were barely doing.
//
// Note what is NOT in that table: the number of keys. The rate depends only on
// the RATIO m/n, so a filter sized at 10 bits per key has the same accuracy
// whether the file holds a thousand keys or a billion.
//
// ============================================================================
// DOUBLE HASHING -- why there are not really k hash functions
// ============================================================================
// Computing 6 independent hashes per key would cost 6x. Instead we compute one
// hash h and one derived delta, then walk:
//
//     bit_i = (h + i * delta) mod m
//
// Kirsch and Mitzenmacher (2006) proved that this "double hashing" scheme has
// asymptotically the same false positive rate as k truly independent hashes.
// So k probes cost one hash and k additions. The empirical check in
// test_bloom.cpp exists to confirm that the predicted rate actually holds for
// THIS implementation, rather than taking the theorem on faith.
#pragma once

#include <cstddef>
#include <string>

#include "lsm/slice.h"

namespace lsm {

class BloomFilterPolicy {
 public:
  // `bits_per_key` is the m/n ratio from the table above. k is derived from it.
  explicit BloomFilterPolicy(int bits_per_key);

  const char* Name() const { return "lsm.BuiltinBloomFilter"; }

  // Appends a filter covering keys[0..n-1] to *dst. Keys may repeat; the
  // filter is a set.
  void CreateFilter(const Slice* keys, int n, std::string* dst) const;

  // False means the key is DEFINITELY absent from the set the filter was
  // built over. True means "probably present" -- go and look.
  bool KeyMayMatch(const Slice& key, const Slice& filter) const;

  int bits_per_key() const { return static_cast<int>(bits_per_key_); }
  int num_probes() const { return static_cast<int>(k_); }

  // The predicted false positive rate for this configuration, from the
  // formula above. Used by the test to check theory against measurement.
  double ExpectedFalsePositiveRate() const;

 private:
  size_t bits_per_key_;
  size_t k_;
};

}  // namespace lsm
