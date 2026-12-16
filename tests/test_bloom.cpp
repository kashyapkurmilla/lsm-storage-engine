#include "util/bloom.h"

#include <cstdio>
#include <string>
#include <vector>

#include "testing.h"
#include "util/coding.h"

namespace lsm {
namespace {

// Keys as 4-byte big-endian-ish integers, so the key space is dense and
// adjacent keys differ in only a few bits -- the hardest case for a hash.
std::string NumKey(int i) {
  char buf[4];
  EncodeFixed32(buf, static_cast<uint32_t>(i));
  return std::string(buf, sizeof(buf));
}

struct Filter {
  std::string data;
  const BloomFilterPolicy* policy;

  bool Matches(const Slice& key) const { return policy->KeyMayMatch(key, Slice(data)); }
};

Filter Build(const BloomFilterPolicy& policy, const std::vector<std::string>& keys) {
  std::vector<Slice> slices;
  slices.reserve(keys.size());
  for (const auto& k : keys) slices.emplace_back(k);
  Filter f;
  f.policy = &policy;
  policy.CreateFilter(slices.data(), static_cast<int>(slices.size()), &f.data);
  return f;
}

}  // namespace

LSM_TEST(EmptyFilterRejectsEverything) {
  const BloomFilterPolicy policy(10);
  const Filter f = Build(policy, {});
  // Nothing was inserted, so every probe must be a confident no. A filter that
  // said "maybe" here would make the whole structure useless on empty files.
  ASSERT_FALSE(f.Matches(Slice("hello")));
  ASSERT_FALSE(f.Matches(Slice("world")));
}

LSM_TEST(SmallFilterMatchesWhatWasInserted) {
  const BloomFilterPolicy policy(10);
  const Filter f = Build(policy, {"hello", "world"});
  ASSERT_TRUE(f.Matches(Slice("hello")));
  ASSERT_TRUE(f.Matches(Slice("world")));
  ASSERT_FALSE(f.Matches(Slice("x")));
  ASSERT_FALSE(f.Matches(Slice("foo")));
}

LSM_TEST(NoFalseNegativesEver) {
  // THE correctness property, and the only one that is absolute. A false
  // positive costs a wasted disk read; a false negative would make the engine
  // report "not found" for data it is storing. There is no acceptable rate of
  // false negatives, so this is tested exhaustively rather than statistically.
  for (int bits : {1, 2, 4, 8, 10, 16, 20, 100}) {
    const BloomFilterPolicy policy(bits);
    for (int n : {1, 2, 10, 100, 1000, 10000}) {
      std::vector<std::string> keys;
      keys.reserve(static_cast<size_t>(n));
      for (int i = 0; i < n; i++) keys.push_back(NumKey(i));
      const Filter f = Build(policy, keys);
      for (int i = 0; i < n; i++) {
        if (!f.Matches(Slice(keys[i]))) {
          LSM_FAIL("FALSE NEGATIVE at bits=" + std::to_string(bits) +
                   " n=" + std::to_string(n) + " key=" + std::to_string(i));
        }
      }
    }
  }
}

LSM_TEST(ProbeCountFollowsTheOptimum) {
  // k = bits_per_key * ln(2), rounded down. Getting this wrong does not break
  // correctness -- it just quietly costs accuracy or speed.
  ASSERT_EQ(BloomFilterPolicy(1).num_probes(), 1);    // floored up to 1
  ASSERT_EQ(BloomFilterPolicy(4).num_probes(), 2);    // 4 * 0.69 = 2.76
  ASSERT_EQ(BloomFilterPolicy(10).num_probes(), 6);   // 10 * 0.69 = 6.9
  ASSERT_EQ(BloomFilterPolicy(16).num_probes(), 11);  // 16 * 0.69 = 11.04
  // Capped so a pathological configuration cannot make every lookup walk
  // hundreds of bits for no accuracy gain.
  ASSERT_EQ(BloomFilterPolicy(1000).num_probes(), 30);
}

LSM_TEST(MeasuredFalsePositiveRateMatchesTheory) {
  // Build a filter over 10,000 keys, then probe 10,000 keys that were
  // definitely NOT inserted and count how many come back "maybe".
  //
  // This is the test that turns the formula in bloom.h from an assertion into
  // a measurement. If double hashing were a bad approximation for independent
  // hashes, or the hash were poorly distributed, or delta could be zero, the
  // measured rate would blow past the prediction and this would catch it.
  constexpr int kNumKeys = 10000;

  std::printf("         %-12s %8s %10s %10s\n", "bits/key", "probes", "predicted", "measured");
  for (int bits : {4, 8, 10, 16}) {
    const BloomFilterPolicy policy(bits);

    std::vector<std::string> keys;
    keys.reserve(kNumKeys);
    for (int i = 0; i < kNumKeys; i++) keys.push_back(NumKey(i));
    const Filter f = Build(policy, keys);

    int false_positives = 0;
    for (int i = 0; i < kNumKeys; i++) {
      // Keys 1,000,000 upward were never inserted.
      if (f.Matches(Slice(NumKey(i + 1000000)))) false_positives++;
    }
    const double measured = static_cast<double>(false_positives) / kNumKeys;
    const double predicted = policy.ExpectedFalsePositiveRate();

    std::printf("         %-12d %8d %9.3f%% %9.3f%%\n", bits, policy.num_probes(),
                predicted * 100.0, measured * 100.0);

    // Allow a generous band: the prediction is asymptotic, double hashing is
    // an approximation, and 10,000 samples of a 0.05% event is a small count.
    // A tight bound here would be a flaky test; the point is to catch an
    // implementation that is wrong by an order of magnitude, not to validate
    // the third decimal place.
    if (measured > predicted * 3.0 + 0.005) {
      LSM_FAIL("false positive rate far above prediction at bits=" +
               std::to_string(bits) + ": measured " + std::to_string(measured) +
               " vs predicted " + std::to_string(predicted));
    }
  }
}

LSM_TEST(MoreBitsPerKeyMeansFewerFalsePositives) {
  // The monotonicity the tuning table depends on. If this failed, the
  // bits-per-key knob would not mean what the documentation says it means.
  constexpr int kNumKeys = 5000;
  std::vector<std::string> keys;
  for (int i = 0; i < kNumKeys; i++) keys.push_back(NumKey(i));

  double previous_rate = 1.0;
  for (int bits : {2, 4, 8, 16}) {
    const BloomFilterPolicy policy(bits);
    const Filter f = Build(policy, keys);
    int fp = 0;
    for (int i = 0; i < kNumKeys; i++) {
      if (f.Matches(Slice(NumKey(i + 1000000)))) fp++;
    }
    const double rate = static_cast<double>(fp) / kNumKeys;
    ASSERT_TRUE(rate <= previous_rate);
    previous_rate = rate;
  }
}

LSM_TEST(FilterSizeIsProportionalToKeysAndBits) {
  std::vector<std::string> keys;
  for (int i = 0; i < 1000; i++) keys.push_back(NumKey(i));

  const Filter f10 = Build(BloomFilterPolicy(10), keys);
  // 1000 keys * 10 bits = 10000 bits = 1250 bytes, plus the trailing probe
  // count byte.
  ASSERT_EQ(f10.data.size(), 1251u);

  const Filter f20 = Build(BloomFilterPolicy(20), keys);
  ASSERT_EQ(f20.data.size(), 2501u);
}

LSM_TEST(TinyFiltersAreFloored) {
  // Below 64 bits the rate degrades disproportionately, so CreateFilter floors
  // the size. 8 bytes is cheap insurance.
  const BloomFilterPolicy policy(10);
  const Filter f = Build(policy, {"only"});
  ASSERT_EQ(f.data.size(), 9u);  // 8 bytes of bits + 1 probe-count byte
  ASSERT_TRUE(f.Matches(Slice("only")));
}

LSM_TEST(ProbeCountIsReadFromTheFilterNotThePolicy) {
  // A file written with 10 bits per key must stay readable by a build
  // configured for 16. The probe count lives in the filter's last byte
  // precisely so that changing the default does not invalidate existing files.
  std::vector<std::string> keys;
  for (int i = 0; i < 500; i++) keys.push_back(NumKey(i));

  const BloomFilterPolicy writer_policy(10);
  Filter f = Build(writer_policy, keys);
  ASSERT_EQ(static_cast<int>(static_cast<unsigned char>(f.data.back())),
            writer_policy.num_probes());

  // Probe it with a DIFFERENTLY configured policy. No false negatives allowed.
  const BloomFilterPolicy reader_policy(16);
  for (const auto& k : keys) {
    ASSERT_TRUE(reader_policy.KeyMayMatch(Slice(k), Slice(f.data)));
  }
}

LSM_TEST(UnknownProbeCountIsTreatedAsMaybe) {
  // A filter claiming more probes than we understand -- a future format, or
  // corruption. The only safe answer is "maybe present": saying "definitely
  // absent" from a filter we cannot interpret would skip a file that holds the
  // key, which is data loss.
  const BloomFilterPolicy policy(10);
  std::string f(16, '\0');
  f.push_back(static_cast<char>(200));  // nonsense probe count
  ASSERT_TRUE(policy.KeyMayMatch(Slice("anything"), Slice(f)));
}

LSM_TEST(TruncatedFilterIsRejectedSafely) {
  const BloomFilterPolicy policy(10);
  ASSERT_FALSE(policy.KeyMayMatch(Slice("k"), Slice("")));
  ASSERT_FALSE(policy.KeyMayMatch(Slice("k"), Slice("x")));
}

}  // namespace lsm

LSM_TEST_MAIN("test_bloom")
