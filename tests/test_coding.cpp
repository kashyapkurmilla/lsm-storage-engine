#include "util/coding.h"

#include <cstdint>
#include <limits>
#include <random>
#include <string>
#include <vector>

#include "testing.h"

namespace lsm {

LSM_TEST(Fixed32RoundTrip) {
  for (uint32_t v : {0u, 1u, 127u, 128u, 255u, 256u, 65535u, 65536u,
                     0x7fffffffu, 0x80000000u, 0xffffffffu}) {
    char buf[4];
    EncodeFixed32(buf, v);
    ASSERT_EQ(DecodeFixed32(buf), v);
  }
}

LSM_TEST(Fixed32IsLittleEndianOnDisk) {
  // The byte order is part of the file format, so pin it down explicitly
  // rather than trusting whatever this host happens to do.
  char buf[4];
  EncodeFixed32(buf, 0x12345678u);
  ASSERT_EQ(static_cast<int>(static_cast<unsigned char>(buf[0])), 0x78);
  ASSERT_EQ(static_cast<int>(static_cast<unsigned char>(buf[1])), 0x56);
  ASSERT_EQ(static_cast<int>(static_cast<unsigned char>(buf[2])), 0x34);
  ASSERT_EQ(static_cast<int>(static_cast<unsigned char>(buf[3])), 0x12);
}

LSM_TEST(Fixed64RoundTrip) {
  const std::vector<uint64_t> values = {
      0, 1, 255, 256, 1ull << 31, 1ull << 32, 1ull << 63,
      std::numeric_limits<uint64_t>::max()};
  for (uint64_t v : values) {
    char buf[8];
    EncodeFixed64(buf, v);
    ASSERT_EQ(DecodeFixed64(buf), v);
  }
}

LSM_TEST(Varint32KnownEncodings) {
  struct Case { uint32_t value; const char* bytes; size_t len; };
  // Worked out by hand; see the bit diagram in coding.h.
  const Case cases[] = {
      {0,      "\x00",             1},
      {1,      "\x01",             1},
      {127,    "\x7f",             1},   // largest 1-byte varint
      {128,    "\x80\x01",         2},   // first 2-byte varint
      {300,    "\xac\x02",         2},   // the example in coding.h
      {16383,  "\xff\x7f",         2},   // largest 2-byte varint
      {16384,  "\x80\x80\x01",     3},
      {0xffffffffu, "\xff\xff\xff\xff\x0f", 5},  // max uint32: 5 bytes
  };
  for (const auto& c : cases) {
    std::string out;
    PutVarint32(&out, c.value);
    ASSERT_EQ(out.size(), c.len);
    ASSERT_EQ(out, std::string(c.bytes, c.len));

    Slice in(out);
    uint32_t decoded = 0;
    ASSERT_TRUE(GetVarint32(&in, &decoded));
    ASSERT_EQ(decoded, c.value);
    ASSERT_TRUE(in.empty());
  }
}

LSM_TEST(Varint32LengthBoundaries) {
  // 7 bits per byte, so each boundary is at a power of 128.
  ASSERT_EQ(VarintLength(0), 1);
  ASSERT_EQ(VarintLength(127), 1);
  ASSERT_EQ(VarintLength(128), 2);
  ASSERT_EQ(VarintLength(16383), 2);
  ASSERT_EQ(VarintLength(16384), 3);
  ASSERT_EQ(VarintLength((1u << 21) - 1), 3);
  ASSERT_EQ(VarintLength(1u << 21), 4);
  ASSERT_EQ(VarintLength(std::numeric_limits<uint32_t>::max()), 5);
  ASSERT_EQ(VarintLength(std::numeric_limits<uint64_t>::max()), 10);
}

LSM_TEST(Varint64RoundTripExhaustiveByPowers) {
  std::string out;
  std::vector<uint64_t> values;
  // Every power of two and its neighbours: the interesting cases are all at
  // the 7-bit boundaries, and this hits every one of them.
  for (int shift = 0; shift < 64; shift++) {
    const uint64_t p = 1ull << shift;
    values.push_back(p - 1);
    values.push_back(p);
    values.push_back(p + 1);
  }
  for (uint64_t v : values) PutVarint64(&out, v);

  Slice in(out);
  for (uint64_t expected : values) {
    uint64_t got = 0;
    ASSERT_TRUE(GetVarint64(&in, &got));
    ASSERT_EQ(got, expected);
  }
  ASSERT_TRUE(in.empty());
}

LSM_TEST(VarintTruncationIsDetected) {
  // A varint whose continuation bits promise another byte that is not there.
  // This is exactly what a truncated file looks like, so returning false here
  // is what stops recovery from reading past the end of a buffer.
  std::string out;
  PutVarint32(&out, 300);          // encodes as AC 02
  out.resize(1);                   // drop the 02
  Slice in(out);
  uint32_t v = 0;
  ASSERT_FALSE(GetVarint32(&in, &v));
}

LSM_TEST(VarintOverlongIsRejected) {
  // Six continuation bytes cannot be a valid uint32 varint. Accepting it
  // would silently wrap around instead of reporting corruption.
  const std::string bad("\x80\x80\x80\x80\x80\x01", 6);
  Slice in(bad);
  uint32_t v = 0;
  ASSERT_FALSE(GetVarint32(&in, &v));
}

LSM_TEST(LengthPrefixedSliceRoundTrip) {
  std::string out;
  // Includes an embedded NUL to prove keys are byte strings, not C strings.
  const std::string with_nul("ab\0cd", 5);
  PutLengthPrefixedSlice(&out, Slice("hello"));
  PutLengthPrefixedSlice(&out, Slice(""));
  PutLengthPrefixedSlice(&out, Slice(with_nul));
  PutLengthPrefixedSlice(&out, Slice(std::string(500, 'x')));  // 2-byte length

  Slice in(out);
  Slice got;
  ASSERT_TRUE(GetLengthPrefixedSlice(&in, &got));
  ASSERT_EQ(got.ToString(), std::string("hello"));
  ASSERT_TRUE(GetLengthPrefixedSlice(&in, &got));
  ASSERT_EQ(got.size(), 0u);
  ASSERT_TRUE(GetLengthPrefixedSlice(&in, &got));
  ASSERT_EQ(got.ToString(), with_nul);
  ASSERT_TRUE(GetLengthPrefixedSlice(&in, &got));
  ASSERT_EQ(got.size(), 500u);
  ASSERT_TRUE(in.empty());
}

LSM_TEST(LengthPrefixedSliceRejectsOverlongLength) {
  // A length field that claims more bytes than remain. Without the check in
  // GetLengthPrefixedSlice this is an out-of-bounds read -- the classic
  // parser vulnerability.
  std::string out;
  PutVarint32(&out, 1000);
  out.append("short");
  Slice in(out);
  Slice got;
  ASSERT_FALSE(GetLengthPrefixedSlice(&in, &got));
}

LSM_TEST(SliceComparePrefixOrdering) {
  ASSERT_TRUE(Slice("ab").compare(Slice("abc")) < 0);
  ASSERT_TRUE(Slice("abc").compare(Slice("ab")) > 0);
  ASSERT_TRUE(Slice("abc").compare(Slice("abc")) == 0);
  // High bytes must compare as unsigned, or 0xFF would sort before 'a' on a
  // platform with a signed char -- and every key containing a non-ASCII byte
  // would land in the wrong place in the tree.
  const std::string high("\xff", 1);
  ASSERT_TRUE(Slice("a").compare(Slice(high)) < 0);
}

}  // namespace lsm

LSM_TEST_MAIN("test_coding")
