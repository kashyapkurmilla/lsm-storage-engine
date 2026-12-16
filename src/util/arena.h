// arena.h -- a bump-pointer allocator.
//
// Every memtable owns one Arena and every skip-list node comes out of it.
// When the memtable is flushed and dropped, the whole Arena is released in a
// handful of free() calls rather than one per node.
//
// WHY NOT JUST USE new/delete:
//   1. SPEED. Allocation is a pointer increment and a bounds check -- a few
//      instructions, no locking, no free-list search, no size-class lookup.
//      A memtable insert allocates twice (the node and the key bytes), and a
//      memtable takes millions of inserts before it is flushed.
//   2. NO PER-OBJECT FREE. The lifetime of every node is exactly the lifetime
//      of the memtable. Tracking them individually is work spent on a
//      question we already know the answer to.
//   3. LOCALITY. Nodes allocated near each other in time end up adjacent in
//      memory. Since a skip-list traversal follows pointers, and pointer
//      chasing is bound by cache misses rather than instructions, this is
//      worth more than the allocation speed.
//   4. ACCOUNTING. "When is the memtable full?" needs a byte count. With a
//      general allocator you would have to estimate per-object overhead; here
//      the number is exact and free.
//
// THE TRADE: you cannot free an individual object, and an Arena holds its
// peak footprint until it dies. For a structure that is built up and then
// thrown away whole, that is precisely the right bargain. For anything with
// mixed lifetimes it would be a leak.
#pragma once

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace lsm {

class Arena {
 public:
  Arena() = default;
  Arena(const Arena&) = delete;
  Arena& operator=(const Arena&) = delete;
  ~Arena();

  // Returns a pointer to `bytes` of newly allocated memory.
  char* Allocate(size_t bytes);

  // Same, aligned to at least pointer size. Skip-list nodes need this: they
  // contain std::atomic<Node*>, and an underaligned atomic is undefined
  // behaviour and can be non-atomic in practice on some architectures.
  char* AllocateAligned(size_t bytes);

  // Total bytes of blocks allocated from the system, including the unused
  // tail of the current block. Read without the writer's lock, hence atomic.
  size_t MemoryUsage() const {
    return memory_usage_.load(std::memory_order_relaxed);
  }

 private:
  char* AllocateFallback(size_t bytes);
  char* AllocateNewBlock(size_t block_bytes);

  char* alloc_ptr_ = nullptr;
  size_t alloc_bytes_remaining_ = 0;
  std::vector<char*> blocks_;
  std::atomic<size_t> memory_usage_{0};

  static constexpr size_t kBlockSize = 4096;
};

inline char* Arena::Allocate(size_t bytes) {
  // Zero-byte allocation would make two distinct objects share an address,
  // which breaks any code that compares pointers for identity.
  assert(bytes > 0);
  if (bytes <= alloc_bytes_remaining_) {
    char* result = alloc_ptr_;
    alloc_ptr_ += bytes;
    alloc_bytes_remaining_ -= bytes;
    return result;
  }
  return AllocateFallback(bytes);
}

}  // namespace lsm
