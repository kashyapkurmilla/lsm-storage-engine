#include "util/arena.h"

namespace lsm {

Arena::~Arena() {
  for (char* block : blocks_) {
    delete[] block;
  }
}

char* Arena::AllocateFallback(size_t bytes) {
  if (bytes > kBlockSize / 4) {
    // A large request gets its own exactly-sized block. Routing it through the
    // current block would waste, on average, half of whatever is left in that
    // block -- and for a request larger than the block it could not fit at
    // all. The quarter-block threshold bounds that waste at 25%.
    return AllocateNewBlock(bytes);
  }

  // Abandon whatever is left in the current block and start a fresh one. The
  // remainder is wasted, which is why the threshold above exists: we only
  // ever discard less than kBlockSize/4 bytes.
  alloc_ptr_ = AllocateNewBlock(kBlockSize);
  alloc_bytes_remaining_ = kBlockSize;

  char* result = alloc_ptr_;
  alloc_ptr_ += bytes;
  alloc_bytes_remaining_ -= bytes;
  return result;
}

char* Arena::AllocateAligned(size_t bytes) {
  // Align to pointer width, but never less than 8, so that a 64-bit atomic in
  // a node is correctly aligned even on a 32-bit build.
  constexpr size_t kAlign = (sizeof(void*) > 8) ? sizeof(void*) : 8;
  static_assert((kAlign & (kAlign - 1)) == 0, "alignment must be a power of 2");

  // How far past an alignment boundary the current pointer sits. The bitwise
  // AND works only because kAlign is a power of two, which the static_assert
  // above guarantees.
  const size_t current_mod = reinterpret_cast<uintptr_t>(alloc_ptr_) & (kAlign - 1);
  const size_t slop = (current_mod == 0) ? 0 : (kAlign - current_mod);
  const size_t needed = bytes + slop;

  char* result;
  if (needed <= alloc_bytes_remaining_) {
    result = alloc_ptr_ + slop;
    alloc_ptr_ += needed;
    alloc_bytes_remaining_ -= needed;
  } else {
    // A fresh block comes from new[], which is already aligned for any
    // fundamental type, so no slop is needed on this path.
    result = AllocateFallback(bytes);
  }
  assert((reinterpret_cast<uintptr_t>(result) & (kAlign - 1)) == 0);
  return result;
}

char* Arena::AllocateNewBlock(size_t block_bytes) {
  char* result = new char[block_bytes];
  blocks_.push_back(result);
  // Count the block plus the vector slot that tracks it, so the number is an
  // honest measure of what this Arena costs the process.
  memory_usage_.fetch_add(block_bytes + sizeof(char*), std::memory_order_relaxed);
  return result;
}

}  // namespace lsm
