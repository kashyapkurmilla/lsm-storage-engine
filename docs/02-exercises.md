# How to learn this codebase

A graded set of exercises against the Phase 1 engine. Everything here is
runnable today and every output shown below is real.

**Use it like this: predict first, then run.** Write down what you expect
before you execute the command. The gap between your prediction and the output
is the only part of this that actually teaches you anything — if you read the
answer first, you will recognise the material later but you will not be able to
reconstruct it under pressure, which is the whole point.

Budget: tiers 0–1 in an evening, tier 2 in a second evening, tier 3 over a
weekend. There is no prize for rushing.

---

## Setup

Requires a C++20 compiler (GCC 11+ / Clang 14+), CMake 3.16+, Python 3, and a
POSIX system. **Linux or macOS natively; on Windows use WSL2** — the file layer
is POSIX (`unistd.h`, `fcntl`, `dirent`) and will not compile under MSVC.

### macOS

```sh
xcode-select --install                 # Apple clang, if you have not already
/bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/Homebrew/install/HEAD/install.sh)"
brew install cmake ninja               # cmake is not preinstalled on macOS
```

Then `clang++ --version` should report Apple clang 14 or newer.

On Apple Silicon the build selects the portable slicing-by-8 CRC table rather
than the SSE4.2 instruction, and `Sync()` uses `F_FULLFSYNC` instead of
`fdatasync`. Both are expected; `cmake` prints which CRC path it chose, and
`test_crc32c` reports it again at run time. Note that `F_FULLFSYNC` is
genuinely slower than Linux's `fdatasync` — often several milliseconds, since
it is a full device cache flush — so expect the `kEveryBatch` row of
`quick_bench` to look worse on a Mac than the numbers quoted in exercise 3.
That is the real cost of the guarantee on that platform, not a regression.

### Debian / Ubuntu

```sh
sudo apt-get update && sudo apt-get install -y build-essential cmake ninja-build python3
```

### Build

```sh
git clone https://github.com/kashyapkurmilla/lsm-storage-engine
cd lsm-storage-engine
cmake -S . -B build -G Ninja     # drop -G Ninja to use make
cmake --build build
```

---

# Tier 0 — Get it running

### Exercise 1. Make the tests pass

```sh
ctest --test-dir build --output-on-failure
```

**Expect:** 4 suites, 53 assertions-bearing tests, all green in well under a
second. One line of `test_crc32c` output tells you whether your CPU is using
the SSE4.2 CRC instruction or the software table.

If anything fails, stop and read the failure before going further — the whole
document assumes a green baseline.

### Exercise 2. Run the durability gate

```sh
tools/crash_test.py --rounds 20 --chain-rounds 5 --threads 2
```

This forks a writer, `SIGKILL`s it at a random moment, reopens the database and
checks that every acknowledged write survived. Roughly a minute.

**Predict before running:** the writer is killed mid-flight with no chance to
clean up. Should *any* writes be missing? Which ones, and why?

### Exercise 3. Measure the cost of durability

```sh
./build/quick_bench 20000 100
```

**Predict first:** how much slower is `fsync`-per-write than no `fsync` at all?
Guess a multiple before you look.

Real numbers, both measured by CI on the same commit — Linux x86-64 and
macOS arm64:

| configuration | Linux µs/write | macOS µs/write |
|---|---|---|
| `kNever` (page cache only) | 1.00 | 2.74 |
| `kInterval` 100 ms | 1.10 | 2.94 |
| `kEveryBatch` (fsync per write) | **92.16** | **674.65** |
| `kEveryBatch`, 100 per batch | 2.23 | 9.40 |
| `kEveryBatch`, 1000 per batch | 0.90 | 1.91 |

**Three questions, in increasing order of interest.**

*First:* row 5 is *faster* than row 1 on both platforms. How can batching 1,000
writes per `fsync` beat not syncing at all? (Hint: count the **syscalls** per
write, not the syncs.)

*Second:* why is durable writing **7.3× more expensive on macOS** when the rows
either side of it differ by less than 3×? The answer is in
`src/util/env_posix.cpp:Sync()`. Linux uses `fdatasync`, which hands the data to
the device and returns. macOS uses `F_FULLFSYNC`, because its plain `fsync`
flushes to the device but does **not** ask the device to flush its own volatile
write cache — the man page says so outright, which means a durability claim
built on macOS `fsync` is false. `F_FULLFSYNC` is a genuine full device cache
flush and waits for it.

*Third, and this is the one worth sitting with:* so is Linux's `fdatasync`
actually durable? It is, if the drive's write cache is disabled or
battery-backed. On a consumer SSD with its cache on, `fdatasync` can return
before the data is on NAND, and Linux has historically been criticised for
exactly this. macOS is not slower because it is worse — it is slower because it
is making the stronger promise by default. **That is the whole lesson of this
exercise: a durability number is meaningless without knowing which layer it
waited for.**

Notice the knock-on effect in CI: the macOS crash-test job verified 7,581
acknowledged writes in the same number of rounds where Linux managed 40,440.
Same code, same test, 675 µs versus 92 µs per write.

---

# Tier 1 — See the format

### Exercise 4. Write a database and read every byte of it

```sh
rm -rf /tmp/demo_db
./build/demo /tmp/demo_db
./build/lsm_hexdump /tmp/demo_db/000001.log
```

`examples/demo.cpp` is 100 lines and uses only the public headers. Read it
first, then read the hexdump it produced.

**Then do this by hand, with no tooling.** Take the third record's payload from
the dump and decode it yourself on paper:

```
03 00 00 00 00 00 00 00  02 00 00 00  01 06 75 73 65 72 3a 31
07 6b 61 73 68 79 61 70  00 04 63 69 74 79
```

You are looking for: a sequence number, an operation count, a tag byte, two
varint lengths, two byte strings, then a second tag with one varint and one
string and *no* value. If you can produce that breakdown without consulting
[01-wal-format.md §3](01-wal-format.md), you understand the format.

**Spot the thing that should bother you.** The bytes `63 69 74 79` appear twice
in that file: once as a live value, once as a tombstone. Why is the old copy
still there? What is ever going to remove it? (Answer: compaction, Phase 3.
That unremoved copy *is* space amplification, and you are looking at it.)

### Exercise 5. Make the varints change size

Edit `examples/demo.cpp` so one key is 200 bytes long instead of 4. Rebuild,
rerun, re-dump.

**Predict:** which byte in the record changes from one byte to two, and what
will its two values be?

```
200 = 0b11001000
  low  7 bits = 0b1001000 = 0x48  →  0x48 | 0x80 = 0xC8
  next 7 bits = 0b0000001 = 0x01
on disk: C8 01
```

Check the dump. Then try a 16,384-byte value and confirm you get three bytes.

### Exercise 6. Watch a record get fragmented

A record that will not fit in the space left in a 32 KiB block is split into
`FIRST` / `MIDDLE` / `LAST`. Force it: write a single 100 KB value.

```sh
rm -rf /tmp/frag_db
python3 - <<'PY'
import subprocess, textwrap, os
src = textwrap.dedent('''
    #include "lsm/db.h"
    #include <string>
    int main() {
      lsm::Options o; o.create_if_missing = true;
      lsm::DB* db = nullptr;
      lsm::DB::Open(o, "/tmp/frag_db", &db);
      db->Put(lsm::WriteOptions(), "big", std::string(100*1024, 'Z'));
      delete db; return 0;
    }
''')
open('/tmp/frag.cpp','w').write(src)
PY
g++ -std=c++20 -Iinclude /tmp/frag.cpp -Lbuild -llsm -o /tmp/frag && /tmp/frag
./build/lsm_hexdump /tmp/frag_db/000001.log --no-hex | grep -E "BLOCK|type   ="
```

**Predict:** how many blocks, and what sequence of record types? Work it out
from `32768 − 7 = 32761` payload bytes per full block before you run it.

---

# Tier 2 — Break it

This tier is where the format stops being a diagram. Keep a byte-flipping
helper handy:

```sh
cat > /tmp/flip.py <<'PY'
import sys
path, off, mask = sys.argv[1], int(sys.argv[2], 0), int(sys.argv[3], 0)
with open(path, 'r+b') as f:
    f.seek(off); b = f.read(1)[0]
    f.seek(off); f.write(bytes([b ^ mask]))
print(f'flipped {mask:#04x} at offset {off:#06x}: {b:#04x} -> {b ^ mask:#04x}')
PY
```

Two tools, two different questions:

- `lsm_hexdump` — **what is in the file**
- `lsm_scan` — **what recovery decided to believe**

The gap between them is the subject of this tier.

### Exercise 7. Flip one bit in a payload

```sh
rm -rf /tmp/demo_db && ./build/demo /tmp/demo_db > /dev/null
cp /tmp/demo_db/000001.log /tmp/log.bak
./build/lsm_scan /tmp/demo_db                        # baseline

python3 /tmp/flip.py /tmp/demo_db/000001.log 0x14 0x01
./build/lsm_hexdump /tmp/demo_db/000001.log --no-hex | head -12
./build/lsm_scan /tmp/demo_db
```

**Predict before running:** one bit, inside one record's value, in a file with
eight records. How many records survive?

Actual:

```
[lsm] WAL corruption in /tmp/demo_db/000001.log: dropped 295 bytes: Corruption: checksum mismatch
[lsm] recovered 0 log records -> 0 memtable entries (tombstones included), sequence 0 (WITH CORRUPTION, see above)
live keys: 0   sequence: 0
```

**All eight gone.** Sit with that for a moment, because it is the design
working as intended, not a bug. A failed checksum means the *length* field
cannot be trusted either, so the reader has no idea where the next record
begins — it only knows that the next **block** begins at a record boundary. All
eight records were in block 0, so block 0 is what gets dropped.

**Follow-up:** make the same corruption cost you almost nothing. Write enough
data to fill several blocks first, then flip a bit in block 0 and rescan. Now
measure what you lost. This is exactly
`test_log.cpp:ReaderResyncsAtTheNextBlockAfterCorruption`.

### Exercise 8. Corrupt each header field in turn

Restore the clean log (`cp /tmp/log.bak /tmp/demo_db/000001.log`) between each
one. For every case, **predict the error message and the survivor count**
before you run it.

| # | What to corrupt | Command | What should happen |
|---|---|---|---|
| a | the stored CRC | `flip.py … 0x00 0xff` | ? |
| b | the length field, low byte | `flip.py … 0x04 0xff` | ? |
| c | the **type** byte | `flip.py … 0x06 0x02` | ? |
| d | a byte in block 1, not block 0 | `flip.py … 0x8100 0x01` | ? |

Case **c** is the one worth thinking hardest about. You are turning a `FULL`
record into a `FIRST` record. Does the checksum catch it? Look at
`log_writer.cpp:EmitPhysicalRecord` and find the line that decides whether it
does. Then ask what would happen if that line checksummed only the payload.

### Exercise 9. Prove the crash test has a blind spot

This is the single most valuable exercise in the repository.

```sh
tools/crash_test.py --rounds 8 --chain-rounds 2 --threads 2 --policy never
```

`--policy never` means **`fsync` is never called at all.** The engine makes no
attempt whatsoever to get data onto the device.

**Predict:** does the durability gate pass or fail?

```
PASS: 10 rounds, 0 failures, 211349 acknowledged writes verified
```

It passes. Without a single `fsync`.

Work out why before reading on. … The reason is that `SIGKILL` destroys a
*process*, and `write(2)` has already handed the bytes to the **kernel page
cache**, which belongs to the kernel and outlives the process completely. The
data was never on the disk, and it comes back anyway.

So: a test that passes for the wrong reason is worse than no test, because it
manufactures confidence. The `kill -9` gate genuinely proves the log format,
the write ordering and recovery are correct — and it proves **nothing at all**
about power loss. That is why [the README says so explicitly](../README.md#what-this-does-not-prove)
rather than quietly claiming durability.

**Think through what a real power-loss test needs.** Three approaches, in
increasing fidelity: a device-mapper `flakey` target that silently drops
writes; a VM whose virtual power you cut; a filesystem fault injector. Pick one
and sketch how you would wire it into `tools/crash_test.py`.

If you can explain this blind spot in an interview, you have demonstrated
something most candidates cannot: that you know the difference between testing
a thing and testing a proxy for it.

### Exercise 10. Change the block size and see what the tests are made of

```sh
sed -i 's/kBlockSize = 32768/kBlockSize = 512/' src/db/log_format.h
cmake --build build && ctest --test-dir build
```

**Predict:** how many tests break? There are assertions in `test_log.cpp` about
*exact file sizes*.

All 32 pass. The assertions are written in terms of `log::kBlockSize` rather
than hardcoded numbers, so they adapt. That is a property worth noticing and
copying: a test that hardcodes a constant tests the constant, while a test that
derives from it tests the *logic*.

Now rerun the fragmentation exercise with 512-byte blocks and look at the
hexdump. Then restore `32768` — `git checkout src/db/log_format.h`.

---

# Tier 3 — Change it

Reading code gets you familiarity. Changing it under a test is what produces
the memory you can actually use.

### Exercise 11. Break the engine deliberately, and let a test catch you

Make each change, predict exactly which test fails and with what message, then
run `ctest` and see whether you were right. Revert after each.

| Change | File | Which test catches it? |
|---|---|---|
| Make `Mask()` the identity: `return crc;` | `src/util/crc32c.h` | ? |
| Checksum only the payload, not the type byte | `src/db/log_writer.cpp` | ? |
| In `MemTable::Add`, change `it->second.seq > seq` to `<` | `src/db/memtable.cpp` | ? |
| Drop the `found != Count()` check in `Iterate` | `src/db/write_batch.cpp` | ? |
| Apply to the memtable **before** appending to the log | `src/db/db_impl.cpp` | ? |

The last row is the interesting one, and it is a trap. Reorder steps 1 and 3 of
the write path and **every test still passes.** Work out why, then work out what
test you would have to write to catch it. (Hint: the bug is only observable to
a *reader inside the crashing process*, and no test currently has one. This is
a genuine gap in the suite — if you write that test, it is a real contribution.)

### Exercise 12. Write a test that does not exist yet

Pick one and add it to `tests/test_log.cpp` or `tests/test_recovery.cpp`:

1. **Interleaved corruption.** A fragmented record whose `MIDDLE` fragment is
   corrupt, with good records after it. Assert that the partial is dropped and
   the later records survive.
2. **A log that is only padding.** A file of 32,768 zero bytes. Assert it
   recovers as empty with **no** corruption reported.
3. **A length field that points inside the next record.** Craft it by hand.
   What does the reader do, and is that acceptable?
4. **Round-trip a 1 MB value.** Thirty-plus fragments. Assert byte equality.

### Exercise 13. Implement the `LOCK` file

The real gap in Phase 1, listed under future work: **two processes can open the
same database directory and interleave their writes into one log**, producing
garbage. Reproduce it first — run two `demo` processes against one directory
and look at the hexdump.

Then fix it. SQLite and LevelDB both use an advisory lock:

1. In `DBImpl::Recover`, open `LockFileName(dbname_)` with `O_CREAT | O_RDWR`.
2. `flock(fd, LOCK_EX | LOCK_NB)`. On `EWOULDBLOCK`, return
   `Status::IOError(dbname_, "held by another process")`.
3. Keep the descriptor open for the lifetime of the `DBImpl`; the kernel
   releases the lock when the process dies, including on `SIGKILL`, which is
   exactly the behaviour you want.
4. Add a test: open twice, assert the second fails. Then assert that after the
   first `DB` is deleted, a second open succeeds.

About 30 lines. **Why `flock` rather than a PID file:** a PID file left behind
by a crashed process locks you out forever and has to be cleaned up by hand,
whereas a kernel lock is released automatically on process death. That
reasoning is the interesting part of the exercise, not the code.

---

# Tier 4 — Say it out loud

The project's real deliverable is being able to answer these from experience
rather than from reading. Say each answer aloud, in full sentences, to an empty
room. If you stall, that is the gap — go back to the exercise that covers it.

1. What does `fsync` actually guarantee, and what does the OS page cache do
   before it? *(Exercises 3, 9)*
2. How do you make a write durable without making it slow? *(Exercise 3 —
   and the answer is a number, not a word)*
3. Why does a write-ahead log use fixed-size blocks when a plain stream of
   length-prefixed records would be simpler? *(Exercises 7, 8d)*
4. Walk me through what a crash halfway through a write leaves on disk, and how
   recovery tells that apart from real corruption. *(Exercise 8,
   [01-wal-format.md §5.4](01-wal-format.md))*
5. Why is a delete not a delete in this design, and what eventually reclaims
   the space? *(Exercise 4)*
6. How do you know your durability test isn't lying to you? *(Exercise 9 — this
   is the one that separates you from the field)*
7. Tell me about a bug you found in your own code. *(Tier 3, if you actually
   did it)*

---

# What next

When tiers 0–2 feel easy, you are ready for Phase 2: a skip-list memtable,
flushing to immutable SSTables, and the bloom filter plus block index that pay
down the read amplification this design creates. [The README roadmap](../README.md#roadmap)
has the sequence.

Do not skip ahead on the strength of having read about it. The reason Phase 1
came with a 613-line format document and a 53-test suite is that Phase 2 builds
directly on top of both, and a shaky foundation there shows up as a corruption
bug in compaction three weeks later, which is a genuinely miserable thing to
debug.
