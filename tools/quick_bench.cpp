// quick_bench -- a smoke benchmark, NOT the YCSB harness.
//
// Its only job in Phase 1 is to make the cost of durability visible: the same
// workload under each sync policy. The real benchmark harness, with YCSB
// workloads A-F and a RocksDB comparison, arrives in Phase 5. Do not quote
// numbers from this tool as benchmark results -- it does no warmup, no
// repetition, and no statistics.
//
// Usage: quick_bench [num_writes] [value_size]
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "lsm/db.h"
#include "util/env.h"

namespace {

struct Result {
  const char* name;
  double seconds;
  double writes_per_sec;
  double usec_per_write;
};

Result RunOne(const char* name, lsm::SyncPolicy policy, int n, size_t value_size) {
  const std::string path = "/tmp/lsm_quick_bench";
  lsm::Options options;
  options.create_if_missing = true;
  options.sync_policy = policy;
  options.sync_interval_ms = 100;
  lsm::DestroyDB(path, options);

  lsm::DB* db = nullptr;
  lsm::Status s = lsm::DB::Open(options, path, &db);
  if (!s.ok()) {
    std::fprintf(stderr, "open failed: %s\n", s.ToString().c_str());
    std::exit(1);
  }

  const std::string value(value_size, 'v');
  const auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < n; i++) {
    char key[32];
    std::snprintf(key, sizeof(key), "key%012d", i);
    s = db->Put(lsm::WriteOptions(), key, value);
    if (!s.ok()) {
      std::fprintf(stderr, "put failed: %s\n", s.ToString().c_str());
      std::exit(1);
    }
  }
  const auto end = std::chrono::steady_clock::now();
  const double secs = std::chrono::duration<double>(end - start).count();

  delete db;
  lsm::DestroyDB(path, options);
  return {name, secs, n / secs, secs * 1e6 / n};
}

// Same number of writes, but batched: shows how much of the fsync cost is
// per-call rather than per-byte.
Result RunBatched(const char* name, int n, size_t value_size, int batch_size) {
  const std::string path = "/tmp/lsm_quick_bench";
  lsm::Options options;
  options.create_if_missing = true;
  options.sync_policy = lsm::SyncPolicy::kEveryBatch;
  lsm::DestroyDB(path, options);

  lsm::DB* db = nullptr;
  if (!lsm::DB::Open(options, path, &db).ok()) std::exit(1);

  const std::string value(value_size, 'v');
  const auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < n; i += batch_size) {
    lsm::WriteBatch batch;
    for (int j = 0; j < batch_size && i + j < n; j++) {
      char key[32];
      std::snprintf(key, sizeof(key), "key%012d", i + j);
      batch.Put(key, value);
    }
    if (!db->Write(lsm::WriteOptions(), &batch).ok()) std::exit(1);
  }
  const auto end = std::chrono::steady_clock::now();
  const double secs = std::chrono::duration<double>(end - start).count();
  delete db;
  lsm::DestroyDB(path, options);
  return {name, secs, n / secs, secs * 1e6 / n};
}

}  // namespace

int main(int argc, char** argv) {
  const int n = (argc > 1) ? std::atoi(argv[1]) : 50000;
  const size_t value_size = (argc > 2) ? static_cast<size_t>(std::atoi(argv[2])) : 100;

  std::printf("quick_bench: %d sequential puts, %zu-byte values\n", n, value_size);
  std::printf("(a smoke test, not a benchmark -- see Phase 5 for the real harness)\n\n");

  std::vector<Result> results;
  results.push_back(RunOne("sync=kNever        (page cache only)",
                           lsm::SyncPolicy::kNever, n, value_size));
  results.push_back(RunOne("sync=kInterval 100ms",
                           lsm::SyncPolicy::kInterval, n, value_size));
  results.push_back(RunOne("sync=kEveryBatch   (fsync per write)",
                           lsm::SyncPolicy::kEveryBatch, n, value_size));
  results.push_back(RunBatched("sync=kEveryBatch, 100 writes per batch",
                               n, value_size, 100));
  results.push_back(RunBatched("sync=kEveryBatch, 1000 writes per batch",
                               n, value_size, 1000));

  std::printf("%-42s %9s %14s %12s\n", "configuration", "seconds", "writes/sec", "us/write");
  for (const auto& r : results) {
    std::printf("%-42s %9.3f %14.0f %12.2f\n", r.name, r.seconds,
                r.writes_per_sec, r.usec_per_write);
  }
  std::printf("\nThe gap between the first and third rows is the cost of durability.\n");
  std::printf("The gap between the third and last rows is why batching exists.\n");
  return 0;
}
