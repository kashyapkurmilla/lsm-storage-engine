// env.h -- the thin layer between the engine and the operating system.
//
// Everything that touches a syscall goes through here. That matters for three
// reasons: it keeps POSIX-specific code out of the engine logic, it gives us
// one place to inject faults in tests, and it is where the durability
// semantics are written down instead of being folklore.
//
// ============================================================================
// WHAT HAPPENS TO A BYTE YOU WRITE  (read this before touching Sync())
// ============================================================================
// Four places your data can be, from least to most durable:
//
//   1. USER-SPACE BUFFER. Our own `buf_` below, and the same thing FILE* does
//      with its stdio buffer. Lost if the *process* dies. This is why a
//      printf-based log loses its last lines on a segfault.
//
//   2. KERNEL PAGE CACHE. write(2) copies your bytes here and returns. The
//      data is now visible to every other process and survives your process
//      being killed -- kill -9 cannot lose it, because the kernel owns it.
//      It does NOT survive the machine losing power.
//
//   3. DEVICE CACHE. The kernel eventually writes pages out to the drive. The
//      drive may hold them in its own volatile DRAM cache and report success
//      immediately. Still lost on power failure, unless the drive has a
//      capacitor-backed cache (enterprise SSDs do; most consumer ones do not).
//
//   4. STABLE MEDIA. The NAND cells or the platter. This is durability.
//
// fsync(2) is the barrier that pushes 2 -> 4 and does not return until the
// device says it is done. That is why it costs a round trip (~20-60us on
// NVMe, ~0.5-2ms on a spinning disk) and why batching matters so much.
//
// fdatasync(2) is fsync without flushing metadata that is not needed to read
// the data back -- mtime, for instance. It DOES flush a size change, which is
// the only metadata an appending log file changes, so for our write-ahead log
// fdatasync is both correct and measurably cheaper. For a file we just
// created, it is not enough: see SyncDirectory.
//
// THE DIRECTORY TRAP (the classic data-loss bug):
// Creating a file adds an entry to its parent directory, and that entry is
// itself metadata living in the directory's own blocks. You can create a
// file, write to it, fsync the file -- and after a power cut find that the
// file does not exist, because the directory entry never reached the disk.
// Every durable file creation must be followed by an fsync of the directory
// that contains it. This is the single most commonly skipped step in
// hand-rolled storage code, and it is why SyncDirectory exists.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "lsm/slice.h"
#include "lsm/status.h"

namespace lsm {

// An append-only file with a user-space buffer.
class WritableFile {
 public:
  // `append` false truncates an existing file; true opens at the end.
  static Status Open(const std::string& fname, bool append, size_t buffer_bytes,
                     std::unique_ptr<WritableFile>* result);

  WritableFile(const WritableFile&) = delete;
  WritableFile& operator=(const WritableFile&) = delete;
  ~WritableFile();

  // Copies into the user-space buffer, spilling to write(2) when full. Large
  // appends bypass the buffer entirely rather than being chopped into
  // buffer-sized memcpys.
  Status Append(const Slice& data);

  // User-space buffer -> page cache. Does NOT make anything durable.
  Status Flush();

  // Flush, then fdatasync. Returns only once the device has acknowledged.
  Status Sync();

  Status Close();

  // Bytes handed to Append so far, buffered or not.
  uint64_t FileSize() const { return file_size_; }

  const std::string& filename() const { return filename_; }

 private:
  WritableFile(int fd, std::string filename, size_t buffer_bytes);

  // Pushes exactly n bytes through write(2), looping on short writes. A
  // write() to a regular file can legally return fewer bytes than requested
  // (a signal arrives, the disk fills); treating that as success is a silent
  // corruption bug.
  Status WriteRaw(const char* data, size_t n);

  int fd_;
  std::string filename_;
  std::vector<char> buf_;
  size_t pos_ = 0;
  uint64_t file_size_ = 0;
  bool closed_ = false;
};

// A file read forward from the beginning. Used only by recovery, which never
// seeks backwards, so this never needs pread.
class SequentialFile {
 public:
  static Status Open(const std::string& fname, std::unique_ptr<SequentialFile>* result);

  SequentialFile(const SequentialFile&) = delete;
  SequentialFile& operator=(const SequentialFile&) = delete;
  ~SequentialFile();

  // Reads up to n bytes into `scratch` and points *result at them. A short
  // read (result->size() < n) means end of file, not an error.
  Status Read(size_t n, Slice* result, char* scratch);
  Status Skip(uint64_t n);

 private:
  explicit SequentialFile(int fd, std::string filename);
  int fd_;
  std::string filename_;
};

// ------------------------------------------------------------------ fs utils
Status CreateDir(const std::string& dirname);
Status RemoveDir(const std::string& dirname);
Status RemoveFile(const std::string& fname);
Status RenameFile(const std::string& from, const std::string& to);
Status GetChildren(const std::string& dirname, std::vector<std::string>* result);
Status GetFileSize(const std::string& fname, uint64_t* size);
bool FileExists(const std::string& fname);
bool DirExists(const std::string& dirname);

// fsync the directory itself, making recent creations and renames inside it
// durable. See the directory trap above.
Status SyncDirectory(const std::string& dirname);

// Milliseconds since an arbitrary fixed point, monotonic. Used for the
// interval sync policy; never for anything stored on disk.
uint64_t NowMillis();

}  // namespace lsm
