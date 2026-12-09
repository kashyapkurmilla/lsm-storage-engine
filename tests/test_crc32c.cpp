#include "util/crc32c.h"

#include <cstdint>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

#include "testing.h"

namespace lsm {
namespace {

// Bit-at-a-time reference implementation, written straight from the
// definition: shift the register right, XOR in the reflected polynomial
// whenever the bit leaving the register is set. Slow and obviously correct.
// Having it here is what lets us trust the table-driven and SIMD paths --
// agreement between three independent implementations is real evidence.
uint32_t ReferenceCrc32c(uint32_t init, const char* data, size_t n) {
  constexpr uint32_t kPoly = 0x82f63b78u;
  uint32_t r = init ^ 0xffffffffu;
  for (size_t i = 0; i < n; i++) {
    r ^= static_cast<uint8_t>(data[i]);
    for (int bit = 0; bit < 8; bit++) {
      r = (r & 1u) ? (kPoly ^ (r >> 1)) : (r >> 1);
    }
  }
  return r ^ 0xffffffffu;
}

}  // namespace

LSM_TEST(KnownCheckValue) {
  // The standard check value for CRC-32C from the CRC catalogue: the
  // checksum of the nine ASCII bytes "123456789" is 0xE3069283. If this
  // fails, the polynomial or the reflection convention is wrong, and every
  // file this engine writes would be unreadable by anything else.
  const std::string msg = "123456789";
  ASSERT_EQ(crc32c::Value(msg.data(), msg.size()), 0xE3069283u);
}

LSM_TEST(EmptyInputIsIdentity) {
  // Extend over nothing must not change the running value, or checksumming a
  // header and an empty payload in two calls would differ from one call.
  ASSERT_EQ(crc32c::Extend(0, "", 0), 0u);
  ASSERT_EQ(crc32c::Extend(0x12345678u, "", 0), 0x12345678u);
}

LSM_TEST(AgreesWithBitAtATimeReference) {
  std::mt19937 rng(12345);
  // Lengths chosen to straddle the 8-byte slicing loop in every way: shorter
  // than one word, exactly one word, one word plus a tail, and long runs.
  for (size_t len : {0u, 1u, 2u, 3u, 7u, 8u, 9u, 15u, 16u, 17u, 31u, 32u,
                     63u, 64u, 127u, 128u, 1000u, 4096u, 32768u}) {
    std::string data(len, '\0');
    for (auto& c : data) c = static_cast<char>(rng() & 0xff);
    ASSERT_EQ(crc32c::Value(data.data(), data.size()),
              ReferenceCrc32c(0, data.data(), data.size()));
  }
}

LSM_TEST(HardwareAndSoftwarePathsAgree) {
  // crc32c::Extend may dispatch to SSE4.2. ExtendSoftwareForTest never does.
  // A byte-order mistake in the SIMD path shows up here and nowhere else,
  // because both paths would still be self-consistent.
  std::mt19937 rng(999);
  for (size_t len = 0; len <= 300; len++) {
    std::string data(len, '\0');
    for (auto& c : data) c = static_cast<char>(rng() & 0xff);
    ASSERT_EQ(crc32c::Extend(0, data.data(), data.size()),
              crc32c::ExtendSoftwareForTest(0, data.data(), data.size()));
  }
}

LSM_TEST(ExtendIsComposable) {
  // The log writer checksums the type byte and the payload in two separate
  // Extend calls because they live in different buffers. That is only correct
  // if splitting the input is invisible to the result.
  const std::string whole = "the quick brown fox jumps over the lazy dog";
  const uint32_t one_shot = crc32c::Value(whole.data(), whole.size());
  for (size_t split = 0; split <= whole.size(); split++) {
    uint32_t c = crc32c::Extend(0, whole.data(), split);
    c = crc32c::Extend(c, whole.data() + split, whole.size() - split);
    ASSERT_EQ(c, one_shot);
  }
}

LSM_TEST(DetectsEverySingleBitFlip) {
  // The property the whole durability story rests on. 64 bytes x 8 bits =
  // 512 corruptions, all of which must change the checksum.
  std::string data(64, 'A');
  const uint32_t good = crc32c::Value(data.data(), data.size());
  for (size_t byte = 0; byte < data.size(); byte++) {
    for (int bit = 0; bit < 8; bit++) {
      data[byte] = static_cast<char>(data[byte] ^ (1 << bit));
      ASSERT_NE(crc32c::Value(data.data(), data.size()), good);
      data[byte] = static_cast<char>(data[byte] ^ (1 << bit));  // restore
    }
  }
}

LSM_TEST(LeadingZeroBytesAreNotInvisible) {
  // If the implementation forgot to complement the register on entry, a run
  // of leading zero bytes would leave the checksum unchanged -- and a file
  // truncated to zeros would checksum identically to an empty one. That is
  // precisely the corruption we most need to catch.
  const std::string zeros4(4, '\0');
  const std::string zeros8(8, '\0');
  ASSERT_NE(crc32c::Value(zeros4.data(), 4), 0u);
  ASSERT_NE(crc32c::Value(zeros4.data(), 4), crc32c::Value(zeros8.data(), 8));
}

LSM_TEST(MaskUnmaskRoundTrip) {
  for (uint32_t v : {0u, 1u, 0xffffffffu, 0xdeadbeefu, 0x80000000u, 12345u}) {
    ASSERT_EQ(crc32c::Unmask(crc32c::Mask(v)), v);
  }
}

LSM_TEST(MaskChangesTheValue) {
  // If Mask were the identity the embedded-CRC hazard described in crc32c.h
  // would be live. Also: a masked value must never be zero for a zero input,
  // which is what makes an all-zero header unambiguously padding.
  ASSERT_NE(crc32c::Mask(0u), 0u);
  ASSERT_NE(crc32c::Mask(0xdeadbeefu), 0xdeadbeefu);
}

LSM_TEST(ReportImplementation) {
  // Not an assertion -- just makes the build's chosen path visible in the
  // test output, so a mysteriously slow benchmark has one less explanation.
  std::printf("         (crc32c hardware acceleration: %s)\n",
              crc32c::UsingHardwareAcceleration() ? "yes (SSE4.2)" : "no (table)");
}

}  // namespace lsm

LSM_TEST_MAIN("test_crc32c")
