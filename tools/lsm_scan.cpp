// lsm_scan -- open a database read-only and list what survived.
//
// Pair it with lsm_hexdump when you are studying corruption. hexdump shows
// you what is in the file; lsm_scan shows you what recovery decided to
// believe. The difference between the two is the whole subject of
// docs/02-exercises.md, tier 2.
//
// Recovery prints its own summary (and any corruption reports) to stderr, so
// redirect the two streams separately to see them apart:
//
//   ./build/lsm_scan /tmp/demo_db 2>/dev/null      # keys only
//   ./build/lsm_scan /tmp/demo_db 1>/dev/null      # recovery log only
//
// Usage: lsm_scan <db_path> [--keys-only] [--prefix P] [--count]
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>

#include "lsm/db.h"

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr,
                 "usage: %s <db_path> [--keys-only] [--prefix P] [--count]\n",
                 argv[0]);
    return 2;
  }
  const std::string path = argv[1];
  bool keys_only = false;
  bool count_only = false;
  std::string prefix;
  for (int i = 2; i < argc; i++) {
    if (std::strcmp(argv[i], "--keys-only") == 0) {
      keys_only = true;
    } else if (std::strcmp(argv[i], "--count") == 0) {
      count_only = true;
    } else if (std::strcmp(argv[i], "--prefix") == 0 && i + 1 < argc) {
      prefix = argv[++i];
    }
  }

  lsm::Options options;
  // Never create: this tool inspects, it does not modify. If the directory is
  // not a database we want to hear about it rather than quietly make one.
  options.create_if_missing = false;
  options.paranoid_checks = true;

  lsm::DB* raw = nullptr;
  // Open() replays the log. Everything printed to stderr from here is
  // recovery talking.
  const lsm::Status s = lsm::DB::Open(options, path, &raw);
  if (!s.ok()) {
    std::fprintf(stderr, "open failed: %s\n", s.ToString().c_str());
    return 1;
  }
  std::unique_ptr<lsm::DB> db(raw);

  std::unique_ptr<lsm::Iterator> it(db->NewIterator(lsm::ReadOptions()));
  long long n = 0;
  for (prefix.empty() ? it->SeekToFirst() : it->Seek(prefix);
       it->Valid(); it->Next()) {
    if (!prefix.empty() && !it->key().starts_with(prefix)) break;
    n++;
    if (count_only) continue;
    if (keys_only) {
      std::printf("%s\n", it->key().ToString().c_str());
    } else {
      std::printf("%-32s %s\n", it->key().ToString().c_str(),
                  it->value().ToString().c_str());
    }
  }
  if (!it->status().ok()) {
    std::fprintf(stderr, "scan error: %s\n", it->status().ToString().c_str());
    return 1;
  }
  std::fprintf(stderr, "live keys: %lld   sequence: %llu\n", n,
               static_cast<unsigned long long>(db->LatestSequence()));
  return 0;
}
