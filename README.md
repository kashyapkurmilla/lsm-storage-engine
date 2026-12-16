# lsm — an LSM-tree storage engine in C++

A persistent key-value storage engine: the layer that sits underneath a
database and actually puts bytes on disk, gets them back, and survives the
machine losing power.

It is an **embedded library, not a server**. The public surface is five calls:
open a database directory, `Put`, `Get`, `Delete`, and an ordered iterator for
range scans. No SQL, no network, no query planner.

Internally it is a **log-structured merge tree**, the same family of design as
LevelDB and RocksDB: writes land in a write-ahead log and an in-memory sorted
structure, get flushed to immutable sorted files on disk, and are merged in the
background by compaction.

> **Status: Phase 1 complete, Phase 2 in progress.** The write-ahead log, crash
> recovery and the durability guarantee are built and tested. The memtable is
> now a skip list over internal keys, and the bloom filter is built and
> measured. The on-disk SSTable format, compaction and the benchmark harness
> are the remaining work — see [Roadmap](#roadmap).

---

## Why an LSM tree

The whole design exists because of one fact about storage hardware: **sequential
writes are dramatically faster than random ones**, and on SSDs random small
writes also wear the device out faster through write amplification inside the
flash translation layer.

A classic B-tree updates pages in place. Every write touches a page somewhere in
the middle of the file, so a write-heavy workload becomes a storm of random I/O.

An LSM tree refuses to do that. It buffers writes in memory; when the buffer is
full it writes the whole thing out as one new sorted file, sequentially, and
never modifies it again.

- **Deletes are not deletes.** They are tombstone records written on top.
- **Updates are not updates.** They are newer records that shadow older ones.

The bill arrives on the read path. A key could be in the memtable or in any
sorted file on disk, so a naive read checks everything. Two structures pay that
bill down: a **bloom filter** per file that answers "definitely not here"
cheaply, and a **block index** that turns "somewhere in this file" into a single
seek. Meanwhile background **compaction** merges files to keep their number
bounded and to discard shadowed records.

That sets up the tradeoff that is the real content of this project. Every
storage engine tunes three quantities that fight each other:

| | What it measures |
|---|---|
| **Read amplification** | how many files or blocks you touch to answer one `get` |
| **Write amplification** | how many times a record gets rewritten by compaction before it settles |
| **Space amplification** | how much disk you hold beyond the live data, in shadowed records and tombstones |

You cannot minimise all three. **Leveled** compaction keeps reads and space
tight and pays in write amplification. **Size-tiered** compaction keeps writes
cheap and pays in space and read amplification. This project implements both and
measures the difference.

---

## Build and run

Requires a C++20 compiler (GCC 11+ / Clang 14+), CMake 3.16+, and POSIX. No
third-party dependencies — not even a test framework. Linux and macOS
(including Apple Silicon) are both covered by CI; on Windows use WSL2. If
`cmake` is missing, see [the setup section of the exercises](docs/02-exercises.md#setup).

```sh
cmake -S . -B build -G Ninja        # or omit -G Ninja for make
ninja -C build

ctest --test-dir build --output-on-failure    # unit tests
tools/crash_test.py --rounds 100              # the durability gate
./build/quick_bench                           # smoke benchmark

./build/demo /tmp/demo_db                     # worked example, ~100 lines
./build/lsm_hexdump /tmp/demo_db/000001.log   # read every byte it wrote
./build/lsm_scan /tmp/demo_db                 # what recovery decided to believe
./build/bench_memtable                        # skip list vs std::map
```

Sanitizers:

```sh
cmake -S . -B build-asan -DLSM_ASAN=ON && ninja -C build-asan
cmake -S . -B build-tsan -DLSM_TSAN=ON && ninja -C build-tsan
```

### Using it

```cpp
#include "lsm/db.h"

lsm::Options options;
options.create_if_missing = true;
options.sync_policy = lsm::SyncPolicy::kEveryBatch;   // durable by default

lsm::DB* db = nullptr;
lsm::Status s = lsm::DB::Open(options, "/path/to/db", &db);
if (!s.ok()) { /* handle */ }

db->Put(lsm::WriteOptions(), "key", "value");

std::string value;
s = db->Get(lsm::ReadOptions(), "key", &value);
if (s.IsNotFound()) { /* absent */ }

db->Delete(lsm::WriteOptions(), "key");

// Several mutations, applied atomically as one log record.
lsm::WriteBatch batch;
batch.Put("a", "1");
batch.Delete("b");
db->Write(lsm::WriteOptions(), &batch);

// Ordered range scan.
std::unique_ptr<lsm::Iterator> it(db->NewIterator(lsm::ReadOptions()));
for (it->Seek("user:"); it->Valid() && it->key().starts_with("user:"); it->Next()) {
  // it->key(), it->value()
}

delete db;
```

---

## Architecture

```
                      ┌─────────────────────────────┐
     Put / Delete ───▶ │  WriteBatch                 │  one atomic unit
                      │  seq + count + operations   │
                      └──────────────┬──────────────┘
                                     │
                    ┌────────────────┴────────────────┐
                    ▼                                 ▼
         ┌─────────────────────┐            ┌──────────────────┐
         │ Write-ahead log     │            │ MemTable         │
         │ 32 KiB blocks       │            │ sorted, in RAM   │
         │ CRC32C per record   │  2. then   │                  │
         │ 1. fsync FIRST      │ ─────────▶ │                  │
         └──────────┬──────────┘            └────────┬─────────┘
                    │                                │ (Phase 2)
            crash ──┘ replay on Open                 ▼ flush at threshold
                                              ┌──────────────┐
                                              │ SSTables     │
                                              │ L0, L1, ...  │
                                              └──────────────┘
```

**Order matters and is not negotiable:** log, then `fsync`, then memtable, then
return. The memtable is volatile; if memory were updated first and the process
died before the log write, a reader in that process would have seen a value that
does not exist after restart. Writing the durable record first means the only
possible disagreement is in the safe direction.

| Path | Contents |
|---|---|
| `include/lsm/` | public headers: `db.h`, `slice.h`, `status.h`, `options.h`, `write_batch.h`, `iterator.h` |
| `src/util/` | encoding (varints, fixed-width LE), CRC32C, hash, bloom filter, arena, POSIX file layer |
| `src/db/` | log format, writer, reader, `WriteBatch`, internal keys, skip list, memtable, `DBIter`, `DBImpl` |
| `tests/` | unit tests and a ~110-line test framework |
| `examples/` | `demo.cpp` — a worked example using only the public headers |
| `tools/` | `lsm_hexdump`, `lsm_scan`, the crash-test harness, `quick_bench`, `bench_memtable` |
| `docs/` | the format document and the exercise set |

### The on-disk format, in one diagram

```
 byte:   0     1     2     3     4     5     6     7     8    ...
       +-----+-----+-----+-----+-----+-----+-----+-----+-----+----
       |     masked CRC32C     |  length   |type | payload ...
       +-----+-----+-----+-----+-----+-----+-----+-----+-----+----
         <------ 4 bytes ------> <-2 bytes-> <1 b>
              little-endian      little-endian
```

**[docs/01-wal-format.md](docs/01-wal-format.md) explains every byte**, plus the
varint encoding bit by bit, why the CRC is masked before it is stored, what
`fsync` actually guarantees, and what a crash looks like at each point in the
write path.

### See the format for yourself

`lsm_hexdump` prints a real log annotated field by field:

```
$ ./build/lsm_hexdump /tmp/demo_db/000001.log
   0x00000040  header
      +0  crc32c (masked) = 0xfc3b42f8  -> unmasked 0x2c102cdc, recomputed 0x2c102cdc  [OK]
      +4  length = 34 bytes
      +6  type   = 1 (FULL)
      WriteBatch header: sequence=3 count=2
        seq=3      PUT    key="user:1"                     value=7 bytes
        seq=4      DELETE key="city"                       (tombstone)
      00000047  03 00 00 00 00 00 00 00  02 00 00 00 01 06 75 73  |..............us|
      00000057  65 72 3a 31 07 6b 61 73  68 79 61 70 00 04 63 69  |er:1.kashyap..ci|
      00000067  74 79                                             |ty|
```

---

## Learning this codebase

**[docs/01-wal-format.md](docs/01-wal-format.md)** explains every byte of the
write-ahead log. **[docs/03-memtable-and-bloom.md](docs/03-memtable-and-bloom.md)**
covers internal keys, the skip list, and the bloom filter's false-positive math
checked against measurement.

**[docs/02-exercises.md](docs/02-exercises.md)** is a graded set of exercises
that run against this engine: build it, read a real log byte by byte, corrupt
each header field in turn and predict what recovery does, change the block size
and discover what the tests are actually made of, then implement the missing
`LOCK` file.

Every exercise asks you to **predict the output before you run it**, because
the gap between the prediction and the result is the part that teaches.

The exercise worth doing even if you skip the rest is
[#9](docs/02-exercises.md#exercise-9-prove-the-crash-test-has-a-blind-spot):
run the durability gate with `fsync` disabled entirely and watch it pass. Then
work out why. It is the clearest possible demonstration that `SIGKILL` is not a
power cut, and that a test can pass for the wrong reason.

---

## The durability guarantee

**Claim:** under `SyncPolicy::kEveryBatch`, no write that `Put()` has
acknowledged can be lost to abrupt process death.

Asserting that is easy. `tools/crash_test.py` tests it:

1. A writer process writes continuously from several threads, reporting each
   write to its parent over a pipe — **after** `Put()` returned, which means
   after `fsync` returned.
2. The parent holds that record of promises in memory, where the child's death
   cannot touch it.
3. The parent `SIGKILL`s the child at a random time. `SIGKILL` cannot be caught
   or handled: no destructor runs, no buffer is flushed, no file is closed.
4. The database is reopened and every promised write is checked, byte for byte.

```
$ tools/crash_test.py --rounds 100 --chain-rounds 15 --threads 2
== 100 independent kill -9 rounds (2 writer threads, sync=every)
  round   0  ok    (killed after 143 ms, 1130 acked)
  round  50  ok    (killed after 330 ms, 3283 acked)
  round  99  ok    (killed after  94 ms,  846 acked)

== 15 chained rounds against a single database
  round  14  ok    (wal 8.6 MiB, 30 writer threads tracked)

PASS: 115 rounds, 0 failures, 234340 acknowledged writes verified
```

The chained rounds are the harder half: each one recovers a log that already
contains recovered data from every previous round, and verification is
cumulative, so a bug in resuming the block grid or in replay idempotence
compounds instead of being reset away.

### What this does *not* prove

`SIGKILL` leaves the kernel page cache intact, so data that reached `write(2)`
but never reached the device still comes back. **This tests process death, not
power loss.** Testing power loss properly needs a device-mapper `flakey` target,
a VM whose power is cut, or a filesystem fault injector; it is listed under
[future work](#future-work).

That distinction is stated here rather than hidden, because a durability claim
with an unstated scope is not a claim.

---

## Performance, so far

Phase 1 has no real benchmark — that is Phase 5, with YCSB workloads A–F against
RocksDB on the same hardware. `quick_bench` exists only to make the cost of
durability visible. These numbers are from a 2-core cloud VM with 20,000
sequential 100-byte puts, no warmup and no repetition, so treat them as an
order of magnitude and nothing more:

| configuration | writes/sec | µs/write |
|---|---|---|
| `kNever` (page cache only) | 999,110 | 1.00 |
| `kInterval` 100 ms | 905,247 | 1.10 |
| `kEveryBatch` (fsync per write) | **10,850** | **92.16** |
| `kEveryBatch`, 100 writes per batch | 448,655 | 2.23 |
| `kEveryBatch`, 1000 writes per batch | 1,114,652 | 0.90 |

Two things to read off that table. The gap between row 1 and row 3 — about 90×
— is the entire cost of durability, and it is a device round trip, not CPU.
The gap between row 3 and row 5 is why batching exists: an `fsync` costs roughly
the same for 100 bytes as for 100 KB, so amortising it over 1,000 writes
recovers essentially all of the loss.

---

## Roadmap

| Phase | Scope | State |
|---|---|---|
| **1 — WAL and recovery** | block format, CRC32C, `WriteBatch`, fsync policies, crash recovery, kill -9 gate | **done** |
| **2a — memtable and filter** | internal keys with sequence folded into the sort order, arena, skip list with lock-free concurrent reads, bloom filter, `DBIter` | **done** |
| **2b — SSTables** | flush to immutable sorted files, data blocks, block index, footer, filter blocks, `MANIFEST` | next |
| **3 — Compaction** | leveled *and* size-tiered, switchable by configuration, with measured amplification figures. **Gate: the amplification numbers must be real.** | |
| **4 — Iterators and snapshots** | merging iterator across memtable and all levels, snapshot reads via sequence numbers | |
| **5 — Benchmarking** | YCSB A–F against this engine and RocksDB on the same machine, `BENCHMARKS.md`, `POSTMORTEM.md` | |

### Explicitly out of scope

SQL or any relational layer; a network server or wire protocol; full
transactions and MVCC beyond snapshot reads; secondary indexes; column families;
replication and distribution. The design should not actively prevent
distribution later, but nothing here depends on it.

### Explicitly not a goal

**Beating RocksDB.** RocksDB has had hundreds of engineer-years poured into it.
Losing to it by 5–10× on some workloads is the expected result, and the
interesting artifact is an honest explanation of *why*, not a flattering number.

### Future work

- Power-loss testing with a device-mapper `flakey` target, rather than only
  `SIGKILL`.
- Fault injection in the `Env` layer: short writes, `ENOSPC`, `EIO` at every
  syscall.
- A `LOCK` file so two processes cannot open the same database and corrupt it.
- Log rotation, which needs the `MANIFEST` from Phase 2 to be crash-safe.

---

## Notes on the code

A few decisions worth knowing about before reading:

- **`Status`, not exceptions.** An I/O error is an expected outcome, not an
  exceptional one, and every embedded storage engine in production gets compiled
  into processes that may build with `-fno-exceptions`. `Status` is one pointer,
  8 bytes, and allocates nothing on success.
- **`Slice` on the hot path.** A non-owning `(ptr, len)` view, so a `Put` does
  not heap-allocate the caller's key and value before looking at them.
- **`memcpy`, never a cast, for reading integers out of buffers.** Our records
  are 7 bytes long so almost nothing is aligned, and a `reinterpret_cast` there
  is undefined behaviour twice over. The compiler emits the same single `mov`.
- **Varints for streaming, fixed width for seeking.** You cannot compute the
  offset of field *N* when every field before it has a variable length. That one
  rule explains every field-width choice in the formats.
- **The memtable is a skip list, and not because it is faster.** Measured
  single-threaded it is about 40% *slower* than `std::map` on point lookups,
  for a reason that is arithmetic rather than implementation quality (see
  [docs/03](docs/03-memtable-and-bloom.md#is-it-actually-faster-no-and-that-is-worth-knowing)).
  It was chosen because a skip list never moves a node, so reads need no locks
  at all and can run concurrently with a writer — which `std::map` cannot do at
  any speed.
- **Sequence numbers live inside the key, not beside it.** An SSTable has
  nowhere to put a side table of versions, so the ordering has to carry the
  metadata. Sorting equal user keys by *descending* sequence turns a point
  lookup into a single seek, makes a snapshot a single integer, and makes
  compaction a linear scan.

---

## References

- O'Neil et al., *The Log-Structured Merge-Tree (LSM-Tree)*, 1996 — the original.
- Google, [LevelDB](https://github.com/google/leveldb) — the clearest readable implementation of this design, and the source of the block-based log layout and the CRC masking convention used here.
- Facebook, [RocksDB](https://github.com/facebook/rocksdb) — the production descendant, and the comparison target for Phase 5.
- Dayan, Athanassoulis, Idreos, *Monkey: Optimal Navigable Key-Value Store*, SIGMOD 2017 — on tuning bloom filters across levels.
- Castagnoli et al., 1993 — the CRC-32C polynomial.

## License

MIT
