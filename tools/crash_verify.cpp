// crash_verify -- the judge in the durability test.
//
// Opens the database that crash_writer was killed while using, and checks the
// one claim that matters:
//
//   EVERY write that was acknowledged before the kill is still there, with
//   exactly the right bytes.
//
// It also checks the weaker but still important property on the other side:
// any key that survived BEYOND the last acknowledged index must still hold
// correct content. A surplus write is fine (it was simply never acked); a
// surplus write with garbage in it would mean the log replayed a damaged
// record as though it were good.
//
// Usage: crash_verify <db_path> <tid>:<acked> [<tid>:<acked> ...]
//        where <acked> is the highest acknowledged index for that thread id,
//        or -1 if the thread acknowledged nothing.
#include <cstdint>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

#include "lsm/db.h"
#include "crash_common.h"

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: %s <db_path> <tid>:<acked> [...]\n", argv[0]);
    return 2;
  }
  const std::string path = argv[1];
  std::vector<std::pair<int, long long>> acked;
  for (int i = 2; i < argc; i++) {
    const std::string arg = argv[i];
    const size_t colon = arg.find(':');
    if (colon == std::string::npos) {
      std::fprintf(stderr, "bad argument %s (want tid:acked)\n", argv[i]);
      return 2;
    }
    acked.emplace_back(std::atoi(arg.substr(0, colon).c_str()),
                       std::atoll(arg.substr(colon + 1).c_str()));
  }

  lsm::Options options;
  options.create_if_missing = false;
  options.paranoid_checks = true;

  lsm::DB* db = nullptr;
  lsm::Status s = lsm::DB::Open(options, path, &db);
  if (!s.ok()) {
    std::fprintf(stderr, "FAIL: could not reopen after crash: %s\n", s.ToString().c_str());
    return 1;
  }

  int failures = 0;
  uint64_t checked = 0;

  // --- the hard guarantee: nothing acknowledged may be missing ---
  for (const auto& [t, high] : acked) {
    for (long long i = 0; i <= high; i++) {
      const std::string key = lsm::crashtest::MakeKey(t, static_cast<uint64_t>(i));
      const std::string want = lsm::crashtest::MakeValue(t, static_cast<uint64_t>(i));
      std::string got;
      const lsm::Status st = db->Get(lsm::ReadOptions(), key, &got);
      checked++;
      if (st.IsNotFound()) {
        std::fprintf(stderr,
                     "FAIL: acknowledged write LOST: key=%s (thread %d index %lld)\n",
                     key.c_str(), t, i);
        if (++failures > 10) goto done;
        continue;
      }
      if (!st.ok()) {
        std::fprintf(stderr, "FAIL: get error for %s: %s\n", key.c_str(),
                     st.ToString().c_str());
        if (++failures > 10) goto done;
        continue;
      }
      if (got != want) {
        std::fprintf(stderr,
                     "FAIL: acknowledged write CORRUPT: key=%s got %zu bytes, want %zu\n",
                     key.c_str(), got.size(), want.size());
        if (++failures > 10) goto done;
      }
    }
  }

  // --- the softer guarantee: surplus writes must not be garbage ---
  for (const auto& [t, high] : acked) {
    // Probe a window past the ack point. A write can legitimately be present
    // here (the ack was lost in the pipe when the process died); it must not
    // be present-but-wrong.
    for (long long i = high + 1; i <= high + 2000; i++) {
      const std::string key = lsm::crashtest::MakeKey(t, static_cast<uint64_t>(i));
      std::string got;
      const lsm::Status st = db->Get(lsm::ReadOptions(), key, &got);
      if (st.IsNotFound()) continue;
      if (!st.ok()) {
        std::fprintf(stderr, "FAIL: get error past ack for %s: %s\n", key.c_str(),
                     st.ToString().c_str());
        if (++failures > 10) goto done;
        continue;
      }
      const std::string want = lsm::crashtest::MakeValue(t, static_cast<uint64_t>(i));
      if (got != want) {
        std::fprintf(stderr,
                     "FAIL: surviving unacked write is CORRUPT: key=%s\n", key.c_str());
        if (++failures > 10) goto done;
      }
    }
  }

done:
  std::printf("verified %llu acknowledged writes, %d failures\n",
              static_cast<unsigned long long>(checked), failures);
  delete db;
  return failures == 0 ? 0 : 1;
}
