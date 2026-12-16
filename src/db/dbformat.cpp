#include "db/dbformat.h"

#include <cstdio>

namespace lsm {

std::string ParsedInternalKey::DebugString() const {
  char buf[64];
  std::snprintf(buf, sizeof(buf), "' @ %llu : %d",
                static_cast<unsigned long long>(sequence),
                static_cast<int>(type));
  std::string result = "'";
  result += user_key.ToString();
  result += buf;
  return result;
}

bool ParseInternalKey(const Slice& internal_key, ParsedInternalKey* result) {
  const size_t n = internal_key.size();
  if (n < 8) return false;
  const uint64_t num = DecodeFixed64(internal_key.data() + n - 8);
  const auto c = static_cast<unsigned char>(num & 0xff);
  result->sequence = num >> 8;
  result->type = static_cast<ValueType>(c);
  result->user_key = Slice(internal_key.data(), n - 8);
  // An unrecognised type byte means corruption or a newer format version.
  // Either way we must not guess: a type we do not understand could be a
  // record whose meaning changes whether a key is visible.
  return c <= static_cast<unsigned char>(kTypeValue);
}

int InternalKeyComparator::Compare(const Slice& akey, const Slice& bkey) const {
  // Primary: user key, ascending, plain bytewise. This is what makes range
  // scans over internal keys behave like range scans over user keys.
  int r = ExtractUserKey(akey).compare(ExtractUserKey(bkey));
  if (r != 0) return r;

  // Secondary: the packed tag, DESCENDING, so newer sequence numbers sort
  // first. Comparing the packed uint64 handles both the sequence number and
  // the type in one step, which is the reason the type lives in the low byte:
  // a single integer comparison implements a two-level ordering.
  const uint64_t anum = DecodeFixed64(akey.data() + akey.size() - 8);
  const uint64_t bnum = DecodeFixed64(bkey.data() + bkey.size() - 8);
  if (anum > bnum) return -1;  // a is NEWER, so a comes FIRST
  if (anum < bnum) return +1;
  return 0;
}

int InternalKeyComparator::Compare(const ParsedInternalKey& a,
                                   const ParsedInternalKey& b) const {
  int r = a.user_key.compare(b.user_key);
  if (r != 0) return r;
  const uint64_t anum = PackSequenceAndType(a.sequence, a.type);
  const uint64_t bnum = PackSequenceAndType(b.sequence, b.type);
  if (anum > bnum) return -1;
  if (anum < bnum) return +1;
  return 0;
}

LookupKey::LookupKey(const Slice& user_key, SequenceNumber s) {
  const size_t usize = user_key.size();
  // 5 bytes is the maximum a varint32 length prefix can take.
  const size_t needed = usize + 13;
  char* dst = (needed <= sizeof(space_)) ? space_ : new char[needed];
  start_ = dst;
  dst = EncodeVarint32(dst, static_cast<uint32_t>(usize + 8));
  kstart_ = dst;
  std::memcpy(dst, user_key.data(), usize);
  dst += usize;
  // Seek with kValueTypeForSeek so this key sorts at or before every real
  // entry for the same user key at the same sequence.
  EncodeFixed64(dst, PackSequenceAndType(s, kValueTypeForSeek));
  dst += 8;
  end_ = dst;
}

}  // namespace lsm
