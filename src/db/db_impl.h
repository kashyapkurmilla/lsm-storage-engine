#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

#include "db/log_reader.h"
#include "db/log_writer.h"
#include "db/memtable.h"
#include "lsm/db.h"
#include "util/env.h"

namespace lsm {

// Filenames. Phase 2 replaces the single fixed log with numbered files
// (000001.log, 000002.log, ...) tracked by a MANIFEST, which is what lets the
// engine have several logs alive at once while a memtable is being flushed.
// Phase 1 needs exactly one, so a constant name is honest and simpler.
inline std::string WalFileName(const std::string& dbname) {
  return dbname + "/000001.log";
}
inline std::string LockFileName(const std::string& dbname) {
  return dbname + "/LOCK";
}

class DBImpl final : public DB {
 public:
  DBImpl(const Options& options, std::string dbname);
  ~DBImpl() override;

  Status Put(const WriteOptions& options, const Slice& key, const Slice& value) override;
  Status Delete(const WriteOptions& options, const Slice& key) override;
  Status Write(const WriteOptions& options, WriteBatch* updates) override;
  Status Get(const ReadOptions& options, const Slice& key, std::string* value) override;
  Iterator* NewIterator(const ReadOptions& options) override;
  Status SyncWAL() override;
  uint64_t LatestSequence() const override;

  // Called once by DB::Open. Replays the log into the memtable, then opens the
  // log for appending.
  Status Recover();

 private:
  // Decides whether this batch needs an fsync, per the policy and the
  // per-write override.
  bool ShouldSync(const WriteOptions& options);

  const Options options_;
  const std::string dbname_;

  // Guards everything below. One mutex for the whole database is the right
  // call in Phase 1: the log is a single append point, so writes serialise
  // regardless, and a reader-writer lock would add contention without adding
  // parallelism until the memtable itself is concurrent (Phase 2's skip list).
  mutable std::mutex mu_;

  std::unique_ptr<MemTable> mem_;
  std::unique_ptr<WritableFile> logfile_;
  std::unique_ptr<log::Writer> log_;

  // Highest sequence number assigned so far. Monotonic, never reused, and
  // recovered from the log on open.
  uint64_t last_sequence_ = 0;

  uint64_t last_sync_millis_ = 0;
};

}  // namespace lsm
