// Shared between crash_writer and crash_verify so both agree, byte for byte,
// on what key N holds. If they disagreed the test would be meaningless.
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>

namespace lsm::crashtest {

// Keys are zero-padded so they sort in the same order as their index. That is
// not required for the test to work, but it makes a hexdump readable and it
// means a range scan over one writer's keys is contiguous.
inline std::string MakeKey(int thread_id, uint64_t index) {
  char buf[64];
  std::snprintf(buf, sizeof(buf), "t%02d:%012llu", thread_id,
                static_cast<unsigned long long>(index));
  return std::string(buf);
}

// Deterministic, variable-length, and content-dependent on the index, so a
// value that came from the wrong record or got truncated is detectable rather
// than looking plausible.
inline std::string MakeValue(int thread_id, uint64_t index) {
  const size_t len = 32 + static_cast<size_t>((index * 37 + thread_id * 11) % 480);
  std::string v(len, '\0');
  for (size_t i = 0; i < len; i++) {
    v[i] = static_cast<char>('A' + ((index + i + thread_id) % 26));
  }
  return v;
}

}  // namespace lsm::crashtest
