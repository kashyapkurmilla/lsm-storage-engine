#include "db/dbformat.h"

#include <algorithm>
#include <string>
#include <vector>

#include "testing.h"

namespace lsm {
namespace {

std::string IKey(const std::string& user_key, uint64_t seq, ValueType vt) {
  std::string encoded;
  AppendInternalKey(&encoded, ParsedInternalKey(user_key, seq, vt));
  return encoded;
}

const InternalKeyComparator kCmp{};

}  // namespace

LSM_TEST(InternalKeyRoundTrip) {
  const std::string encoded = IKey("hello", 47, kTypeValue);
  // user key + 8-byte tag
  ASSERT_EQ(encoded.size(), 13u);

  ParsedInternalKey decoded;
  ASSERT_TRUE(ParseInternalKey(Slice(encoded), &decoded));
  ASSERT_EQ(decoded.user_key.ToString(), std::string("hello"));
  ASSERT_EQ(decoded.sequence, 47u);
  ASSERT_EQ(static_cast<int>(decoded.type), static_cast<int>(kTypeValue));
}

LSM_TEST(TagLayoutIsSequenceShiftedWithTypeInLowByte) {
  // Pin the on-disk layout down explicitly: the type must be the LOW byte,
  // because that is what lets one 64-bit comparison order by sequence and
  // then by type. Swap the two and the comparator silently orders by type
  // first, which would be a catastrophic and very quiet bug.
  const std::string encoded = IKey("k", 47, kTypeValue);
  const uint64_t tag = ExtractTag(Slice(encoded));
  ASSERT_EQ(tag, (47ull << 8) | 0x01ull);
  ASSERT_EQ(static_cast<int>(static_cast<unsigned char>(encoded[1])), 0x01);  // type
  ASSERT_EQ(static_cast<int>(static_cast<unsigned char>(encoded[2])), 47);    // seq
}

LSM_TEST(ExtractorsAgreeWithParse) {
  const std::string encoded = IKey("user:42", 9001, kTypeDeletion);
  ASSERT_EQ(ExtractUserKey(Slice(encoded)).ToString(), std::string("user:42"));
  ASSERT_EQ(ExtractSequence(Slice(encoded)), 9001u);
  ASSERT_EQ(static_cast<int>(ExtractValueType(Slice(encoded))),
            static_cast<int>(kTypeDeletion));
}

LSM_TEST(ParseRejectsMalformedKeys) {
  ParsedInternalKey ignored;
  // Shorter than the 8-byte tag.
  ASSERT_FALSE(ParseInternalKey(Slice("short"), &ignored));
  ASSERT_FALSE(ParseInternalKey(Slice(""), &ignored));

  // A type byte we do not recognise. These bytes came off a disk; guessing
  // would mean guessing whether a key is visible.
  std::string bad = IKey("k", 5, kTypeValue);
  bad[bad.size() - 8] = static_cast<char>(0x7f);
  ASSERT_FALSE(ParseInternalKey(Slice(bad), &ignored));
}

LSM_TEST(UserKeysOrderAscending) {
  ASSERT_TRUE(kCmp.Compare(IKey("a", 1, kTypeValue), IKey("b", 1, kTypeValue)) < 0);
  ASSERT_TRUE(kCmp.Compare(IKey("b", 1, kTypeValue), IKey("a", 1, kTypeValue)) > 0);
  // A prefix sorts before what extends it, regardless of sequence numbers --
  // the user key comparison happens first and wins.
  ASSERT_TRUE(kCmp.Compare(IKey("ab", 1, kTypeValue), IKey("abc", 999, kTypeValue)) < 0);
}

LSM_TEST(EqualUserKeysOrderByDescendingSequence) {
  // THE central property. Newer versions must sort FIRST, so that seeking to
  // (key, max_sequence) lands on the newest one and a point lookup is a single
  // seek rather than a scan.
  ASSERT_TRUE(kCmp.Compare(IKey("k", 100, kTypeValue), IKey("k", 50, kTypeValue)) < 0);
  ASSERT_TRUE(kCmp.Compare(IKey("k", 50, kTypeValue), IKey("k", 100, kTypeValue)) > 0);
  ASSERT_TRUE(kCmp.Compare(IKey("k", 7, kTypeValue), IKey("k", 7, kTypeValue)) == 0);
}

LSM_TEST(AtEqualSequenceValueSortsBeforeDeletion) {
  // Our writer never emits two entries at one sequence, but leaving the case
  // undefined would make the comparator not a strict weak ordering, and an
  // undefined comparison inside a sorted container corrupts data silently.
  ASSERT_TRUE(kCmp.Compare(IKey("k", 5, kTypeValue), IKey("k", 5, kTypeDeletion)) < 0);
}

LSM_TEST(SortedOrderMatchesTheDocumentedLayout) {
  // Sort a mixed set and check it comes out exactly as docs/03 describes.
  std::vector<std::string> keys = {
      IKey("user:2", 15, kTypeValue),
      IKey("user:1", 10, kTypeValue),
      IKey("user:1", 30, kTypeDeletion),
      IKey("user:1", 20, kTypeValue),
  };
  std::sort(keys.begin(), keys.end(),
            [](const std::string& a, const std::string& b) {
              return kCmp.Compare(Slice(a), Slice(b)) < 0;
            });

  std::vector<std::string> got;
  for (const auto& k : keys) {
    ParsedInternalKey p;
    ASSERT_TRUE(ParseInternalKey(Slice(k), &p));
    got.push_back(p.user_key.ToString() + "@" + std::to_string(p.sequence));
  }
  ASSERT_EQ(got[0], std::string("user:1@30"));  // newest version of user:1
  ASSERT_EQ(got[1], std::string("user:1@20"));
  ASSERT_EQ(got[2], std::string("user:1@10"));  // oldest
  ASSERT_EQ(got[3], std::string("user:2@15"));
}

LSM_TEST(LookupKeySortsAtOrBeforeEveryRealEntry) {
  // A lookup key for (k, 100) must sort at or before every real entry for k
  // with sequence <= 100, so a seek lands on the newest visible version.
  const LookupKey lkey("k", 100);
  ASSERT_TRUE(kCmp.Compare(lkey.internal_key(), IKey("k", 100, kTypeValue)) <= 0);
  ASSERT_TRUE(kCmp.Compare(lkey.internal_key(), IKey("k", 99, kTypeValue)) < 0);
  ASSERT_TRUE(kCmp.Compare(lkey.internal_key(), IKey("k", 1, kTypeValue)) < 0);
  // ... and AFTER anything newer than the snapshot, so those get skipped.
  ASSERT_TRUE(kCmp.Compare(lkey.internal_key(), IKey("k", 101, kTypeValue)) > 0);
}

LSM_TEST(LookupKeyViewsAreConsistent) {
  const LookupKey lkey("mykey", 42);
  ASSERT_EQ(lkey.user_key().ToString(), std::string("mykey"));
  ASSERT_EQ(lkey.internal_key().size(), 13u);
  // memtable_key is the internal key with a varint32 length prefix: for a
  // 13-byte internal key that is one extra byte.
  ASSERT_EQ(lkey.memtable_key().size(), 14u);
  ASSERT_EQ(static_cast<int>(static_cast<unsigned char>(lkey.memtable_key()[0])), 13);
}

LSM_TEST(LookupKeyHandlesKeysLargerThanTheStackBuffer) {
  // space_ is 200 bytes; a longer key must spill to the heap and still be
  // correct, and must not leak (ASan checks the latter).
  const std::string big(5000, 'x');
  const LookupKey lkey(big, 7);
  ASSERT_EQ(lkey.user_key().ToString(), big);
  ASSERT_EQ(lkey.internal_key().size(), big.size() + 8);
}

LSM_TEST(MaxSequenceNumberFitsBesideTheTypeByte) {
  // 56 bits for the sequence, 8 for the type. One more and they collide.
  ASSERT_EQ(kMaxSequenceNumber, (1ull << 56) - 1);
  const uint64_t packed = PackSequenceAndType(kMaxSequenceNumber, kTypeValue);
  ASSERT_EQ(packed >> 8, kMaxSequenceNumber);
  ASSERT_EQ(packed & 0xff, static_cast<uint64_t>(kTypeValue));
}

}  // namespace lsm

LSM_TEST_MAIN("test_dbformat")
