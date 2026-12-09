// coding.h -- the primitives that turn C++ values into bytes on disk.
//
// Everything in this engine's file formats is built from four operations:
// fixed-width little-endian integers, variable-length integers, and
// length-prefixed byte strings. Get these right and the rest of the formats
// are just compositions of them.
//
// ============================================================================
// FIXED-WIDTH: why little-endian, explicitly
// ============================================================================
// A file written by this engine must be readable by a build of this engine on
// another machine. So the byte order in the file is part of the format and
// cannot be "whatever the CPU does".
//
// We pick little-endian because x86-64 and ARM (in practice) are
// little-endian, so on every machine anyone will run this on, the encode and
// decode collapse to a single unaligned load/store instruction.
//
// We implement it with memcpy rather than a cast:
//
//     uint32_t v = *reinterpret_cast<const uint32_t*>(ptr);   // DON'T
//     uint32_t v; memcpy(&v, ptr, 4);                         // DO
//
// The cast is undefined behaviour twice over: `ptr` is very likely not 4-byte
// aligned (our records are 7 bytes long, so almost nothing is aligned), and it
// violates strict aliasing. On x86 it usually "works"; on some ARM configs it
// faults, and with -O2 plus strict aliasing the optimiser is entitled to
// assume it never happens and delete surrounding code. memcpy of a constant
// small size is recognised by every modern compiler and emits exactly the same
// single `mov` -- it is free. Verify with: objdump -d | grep -A3 DecodeFixed32
//
// ============================================================================
// VARINT: the encoding, bit by bit
// ============================================================================
// Most integers we store are small. A key length is usually under 128. A
// 4-byte fixed field for it wastes 3 bytes on every single record, and records
// are the most repeated thing in the database.
//
// A varint (LEB128, the same encoding Protocol Buffers and DWARF use) spends
// one byte per 7 bits of payload. In each byte:
//
//     bit 7 (0x80)  continuation flag: 1 = another byte follows, 0 = last byte
//     bits 6..0     seven bits of the value, LEAST significant group first
//
// Encode 300 (binary 1_0010_1100):
//
//     300 = 0b100101100
//     split into 7-bit groups, low group first:
//         low  7 bits = 0b0101100 = 0x2C
//         next 7 bits = 0b0000010 = 0x02
//     set the continuation bit on every group but the last:
//         byte 0 = 0x2C | 0x80 = 0xAC
//         byte 1 = 0x02        = 0x02
//     on disk: AC 02
//
//     byte 0:  1 0101100
//              ^ ^^^^^^^-- low 7 bits of value
//              '---------- "more bytes follow"
//     byte 1:  0 0000010
//              ^ ^^^^^^^-- next 7 bits
//              '---------- "this is the last byte"
//
// Reconstruct: 0x2C | (0x02 << 7) = 44 + 256 = 300. Correct.
//
// Sizes: 1 byte for 0..127, 2 for 128..16,383, 3 for up to 2,097,151, and so
// on; 5 bytes maximum for a uint32, 10 for a uint64.
//
// THE COST: a varint is NOT free. Decoding is a serial loop with a
// data-dependent branch per byte -- the CPU cannot start byte 2 until it has
// byte 1's continuation bit. Where we need to *seek* rather than stream (the
// SSTable footer and block index in Phase 2) we deliberately use fixed-width
// fields, because you cannot compute the offset of field N when every field
// before it has a variable length. Varints for streaming, fixed for seeking.
// That rule explains every field-width choice in this engine's formats.
#pragma once

#include <cstdint>
#include <cstring>
#include <string>

#include "lsm/slice.h"

namespace lsm {

// Maximum encoded size of a 32-bit varint: ceil(32 / 7) = 5.
static constexpr int kMaxVarint32Length = 5;
// ceil(64 / 7) = 10.
static constexpr int kMaxVarint64Length = 10;

// ---------------------------------------------------------------- fixed-width
inline void EncodeFixed32(char* dst, uint32_t value) {
  // Hand-rolled little-endian store, then memcpy'd. On a little-endian host
  // the compiler folds the whole thing into one `mov`.
  uint8_t buf[4];
  buf[0] = static_cast<uint8_t>(value);
  buf[1] = static_cast<uint8_t>(value >> 8);
  buf[2] = static_cast<uint8_t>(value >> 16);
  buf[3] = static_cast<uint8_t>(value >> 24);
  std::memcpy(dst, buf, 4);
}

inline void EncodeFixed64(char* dst, uint64_t value) {
  uint8_t buf[8];
  for (int i = 0; i < 8; i++) {
    buf[i] = static_cast<uint8_t>(value >> (8 * i));
  }
  std::memcpy(dst, buf, 8);
}

inline uint32_t DecodeFixed32(const char* ptr) {
  uint8_t buf[4];
  std::memcpy(buf, ptr, 4);
  return (static_cast<uint32_t>(buf[0])) |
         (static_cast<uint32_t>(buf[1]) << 8) |
         (static_cast<uint32_t>(buf[2]) << 16) |
         (static_cast<uint32_t>(buf[3]) << 24);
}

inline uint64_t DecodeFixed64(const char* ptr) {
  uint8_t buf[8];
  std::memcpy(buf, ptr, 8);
  uint64_t result = 0;
  for (int i = 7; i >= 0; i--) {
    result = (result << 8) | buf[i];
  }
  return result;
}

inline void PutFixed32(std::string* dst, uint32_t value) {
  char buf[4];
  EncodeFixed32(buf, value);
  dst->append(buf, sizeof(buf));
}

inline void PutFixed64(std::string* dst, uint64_t value) {
  char buf[8];
  EncodeFixed64(buf, value);
  dst->append(buf, sizeof(buf));
}

// ---------------------------------------------------------------- varints
// Writes the varint encoding of `v` at `dst`; returns one past the last byte
// written. `dst` must have room for kMaxVarint32Length bytes.
char* EncodeVarint32(char* dst, uint32_t v);
char* EncodeVarint64(char* dst, uint64_t v);

void PutVarint32(std::string* dst, uint32_t v);
void PutVarint64(std::string* dst, uint64_t v);

// Number of bytes EncodeVarint64 would write. Used to size buffers up front.
int VarintLength(uint64_t v);

// Pointer-based decode. Returns nullptr on malformed or truncated input --
// which includes input that merely *ends* before the continuation bits do, so
// a truncated file is detected here rather than read past the end.
const char* GetVarint32Ptr(const char* p, const char* limit, uint32_t* value);
const char* GetVarint64Ptr(const char* p, const char* limit, uint64_t* value);

// Slice-based decode: on success advances *input past the varint.
bool GetVarint32(Slice* input, uint32_t* value);
bool GetVarint64(Slice* input, uint64_t* value);

// ------------------------------------------------- length-prefixed byte string
// Writes varint32(length) followed by the bytes. This is how every key and
// value is framed; it is why a key may contain NUL bytes, unlike a C string.
void PutLengthPrefixedSlice(std::string* dst, const Slice& value);
bool GetLengthPrefixedSlice(Slice* input, Slice* result);

}  // namespace lsm
