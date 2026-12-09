// demo -- the smallest useful program that exercises the whole engine.
//
// Build it along with everything else, then run it and look at the log file
// it leaves behind with lsm_hexdump. It is deliberately short enough to read
// in one sitting and prints what it is doing at each step.
//
//   ninja -C build
//   ./build/demo /tmp/demo_db
//   ./build/lsm_hexdump /tmp/demo_db/000001.log
#include <cstdio>
#include <memory>
#include <string>

#include "lsm/db.h"

namespace {

void Show(lsm::DB* db, const std::string& key) {
  std::string value;
  const lsm::Status s = db->Get(lsm::ReadOptions(), key, &value);
  if (s.IsNotFound()) {
    std::printf("  get(%-10s) -> NOT FOUND\n", ("\"" + key + "\"").c_str());
  } else if (!s.ok()) {
    std::printf("  get(%-10s) -> error: %s\n", ("\"" + key + "\"").c_str(),
                s.ToString().c_str());
  } else {
    std::printf("  get(%-10s) -> \"%s\"\n", ("\"" + key + "\"").c_str(), value.c_str());
  }
}

}  // namespace

int main(int argc, char** argv) {
  const std::string path = (argc > 1) ? argv[1] : "/tmp/demo_db";

  lsm::Options options;
  options.create_if_missing = true;
  // kEveryBatch: every Put fsyncs before returning, so "Put returned" means
  // "a power cut cannot undo this". Change it to kNever and compare the
  // hexdump and the timing -- see docs/02-exercises.md, exercise 9.
  options.sync_policy = lsm::SyncPolicy::kEveryBatch;

  std::printf("=== opening %s ===\n", path.c_str());
  std::printf("(a successful open means the log has ALREADY been replayed)\n");

  lsm::DB* raw = nullptr;
  lsm::Status s = lsm::DB::Open(options, path, &raw);
  if (!s.ok()) {
    std::fprintf(stderr, "open failed: %s\n", s.ToString().c_str());
    return 1;
  }
  std::unique_ptr<lsm::DB> db(raw);
  std::printf("sequence number after recovery: %llu\n\n",
              static_cast<unsigned long long>(db->LatestSequence()));

  std::printf("=== two single puts ===\n");
  db->Put(lsm::WriteOptions(), "city", "bangalore");
  db->Put(lsm::WriteOptions(), "lang", "c++");
  std::printf("  wrote city, lang  (sequence now %llu)\n\n",
              static_cast<unsigned long long>(db->LatestSequence()));

  std::printf("=== one atomic batch: a put and a delete together ===\n");
  {
    lsm::WriteBatch batch;
    batch.Put("user:1", "kashyap");
    batch.Delete("city");
    std::printf("  batch holds %u operations, %zu encoded bytes\n",
                batch.Count(), batch.ByteSize());
    db->Write(lsm::WriteOptions(), &batch);
  }
  std::printf("  wrote batch       (sequence now %llu)\n",
              static_cast<unsigned long long>(db->LatestSequence()));
  std::printf("  note: two operations consumed TWO sequence numbers\n\n");

  std::printf("=== reads ===\n");
  Show(db.get(), "city");       // deleted by the batch: a tombstone shadows it
  Show(db.get(), "lang");
  Show(db.get(), "user:1");
  Show(db.get(), "missing");
  std::printf("\n");

  std::printf("=== ordered scan ===\n");
  {
    std::unique_ptr<lsm::Iterator> it(db->NewIterator(lsm::ReadOptions()));
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      std::printf("  %-10s -> %s\n", it->key().ToString().c_str(),
                  it->value().ToString().c_str());
    }
    std::printf("  (\"city\" is absent: the iterator skips tombstones)\n\n");
  }

  std::printf("=== prefix scan, the thing a hash table cannot do ===\n");
  for (int i = 0; i < 5; i++) {
    db->Put(lsm::WriteOptions(), "user:" + std::to_string(100 + i),
            "person_" + std::to_string(i));
  }
  {
    std::unique_ptr<lsm::Iterator> it(db->NewIterator(lsm::ReadOptions()));
    // Seek lands on the first key >= "user:1", which is what makes a prefix
    // scan a seek plus a walk rather than a full table scan.
    for (it->Seek("user:1"); it->Valid() && it->key().starts_with("user:1"); it->Next()) {
      std::printf("  %-10s -> %s\n", it->key().ToString().c_str(),
                  it->value().ToString().c_str());
    }
  }

  std::printf("\n=== done ===\n");
  std::printf("now run:  ./build/lsm_hexdump %s/000001.log\n", path.c_str());
  std::printf("and read every byte you just wrote.\n");
  return 0;
}
