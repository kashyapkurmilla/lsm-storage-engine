#pragma once

#include <cstddef>
#include <cstdint>

namespace lsm {

// How hard the write-ahead log works to get bytes onto the physical device.
//
// This is THE durability/throughput dial, and the whole point of making it a
// knob is that there is no universally right answer. See docs/01-wal-format.md
// for the full discussion of what each level actually guarantees.
enum class SyncPolicy {
  // write(2) only. Bytes reach the OS page cache and no further. A process
  // crash (kill -9, segfault, assert) loses nothing, because the page cache
  // belongs to the kernel and outlives the process. A machine crash or power
  // loss loses everything still in the cache -- potentially seconds of writes.
  kNever,

  // fsync(2) after every batch, before the Put() returns. A power cut loses
  // nothing that was acknowledged. This costs a device round trip per write:
  // roughly 20-60us on NVMe, 0.5-2ms on a spinning disk. It is the only
  // setting under which "zero acknowledged writes lost" is a true claim.
  kEveryBatch,

  // fsync(2) at most every `sync_interval_ms`. The pragmatic middle: bounds
  // the loss window in *time* instead of eliminating it. This is what most
  // production deployments actually run, and what MySQL's
  // innodb_flush_log_at_trx_commit=2 and Postgres's synchronous_commit=off
  // amount to.
  kInterval,
};

struct Options {
  // Create the database directory if it is missing.
  bool create_if_missing = true;

  // Refuse to open a directory that already contains a database.
  bool error_if_exists = false;

  // Verify the CRC of every log record during recovery. Costs ~1 GB/s of CPU
  // on the recovery path. Leaving this on is almost always right: the whole
  // reason the checksum is on disk is to be checked.
  bool paranoid_checks = true;

  SyncPolicy sync_policy = SyncPolicy::kEveryBatch;

  // Only consulted when sync_policy == kInterval.
  uint64_t sync_interval_ms = 1000;

  // Bytes buffered in user space before we issue a write(2). Larger means
  // fewer syscalls; smaller means a tighter bound on what a *process* crash
  // can lose when sync_policy is kNever.
  size_t wal_write_buffer_bytes = 64 * 1024;
};

struct ReadOptions {
  // Verify checksums of data read from disk. (Used from Phase 2 onward, when
  // reads can actually touch disk; in Phase 1 every read is from memory.)
  bool verify_checksums = true;
};

struct WriteOptions {
  // Force an fsync for this one write, whatever the database-wide policy says.
  // Lets a caller run fast by default and pay for durability only at the
  // moments that matter (a checkpoint, a user-visible commit).
  bool sync = false;
};

}  // namespace lsm
