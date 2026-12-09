// Slice: a non-owning (pointer, length) view over bytes.
//
// WHY THIS EXISTS AT ALL:
// A storage engine spends its life moving bytes between buffers. If the public
// API took std::string by value, every put() would heap-allocate and memcpy the
// caller's key and value before we even looked at them. Slice is 16 bytes on
// x86-64 (8-byte pointer + 8-byte size), fits in two registers, and copies for
// free. It is std::string_view with two differences that matter here:
//   1. We control it, so we can add engine-specific helpers.
//   2. It is explicit about the lifetime contract (see the warning below).
//
// LIFETIME CONTRACT (the one way to misuse this):
// A Slice does NOT own its bytes. It is only valid while the underlying buffer
// is alive and unmodified. This is safe:
//     std::string k = "key"; db->Put(opts, k, "v");
// This is a dangling pointer:
//     Slice s = std::string("key") + "suffix";   // temporary dies here
// Anything the engine needs to keep (a memtable entry, say) copies out of the
// Slice immediately. Anything on the hot path passes the Slice through.
#pragma once

#include <cassert>
#include <cstddef>
#include <cstring>
#include <string>
#include <string_view>

namespace lsm {

class Slice {
 public:
  // An empty slice points at "" rather than nullptr, so data() is always
  // dereferenceable for a 0-length read and memcmp(data(), x, 0) is legal.
  Slice() : data_(""), size_(0) {}
  Slice(const char* d, size_t n) : data_(d), size_(n) {}
  Slice(const std::string& s) : data_(s.data()), size_(s.size()) {}
  Slice(std::string_view sv) : data_(sv.data()), size_(sv.size()) {}
  Slice(const char* s) : data_(s), size_(std::strlen(s)) {}

  const char* data() const { return data_; }
  size_t size() const { return size_; }
  bool empty() const { return size_ == 0; }

  char operator[](size_t n) const {
    assert(n < size_);
    return data_[n];
  }

  void clear() {
    data_ = "";
    size_ = 0;
  }

  // Advance the view without touching the bytes. Used constantly by the
  // decoders: "I consumed 5 bytes, here is the rest."
  void remove_prefix(size_t n) {
    assert(n <= size_);
    data_ += n;
    size_ -= n;
  }

  std::string ToString() const { return std::string(data_, size_); }
  std::string_view ToStringView() const { return std::string_view(data_, size_); }

  // Lexicographic byte-order comparison: < 0, == 0, > 0.
  //
  // This single function defines the sort order of the entire database. Keys
  // are compared as *unsigned* bytes (memcmp semantics), which is what makes
  // the ordering independent of whether `char` is signed on this platform, and
  // what makes a big-endian-encoded integer key sort numerically.
  int compare(const Slice& b) const {
    const size_t min_len = (size_ < b.size_) ? size_ : b.size_;
    int r = std::memcmp(data_, b.data_, min_len);
    if (r == 0) {
      if (size_ < b.size_) {
        r = -1;  // "ab" < "abc": a prefix sorts before what extends it
      } else if (size_ > b.size_) {
        r = +1;
      }
    }
    return r;
  }

  bool starts_with(const Slice& x) const {
    return size_ >= x.size_ && std::memcmp(data_, x.data_, x.size_) == 0;
  }

 private:
  const char* data_;
  size_t size_;
};

inline bool operator==(const Slice& x, const Slice& y) {
  return x.size() == y.size() && std::memcmp(x.data(), y.data(), x.size()) == 0;
}
inline bool operator!=(const Slice& x, const Slice& y) { return !(x == y); }
inline bool operator<(const Slice& x, const Slice& y) { return x.compare(y) < 0; }

}  // namespace lsm
