// Status: the engine's error type. Returned by value from everything that can
// fail, which in a storage engine is nearly everything.
//
// WHY NOT EXCEPTIONS:
// Two reasons, one technical and one social. Technically, an I/O error is an
// expected outcome, not an exceptional one -- a full disk is Tuesday, and
// exceptions make the error path invisible at the call site. Socially, every
// embedded storage engine in production (LevelDB, RocksDB, SQLite, LMDB) is
// compiled into processes that may build with -fno-exceptions, so throwing
// across the library boundary would be a non-starter for its users.
//
// WHY NOT std::error_code OR A PLAIN ENUM:
// We need to attach a message ("corrupted record at offset 81920 of
// 000001.log") or debugging a format bug is miserable. But an error message
// means a heap allocation, and we return Status from functions that succeed
// billions of times.
//
// THE REPRESENTATION TRICK (worth understanding -- it comes up in interviews):
// Status is exactly one pointer, 8 bytes. On success state_ == nullptr, so the
// overwhelmingly common case allocates nothing and ok() is a null check that
// the branch predictor gets right every time. On failure state_ points at one
// heap block laid out as:
//
//   offset  size  meaning
//   ------  ----  ----------------------------------------
//     0      4    uint32 message length (native byte order; never on disk)
//     4      1    Code enum value
//     5      N    message bytes, NOT null-terminated
//
// One allocation, one pointer, no vtable, no std::string inside.
#pragma once

#include <cstdint>
#include <string>

#include "lsm/slice.h"

namespace lsm {

class Status {
 public:
  Status() noexcept : state_(nullptr) {}
  ~Status() { delete[] state_; }

  Status(const Status& rhs) : state_(rhs.state_ == nullptr ? nullptr : CopyState(rhs.state_)) {}
  Status& operator=(const Status& rhs) {
    // Self-assignment safe: the guard means we never delete what we then copy.
    if (state_ != rhs.state_) {
      delete[] state_;
      state_ = (rhs.state_ == nullptr) ? nullptr : CopyState(rhs.state_);
    }
    return *this;
  }
  Status(Status&& rhs) noexcept : state_(rhs.state_) { rhs.state_ = nullptr; }
  Status& operator=(Status&& rhs) noexcept {
    std::swap(state_, rhs.state_);  // rhs destructor frees our old state
    return *this;
  }

  static Status OK() { return Status(); }
  static Status NotFound(const Slice& msg, const Slice& msg2 = Slice()) {
    return Status(kNotFound, msg, msg2);
  }
  static Status Corruption(const Slice& msg, const Slice& msg2 = Slice()) {
    return Status(kCorruption, msg, msg2);
  }
  static Status NotSupported(const Slice& msg, const Slice& msg2 = Slice()) {
    return Status(kNotSupported, msg, msg2);
  }
  static Status InvalidArgument(const Slice& msg, const Slice& msg2 = Slice()) {
    return Status(kInvalidArgument, msg, msg2);
  }
  static Status IOError(const Slice& msg, const Slice& msg2 = Slice()) {
    return Status(kIOError, msg, msg2);
  }

  bool ok() const { return state_ == nullptr; }
  bool IsNotFound() const { return code() == kNotFound; }
  bool IsCorruption() const { return code() == kCorruption; }
  bool IsIOError() const { return code() == kIOError; }
  bool IsNotSupported() const { return code() == kNotSupported; }
  bool IsInvalidArgument() const { return code() == kInvalidArgument; }

  std::string ToString() const;

 private:
  enum Code {
    kOk = 0,
    kNotFound = 1,
    kCorruption = 2,
    kNotSupported = 3,
    kInvalidArgument = 4,
    kIOError = 5,
  };

  Code code() const {
    return (state_ == nullptr) ? kOk : static_cast<Code>(state_[4]);
  }

  Status(Code code, const Slice& msg, const Slice& msg2);
  static const char* CopyState(const char* s);

  const char* state_;
};

}  // namespace lsm
