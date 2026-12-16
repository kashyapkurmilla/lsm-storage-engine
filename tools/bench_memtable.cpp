// bench_memtable -- the skip list against std::map, on the same keys.
//
// This exists to answer an honest question: the memtable was rewritten from a
// red-black tree to a skip list, so is it actually faster? The answer is
// nuanced, and pretending otherwise would be worse than not measuring.
//
// Not a rigorous benchmark: no warmup, no repetition, no statistics. Treat the
// numbers as an order of magnitude.
//
// Usage: bench_memtable [num_keys] [value_size]
#include <algorithm>
#include <chrono>
#include <memory>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "db/dbformat.h"
#include "db/memtable.h"
#include "lsm/status.h"

namespace {

double Seconds(std::chrono::steady_clock::time_point a,
               std::chrono::steady_clock::time_point b) {
  return std::chrono::duration<double>(b - a).count();
}

std::string MakeKey(uint64_t i) {
  char buf[24];
  std::snprintf(buf, sizeof(buf), "key%016llu", static_cast<unsigned long long>(i));
  return std::string(buf);
}

}  // namespace

int main(int argc, char** argv) {
  const int n = (argc > 1) ? std::atoi(argv[1]) : 200000;
  const size_t value_size = (argc > 2) ? static_cast<size_t>(std::atoi(argv[2])) : 100;

  std::printf("bench_memtable: %d keys, %zu-byte values\n", n, value_size);
  std::printf("(a smoke test, not a benchmark -- no warmup, no repetition)\n\n");

  // Shuffled insertion order, which is the realistic case: a memtable receives
  // keys in whatever order the application writes them, not sorted.
  std::vector<uint64_t> order(static_cast<size_t>(n));
  for (int i = 0; i < n; i++) order[static_cast<size_t>(i)] = static_cast<uint64_t>(i);
  std::mt19937_64 rng(12345);
  std::shuffle(order.begin(), order.end(), rng);

  const std::string value(value_size, 'v');
  const lsm::InternalKeyComparator icmp{};

  // Sinks that get printed at the end. Without a consumer the optimiser is
  // entitled to delete a scan loop entirely -- which it did, and the first
  // run of this tool reported std::map scanning 200,000 entries in 0 ns.
  // A benchmark that measures nothing reports zero, not an error.
  size_t sl_sink = 0;
  size_t map_sink = 0;

  // ---------------------------------------------------------------- skip list
  double sl_insert = 0, sl_lookup = 0, sl_scan = 0;
  size_t sl_memory = 0;
  {
    lsm::MemTable* mem = new lsm::MemTable(icmp);
    mem->Ref();

    auto t0 = std::chrono::steady_clock::now();
    lsm::SequenceNumber seq = 1;
    for (uint64_t i : order) {
      mem->Add(seq++, lsm::kTypeValue, MakeKey(i), value);
    }
    auto t1 = std::chrono::steady_clock::now();
    sl_insert = Seconds(t0, t1);
    sl_memory = mem->ApproximateMemoryUsage();

    // Point lookups in random order, so the cache cannot help.
    t0 = std::chrono::steady_clock::now();
    uint64_t found = 0;
    for (uint64_t i : order) {
      const lsm::LookupKey lkey(MakeKey(i), lsm::kMaxSequenceNumber);
      std::string out;
      lsm::Status s;
      if (mem->Get(lkey, &out, &s)) found++;
    }
    t1 = std::chrono::steady_clock::now();
    sl_lookup = Seconds(t0, t1);
    if (found != static_cast<uint64_t>(n)) {
      std::fprintf(stderr, "BUG: skip list found %llu of %d\n",
                   static_cast<unsigned long long>(found), n);
      return 1;
    }

    t0 = std::chrono::steady_clock::now();
    {
      std::unique_ptr<lsm::Iterator> it(mem->NewIterator());
      for (it->SeekToFirst(); it->Valid(); it->Next()) {
        // Touch both key and value bytes, so the scan measures the same work
        // the map scan does and the optimiser cannot elide it.
        sl_sink += it->key().size() + static_cast<size_t>(it->value()[0]);
      }
    }
    t1 = std::chrono::steady_clock::now();
    sl_scan = Seconds(t0, t1);
    mem->Unref();
  }

  // ------------------------------------------------------------------ std::map
  double map_insert = 0, map_lookup = 0, map_scan = 0;
  {
    std::map<std::string, std::string> table;

    auto t0 = std::chrono::steady_clock::now();
    for (uint64_t i : order) table[MakeKey(i)] = value;
    auto t1 = std::chrono::steady_clock::now();
    map_insert = Seconds(t0, t1);

    t0 = std::chrono::steady_clock::now();
    uint64_t found = 0;
    for (uint64_t i : order) {
      if (table.find(MakeKey(i)) != table.end()) found++;
    }
    t1 = std::chrono::steady_clock::now();
    map_lookup = Seconds(t0, t1);
    if (found != static_cast<uint64_t>(n)) return 1;

    t0 = std::chrono::steady_clock::now();
    for (const auto& kv : table) {
      map_sink += kv.first.size() + static_cast<size_t>(kv.second[0]);
    }
    t1 = std::chrono::steady_clock::now();
    map_scan = Seconds(t0, t1);
  }

  std::printf("%-22s %12s %12s %10s\n", "operation", "skip list", "std::map", "ratio");
  auto row = [&](const char* name, double sl, double mp) {
    std::printf("%-22s %9.0f ns %9.0f ns %9.2fx\n", name, sl * 1e9 / n, mp * 1e9 / n,
                mp / sl);
  };
  row("insert", sl_insert, map_insert);
  row("point lookup", sl_lookup, map_lookup);
  row("full scan", sl_scan, map_scan);

  std::printf("\n(checksums %zu / %zu -- printed so the scan loops cannot be optimised away)\n",
              sl_sink, map_sink);
  std::printf("arena memory: %.1f MiB for %d keys (%.0f bytes/key)\n",
              static_cast<double>(sl_memory) / (1024.0 * 1024.0), n,
              static_cast<double>(sl_memory) / n);
  std::printf("\nRead the ratios with care. The skip list was NOT adopted because it\n");
  std::printf("wins a single-threaded race -- it is chosen because it supports\n");
  std::printf("lock-free reads concurrent with a writer, which std::map cannot do at\n");
  std::printf("any speed, and because it holds multiple versions of a key. Any\n");
  std::printf("single-threaded speed difference here is a side effect of the arena.\n");
  return 0;
}
