#include "util/coding.h"

namespace lsm {

char* EncodeVarint32(char* dst, uint32_t v) {
  auto* ptr = reinterpret_cast<uint8_t*>(dst);
  static constexpr int B = 128;  // 0b1000_0000, the continuation bit
  // Each iteration peels off the low 7 bits. The `| B` sets the continuation
  // flag on every byte except the last, whose high bit is left clear.
  while (v >= B) {
    *(ptr++) = static_cast<uint8_t>(v) | B;
    v >>= 7;
  }
  *(ptr++) = static_cast<uint8_t>(v);
  return reinterpret_cast<char*>(ptr);
}

char* EncodeVarint64(char* dst, uint64_t v) {
  auto* ptr = reinterpret_cast<uint8_t*>(dst);
  static constexpr int B = 128;
  while (v >= B) {
    *(ptr++) = static_cast<uint8_t>(v) | B;
    v >>= 7;
  }
  *(ptr++) = static_cast<uint8_t>(v);
  return reinterpret_cast<char*>(ptr);
}

void PutVarint32(std::string* dst, uint32_t v) {
  char buf[kMaxVarint32Length];
  char* ptr = EncodeVarint32(buf, v);
  dst->append(buf, static_cast<size_t>(ptr - buf));
}

void PutVarint64(std::string* dst, uint64_t v) {
  char buf[kMaxVarint64Length];
  char* ptr = EncodeVarint64(buf, v);
  dst->append(buf, static_cast<size_t>(ptr - buf));
}

int VarintLength(uint64_t v) {
  int len = 1;
  while (v >= 128) {
    v >>= 7;
    len++;
  }
  return len;
}

const char* GetVarint32Ptr(const char* p, const char* limit, uint32_t* value) {
  // Fast path: one-byte varint, which is the overwhelmingly common case
  // because most keys and values are shorter than 128 bytes. Checking the
  // high bit here avoids entering the loop at all.
  if (p < limit) {
    uint32_t result = static_cast<uint8_t>(*p);
    if ((result & 128) == 0) {
      *value = result;
      return p + 1;
    }
  }

  uint32_t result = 0;
  // shift <= 28 caps us at five bytes (0,7,14,21,28), the maximum for 32 bits.
  // A sixth continuation byte means the stream is malformed, and we fall out
  // of the loop and return nullptr rather than silently wrapping.
  for (uint32_t shift = 0; shift <= 28 && p < limit; shift += 7) {
    uint32_t byte = static_cast<uint8_t>(*p);
    p++;
    if (byte & 128) {
      // More bytes to come: keep the low 7 bits.
      result |= ((byte & 127) << shift);
    } else {
      // Last byte: no continuation bit to strip.
      result |= (byte << shift);
      *value = result;
      return p;
    }
  }
  // Ran past `limit` mid-varint (truncated file) or exceeded five bytes
  // (corrupt). Both are a decode failure, not something to guess at.
  return nullptr;
}

const char* GetVarint64Ptr(const char* p, const char* limit, uint64_t* value) {
  uint64_t result = 0;
  for (uint32_t shift = 0; shift <= 63 && p < limit; shift += 7) {
    uint64_t byte = static_cast<uint8_t>(*p);
    p++;
    if (byte & 128) {
      result |= ((byte & 127) << shift);
    } else {
      result |= (byte << shift);
      *value = result;
      return p;
    }
  }
  return nullptr;
}

bool GetVarint32(Slice* input, uint32_t* value) {
  const char* p = input->data();
  const char* limit = p + input->size();
  const char* q = GetVarint32Ptr(p, limit, value);
  if (q == nullptr) return false;
  *input = Slice(q, static_cast<size_t>(limit - q));
  return true;
}

bool GetVarint64(Slice* input, uint64_t* value) {
  const char* p = input->data();
  const char* limit = p + input->size();
  const char* q = GetVarint64Ptr(p, limit, value);
  if (q == nullptr) return false;
  *input = Slice(q, static_cast<size_t>(limit - q));
  return true;
}

void PutLengthPrefixedSlice(std::string* dst, const Slice& value) {
  PutVarint32(dst, static_cast<uint32_t>(value.size()));
  dst->append(value.data(), value.size());
}

bool GetLengthPrefixedSlice(Slice* input, Slice* result) {
  uint32_t len = 0;
  if (!GetVarint32(input, &len)) return false;
  // The length claims more bytes than remain: truncated or corrupt. Checking
  // this is what stops a bad length field from becoming an out-of-bounds read,
  // and it is exactly the class of bug that makes parsers exploitable.
  if (input->size() < len) return false;
  *result = Slice(input->data(), len);
  input->remove_prefix(len);
  return true;
}

}  // namespace lsm
