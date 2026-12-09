#include "util/env.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <ctime>

namespace lsm {
namespace {

Status PosixError(const std::string& context, int err) {
  if (err == ENOENT) {
    return Status::NotFound(context, std::strerror(err));
  }
  return Status::IOError(context, std::strerror(err));
}

}  // namespace

// ============================================================ WritableFile

WritableFile::WritableFile(int fd, std::string filename, size_t buffer_bytes)
    : fd_(fd), filename_(std::move(filename)), buf_(buffer_bytes) {}

WritableFile::~WritableFile() {
  if (!closed_ && fd_ >= 0) {
    // Best effort. A destructor cannot report failure, which is exactly why
    // Close() exists and why the engine calls it explicitly on the paths
    // where the result matters.
    Flush();
    ::close(fd_);
  }
}

Status WritableFile::Open(const std::string& fname, bool append,
                          size_t buffer_bytes,
                          std::unique_ptr<WritableFile>* result) {
  // O_CLOEXEC: if this process forks and execs (our crash test does exactly
  // that), the child must not inherit a writable handle to the log. A leaked
  // descriptor keeps the inode alive after deletion and can let a child write
  // into a file the parent believes it owns alone.
  int flags = O_WRONLY | O_CREAT | O_CLOEXEC;
  flags |= append ? O_APPEND : O_TRUNC;

  // 0644: owner writes, everyone reads. The umask narrows this further.
  int fd = ::open(fname.c_str(), flags, 0644);
  if (fd < 0) {
    return PosixError("open for write " + fname, errno);
  }

  auto file = std::unique_ptr<WritableFile>(
      new WritableFile(fd, fname, buffer_bytes));

  if (append) {
    // Start FileSize() from the real length so offsets reported to the log
    // writer are absolute within the file.
    struct ::stat st {};
    if (::fstat(fd, &st) == 0) {
      file->file_size_ = static_cast<uint64_t>(st.st_size);
    }
  }
  *result = std::move(file);
  return Status::OK();
}

Status WritableFile::WriteRaw(const char* data, size_t n) {
  while (n > 0) {
    ssize_t written = ::write(fd_, data, n);
    if (written < 0) {
      // EINTR: a signal arrived before any bytes were written. Nothing
      // happened, so retrying is correct and loses nothing.
      if (errno == EINTR) continue;
      return PosixError("write " + filename_, errno);
    }
    // A partial write is legal and must be looped on, not treated as done.
    data += written;
    n -= static_cast<size_t>(written);
  }
  return Status::OK();
}

Status WritableFile::Append(const Slice& data) {
  const char* p = data.data();
  size_t n = data.size();

  // Fill whatever room is left in the buffer.
  size_t room = buf_.size() - pos_;
  size_t copy = (n < room) ? n : room;
  std::memcpy(buf_.data() + pos_, p, copy);
  pos_ += copy;
  p += copy;
  n -= copy;
  file_size_ += data.size();

  if (n == 0) return Status::OK();

  // Buffer is full; drain it so the file keeps its byte order.
  Status s = Flush();
  if (!s.ok()) return s;

  if (n < buf_.size()) {
    // The remainder fits: buffer it and return, so a run of small appends
    // costs one syscall per buffer rather than one per append.
    std::memcpy(buf_.data(), p, n);
    pos_ = n;
    return Status::OK();
  }
  // Large append: hand it straight to the kernel. Chopping it into
  // buffer-sized memcpys would double the memory traffic for no benefit.
  return WriteRaw(p, n);
}

Status WritableFile::Flush() {
  if (pos_ == 0) return Status::OK();
  Status s = WriteRaw(buf_.data(), pos_);
  // Reset pos_ unconditionally: if the write failed we have no idea how much
  // landed, and replaying the buffer would risk duplicating bytes. The caller
  // sees the error and must treat the file as untrustworthy.
  pos_ = 0;
  return s;
}

Status WritableFile::Sync() {
  Status s = Flush();
  if (!s.ok()) return s;

  // fdatasync rather than fsync: the only metadata an append changes is the
  // file size, and fdatasync is required to flush that. Skipping mtime saves
  // a separate inode write on ext4 and is worth 10-20% on small syncs.
#if defined(__linux__)
  if (::fdatasync(fd_) != 0) {
    return PosixError("fdatasync " + filename_, errno);
  }
#elif defined(F_FULLFSYNC)
  // On macOS, fsync(2) flushes the page cache to the DEVICE but does not ask
  // the device to flush its own volatile write cache. The man page says so
  // outright. So a plain fsync on a Mac returns before the data is on stable
  // media, and any durability claim built on it is false. F_FULLFSYNC is the
  // barrier that actually waits for the drive.
  //
  // It costs considerably more than fsync -- often several milliseconds, since
  // it is a full device cache flush rather than a queued write -- and that is
  // the honest price of the guarantee, not a bug to optimise away.
  if (::fcntl(fd_, F_FULLFSYNC) == -1) {
    // Not every filesystem implements it (some network and virtual mounts
    // return ENOTSUP or EINVAL). Fall back to fsync rather than failing the
    // write, but note that on such a mount the strong guarantee does not hold.
    if (::fsync(fd_) != 0) return PosixError("fsync " + filename_, errno);
  }
#else
  // Other POSIX systems: plain fsync is the strongest portable barrier.
  if (::fsync(fd_) != 0) {
    return PosixError("fsync " + filename_, errno);
  }
#endif
  return Status::OK();
}

Status WritableFile::Close() {
  if (closed_) return Status::OK();
  Status s = Flush();
  // Close even if the flush failed -- leaking the descriptor on top of an I/O
  // error makes things strictly worse.
  if (::close(fd_) != 0 && s.ok()) {
    s = PosixError("close " + filename_, errno);
  }
  fd_ = -1;
  closed_ = true;
  return s;
}

// ============================================================ SequentialFile

SequentialFile::SequentialFile(int fd, std::string filename)
    : fd_(fd), filename_(std::move(filename)) {}

SequentialFile::~SequentialFile() {
  if (fd_ >= 0) ::close(fd_);
}

Status SequentialFile::Open(const std::string& fname,
                            std::unique_ptr<SequentialFile>* result) {
  int fd = ::open(fname.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return PosixError("open for read " + fname, errno);
  result->reset(new SequentialFile(fd, fname));
  return Status::OK();
}

Status SequentialFile::Read(size_t n, Slice* result, char* scratch) {
  size_t total = 0;
  while (total < n) {
    ssize_t got = ::read(fd_, scratch + total, n - total);
    if (got < 0) {
      if (errno == EINTR) continue;
      return PosixError("read " + filename_, errno);
    }
    if (got == 0) break;  // end of file
    total += static_cast<size_t>(got);
  }
  // A short read is how the caller learns the file ended. Looping above means
  // a short read is never merely a signal interruption, which would otherwise
  // make the log reader think the file ended early.
  *result = Slice(scratch, total);
  return Status::OK();
}

Status SequentialFile::Skip(uint64_t n) {
  if (::lseek(fd_, static_cast<off_t>(n), SEEK_CUR) == static_cast<off_t>(-1)) {
    return PosixError("lseek " + filename_, errno);
  }
  return Status::OK();
}

// ============================================================ fs utils

Status CreateDir(const std::string& dirname) {
  if (::mkdir(dirname.c_str(), 0755) != 0) {
    if (errno == EEXIST) return Status::OK();
    return PosixError("mkdir " + dirname, errno);
  }
  return Status::OK();
}

Status RemoveDir(const std::string& dirname) {
  if (::rmdir(dirname.c_str()) != 0) return PosixError("rmdir " + dirname, errno);
  return Status::OK();
}

Status RemoveFile(const std::string& fname) {
  if (::unlink(fname.c_str()) != 0) return PosixError("unlink " + fname, errno);
  return Status::OK();
}

Status RenameFile(const std::string& from, const std::string& to) {
  // rename(2) is atomic within a filesystem: a crash leaves either the old
  // name or the new one, never neither and never both. Every "install this
  // file as the current one" step in later phases depends on that.
  if (::rename(from.c_str(), to.c_str()) != 0) {
    return PosixError("rename " + from + " -> " + to, errno);
  }
  return Status::OK();
}

Status GetChildren(const std::string& dirname, std::vector<std::string>* result) {
  result->clear();
  DIR* d = ::opendir(dirname.c_str());
  if (d == nullptr) return PosixError("opendir " + dirname, errno);
  struct ::dirent* entry;
  while ((entry = ::readdir(d)) != nullptr) {
    std::string name(entry->d_name);
    if (name == "." || name == "..") continue;
    result->push_back(std::move(name));
  }
  ::closedir(d);
  return Status::OK();
}

Status GetFileSize(const std::string& fname, uint64_t* size) {
  struct ::stat st {};
  if (::stat(fname.c_str(), &st) != 0) {
    *size = 0;
    return PosixError("stat " + fname, errno);
  }
  *size = static_cast<uint64_t>(st.st_size);
  return Status::OK();
}

bool FileExists(const std::string& fname) {
  return ::access(fname.c_str(), F_OK) == 0;
}

bool DirExists(const std::string& dirname) {
  struct ::stat st {};
  if (::stat(dirname.c_str(), &st) != 0) return false;
  return S_ISDIR(st.st_mode);
}

Status SyncDirectory(const std::string& dirname) {
  // A directory must be opened read-only to be fsync'd; O_RDWR on a directory
  // fails with EISDIR.
  int fd = ::open(dirname.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) return PosixError("open dir " + dirname, errno);
  Status s;
  // fsync, not fdatasync: here the metadata (the directory entry) IS the data
  // we are trying to make durable.
  if (::fsync(fd) != 0) {
    // Some filesystems legitimately refuse to fsync a directory. EINVAL from
    // such a filesystem is not a durability failure for us, so we tolerate it
    // rather than refusing to open the database.
    if (errno != EINVAL) s = PosixError("fsync dir " + dirname, errno);
  }
  ::close(fd);
  return s;
}

uint64_t NowMillis() {
  struct ::timespec ts {};
  // CLOCK_MONOTONIC never jumps backwards when NTP adjusts the wall clock,
  // which CLOCK_REALTIME does. Using the wall clock for an interval would let
  // a clock correction either skip a sync or trigger a storm of them.
  ::clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000ull +
         static_cast<uint64_t>(ts.tv_nsec) / 1000000ull;
}

}  // namespace lsm
