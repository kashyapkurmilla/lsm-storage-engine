// DB: the entire public surface of the engine.
//
// Five calls, as the brief specifies: open a directory, Put, Get, Delete, and
// an ordered iterator. No SQL, no server, no query planner. Everything else in
// this repository is an implementation detail of these five.
#pragma once

#include <memory>
#include <string>

#include "lsm/iterator.h"
#include "lsm/options.h"
#include "lsm/slice.h"
#include "lsm/status.h"
#include "lsm/write_batch.h"

namespace lsm {

class DB {
 public:
  // Open (or create) the database rooted at directory `name`.
  //
  // On success *dbptr owns a live DB and the caller must delete it. On failure
  // *dbptr is left untouched. Opening performs crash recovery: the write-ahead
  // log is replayed into memory before this call returns, so a successful Open
  // means the database is already consistent with the last durable write.
  static Status Open(const Options& options, const std::string& name, DB** dbptr);

  DB() = default;
  DB(const DB&) = delete;
  DB& operator=(const DB&) = delete;
  virtual ~DB() = default;

  virtual Status Put(const WriteOptions& options, const Slice& key, const Slice& value) = 0;

  // Removing a key that is not present is NOT an error. It writes a tombstone
  // regardless, because the engine cannot cheaply know whether an older record
  // for that key exists in some file on disk, and guessing wrong would
  // resurrect deleted data.
  virtual Status Delete(const WriteOptions& options, const Slice& key) = 0;

  // Apply every mutation in the batch atomically.
  virtual Status Write(const WriteOptions& options, WriteBatch* updates) = 0;

  // Returns Status::NotFound when the key is absent. A tombstone counts as
  // absent -- that distinction is invisible from out here, and should be.
  virtual Status Get(const ReadOptions& options, const Slice& key, std::string* value) = 0;

  // Caller owns the returned iterator and must delete it before the DB.
  virtual Iterator* NewIterator(const ReadOptions& options) = 0;

  // Flush buffered log data and fsync it. Lets a caller running with a relaxed
  // SyncPolicy create a durability point on demand.
  virtual Status SyncWAL() = 0;

  // Last sequence number assigned. Diagnostics and tests.
  virtual uint64_t LatestSequence() const = 0;
};

// Delete every file belonging to the database at `name`. Be certain.
Status DestroyDB(const std::string& name, const Options& options);

}  // namespace lsm
