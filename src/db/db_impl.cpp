#include "db/db_impl.h"

#include <cstdio>
#include <vector>

#include "util/coding.h"

namespace lsm {

// ===========================================================================
// THE WRITE PATH -- the ordering here is the whole ballgame
// ===========================================================================
// For a Put to be durable AND for recovery to produce a correct state, three
// things must happen in exactly this order:
//
//   1. Append the batch to the write-ahead log.
//   2. fsync the log (if the policy says so). <-- durability happens HERE
//   3. Apply the batch to the memtable.
//   4. Advance last_sequence_.
//   5. Return success to the caller.
//
// Why log BEFORE memtable: the memtable is volatile. If we applied to memory
// first and then crashed before the log write, a reader in this process would
// have seen a value that does not exist after restart -- the database would
// have lied. Writing the durable record first means the only possible
// disagreement is the safe direction: the log knows about a write that memory
// does not yet, and recovery fixes that by replaying.
//
// Why the fsync is before step 3 and not after step 5: because "acknowledged"
// has to mean "durable". The moment Put() returns, the caller is entitled to
// assume a power cut cannot undo it. Any fsync after the return is a lie.
//
// What a crash at each point leaves behind:
//   before 1  -- nothing happened. Caller got no ack.
//   during 1  -- partial record in the log; the CRC catches it and recovery
//                drops it. Caller got no ack.
//   after 1, before 2 -- record is in the page cache. A kill -9 keeps it (the
//                kernel owns those pages); a power cut loses it. Caller got no
//                ack either way, so both are correct.
//   after 2, before 3 -- durable on disk but not in memory. Recovery replays
//                it. Caller got no ack, so the write appearing is a benign
//                surplus, not a correctness violation.
//   after 3, before 5 -- fully applied. Recovery replays it, idempotently.
// ===========================================================================

DBImpl::DBImpl(const Options& options, std::string dbname)
    : options_(options),
      dbname_(std::move(dbname)),
      mem_(new MemTable(internal_comparator_)),
      last_sync_millis_(NowMillis()) {
  mem_->Ref();
}

DBImpl::~DBImpl() {
  std::lock_guard<std::mutex> lock(mu_);
  if (log_) {
    // Flush, not Sync. A clean shutdown is not a durability point unless the
    // caller asked for one -- and pretending otherwise would hide a missing
    // SyncWAL() call in the caller's code until the day the machine
    // actually lost power.
    log_->Flush();
  }
  if (logfile_) {
    logfile_->Close();
  }
  if (mem_ != nullptr) mem_->Unref();
}

// ------------------------------------------------------------------ recovery

namespace {

// Applies a replayed batch to the memtable and tracks the highest sequence
// number seen. One Handler, used by both recovery and the normal write path,
// so there is exactly one piece of code that knows how a batch maps onto the
// memtable.
class MemTableInserter final : public WriteBatch::Handler {
 public:
  MemTableInserter(MemTable* mem, uint64_t* max_seq)
      : mem_(mem), max_seq_(max_seq) {}

  void Put(uint64_t seq, const Slice& key, const Slice& value) override {
    mem_->Add(seq, kTypeValue, key, value);
    if (seq > *max_seq_) *max_seq_ = seq;
  }
  void Delete(uint64_t seq, const Slice& key) override {
    // A tombstone carries an empty value. It is a real entry in the memtable,
    // not the absence of one.
    mem_->Add(seq, kTypeDeletion, key, Slice());
    if (seq > *max_seq_) *max_seq_ = seq;
  }

 private:
  MemTable* mem_;
  uint64_t* max_seq_;
};

// Reports log corruption. In Phase 1 this prints to stderr; in a real
// deployment it would feed a metric and a log line, because silent corruption
// is how a data-loss incident becomes a mystery.
class LogReporter final : public log::Reader::Reporter {
 public:
  explicit LogReporter(std::string fname) : fname_(std::move(fname)) {}

  void Corruption(size_t bytes, const Status& status) override {
    dropped_bytes_ += bytes;
    events_++;
    std::fprintf(stderr, "[lsm] WAL corruption in %s: dropped %zu bytes: %s\n",
                 fname_.c_str(), bytes, status.ToString().c_str());
  }

  size_t dropped_bytes() const { return dropped_bytes_; }
  int events() const { return events_; }

 private:
  std::string fname_;
  size_t dropped_bytes_ = 0;
  int events_ = 0;
};

}  // namespace

Status DBImpl::Recover() {
  if (!DirExists(dbname_)) {
    if (!options_.create_if_missing) {
      return Status::InvalidArgument(dbname_, "does not exist (create_if_missing is false)");
    }
    Status s = CreateDir(dbname_);
    if (!s.ok()) return s;
    // The directory entry for the new database directory must itself be
    // durable, or a power cut can leave us with no database at all. Sync the
    // PARENT of dbname_. "." is the right parent for a relative path.
    const size_t slash = dbname_.find_last_of('/');
    const std::string parent = (slash == std::string::npos) ? "." : dbname_.substr(0, slash);
    SyncDirectory(parent);  // best effort; some filesystems refuse
  } else if (options_.error_if_exists) {
    return Status::InvalidArgument(dbname_, "exists (error_if_exists is true)");
  }

  const std::string wal = WalFileName(dbname_);

  // --- replay ---
  if (FileExists(wal)) {
    std::unique_ptr<SequentialFile> file;
    Status s = SequentialFile::Open(wal, &file);
    if (!s.ok()) return s;

    LogReporter reporter(wal);
    log::Reader reader(file.get(), &reporter, options_.paranoid_checks);

    std::string scratch;
    Slice record;
    WriteBatch batch;
    uint64_t max_seq = 0;
    uint64_t records = 0;

    while (reader.ReadRecord(&record, &scratch)) {
      s = batch.SetContents(record);
      if (!s.ok()) {
        // A record that passed its CRC but is structurally nonsense. Rare and
        // alarming: it means either a bug in our encoder or corruption that
        // happened to preserve the checksum. Report and skip rather than
        // refusing to open.
        std::fprintf(stderr, "[lsm] skipping malformed batch at offset %llu: %s\n",
                     static_cast<unsigned long long>(reader.LastRecordOffset()),
                     s.ToString().c_str());
        continue;
      }
      MemTableInserter inserter(mem_, &max_seq);
      s = batch.Iterate(&inserter);
      if (!s.ok()) {
        std::fprintf(stderr, "[lsm] partial batch at offset %llu: %s\n",
                     static_cast<unsigned long long>(reader.LastRecordOffset()),
                     s.ToString().c_str());
      }
      records++;
    }

    last_sequence_ = max_seq;
    // "entries" deliberately, not "keys": a tombstone occupies a memtable
    // entry but is not a live key, so this number is legitimately higher than
    // what an iterator will show you. Conflating the two is how you end up
    // confused about where a deleted key went.
    std::fprintf(stderr,
                 "[lsm] recovered %llu log records -> %zu memtable entries "
                 "(tombstones included), sequence %llu%s\n",
                 static_cast<unsigned long long>(records), mem_->NumEntries(),
                 static_cast<unsigned long long>(last_sequence_),
                 reporter.events() ? " (WITH CORRUPTION, see above)" : "");
  }

  // --- reopen for appending ---
  //
  // We append to the existing log rather than starting a fresh one. The
  // alternative (write a new log, delete the old) needs the MANIFEST from
  // Phase 2 to be crash-safe, because between creating the new file and
  // deleting the old one there is a window where recovery cannot tell which
  // is authoritative.
  uint64_t existing_size = 0;
  if (FileExists(wal)) {
    Status s = GetFileSize(wal, &existing_size);
    if (!s.ok()) return s;
  }

  Status s = WritableFile::Open(wal, /*append=*/true,
                                options_.wal_write_buffer_bytes, &logfile_);
  if (!s.ok()) return s;

  // The writer must know where it sits in the 32 KiB block grid, or its first
  // record will straddle a boundary the reader does not expect.
  log_ = std::make_unique<log::Writer>(logfile_.get(), existing_size);

  // Make the log file's own directory entry durable before we acknowledge any
  // write into it. See the directory trap in env.h.
  return SyncDirectory(dbname_);
}

// ------------------------------------------------------------------ writes

bool DBImpl::ShouldSync(const WriteOptions& options) {
  if (options.sync) return true;
  switch (options_.sync_policy) {
    case SyncPolicy::kNever:
      return false;
    case SyncPolicy::kEveryBatch:
      return true;
    case SyncPolicy::kInterval: {
      const uint64_t now = NowMillis();
      if (now - last_sync_millis_ >= options_.sync_interval_ms) {
        last_sync_millis_ = now;
        return true;
      }
      return false;
    }
  }
  return true;  // unreachable; default to the safe answer
}

Status DBImpl::Write(const WriteOptions& options, WriteBatch* updates) {
  if (updates == nullptr || updates->Count() == 0) return Status::OK();

  std::lock_guard<std::mutex> lock(mu_);

  // Assign sequence numbers: this batch's operations occupy
  // [last_sequence_+1, last_sequence_+Count()].
  const uint64_t first_seq = last_sequence_ + 1;
  updates->SetSequence(first_seq);

  // STEP 1: durable record first. See the comment at the top of this file.
  Status s = log_->AddRecord(updates->Contents());
  if (!s.ok()) {
    // The log may now hold a partial record. We do NOT touch the memtable, so
    // in-memory state stays consistent with what was acknowledged, and
    // recovery will drop the partial record on its checksum.
    return s;
  }

  // STEP 2: durability barrier.
  if (ShouldSync(options)) {
    s = log_->Sync();
    if (!s.ok()) return s;
  } else {
    // Still push out of our own buffer so a process crash (as opposed to a
    // power cut) cannot lose it.
    s = log_->Flush();
    if (!s.ok()) return s;
  }

  // STEP 3: now, and only now, make it visible in memory.
  uint64_t max_seq = last_sequence_;
  MemTableInserter inserter(mem_, &max_seq);
  s = updates->Iterate(&inserter);
  if (!s.ok()) return s;  // our own encoder is broken; the log record is fine

  // STEP 4.
  last_sequence_ = first_seq + updates->Count() - 1;
  return Status::OK();
}

Status DBImpl::Put(const WriteOptions& options, const Slice& key, const Slice& value) {
  WriteBatch batch;
  batch.Put(key, value);
  return Write(options, &batch);
}

Status DBImpl::Delete(const WriteOptions& options, const Slice& key) {
  WriteBatch batch;
  batch.Delete(key);
  return Write(options, &batch);
}

Status DBImpl::SyncWAL() {
  std::lock_guard<std::mutex> lock(mu_);
  if (!log_) return Status::OK();
  last_sync_millis_ = NowMillis();
  return log_->Sync();
}

// ------------------------------------------------------------------ reads

Status DBImpl::Get(const ReadOptions&, const Slice& key, std::string* value) {
  std::lock_guard<std::mutex> lock(mu_);

  // Read as of the latest sequence. Passing a smaller number here is all a
  // snapshot read requires -- the lookup key carries it, and the internal key
  // ordering does the rest.
  const LookupKey lkey(key, last_sequence_);

  Status s;
  if (mem_->Get(lkey, value, &s)) {
    return s;  // OK with the value, or NotFound from a tombstone
  }
  // Next phase: on a false return the search descends into the SSTables,
  // newest level first, consulting each file's bloom filter before opening it.
  return Status::NotFound("not found", key);
}

Iterator* DBImpl::NewIterator(const ReadOptions&) {
  std::lock_guard<std::mutex> lock(mu_);
  // The memtable iterator yields every version and every tombstone in
  // internal order; NewDBIterator collapses that to the user-facing view as
  // of a sequence number. Once SSTables exist, the only change here is that
  // the inner iterator becomes a MergingIterator over the memtable plus every
  // level -- the DBIter wrapper does not change at all, which is the payoff
  // for separating the two layers now.
  //
  // No copying any more: Phase 1 snapshotted the whole map because a std::map
  // cannot be iterated while it is mutated. The skip list can, so this is
  // O(1) and the iterator sees a consistent view without duplicating data.
  return NewDBIterator(mem_->NewIterator(), last_sequence_);
}

Iterator* DBImpl::NewInternalIteratorForTest(SequenceNumber sequence) {
  std::lock_guard<std::mutex> lock(mu_);
  return NewDBIterator(mem_->NewIterator(), sequence);
}

uint64_t DBImpl::LatestSequence() const {
  std::lock_guard<std::mutex> lock(mu_);
  return last_sequence_;
}

// ------------------------------------------------------------------ factory

Status DB::Open(const Options& options, const std::string& name, DB** dbptr) {
  *dbptr = nullptr;
  auto impl = std::make_unique<DBImpl>(options, name);
  Status s = impl->Recover();
  if (!s.ok()) return s;
  *dbptr = impl.release();
  return Status::OK();
}

Status DestroyDB(const std::string& name, const Options&) {
  if (!DirExists(name)) return Status::OK();
  std::vector<std::string> children;
  Status s = GetChildren(name, &children);
  if (!s.ok()) return s;
  for (const auto& child : children) {
    Status del = RemoveFile(name + "/" + child);
    if (!del.ok() && s.ok()) s = del;
  }
  Status rd = RemoveDir(name);
  if (!rd.ok() && s.ok()) s = rd;
  return s;
}

}  // namespace lsm
