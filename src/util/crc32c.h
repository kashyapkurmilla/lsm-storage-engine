// crc32c.h -- CRC-32/Castagnoli.
//
// Every durability claim this engine makes bottoms out here. Recovery decides
// whether a record is real by recomputing its checksum and comparing. If the
// checksum is weak or the implementation is wrong, "zero acknowledged writes
// lost" is not a guarantee, it is a hope.
//
// ============================================================================
// WHAT A CRC ACTUALLY IS
// ============================================================================
// Treat the message as the coefficients of a polynomial over GF(2) -- the
// field with two elements, where addition is XOR and there are no carries.
// The CRC is the remainder of dividing that polynomial by a fixed generator
// polynomial. That is all it is: long division where every add is an XOR.
//
// The Castagnoli generator, CRC-32C, is:
//
//     x^32 + x^28 + x^27 + x^26 + x^25 + x^23 + x^22 + x^20 + x^19 + x^18
//          + x^14 + x^13 + x^11 + x^10 + x^9 + x^8 + x^6 + 1
//
// written as the 32-bit word 0x1EDC6F41 (the x^32 term is implicit).
//
// We implement the *reflected* form, where bits travel least-significant-first
// and the polynomial is bit-reversed to 0x82F63B78. Reflection is not a
// different algorithm -- it is the same division with the bit order flipped,
// and it is the convention because it makes the table-driven inner loop a
// right shift, which matches how bytes arrive from memory.
//
// WHY CASTAGNOLI RATHER THAN THE CRC-32 IN ZIP/ETHERNET (0x04C11DB7):
//   1. Better error detection. Castagnoli's polynomial was chosen by search to
//      maximise Hamming distance at the message lengths that storage systems
//      actually use. For payloads up to ~2^14 bits it detects ALL 3-bit
//      errors, where the classic polynomial does not.
//   2. Hardware. Intel's SSE4.2 added the crc32 instruction (Nehalem, 2008)
//      and it implements Castagnoli specifically, not the zip polynomial. That
//      makes it 10-20x faster than a table lookup -- around 1 byte per cycle,
//      so tens of GB/s. ARMv8 has CRC32CB/H/W/X for the same reason.
//
// WHAT A CRC DOES AND DOES NOT BUY YOU:
//   DOES detect: single-bit flips, all burst errors up to 32 bits, all 2- and
//     3-bit errors in our record sizes, and the overwhelming majority of
//     random corruption (an undetected-error probability of about 2^-32).
//     Critically, it detects a *torn write* -- the half-written record that a
//     power cut leaves behind -- because the tail is garbage or zeros and the
//     checksum will not match.
//   DOES NOT detect: deliberate tampering. A CRC is linear, so an attacker who
//     can change the data can recompute the checksum, or flip bits in the data
//     and in the CRC in a compensating pattern. A CRC is an accident detector,
//     not a signature. If you need tamper detection you need a MAC.
//
// ============================================================================
// THE MASKING TRICK (the subtle bit)
// ============================================================================
// Linearity is also a problem for us, not just for security. CRCs have this
// property: if you append the correct CRC to a message and then CRC the whole
// thing, you get a constant (zero, in the unreflected no-final-XOR form).
// Said differently, computing a CRC over a buffer that already *contains* a
// CRC makes certain corruption patterns cancel out and go undetected.
//
// Our log record header contains a CRC, and in later phases blocks nest inside
// other checksummed structures, so this is a live hazard. The fix, taken from
// LevelDB, is to never store a raw CRC. We store
//
//     masked = rotate_right_15(crc) + 0xa282ead8
//
// The rotate and the addition are both non-linear over GF(2), so the stored
// value is no longer in a CRC relationship with anything. It is not
// cryptography and is not meant to be -- it costs two instructions and
// removes an entire family of silent-corruption cases.
//
// A side benefit worth knowing: because kMaskDelta is nonzero, an all-zero
// 7-byte header -- which is exactly what a zero-filled or sparse region of a
// file looks like -- can never be read as a valid record. Zeros decode to a
// masked CRC of 0, which unmasks to something that will not match. That is
// what lets the log reader treat trailing zeros as "end of data" safely.
#pragma once

#include <cstddef>
#include <cstdint>

namespace lsm::crc32c {

// Checksum of data[0..n-1], continuing from a previous partial result.
// Extend(0, ...) starts fresh, so Value() is the common entry point. The
// `init_crc` form lets us checksum a header and a payload that live in
// separate buffers without copying them together first.
uint32_t Extend(uint32_t init_crc, const char* data, size_t n);

inline uint32_t Value(const char* data, size_t n) { return Extend(0, data, n); }

// True if the SSE4.2 hardware path was selected at startup. Diagnostics only.
bool UsingHardwareAcceleration();

// Forces the portable table-driven path. Exists so the unit test can prove the
// hardware and software implementations agree on every input, which is the
// only way to catch a byte-order mistake in the SIMD path.
uint32_t ExtendSoftwareForTest(uint32_t init_crc, const char* data, size_t n);

static constexpr uint32_t kMaskDelta = 0xa282ead8ul;

// Transform a CRC into the form we are willing to put on disk. See the long
// comment above for why this is not optional.
inline uint32_t Mask(uint32_t crc) {
  // Rotate right by 15. Writing it as two shifts rather than std::rotr keeps
  // this readable next to the Unmask that must undo it exactly.
  return ((crc >> 15) | (crc << 17)) + kMaskDelta;
}

inline uint32_t Unmask(uint32_t masked_crc) {
  uint32_t rot = masked_crc - kMaskDelta;
  // Rotate left by 15 == rotate right by 17. Inverse of the above.
  return ((rot >> 17) | (rot << 15));
}

}  // namespace lsm::crc32c
