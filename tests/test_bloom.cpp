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

// Builds a filter over `keys` into caller-owned storage.
//
// Deliberately an out-parameter rather than a returned struct. The earlier
// version returned a small struct bundling a std::string with a borrowed
// pointer to the policy, built from braced-list vector temporaries at the call
// sites -- which is both a lifetime hazard waiting to happen and, on GCC 15 at
// -O2, a -Wfree-nonheap-object false positive raised inside libstdc++'s
// inlined vector destructor. The caller owning its own keys and its own filter
// bytes is clearer regardless of the compiler.
void BuildFilter(const BloomFilterPolicy& policy, const std::vector<std::string>& keys,
                 std::string* out) {
  std::vector<Slice> slices;
  slices.reserve(keys.size());
  for (const std::string& k : keys) slices.emplace_back(k);
  out->clear();
  policy.CreateFilter(slices.data(), static_cast<int>(slices.size()), out);
}

// Convenience for the dense-integer-key tests.
std::vector<std::string> NumKeys(int first, int count) {
  std::vector<std::string> keys;
  keys.reserve(static_cast<size_t>(count));
  for (int i = 0; i < count; i++) keys.push_back(NumKey(first + i));
  return keys;
}

}  // namespace

LSM_TEST(EmptyFilterRejectsEverything) {
  const BloomFilterPolicy policy(10);
  const std::vector<std::string> no_keys;
  std::string filter;
  BuildFilter(policy, no_keys, &filter);
  // Nothing was inserted, so every probe must be a confident no. A filter that
  // said "maybe" here would make the whole structure useless on empty files.
  ASSERT_FALSE(policy.KeyMayMatch(Slice("hello"), Slice(filter)));
  ASSERT_FALSE(policy.KeyMayMatch(Slice("world"), Slice(filter)));
}

LSM_TEST(SmallFilterMatchesWhatWasInserted) {
  const BloomFilterPolicy policy(10);
  std::vector<std::string> keys;
  keys.push_back("hello");
  keys.push_back("world");
  std::string filter;
  BuildFilter(policy, keys, &filter);
  ASSERT_TRUE(policy.KeyMayMatch(Slice("hello"), Slice(filter)));
  ASSERT_TRUE(policy.KeyMayMatch(Slice("world"), Slice(filter)));
  ASSERT_FALSE(policy.KeyMayMatch(Slice("x"), Slice(filter)));
  ASSERT_FALSE(policy.KeyMayMatch(Slice("foo"), Slice(filter)));
}

LSM_TEST(NoFalseNegativesEver) {
  // THE correctness property, and the only one that is absolute. A false
  // positive costs a wasted disk read; a false negative would make the engine
  // report "not found" for data it is storing. There is no acceptable rate of
  // false negatives, so this is tested exhaustively rather than statistically.
  for (int bits : {1, 2, 4, 8, 10, 16, 20, 100}) {
    const BloomFilterPolicy policy(bits);
    for (int n : {1, 2, 10, 100, 1000, 10000}) {
      const std::vector<std::string> keys = NumKeys(0, n);
      std::string filter;
      BuildFilter(policy, keys, &filter);
      for (int i = 0; i < n; i++) {
        if (!policy.KeyMayMatch(Slice(keys[i]), Slice(filter))) {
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

    const std::vector<std::string> keys = NumKeys(0, kNumKeys);
    std::string filter;
    BuildFilter(policy, keys, &filter);

    int false_positives = 0;
    for (int i = 0; i < kNumKeys; i++) {
      // Keys 1,000,000 upward were never inserted.
      const std::string probe = NumKey(i + 1000000);
      if (policy.KeyMayMatch(Slice(probe), Slice(filter))) false_positives++;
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
  const std::vector<std::string> keys = NumKeys(0, kNumKeys);

  double previous_rate = 1.0;
  for (int bits : {2, 4, 8, 16}) {
    const BloomFilterPolicy policy(bits);
    std::string filter;
    BuildFilter(policy, keys, &filter);
    int fp = 0;
    for (int i = 0; i < kNumKeys; i++) {
      const std::string probe = NumKey(i + 1000000);
      if (policy.KeyMayMatch(Slice(probe), Slice(filter))) fp++;
    }
    const double rate = static_cast<double>(fp) / kNumKeys;
    ASSERT_TRUE(rate <= previous_rate);
    previous_rate = rate;
  }
}

LSM_TEST(FilterSizeIsProportionalToKeysAndBits) {
  const std::vector<std::string> keys = NumKeys(0, 1000);

  const BloomFilterPolicy policy10(10);
  std::string f10;
  BuildFilter(policy10, keys, &f10);
  // 1000 keys * 10 bits = 10000 bits = 1250 bytes, plus the trailing probe
  // count byte.
  ASSERT_EQ(f10.size(), 1251u);

  const BloomFilterPolicy policy20(20);
  std::string f20;
  BuildFilter(policy20, keys, &f20);
  ASSERT_EQ(f20.size(), 2501u);
}

LSM_TEST(TinyFiltersAreFloored) {
  // Below 64 bits the rate degrades disproportionately, so CreateFilter floors
  // the size. 8 bytes is cheap insurance.
  const BloomFilterPolicy policy(10);
  std::vector<std::string> keys;
  keys.push_back("only");
  std::string filter;
  BuildFilter(policy, keys, &filter);
  ASSERT_EQ(filter.size(), 9u);  // 8 bytes of bits + 1 probe-count byte
  ASSERT_TRUE(policy.KeyMayMatch(Slice("only"), Slice(filter)));
}

LSM_TEST(ProbeCountIsReadFromTheFilterNotThePolicy) {
  // A file written with 10 bits per key must stay readable by a build
  // configured for 16. The probe count lives in the filter's last byte
  // precisely so that changing the default does not invalidate existing files.
  const std::vector<std::string> keys = NumKeys(0, 500);

  const BloomFilterPolicy writer_policy(10);
  std::string filter;
  BuildFilter(writer_policy, keys, &filter);
  ASSERT_EQ(static_cast<int>(static_cast<unsigned char>(filter.back())),
            writer_policy.num_probes());

  // Probe it with a DIFFERENTLY configured policy. No false negatives allowed.
  const BloomFilterPolicy reader_policy(16);
  for (const std::string& k : keys) {
    ASSERT_TRUE(reader_policy.KeyMayMatch(Slice(k), Slice(filter)));
  }
}

LSM_TEST(UnknownProbeCountIsTreatedAsMaybe) {
  // A filter claiming more probes than we understand -- a future format, or
  // corruption. The only safe answer is "maybe present": saying "definitely
  // absent" from a filter we cannot interpret would skip a file that holds the
  // key, which is data loss.
  const BloomFilterPolicy policy(10);
  std::string filter(16, '\0');
  filter.push_back(static_cast<char>(200));  // nonsense probe count
  ASSERT_TRUE(policy.KeyMayMatch(Slice("anything"), Slice(filter)));
}

LSM_TEST(TruncatedFilterIsRejectedSafely) {
  const BloomFilterPolicy policy(10);
  ASSERT_FALSE(policy.KeyMayMatch(Slice("k"), Slice("")));
  ASSERT_FALSE(policy.KeyMayMatch(Slice("k"), Slice("x")));
}

}  // namespace lsm

LSM_TEST_MAIN("test_bloom")
