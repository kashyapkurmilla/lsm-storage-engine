#include "util/crc32c.h"

#include <cstring>

#include "util/coding.h"

#if defined(LSM_HAVE_SSE42)
#include <nmmintrin.h>
#endif

namespace lsm::crc32c {
namespace {

// The reflected Castagnoli polynomial. See crc32c.h for where this comes from.
constexpr uint32_t kPolyReflected = 0x82f63b78u;

// Slicing-by-8 tables.
//
// table[0][b] is the CRC register after feeding byte b into a zero register --
// i.e. eight rounds of the bit-at-a-time division, precomputed. That alone
// turns 8 shift/XOR steps into one lookup.
//
// table[k] generalises it: table[k][b] accounts for byte b having k further
// bytes fed in after it. With all eight tables we can consume 8 input bytes
// per iteration with 8 independent loads that the CPU pipelines, instead of
// 8 serially dependent steps. Costs 8 KiB of read-only data.
struct Tables {
  uint32_t t[8][256];
};

constexpr Tables MakeTables() {
  Tables tab{};
  // Bit-at-a-time division, the textbook definition. For each possible byte:
  // shift right, and XOR in the polynomial whenever the bit leaving the
  // register is 1. (Right-shift because this is the reflected form.)
  for (uint32_t i = 0; i < 256; i++) {
    uint32_t c = i;
    for (int bit = 0; bit < 8; bit++) {
      c = (c & 1u) ? (kPolyReflected ^ (c >> 1)) : (c >> 1);
    }
    tab.t[0][i] = c;
  }
  // Each higher table is one more byte-step applied to the previous one.
  for (uint32_t i = 0; i < 256; i++) {
    uint32_t c = tab.t[0][i];
    for (int k = 1; k < 8; k++) {
      c = tab.t[0][c & 0xffu] ^ (c >> 8);
      tab.t[k][i] = c;
    }
  }
  return tab;
}

constexpr Tables kTab = MakeTables();

// ---------------------------------------------------------------------------
// Software path.
//
// Note the register convention, which is shared with the hardware path and is
// the usual CRC-32 one: the running register is the complement of the
// "logical" CRC. We complement on entry and on exit. That is what makes a CRC
// of a leading run of zero bytes change the register -- without it, zeros
// would be invisible and a truncated-to-zeros file would checksum the same as
// an empty one.
// ---------------------------------------------------------------------------
uint32_t ExtendSoftware(uint32_t init_crc, const char* data, size_t n) {
  uint32_t r = init_crc ^ 0xffffffffu;
  const char* p = data;

  while (n >= 8) {
    // Read two little-endian 32-bit words. DecodeFixed32 fixes the byte order
    // explicitly so the checksum of a given file is identical on any host.
    const uint32_t lo = DecodeFixed32(p);
    const uint32_t hi = DecodeFixed32(p + 4);
    r ^= lo;
    r = kTab.t[7][(r >> 0) & 0xffu] ^
        kTab.t[6][(r >> 8) & 0xffu] ^
        kTab.t[5][(r >> 16) & 0xffu] ^
        kTab.t[4][(r >> 24) & 0xffu] ^
        kTab.t[3][(hi >> 0) & 0xffu] ^
        kTab.t[2][(hi >> 8) & 0xffu] ^
        kTab.t[1][(hi >> 16) & 0xffu] ^
        kTab.t[0][(hi >> 24) & 0xffu];
    p += 8;
    n -= 8;
  }

  // Tail, byte at a time: fold the next byte into the low 8 bits, look up,
  // shift the register down. This is the loop the tables were built from.
  while (n-- > 0) {
    r = kTab.t[0][(r ^ static_cast<uint8_t>(*p++)) & 0xffu] ^ (r >> 8);
  }

  return r ^ 0xffffffffu;
}

#if defined(LSM_HAVE_SSE42)
// ---------------------------------------------------------------------------
// Hardware path. _mm_crc32_u64 is one instruction with 3-cycle latency and
// 1-cycle throughput that consumes 8 bytes, so a long buffer runs at about
// one byte per cycle. The compiler only lets us name it when the file is
// compiled with -msse4.2 (see CMakeLists.txt), which is why dispatch is a
// run-time function-pointer choice rather than an #ifdef alone.
// ---------------------------------------------------------------------------
uint32_t ExtendHardware(uint32_t init_crc, const char* data, size_t n) {
  uint32_t r = init_crc ^ 0xffffffffu;
  const auto* p = reinterpret_cast<const uint8_t*>(data);

  // Walk to an 8-byte boundary first. Unaligned 8-byte loads are legal on
  // x86 but cross cache lines, and the aligned loop is measurably faster on
  // long buffers.
  while (n > 0 && (reinterpret_cast<uintptr_t>(p) & 7u) != 0) {
    r = _mm_crc32_u8(r, *p++);
    n--;
  }

  uint64_t r64 = r;
  while (n >= 8) {
    uint64_t word;
    std::memcpy(&word, p, 8);
    // On a little-endian host the first byte in memory lands in the low bits
    // of `word`, which is the order the instruction consumes -- so this
    // matches the software path byte for byte.
    r64 = _mm_crc32_u64(r64, word);
    p += 8;
    n -= 8;
  }
  r = static_cast<uint32_t>(r64);

  while (n-- > 0) {
    r = _mm_crc32_u8(r, *p++);
  }
  return r ^ 0xffffffffu;
}
#endif

using ExtendFn = uint32_t (*)(uint32_t, const char*, size_t);

bool g_hardware = false;

ExtendFn ChooseImplementation() {
#if defined(LSM_HAVE_SSE42)
  // __builtin_cpu_supports consults CPUID once; the result is cached by the
  // compiler runtime. Checking at run time (not just compile time) means one
  // binary works on a machine without SSE4.2.
  if (__builtin_cpu_supports("sse4.2")) {
    g_hardware = true;
    return &ExtendHardware;
  }
#endif
  g_hardware = false;
  return &ExtendSoftware;
}

// Initialised before main() on first use; no locking needed because
// initialisation of a function-local static is thread-safe in C++11 and later.
ExtendFn Impl() {
  static const ExtendFn fn = ChooseImplementation();
  return fn;
}

}  // namespace

uint32_t Extend(uint32_t init_crc, const char* data, size_t n) {
  return Impl()(init_crc, data, n);
}

bool UsingHardwareAcceleration() {
  (void)Impl();  // force selection
  return g_hardware;
}

// Exposed for the unit test, which cross-checks the two paths against each
// other and against a bit-at-a-time reference.
uint32_t ExtendSoftwareForTest(uint32_t init_crc, const char* data, size_t n) {
  return ExtendSoftware(init_crc, data, n);
}

}  // namespace lsm::crc32c
