// crash_writer -- the victim process in the durability test.
//
// Writes an unbounded stream of key/value pairs from several threads and
// reports each ACKNOWLEDGED write on stdout. The parent kills it with SIGKILL
// at an unpredictable moment, then checks that everything reported here is
// still in the database.
//
// WHY THE ACK GOES TO A PIPE AND NOT A FILE:
// A progress file would need its own fsync to be trustworthy, which would
// change the timing we are trying to test and would itself be a second
// durability problem. A pipe is held by the parent, so the parent's copy of
// the ack survives the child's death with no disk involvement at all.
//
// WHY ::write AND NOT printf:
// stdout to a pipe is block-buffered. With printf, thousands of acks would sit
// in the child's userspace buffer and die with it, and the test would verify
// almost nothing. A direct write(2) of under PIPE_BUF (4096) bytes is also
// atomic on a pipe, so acks from different threads cannot interleave
// mid-line.
//
// Usage: crash_writer <db_path> <num_threads> [sync_policy] [thread_base]
//        sync_policy: every (default) | never | interval
//        thread_base: added to every thread id, so successive rounds against
//        the same database write disjoint key ranges
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "lsm/db.h"
#include "crash_common.h"

namespace {

void ReportAck(int thread_id, uint64_t index) {
  char line[64];
  const int n = std::snprintf(line, sizeof(line), "%d %llu\n", thread_id,
                              static_cast<unsigned long long>(index));
  // Short writes on a pipe are possible if the pipe is nearly full; loop.
  ssize_t off = 0;
  while (off < n) {
    const ssize_t w = ::write(STDOUT_FILENO, line + off, static_cast<size_t>(n - off));
    if (w < 0) {
      if (errno == EINTR) continue;
      return;  // parent closed the pipe; it is done with us
    }
    off += w;
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr,
                 "usage: %s <db_path> <num_threads> [every|never|interval] [thread_base]\n",
                 argv[0]);
    return 2;
  }
  const std::string path = argv[1];
  const int num_threads = std::atoi(argv[2]);
  const int thread_base = (argc >= 5) ? std::atoi(argv[4]) : 0;

  lsm::Options options;
  options.create_if_missing = true;
  options.sync_policy = lsm::SyncPolicy::kEveryBatch;
  if (argc >= 4) {
    if (std::strcmp(argv[3], "never") == 0) {
      options.sync_policy = lsm::SyncPolicy::kNever;
    } else if (std::strcmp(argv[3], "interval") == 0) {
      options.sync_policy = lsm::SyncPolicy::kInterval;
      options.sync_interval_ms = 50;
    }
  }

  lsm::DB* db = nullptr;
  lsm::Status s = lsm::DB::Open(options, path, &db);
  if (!s.ok()) {
    std::fprintf(stderr, "open failed: %s\n", s.ToString().c_str());
    return 1;
  }

  // Tell the parent we are ready, so it does not start its kill timer while
  // we are still replaying a log from a previous round.
  std::fprintf(stderr, "ready\n");
  std::fflush(stderr);

  std::vector<std::thread> threads;
  threads.reserve(static_cast<size_t>(num_threads));
  for (int slot = 0; slot < num_threads; slot++) {
    const int tid = thread_base + slot;
    threads.emplace_back([db, t = tid]() {
      for (uint64_t i = 0;; i++) {
        const std::string key = lsm::crashtest::MakeKey(t, i);
        const std::string value = lsm::crashtest::MakeValue(t, i);
        const lsm::Status st = db->Put(lsm::WriteOptions(), key, value);
        if (!st.ok()) {
          std::fprintf(stderr, "put failed: %s\n", st.ToString().c_str());
          std::_Exit(1);
        }
        // Put() has returned, which under kEveryBatch means fsync has
        // returned, which means this write is on stable media. Only now may
        // we claim it. Reporting before the Put would be the bug this whole
        // test exists to catch.
        ReportAck(t, i);
      }
    });
  }
  for (auto& th : threads) th.join();  // never reached; we get SIGKILLed
  delete db;
  return 0;
}
