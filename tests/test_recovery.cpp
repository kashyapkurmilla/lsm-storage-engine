#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <thread>
#include <random>
#include <string>
#include <vector>

#include "db/db_impl.h"
#include "lsm/db.h"
#include "testing.h"
#include "util/env.h"

namespace lsm {
namespace {

std::string TempDB(const char* tag) {
  return "/tmp/lsm_db_" + std::string(tag) + "_" + std::to_string(::getpid());
}

// Opens a database at `path`, having removed anything already there.
DB* FreshOpen(const std::string& path, Options opts = Options()) {
  DestroyDB(path, opts);
  DB* db = nullptr;
  Status s = DB::Open(opts, path, &db);
  if (!s.ok()) LSM_FAIL("open failed: " + s.ToString());
  return db;
}

DB* Reopen(const std::string& path, Options opts = Options()) {
  DB* db = nullptr;
  Status s = DB::Open(opts, path, &db);
  if (!s.ok()) LSM_FAIL("reopen failed: " + s.ToString());
  return db;
}

std::string Get(DB* db, const std::string& key) {
  std::string value;
  Status s = db->Get(ReadOptions(), key, &value);
  if (s.IsNotFound()) return "__NOT_FOUND__";
  if (!s.ok()) return "__ERROR__:" + s.ToString();
  return value;
}

}  // namespace

LSM_TEST(PutGetDelete) {
  const std::string p = TempDB("basic");
  DB* db = FreshOpen(p);
  ASSERT_OK(db->Put(WriteOptions(), "alpha", "one"));
  ASSERT_OK(db->Put(WriteOptions(), "beta", "two"));
  ASSERT_EQ(Get(db, "alpha"), std::string("one"));
  ASSERT_EQ(Get(db, "beta"), std::string("two"));
  ASSERT_EQ(Get(db, "gamma"), std::string("__NOT_FOUND__"));

  ASSERT_OK(db->Delete(WriteOptions(), "alpha"));
  ASSERT_EQ(Get(db, "alpha"), std::string("__NOT_FOUND__"));
  // Deleting a key that was never there is not an error -- it writes a
  // tombstone anyway, because the engine cannot know whether an older record
  // exists somewhere on disk.
  ASSERT_OK(db->Delete(WriteOptions(), "never_existed"));
  delete db;
  DestroyDB(p, Options());
}

LSM_TEST(OverwriteTakesTheNewerValue) {
  const std::string p = TempDB("overwrite");
  DB* db = FreshOpen(p);
  ASSERT_OK(db->Put(WriteOptions(), "k", "v1"));
  ASSERT_OK(db->Put(WriteOptions(), "k", "v2"));
  ASSERT_OK(db->Put(WriteOptions(), "k", "v3"));
  ASSERT_EQ(Get(db, "k"), std::string("v3"));
  delete db;

  // And after recovery, which replays all three records in order. If the
  // memtable's sequence-number comparison were backwards, this would come
  // back as v1.
  db = Reopen(p);
  ASSERT_EQ(Get(db, "k"), std::string("v3"));
  delete db;
  DestroyDB(p, Options());
}

LSM_TEST(DataSurvivesReopen) {
  const std::string p = TempDB("reopen");
  DB* db = FreshOpen(p);
  for (int i = 0; i < 500; i++) {
    ASSERT_OK(db->Put(WriteOptions(), "key" + std::to_string(i),
                      "value" + std::to_string(i * 7)));
  }
  const uint64_t seq_before = db->LatestSequence();
  delete db;

  db = Reopen(p);
  ASSERT_EQ(db->LatestSequence(), seq_before);
  for (int i = 0; i < 500; i++) {
    ASSERT_EQ(Get(db, "key" + std::to_string(i)),
              "value" + std::to_string(i * 7));
  }
  delete db;
  DestroyDB(p, Options());
}

LSM_TEST(TombstonesSurviveReopen) {
  // The subtle one. A delete is a record, not an erasure, so recovery must
  // replay it and end up with the key absent. If recovery skipped tombstones,
  // deleted data would come back from the dead on every restart.
  const std::string p = TempDB("tombstone");
  DB* db = FreshOpen(p);
  ASSERT_OK(db->Put(WriteOptions(), "doomed", "payload"));
  ASSERT_OK(db->Put(WriteOptions(), "kept", "payload"));
  ASSERT_OK(db->Delete(WriteOptions(), "doomed"));
  delete db;

  db = Reopen(p);
  ASSERT_EQ(Get(db, "doomed"), std::string("__NOT_FOUND__"));
  ASSERT_EQ(Get(db, "kept"), std::string("payload"));
  delete db;
  DestroyDB(p, Options());
}

LSM_TEST(ResurrectionAfterDeleteWorks) {
  const std::string p = TempDB("resurrect");
  DB* db = FreshOpen(p);
  ASSERT_OK(db->Put(WriteOptions(), "k", "first"));
  ASSERT_OK(db->Delete(WriteOptions(), "k"));
  ASSERT_OK(db->Put(WriteOptions(), "k", "second"));
  delete db;
  db = Reopen(p);
  ASSERT_EQ(Get(db, "k"), std::string("second"));
  delete db;
  DestroyDB(p, Options());
}

LSM_TEST(BatchIsAtomicAndSequenced) {
  const std::string p = TempDB("batch");
  DB* db = FreshOpen(p);

  WriteBatch batch;
  batch.Put("b1", "x");
  batch.Put("b2", "y");
  batch.Delete("b1");
  batch.Put("b3", "z");
  ASSERT_EQ(batch.Count(), 4u);
  ASSERT_OK(db->Write(WriteOptions(), &batch));

  // Within a batch, later operations shadow earlier ones, because each gets
  // the next sequence number.
  ASSERT_EQ(Get(db, "b1"), std::string("__NOT_FOUND__"));
  ASSERT_EQ(Get(db, "b2"), std::string("y"));
  ASSERT_EQ(Get(db, "b3"), std::string("z"));
  // Four operations consumed four sequence numbers.
  ASSERT_EQ(db->LatestSequence(), 4u);
  delete db;

  db = Reopen(p);
  ASSERT_EQ(Get(db, "b1"), std::string("__NOT_FOUND__"));
  ASSERT_EQ(Get(db, "b2"), std::string("y"));
  ASSERT_EQ(Get(db, "b3"), std::string("z"));
  ASSERT_EQ(db->LatestSequence(), 4u);
  delete db;
  DestroyDB(p, Options());
}

LSM_TEST(SequenceNumbersAreMonotonicAcrossReopens) {
  const std::string p = TempDB("seq");
  DB* db = FreshOpen(p);
  ASSERT_EQ(db->LatestSequence(), 0u);
  ASSERT_OK(db->Put(WriteOptions(), "a", "1"));
  ASSERT_EQ(db->LatestSequence(), 1u);
  ASSERT_OK(db->Put(WriteOptions(), "b", "2"));
  ASSERT_EQ(db->LatestSequence(), 2u);
  delete db;

  db = Reopen(p);
  // Recovery must restore the counter, not restart it. Reusing a sequence
  // number would make "which write is newer" unanswerable, and in Phase 4 it
  // would silently break snapshots.
  ASSERT_EQ(db->LatestSequence(), 2u);
  ASSERT_OK(db->Put(WriteOptions(), "c", "3"));
  ASSERT_EQ(db->LatestSequence(), 3u);
  delete db;
  DestroyDB(p, Options());
}

LSM_TEST(EmptyKeysAndValuesAreLegal) {
  const std::string p = TempDB("empty");
  DB* db = FreshOpen(p);
  ASSERT_OK(db->Put(WriteOptions(), "", "value for empty key"));
  ASSERT_OK(db->Put(WriteOptions(), "empty_value", ""));
  delete db;
  db = Reopen(p);
  ASSERT_EQ(Get(db, ""), std::string("value for empty key"));
  ASSERT_EQ(Get(db, "empty_value"), std::string(""));
  delete db;
  DestroyDB(p, Options());
}

LSM_TEST(KeysWithNulBytesAreLegal) {
  // Length-prefixed encoding means a key is an arbitrary byte string. If any
  // part of the pipeline used strlen, this test would fail.
  const std::string p = TempDB("nul");
  const std::string key("a\0b\0c", 5);
  const std::string value("x\0y", 3);
  DB* db = FreshOpen(p);
  ASSERT_OK(db->Put(WriteOptions(), key, value));
  delete db;
  db = Reopen(p);
  ASSERT_EQ(Get(db, key), value);
  delete db;
  DestroyDB(p, Options());
}

LSM_TEST(LargeValueSpanningBlocksSurvives) {
  // A 200 KB value forces the batch into a fragmented log record, so this
  // exercises FIRST/MIDDLE/LAST reassembly through the whole stack.
  const std::string p = TempDB("bigvalue");
  std::mt19937 rng(314);
  std::string big(200 * 1024, '\0');
  for (auto& c : big) c = static_cast<char>(rng() & 0xff);

  DB* db = FreshOpen(p);
  ASSERT_OK(db->Put(WriteOptions(), "big", big));
  ASSERT_OK(db->Put(WriteOptions(), "small", "s"));
  delete db;

  db = Reopen(p);
  ASSERT_TRUE(Get(db, "big") == big);
  ASSERT_EQ(Get(db, "small"), std::string("s"));
  delete db;
  DestroyDB(p, Options());
}

LSM_TEST(IteratorReturnsKeysInSortedOrder) {
  const std::string p = TempDB("iter");
  DB* db = FreshOpen(p);
  // Inserted out of order; must come back sorted.
  for (const char* k : {"delta", "alpha", "echo", "bravo", "charlie"}) {
    ASSERT_OK(db->Put(WriteOptions(), k, std::string("v_") + k));
  }
  ASSERT_OK(db->Delete(WriteOptions(), "charlie"));

  std::unique_ptr<Iterator> it(db->NewIterator(ReadOptions()));
  std::vector<std::string> keys;
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    keys.push_back(it->key().ToString());
  }
  ASSERT_OK(it->status());
  // "charlie" was deleted, so the iterator must not show it.
  ASSERT_EQ(keys.size(), 4u);
  ASSERT_EQ(keys[0], std::string("alpha"));
  ASSERT_EQ(keys[1], std::string("bravo"));
  ASSERT_EQ(keys[2], std::string("delta"));
  ASSERT_EQ(keys[3], std::string("echo"));
  it.reset();
  delete db;
  DestroyDB(p, Options());
}

LSM_TEST(IteratorSeekFindsFirstKeyAtOrAfterTarget) {
  const std::string p = TempDB("seek");
  DB* db = FreshOpen(p);
  for (const char* k : {"user:100", "user:200", "user:300"}) {
    ASSERT_OK(db->Put(WriteOptions(), k, "x"));
  }
  std::unique_ptr<Iterator> it(db->NewIterator(ReadOptions()));

  it->Seek("user:200");
  ASSERT_TRUE(it->Valid());
  ASSERT_EQ(it->key().ToString(), std::string("user:200"));

  // A target that does not exist lands on the next key -- this is what makes
  // prefix scans work.
  it->Seek("user:250");
  ASSERT_TRUE(it->Valid());
  ASSERT_EQ(it->key().ToString(), std::string("user:300"));

  it->Seek("user:999");
  ASSERT_FALSE(it->Valid());

  it->Seek("");
  ASSERT_TRUE(it->Valid());
  ASSERT_EQ(it->key().ToString(), std::string("user:100"));
  it.reset();
  delete db;
  DestroyDB(p, Options());
}

LSM_TEST(CreateIfMissingFalseRefusesToCreate) {
  Options opts;
  opts.create_if_missing = false;
  const std::string p = TempDB("nocreate");
  DestroyDB(p, opts);
  DB* db = nullptr;
  Status s = DB::Open(opts, p, &db);
  ASSERT_FALSE(s.ok());
  ASSERT_TRUE(db == nullptr);
}

LSM_TEST(ErrorIfExistsRefusesToReopen) {
  const std::string p = TempDB("exists");
  DB* db = FreshOpen(p);
  ASSERT_OK(db->Put(WriteOptions(), "k", "v"));
  delete db;

  Options opts;
  opts.error_if_exists = true;
  DB* db2 = nullptr;
  Status s = DB::Open(opts, p, &db2);
  ASSERT_FALSE(s.ok());
  DestroyDB(p, Options());
}

LSM_TEST(RelaxedSyncPolicyStillRecoversAfterCleanClose) {
  // With kNever, nothing is fsynced -- but the bytes still reach the page
  // cache, which outlives the process. So a clean close (or even a kill -9)
  // loses nothing; only a power cut would.
  Options opts;
  opts.sync_policy = SyncPolicy::kNever;
  const std::string p = TempDB("nosync");
  DB* db = FreshOpen(p, opts);
  for (int i = 0; i < 200; i++) {
    ASSERT_OK(db->Put(WriteOptions(), "k" + std::to_string(i), "v"));
  }
  delete db;

  db = Reopen(p, opts);
  for (int i = 0; i < 200; i++) {
    ASSERT_EQ(Get(db, "k" + std::to_string(i)), std::string("v"));
  }
  delete db;
  DestroyDB(p, opts);
}

LSM_TEST(PerWriteSyncOverridesTheDatabasePolicy) {
  Options opts;
  opts.sync_policy = SyncPolicy::kNever;
  const std::string p = TempDB("forcesync");
  DB* db = FreshOpen(p, opts);
  WriteOptions wo;
  wo.sync = true;  // this one write pays for durability
  ASSERT_OK(db->Put(wo, "important", "must survive"));
  ASSERT_OK(db->SyncWAL());
  delete db;
  db = Reopen(p, opts);
  ASSERT_EQ(Get(db, "important"), std::string("must survive"));
  delete db;
  DestroyDB(p, opts);
}

LSM_TEST(ManyReopensAccumulateCorrectly) {
  // Each reopen appends to the same log, so this checks that block alignment
  // on resume is right and that replay is idempotent over many sessions.
  const std::string p = TempDB("sessions");
  DestroyDB(p, Options());
  for (int session = 0; session < 10; session++) {
    DB* db = Reopen(p);
    for (int i = 0; i < 20; i++) {
      const int n = session * 20 + i;
      ASSERT_OK(db->Put(WriteOptions(), "k" + std::to_string(n),
                        "s" + std::to_string(session)));
    }
    delete db;
  }
  DB* db = Reopen(p);
  for (int n = 0; n < 200; n++) {
    ASSERT_EQ(Get(db, "k" + std::to_string(n)),
              "s" + std::to_string(n / 20));
  }
  ASSERT_EQ(db->LatestSequence(), 200u);
  delete db;
  DestroyDB(p, Options());
}

LSM_TEST(ConcurrentWritersAllSucceed) {
  // Exercises the database mutex. Under TSan this is the test that would
  // catch an unguarded read of last_sequence_ or of the memtable.
  //
  // Note what this does NOT test: parallelism. All four threads serialise
  // behind one mutex and behind the single log append point, so throughput
  // here is no better than one thread. That is correct for Phase 1 -- the log
  // is inherently a serial resource -- and it is why a reader-writer lock
  // would add contention without adding concurrency until the memtable itself
  // becomes lock-free in Phase 2.
  const std::string p = TempDB("concurrent");
  Options opts;
  opts.sync_policy = SyncPolicy::kNever;  // keep the test fast
  DB* db = FreshOpen(p, opts);

  constexpr int kThreads = 4;
  constexpr int kPerThread = 500;
  std::vector<std::thread> threads;
  std::atomic<int> failures{0};
  for (int t = 0; t < kThreads; t++) {
    threads.emplace_back([db, t, &failures]() {
      for (int i = 0; i < kPerThread; i++) {
        const std::string key = "t" + std::to_string(t) + ":" + std::to_string(i);
        if (!db->Put(WriteOptions(), key, "v" + std::to_string(i)).ok()) {
          failures++;
        }
      }
    });
  }
  for (auto& th : threads) th.join();
  ASSERT_EQ(failures.load(), 0);

  // Every write landed, and the sequence counter accounts for all of them
  // exactly once -- no lost updates, no double counting.
  for (int t = 0; t < kThreads; t++) {
    for (int i = 0; i < kPerThread; i++) {
      ASSERT_EQ(Get(db, "t" + std::to_string(t) + ":" + std::to_string(i)),
                "v" + std::to_string(i));
    }
  }
  ASSERT_EQ(db->LatestSequence(), static_cast<uint64_t>(kThreads * kPerThread));
  delete db;

  db = Reopen(p, opts);
  ASSERT_EQ(db->LatestSequence(), static_cast<uint64_t>(kThreads * kPerThread));
  for (int t = 0; t < kThreads; t++) {
    for (int i = 0; i < kPerThread; i++) {
      ASSERT_EQ(Get(db, "t" + std::to_string(t) + ":" + std::to_string(i)),
                "v" + std::to_string(i));
    }
  }
  delete db;
  DestroyDB(p, opts);
}

LSM_TEST(ReverseIterationMatchesForward) {
  // Backward iteration is the hard direction. Going forward, the first entry
  // for a user key is the newest, so the answer is immediate. Going backward
  // you meet the OLDEST version first and cannot know whether a newer one
  // exists until you step past the key entirely -- so DBIter has to carry a
  // candidate and only commit when the user key changes.
  //
  // This fixture is built to break a naive implementation: a key with two
  // versions (b), and a tombstone in the middle of the range (c).
  const std::string p = TempDB("reverse");
  DB* db = FreshOpen(p);
  for (const char* k : {"a", "b", "c", "d", "e"}) {
    ASSERT_OK(db->Put(WriteOptions(), k, std::string("v_") + k));
  }
  ASSERT_OK(db->Delete(WriteOptions(), "c"));
  ASSERT_OK(db->Put(WriteOptions(), "b", "v_b2"));

  std::vector<std::string> forward;
  {
    std::unique_ptr<Iterator> it(db->NewIterator(ReadOptions()));
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      forward.push_back(it->key().ToString() + "=" + it->value().ToString());
    }
    ASSERT_OK(it->status());
  }

  std::vector<std::string> reverse;
  {
    std::unique_ptr<Iterator> it(db->NewIterator(ReadOptions()));
    for (it->SeekToLast(); it->Valid(); it->Prev()) {
      reverse.push_back(it->key().ToString() + "=" + it->value().ToString());
    }
    ASSERT_OK(it->status());
  }
  std::reverse(reverse.begin(), reverse.end());

  // Four live keys: c is deleted, and b must show its NEWER value.
  ASSERT_EQ(forward.size(), 4u);
  ASSERT_EQ(forward[1], std::string("b=v_b2"));
  ASSERT_TRUE(reverse == forward);

  delete db;
  DestroyDB(p, Options());
}

LSM_TEST(MemTableKeepsEveryVersionNotJustTheLatest) {
  // The visible consequence of moving from std::map<user_key, Entry> to a skip
  // list over internal keys: writing the same key twice now stores TWO
  // entries, where Phase 1 stored one. That is required -- an SSTable has
  // nowhere to put a side table of versions, and compaction must see all of
  // them to decide what to discard.
  const std::string p = TempDB("versions");
  DB* db = FreshOpen(p);
  for (int i = 0; i < 10; i++) {
    ASSERT_OK(db->Put(WriteOptions(), "same_key", "v" + std::to_string(i)));
  }
  // Ten versions, ten sequence numbers, one live key.
  ASSERT_EQ(db->LatestSequence(), 10u);
  ASSERT_EQ(Get(db, "same_key"), std::string("v9"));

  std::unique_ptr<Iterator> it(db->NewIterator(ReadOptions()));
  int live = 0;
  for (it->SeekToFirst(); it->Valid(); it->Next()) live++;
  ASSERT_EQ(live, 1);  // the user-facing view still shows exactly one
  it.reset();
  delete db;
  DestroyDB(p, Options());
}

LSM_TEST(SnapshotSequenceReconstructsAnEarlierState) {
  // Phase 4 adds the public API for snapshots, but the mechanism is already
  // here: an iterator built at a lower sequence number sees the database as it
  // was at that moment. This goes through the internal plumbing directly to
  // prove the ordering actually supports it.
  const std::string p = TempDB("snapshot");
  DB* db = FreshOpen(p);
  ASSERT_OK(db->Put(WriteOptions(), "k", "first"));   // seq 1
  const uint64_t snapshot = db->LatestSequence();
  ASSERT_OK(db->Put(WriteOptions(), "k", "second"));  // seq 2
  ASSERT_OK(db->Put(WriteOptions(), "late", "x"));    // seq 3

  // Present-day view.
  ASSERT_EQ(Get(db, "k"), std::string("second"));

  auto* impl = static_cast<DBImpl*>(db);
  std::unique_ptr<Iterator> snap(impl->NewInternalIteratorForTest(snapshot));
  std::vector<std::string> seen;
  for (snap->SeekToFirst(); snap->Valid(); snap->Next()) {
    seen.push_back(snap->key().ToString() + "=" + snap->value().ToString());
  }
  // As of seq 1: k was "first", and "late" did not exist yet.
  ASSERT_EQ(seen.size(), 1u);
  ASSERT_EQ(seen[0], std::string("k=first"));

  snap.reset();
  delete db;
  DestroyDB(p, Options());
}

}  // namespace lsm

LSM_TEST_MAIN("test_recovery")
