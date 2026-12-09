#pragma once

#include <cstdint>
#include <memory>

#include "db/log_format.h"
#include "lsm/slice.h"
#include "lsm/status.h"
#include "util/env.h"

namespace lsm::log {

// Appends logical records to a log file, fragmenting them across 32 KiB
// blocks as needed. One instance owns one file and is NOT thread-safe: the
// database serialises all writers behind a mutex, because the log is a single
// append point and interleaving two records would destroy framing.
class Writer {
 public:
  // Starts a new log. `file` must be positioned at offset 0.
  explicit Writer(WritableFile* file);

  // Resumes an existing log whose current length is `dest_length`, so the
  // first record lands correctly relative to the block grid.
  Writer(WritableFile* file, uint64_t dest_length);

  Writer(const Writer&) = delete;
  Writer& operator=(const Writer&) = delete;

  // Appends one logical record. On return the bytes are in the user-space
  // buffer at best -- call Sync() to make them durable.
  Status AddRecord(const Slice& slice);

  // Push the user-space buffer into the page cache. Survives process death,
  // not power loss.
  Status Flush();

  // Flush + fdatasync. Returns only when the device has acknowledged, and is
  // therefore the single point at which a write becomes durable.
  Status Sync();

 private:
  Status EmitPhysicalRecord(RecordType type, const char* ptr, size_t length);

  WritableFile* file_;  // not owned
  // Offset within the current 32 KiB block, i.e. file_length % kBlockSize.
  size_t block_offset_;
};

}  // namespace lsm::log
