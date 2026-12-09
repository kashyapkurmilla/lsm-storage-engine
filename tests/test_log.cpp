#include <unistd.h>

#include <cstdio>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "db/log_format.h"
#include "db/log_reader.h"
#include "db/log_writer.h"
#include "testing.h"
#include "util/env.h"

namespace lsm {
namespace {

std::string TempPath(const char* tag) {
  return "/tmp/lsm_log_" + std::string(tag) + "_" + std::to_string(::getpid());
}

// Collects corruption reports so tests can assert on them instead of only
// seeing them on stderr.
class CountingReporter final : public log::Reader::Reporter {
 public:
  void Corruption(size_t bytes, const Status& status) override {
    events++;
    dropped += bytes;
    last = status.ToString();
  }
  int events = 0;
  size_t dropped = 0;
  std::string last;
};

// Writes `records` to a fresh file and returns the resulting file size.
uint64_t WriteLog(const std::string& path, const std::vector<std::string>& records) {
  std::unique_ptr<WritableFile> file;
  Status s = WritableFile::Open(path, /*append=*/false, 65536, &file);
  if (!s.ok()) LSM_FAIL("open for write failed: " + s.ToString());
  log::Writer writer(file.get());
  for (const auto& r : records) {
    s = writer.AddRecord(Slice(r));
    if (!s.ok()) LSM_FAIL("AddRecord failed: " + s.ToString());
  }
  s = writer.Sync();
  if (!s.ok()) LSM_FAIL("Sync failed: " + s.ToString());
  const uint64_t size = file->FileSize();
  file->Close();
  return size;
}

std::vector<std::string> ReadLog(const std::string& path, CountingReporter* reporter) {
  std::unique_ptr<SequentialFile> file;
  Status s = SequentialFile::Open(path, &file);
  if (!s.ok()) LSM_FAIL("open for read failed: " + s.ToString());
  log::Reader reader(file.get(), reporter, /*checksum=*/true);
  std::vector<std::string> out;
  std::string scratch;
  Slice record;
  while (reader.ReadRecord(&record, &scratch)) {
    out.push_back(record.ToString());
  }
  return out;
}

// Flips one bit at a byte offset in an existing file.
void CorruptByte(const std::string& path, uint64_t offset, uint8_t xor_mask) {
  FILE* f = std::fopen(path.c_str(), "r+b");
  if (f == nullptr) LSM_FAIL("could not reopen for corruption");
  std::fseek(f, static_cast<long>(offset), SEEK_SET);
  int c = std::fgetc(f);
  if (c == EOF) LSM_FAIL("offset past end of file");
  std::fseek(f, static_cast<long>(offset), SEEK_SET);
  std::fputc(c ^ xor_mask, f);
  std::fclose(f);
}

void TruncateTo(const std::string& path, uint64_t size) {
  if (::truncate(path.c_str(), static_cast<off_t>(size)) != 0) {
    LSM_FAIL("truncate failed");
  }
}

std::string Repeat(char c, size_t n) { return std::string(n, c); }

}  // namespace

LSM_TEST(EmptyLogReadsNothing) {
  const std::string p = TempPath("empty");
  WriteLog(p, {});
  CountingReporter r;
  ASSERT_EQ(ReadLog(p, &r).size(), 0u);
  ASSERT_EQ(r.events, 0);
  RemoveFile(p);
}

LSM_TEST(SingleRecordRoundTrip) {
  const std::string p = TempPath("single");
  const uint64_t size = WriteLog(p, {"hello world"});
  // 7-byte header plus an 11-byte payload. Pinning the exact size down is how
  // we notice if the header ever silently changes size.
  ASSERT_EQ(size, static_cast<uint64_t>(log::kHeaderSize + 11));
  CountingReporter r;
  const auto got = ReadLog(p, &r);
  ASSERT_EQ(got.size(), 1u);
  ASSERT_EQ(got[0], std::string("hello world"));
  ASSERT_EQ(r.events, 0);
  RemoveFile(p);
}

LSM_TEST(ZeroLengthRecordSurvives) {
  // An empty record must still occupy a physical record, or the reader's
  // record count would silently disagree with the writer's.
  const std::string p = TempPath("zerolen");
  WriteLog(p, {"", "after"});
  CountingReporter r;
  const auto got = ReadLog(p, &r);
  ASSERT_EQ(got.size(), 2u);
  ASSERT_EQ(got[0].size(), 0u);
  ASSERT_EQ(got[1], std::string("after"));
  ASSERT_EQ(r.events, 0);
  RemoveFile(p);
}

LSM_TEST(ManyRecordsAcrossManyBlocks) {
  const std::string p = TempPath("many");
  std::mt19937 rng(7);
  std::vector<std::string> records;
  // ~2000 records of random length up to 400 bytes: several hundred KB, so
  // dozens of block boundaries get crossed.
  for (int i = 0; i < 2000; i++) {
    records.push_back(Repeat(static_cast<char>('a' + (i % 26)), rng() % 400));
  }
  WriteLog(p, records);
  CountingReporter r;
  const auto got = ReadLog(p, &r);
  ASSERT_EQ(got.size(), records.size());
  for (size_t i = 0; i < records.size(); i++) {
    ASSERT_EQ(got[i], records[i]);
  }
  ASSERT_EQ(r.events, 0);
  RemoveFile(p);
}

LSM_TEST(RecordExactlyFillsBlock) {
  // Payload = 32768 - 7, so the record ends precisely on the block boundary
  // and zero padding is needed. An off-by-one in the writer's `avail`
  // calculation shows up here.
  const std::string p = TempPath("exact");
  const std::string big = Repeat('X', log::kBlockSize - log::kHeaderSize);
  const uint64_t size = WriteLog(p, {big, "next"});
  ASSERT_EQ(size, static_cast<uint64_t>(log::kBlockSize + log::kHeaderSize + 4));
  CountingReporter r;
  const auto got = ReadLog(p, &r);
  ASSERT_EQ(got.size(), 2u);
  ASSERT_EQ(got[0], big);
  ASSERT_EQ(got[1], std::string("next"));
  ASSERT_EQ(r.events, 0);
  RemoveFile(p);
}

LSM_TEST(PaddingWhenTooLittleRoomForAHeader) {
  // Leave exactly 3 bytes at the end of block 0 -- fewer than the 7 a header
  // needs -- so the writer must zero-pad and move to block 1.
  const std::string p = TempPath("pad");
  const size_t leftover = 3;
  const std::string filler =
      Repeat('F', log::kBlockSize - log::kHeaderSize - leftover);
  const uint64_t size = WriteLog(p, {filler, "second"});
  // block 0 is full (32768 bytes: header + filler + 3 pad), then the second
  // record's header + payload.
  ASSERT_EQ(size, static_cast<uint64_t>(log::kBlockSize + log::kHeaderSize + 6));
  CountingReporter r;
  const auto got = ReadLog(p, &r);
  ASSERT_EQ(got.size(), 2u);
  ASSERT_EQ(got[0], filler);
  ASSERT_EQ(got[1], std::string("second"));
  // Padding must NOT be reported as corruption, or every log would look
  // damaged and the signal would be worthless.
  ASSERT_EQ(r.events, 0);
  RemoveFile(p);
}

LSM_TEST(LargeRecordIsFragmentedAndReassembled) {
  // 100 KB record: FIRST + MIDDLE + MIDDLE + LAST across four blocks.
  const std::string p = TempPath("frag");
  std::mt19937 rng(42);
  std::string big(100 * 1024, '\0');
  for (auto& c : big) c = static_cast<char>(rng() & 0xff);
  WriteLog(p, {"before", big, "after"});
  CountingReporter r;
  const auto got = ReadLog(p, &r);
  ASSERT_EQ(got.size(), 3u);
  ASSERT_EQ(got[0], std::string("before"));
  ASSERT_EQ(got[1].size(), big.size());
  ASSERT_TRUE(got[1] == big);
  ASSERT_EQ(got[2], std::string("after"));
  ASSERT_EQ(r.events, 0);
  RemoveFile(p);
}

LSM_TEST(ChecksumMismatchIsReported) {
  const std::string p = TempPath("crc");
  WriteLog(p, {"first record", "second record"});
  // Flip a bit inside the first record's payload. Its header says the payload
  // is 12 bytes, so the length is still consistent -- only the checksum can
  // catch this. That is the entire point of storing it.
  CorruptByte(p, log::kHeaderSize + 2, 0x01);
  CountingReporter r;
  const auto got = ReadLog(p, &r);
  ASSERT_EQ(r.events, 1);
  ASSERT_TRUE(r.last.find("checksum mismatch") != std::string::npos);
  // Both records lived in block 0, and a bad checksum means we cannot trust
  // the length field either, so the rest of the block is dropped with it.
  // Losing one block is the documented cost of the design.
  ASSERT_EQ(got.size(), 0u);
  RemoveFile(p);
}

LSM_TEST(ReaderResyncsAtTheNextBlockAfterCorruption) {
  // The property that justifies the whole block structure. Fill block 0, put
  // more records in later blocks, then corrupt block 0 and confirm the later
  // records survive.
  const std::string p = TempPath("resync");
  const std::string block_filler = Repeat('A', log::kBlockSize - log::kHeaderSize);
  WriteLog(p, {block_filler, "survivor one", "survivor two"});
  CorruptByte(p, 20, 0xff);  // inside block 0's payload

  CountingReporter r;
  const auto got = ReadLog(p, &r);
  ASSERT_EQ(r.events, 1);
  // Block 0 is lost; everything from block 1 onward is intact.
  ASSERT_EQ(got.size(), 2u);
  ASSERT_EQ(got[0], std::string("survivor one"));
  ASSERT_EQ(got[1], std::string("survivor two"));
  RemoveFile(p);
}

LSM_TEST(TruncatedPayloadAtEofIsNotCorruption) {
  // The signature of a crash partway through a write: the header reached the
  // disk, some of the payload did not. The write was never acknowledged, so
  // dropping it silently is correct -- reporting corruption here would mean
  // every single crash looked like damage.
  const std::string p = TempPath("trunc_payload");
  const uint64_t size = WriteLog(p, {"kept", "this one gets cut short"});
  TruncateTo(p, size - 10);

  CountingReporter r;
  const auto got = ReadLog(p, &r);
  ASSERT_EQ(got.size(), 1u);
  ASSERT_EQ(got[0], std::string("kept"));
  ASSERT_EQ(r.events, 0);
  RemoveFile(p);
}

LSM_TEST(TruncatedHeaderAtEofIsNotCorruption) {
  // Even less of the record made it: only part of the 7-byte header.
  const std::string p = TempPath("trunc_header");
  const uint64_t size = WriteLog(p, {"kept", "second"});
  TruncateTo(p, size - 6 - 3);  // leaves 4 of the second header's 7 bytes

  CountingReporter r;
  const auto got = ReadLog(p, &r);
  ASSERT_EQ(got.size(), 1u);
  ASSERT_EQ(got[0], std::string("kept"));
  ASSERT_EQ(r.events, 0);
  RemoveFile(p);
}

LSM_TEST(TruncatedFragmentedRecordIsDropped) {
  // A large record whose LAST fragment never made it. The partial must be
  // discarded, not handed to the caller as a short record -- that would be
  // silent data corruption visible to the application.
  const std::string p = TempPath("trunc_frag");
  const std::string big = Repeat('Z', 80 * 1024);
  const uint64_t size = WriteLog(p, {"small", big});
  TruncateTo(p, size - 40 * 1024);

  CountingReporter r;
  const auto got = ReadLog(p, &r);
  ASSERT_EQ(got.size(), 1u);
  ASSERT_EQ(got[0], std::string("small"));
  RemoveFile(p);
}

LSM_TEST(CorruptLengthFieldIsCaught) {
  // Overwrite the length field with a value larger than the block. The reader
  // must notice that the claimed payload runs past what it read, rather than
  // reading out of bounds.
  const std::string p = TempPath("badlen");
  const std::string block_filler = Repeat('B', log::kBlockSize - log::kHeaderSize);
  WriteLog(p, {block_filler, "later record"});
  CorruptByte(p, 4, 0xff);  // low byte of the length field
  CorruptByte(p, 5, 0xff);  // high byte -> claims 65535 bytes

  CountingReporter r;
  const auto got = ReadLog(p, &r);
  ASSERT_TRUE(r.events >= 1);
  // Resync still works: the record in block 1 comes back.
  ASSERT_EQ(got.size(), 1u);
  ASSERT_EQ(got[0], std::string("later record"));
  RemoveFile(p);
}

LSM_TEST(AppendingToAnExistingLogKeepsBlockAlignment) {
  // Reopening a log must resume at the right offset within the block grid.
  // Getting this wrong puts a record across a boundary the reader does not
  // expect, and the corruption only appears after a restart.
  const std::string p = TempPath("append");
  const uint64_t size = WriteLog(p, {"first session"});

  {
    std::unique_ptr<WritableFile> file;
    ASSERT_OK(WritableFile::Open(p, /*append=*/true, 65536, &file));
    log::Writer writer(file.get(), size);
    ASSERT_OK(writer.AddRecord(Slice("second session")));
    ASSERT_OK(writer.AddRecord(Slice(Repeat('Q', 50 * 1024))));  // forces blocks
    ASSERT_OK(writer.Sync());
    file->Close();
  }

  CountingReporter r;
  const auto got = ReadLog(p, &r);
  ASSERT_EQ(got.size(), 3u);
  ASSERT_EQ(got[0], std::string("first session"));
  ASSERT_EQ(got[1], std::string("second session"));
  ASSERT_EQ(got[2].size(), 50u * 1024u);
  ASSERT_EQ(r.events, 0);
  RemoveFile(p);
}

}  // namespace lsm

LSM_TEST_MAIN("test_log")
