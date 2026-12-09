# Phase 1 — The Write-Ahead Log, byte by byte

This document explains every byte the engine puts on disk in Phase 1, and the
reasoning behind each field. It is the reference for `src/db/log_format.h`,
`src/db/log_writer.cpp`, `src/db/log_reader.cpp` and `src/db/write_batch.cpp`.

If you read one section, read [The durability
contract](#5-the-durability-contract). It is the thing the rest of the phase
exists to support.

---

## 1. The problem a write-ahead log solves

The engine's fast path writes into memory — a sorted structure that is cheap to
update and cheap to search. Memory is volatile. So on its own, an in-memory
database has a durability of exactly zero: the process dies, the data is gone.

The obvious fix — write the sorted structure to disk on every update — is
catastrophically slow, because a single key insertion can move bytes anywhere in
the file. You would turn one logical write into a random I/O.

The write-ahead log is the standard escape. The idea in one sentence:

> **Before changing anything in memory, append a description of the change to
> the end of a file, and make that append durable.**

Appending is the one disk operation that is cheap on every storage medium ever
built. On a spinning disk the head is already where it needs to be. On an SSD
the flash translation layer can write the page out sequentially without a
read-modify-write cycle. You get durability at the cost of a sequential append
instead of a random write, and the in-memory structure stays free to be as
mutable as you like — because if the process dies, you rebuild it by replaying
the log.

That rebuild is **recovery**, and it is why "the engine opened successfully"
means "the engine has already replayed the log."

---

## 2. The physical layout

### 2.1 Blocks

A log file is a sequence of **32 KiB blocks**. The last block may be short.

```
file
+---------------- 32768 ----------------+---------------- 32768 ----------------+-------
| block 0                               | block 1                               | ...
+---------------------------------------+---------------------------------------+-------
```

Nothing forces records into fixed-size containers. A plain stream of
length-prefixed records would be simpler to write. Blocks exist for exactly one
reason:

> **Corruption in the middle of the file must not destroy the rest of it.**

In a pure stream, one corrupted length field leaves the reader with no way to
find the next record. It has lost framing, every subsequent byte is garbage, and
a single bad sector costs you the entire remaining log.

With blocks, record boundaries are guaranteed to coincide with block boundaries
at least every 32 KiB. A reader that hits a bad checksum skips to the start of
the next block and resumes with confidence. One corruption event costs one
block, not the file. `test_log.cpp:ReaderResyncsAtTheNextBlockAfterCorruption`
is the test that proves it.

**Why 32 KiB specifically.** It trades two wastes against each other. Smaller
blocks mean more boundaries, so more padding thrown away. Larger blocks mean one
corruption event destroys more data. 32 KiB is also a clean multiple of a 4 KiB
page, so a block read is exactly 8 pages. LevelDB and RocksDB both use it; there
is no deep magic in the number.

### 2.2 The record header — 7 bytes

Each block holds a sequence of **physical records**. Each one starts with a
7-byte header:

```
 byte:   0     1     2     3     4     5     6     7     8    ...
       +-----+-----+-----+-----+-----+-----+-----+-----+-----+----
       |     masked CRC32C     |  length   |type | payload ...
       +-----+-----+-----+-----+-----+-----+-----+-----+-----+----
         <------ 4 bytes ------> <-2 bytes-> <1 b>  <- `length` bytes ->
              little-endian      little-endian
```

| offset | size | field | why this width |
|---|---|---|---|
| 0 | 4 | masked CRC32C of (type byte ‖ payload) | A 32-bit CRC gives ~2⁻³² undetected-error probability. 64 bits would double the per-record overhead for a guarantee nobody needs here. |
| 4 | 2 | payload length | A payload can never exceed `32768 − 7 = 32761`, which fits in 16 bits. **Fixed width, not a varint** — the reader must know where the payload ends *before* it can trust anything, and a varint length would itself need validating first. |
| 6 | 1 | record type | 5 values today, 8 bits leaves room. |

**What the checksum covers, and what it does not.** It covers the type byte and
the payload. It does **not** cover the length field.

- Covering the type byte is deliberate: without it, a bit flip turning `FIRST`
  into `FULL` would pass the checksum, and the reader would hand a truncated
  fragment to the application as though it were a whole record. Silent data
  corruption, visible all the way up to the user.
- Not covering the length is a chicken-and-egg problem: you need the length to
  know how many bytes to feed into the checksum. A corrupted length is caught
  *indirectly* — the wrong number of bytes gets checksummed and the comparison
  fails anyway. `test_log.cpp:CorruptLengthFieldIsCaught` demonstrates this.

### 2.3 Record types and fragmentation

```c
kZeroType   = 0   // padding / zero-filled space
kFullType   = 1   // a complete record, entirely inside one block
kFirstType  = 2   // first fragment of a split record
kMiddleType = 3   // a middle fragment
kLastType   = 4   // the final fragment
```

A record that does not fit in the room left in the current block gets **split**.
A 100 KB record becomes `FIRST + MIDDLE + MIDDLE + LAST` across four blocks:

```
block 0                          block 1              block 2        block 3
+---+------------------------+   +---+-------------+  +---+--------+  +---+------+
|hdr| FIRST  (32761 bytes)   |   |hdr| MIDDLE      |  |hdr| MIDDLE |  |hdr| LAST |
+---+------------------------+   +---+-------------+  +---+--------+  +---+------+
```

**Padding.** If fewer than 7 bytes remain in a block, there is not even room for
a header. The writer zero-fills the remainder and starts a new block. Those
zeros are not arbitrary: an all-zero 7-byte header decodes to a masked CRC of 0,
which unmasks to a value that cannot match the checksum of a zero-length type-0
payload. So **padding can never be mistaken for a real record**, which is what
lets the reader treat zero-filled regions as "nothing here" without reporting
corruption. `test_log.cpp:PaddingWhenTooLittleRoomForAHeader` pins it down.

### 2.4 A real file

`tools/lsm_hexdump` prints a log annotated field by field. Three writes —
two single puts, then a batch containing a put and a delete:

```
$ ./build/lsm_hexdump /tmp/demo_db/000001.log

file:        /tmp/demo_db/000001.log
size:        105 bytes
block size:  32768 bytes -> 1 block(s)
header size: 7 bytes (4 crc + 2 length + 1 type)

== BLOCK 0  [0x00000000 .. 0x00000069)
   0x00000000  header
      +0  crc32c (masked) = 0xa292eaa0  -> unmasked 0xffe40007, recomputed 0xffe40007  [OK]
      +4  length = 28 bytes
      +6  type   = 1 (FULL)
      WriteBatch header: sequence=1 count=1
        seq=1      PUT    key="city"                       value=9 bytes
      00000007  01 00 00 00 00 00 00 00  01 00 00 00 01 04 63 69  |..............ci|
      00000017  74 79 09 62 61 6e 67 61  6c 6f 72 65              |ty.bangalore|

   0x00000023  header
      +0  crc32c (masked) = 0x8b119a72  -> unmasked 0x57cd7447, recomputed 0x57cd7447  [OK]
      +4  length = 22 bytes
      +6  type   = 1 (FULL)
      WriteBatch header: sequence=2 count=1
        seq=2      PUT    key="lang"                       value=3 bytes
      0000002a  02 00 00 00 00 00 00 00  01 00 00 00 01 04 6c 61  |..............la|
      0000003a  6e 67 03 63 2b 2b                                 |ng.c++|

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

Read the third record's payload by hand, because this is where the format stops
being abstract:

```
03 00 00 00 00 00 00 00   sequence = 3        (LE uint64)
02 00 00 00               count = 2           (LE uint32)
01                        tag = kTypeValue
06                        varint32 key length = 6
75 73 65 72 3a 31         "user:1"
07                        varint32 value length = 7
6b 61 73 68 79 61 70      "kashyap"
00                        tag = kTypeDeletion
04                        varint32 key length = 4
63 69 74 79               "city"              (no value follows a tombstone)
```

Note `63 69 74 79` — `"city"` — sitting in the file *twice*: once as a live put
at sequence 1, once as a tombstone at sequence 4. The old bytes are never
erased. That is the append-only discipline, visible in the raw file.

---

## 3. The logical layout: WriteBatch

The log does not know what is inside a record. The layer above defines it.

```
  offset  size      field
  ------  --------  ------------------------------------------
    0      8        sequence number of the first op, LE uint64
    8      4        operation count, LE uint32
   12      ...      operations, back to back

  each operation:
    1 byte     tag: 0x00 = deletion, 0x01 = value
    varint32   key length
    N bytes    key
    varint32   value length    } only when tag == 0x01
    M bytes    value           }
```

### Why the batch is the real unit of writing

`Put()` and `Delete()` look like the primitives, but each builds a
single-operation batch internally. The batch is the primitive:

1. **Atomicity falls out of the format.** One batch is one log record. A record
   either passes its CRC or it does not. So "these five mutations all happened
   or none did" costs nothing extra — there is no partial-batch state recovery
   could land in.
2. **It amortises `fsync`.** An `fsync` is a device round trip and costs
   roughly the same for 100 bytes as for 100 KB. Batching 1,000 puts turns
   1,000 round trips into one. This is the single largest write-throughput lever
   in the engine.
3. **One serialisation.** The bytes handed to the log are the same bytes walked
   to update the memtable. No second encoding pass.

### Why the sequence number is stored once, not per operation

Operation *i* in a batch gets `Sequence() + i`. Storing 8 bytes per operation
would be pure waste. The consequence is that sequence numbers are consumed in
contiguous runs, which is also what makes a snapshot expressible as a single
integer in Phase 4: *"show me everything with seq ≤ S."*

### Why a deletion carries no value

A tombstone's entire content is its key and its sequence number. "This key was
removed as of sequence S." In a delete-heavy workload that is the difference
between a 20-byte record and a 1 KB one.

---

## 4. Encoding primitives

### 4.1 Fixed-width integers: little-endian, via memcpy

Byte order in the file is **part of the format**, not "whatever the CPU does",
because a file written on one machine must be readable on another. We pick
little-endian because x86-64 and ARM are little-endian in practice, so encode
and decode collapse to a single instruction.

The implementation uses `memcpy`, never a cast:

```cpp
uint32_t v = *reinterpret_cast<const uint32_t*>(ptr);   // DON'T
uint32_t v; memcpy(&v, ptr, 4);                         // DO
```

The cast is undefined behaviour twice over. The pointer is very likely not
4-byte aligned — our records are 7 bytes long, so almost nothing is aligned —
and it violates strict aliasing. On x86 it usually "works"; on some ARM
configurations it faults, and at `-O2` the optimiser is entitled to assume it
never happens and delete surrounding code. `memcpy` of a constant small size is
recognised by every modern compiler and emits the identical single `mov`. It is
free. Check for yourself:

```sh
objdump -d build/CMakeFiles/lsm.dir/src/util/coding.cpp.o | less
```

### 4.2 Varints (LEB128), bit by bit

Most integers we store are small. A key length is usually under 128. A 4-byte
fixed field wastes 3 bytes on every record, and records are the most repeated
thing in the database.

A varint spends one byte per 7 bits of payload. In each byte:

```
  bit 7 (0x80)  continuation flag: 1 = another byte follows, 0 = last byte
  bits 6..0     seven bits of the value, LEAST significant group first
```

Encoding 300:

```
300 = 0b1_0010_1100

split into 7-bit groups, low group first:
    low  7 bits = 0b0101100 = 0x2C
    next 7 bits = 0b0000010 = 0x02

set the continuation bit on every group but the last:
    byte 0 = 0x2C | 0x80 = 0xAC
    byte 1 = 0x02        = 0x02

on disk:  AC 02

  byte 0:  1 0101100
           ^ ^^^^^^^-- low 7 bits of the value
           '---------- "more bytes follow"
  byte 1:  0 0000010
           ^ ^^^^^^^-- next 7 bits
           '---------- "this is the last byte"

reconstruct: 0x2C | (0x02 << 7) = 44 + 256 = 300   ✓
```

Sizes: 1 byte for 0–127, 2 for 128–16 383, 3 up to 2 097 151; 5 bytes maximum
for a `uint32`, 10 for a `uint64`.

**Varints are not free.** Decoding is a serial loop with a data-dependent branch
per byte — the CPU cannot start byte 2 until it has byte 1's continuation bit.
That gives the rule that explains every field-width choice in this engine:

> **Varints for streaming. Fixed width for seeking.**

You cannot compute the offset of field *N* when every field before it has a
variable length. So the SSTable footer and block index in Phase 2 will use fixed
widths, and the key/value lengths inside a block will use varints.

**Both failure modes are checked.** A varint whose continuation bits promise a
byte that is not there (a truncated file) returns failure rather than reading
past the buffer. A varint longer than 5 bytes for a `uint32` is rejected rather
than silently wrapping. `test_coding.cpp` covers both, along with a
length-prefixed slice whose length field claims more bytes than remain — the
classic parser vulnerability.

### 4.3 CRC32C

**What a CRC is.** Treat the message as the coefficients of a polynomial over
GF(2) — the field with two elements, where addition is XOR and there are no
carries. The CRC is the remainder of dividing that polynomial by a fixed
generator. That is all it is: long division where every add is an XOR.

The Castagnoli generator is

```
x^32 + x^28 + x^27 + x^26 + x^25 + x^23 + x^22 + x^20 + x^19 + x^18
     + x^14 + x^13 + x^11 + x^10 + x^9 + x^8 + x^6 + 1
```

written as `0x1EDC6F41`, with the `x^32` term implicit. We implement the
*reflected* form, polynomial `0x82F63B78`, where bits travel least-significant
first. Reflection is not a different algorithm — it is the same division with
the bit order flipped, and it is the convention because it makes the
table-driven inner loop a right shift, matching how bytes arrive from memory.

**Why Castagnoli rather than the CRC-32 in zip and Ethernet (`0x04C11DB7`):**

1. Better error detection. The polynomial was found by search to maximise
   Hamming distance at the message lengths storage systems actually use. For
   payloads up to ~2¹⁴ bits it detects *all* 3-bit errors, where the classic
   polynomial does not.
2. Hardware. Intel's SSE4.2 `crc32` instruction (Nehalem, 2008) implements
   Castagnoli specifically. That is 10–20× faster than a table lookup — about
   one byte per cycle. ARMv8 has `CRC32C{B,H,W,X}` for the same reason.

**What it buys and what it does not.**

- *Detects:* single-bit flips, all burst errors up to 32 bits, all 2- and 3-bit
  errors at our record sizes, and the overwhelming majority of random
  corruption (~2⁻³² undetected). Critically it detects a **torn write** — the
  half-written record a power cut leaves behind — because the tail is garbage or
  zeros.
- *Does not detect:* deliberate tampering. A CRC is linear, so anyone who can
  change the data can recompute the checksum. It is an accident detector, not a
  signature.

**The masking trick.** Linearity is a problem for us too, not just for security.
CRCs have the property that appending a correct CRC to a message and then
CRC-ing the whole thing yields a constant. Said differently: computing a CRC
over a buffer that already *contains* a CRC makes certain corruption patterns
cancel and go undetected. Our record header contains a CRC, and in later phases
blocks nest inside other checksummed structures, so the hazard is live.

So we never store a raw CRC. We store

```
masked = rotate_right_15(crc) + 0xa282ead8
```

The rotate and the addition are both non-linear over GF(2), so the stored value
is no longer in a CRC relationship with anything. Two instructions, and an
entire family of silent-corruption cases disappears. The side benefit noted in
§2.3 follows from `kMaskDelta` being nonzero: an all-zero header can never be a
valid record.

**Three implementations, cross-checked.** `test_crc32c.cpp` runs a bit-at-a-time
reference straight from the definition, the portable slicing-by-8 table path,
and the SSE4.2 path, and asserts all three agree on every input. Agreement
between three independent implementations is real evidence; a single
implementation agreeing with itself is not. The suite also asserts that every
one of 512 single-bit flips in a 64-byte buffer changes the checksum, and that
leading zero bytes are not invisible — which they would be if the register were
not complemented on entry, and which is exactly the corruption we most need to
catch.

---

## 5. The durability contract

### 5.1 Where a byte can be

Four places, least to most durable:

| # | Where | Survives `kill -9`? | Survives power loss? |
|---|---|---|---|
| 1 | Our user-space buffer | **No** | No |
| 2 | Kernel page cache (after `write(2)`) | **Yes** — the kernel owns those pages | No |
| 3 | Device DRAM cache | Yes | Only with a capacitor-backed cache |
| 4 | Stable media (NAND / platter) | Yes | **Yes** |

`fsync(2)` is the barrier that pushes 2 → 4 and does not return until the device
acknowledges. That is why it costs a round trip — roughly 20–60 µs on NVMe,
0.5–2 ms on a spinning disk — and why batching matters so much.

We use `fdatasync(2)` for the log: it skips metadata not needed to read the data
back (such as `mtime`) but *does* flush a size change, which is the only
metadata an appending file changes. On macOS plain `fsync` does not flush the
drive's own cache and `F_FULLFSYNC` is required; without it a durability claim
on a Mac is false. `src/util/env_posix.cpp` handles both.

### 5.2 The directory trap

Creating a file adds an entry to its parent directory, and that entry is itself
metadata living in the directory's blocks. You can create a file, write to it,
`fsync` the file — and after a power cut find the file does not exist, because
the directory entry never reached the disk.

**Every durable file creation must be followed by an `fsync` of the containing
directory.** This is the most commonly skipped step in hand-rolled storage code.
`SyncDirectory()` exists for it, and `DBImpl::Recover()` calls it on both the
database directory and its parent.

### 5.3 The write path, and why the order is what it is

```
1. Append the batch to the write-ahead log.
2. fsync the log (if the policy says so).      <-- durability happens HERE
3. Apply the batch to the memtable.
4. Advance last_sequence_.
5. Return success to the caller.
```

**Why log before memtable.** The memtable is volatile. If we applied to memory
first and then crashed before the log write, a reader in this process would have
seen a value that does not exist after restart — the database would have lied.
Writing the durable record first means the only possible disagreement is in the
safe direction: the log knows about a write that memory does not yet, and
recovery fixes that by replaying.

**Why the `fsync` is before step 5.** Because *acknowledged* has to mean
*durable*. The moment `Put()` returns, the caller is entitled to assume a power
cut cannot undo it. Any `fsync` after the return is a lie.

### 5.4 What a crash at each point leaves behind

| Crash point | On-disk state | Correct? |
|---|---|---|
| before 1 | nothing happened | ✓ caller got no ack |
| during 1 | partial record; CRC catches it, recovery drops it | ✓ no ack |
| after 1, before 2 | record in page cache: `kill -9` keeps it, power cut loses it | ✓ no ack either way |
| after 2, before 3 | durable on disk, absent from memory; recovery replays it | ✓ a surplus write, not a violation |
| after 3, before 5 | fully applied; recovery replays it idempotently | ✓ |

The invariant that makes all five rows safe: **a write is acknowledged only
after `fsync` returns, so anything a crash can destroy was never
acknowledged.**

### 5.5 Sync policies

| Policy | Behaviour | Loses on process crash | Loses on power cut |
|---|---|---|---|
| `kNever` | `write(2)` only | nothing | everything still in the page cache |
| `kEveryBatch` | `fsync` before every `Put()` returns | nothing | nothing acknowledged |
| `kInterval` | `fsync` at most every *N* ms | nothing | up to *N* ms of writes |

`kInterval` is what most production deployments actually run, and what MySQL's
`innodb_flush_log_at_trx_commit=2` and Postgres's `synchronous_commit=off`
amount to. It bounds the loss window in *time* rather than eliminating it.
`WriteOptions::sync` overrides the policy for a single write, so a caller can
run fast by default and pay only at the moments that matter.

Only under `kEveryBatch` is "zero acknowledged writes lost" a true claim.

---

## 6. Recovery

`DB::Open()` replays the log before returning. The reader reassembles
fragments, verifies checksums, and must decide what to do with a bad record.
Three options:

- **(a) Refuse to open.** Safe and useless: one bad sector in a log you were
  going to discard anyway bricks the database.
- **(b) Skip it, report it, resync at the next block, carry on.** What we do.
- **(c) Stop at the first bad record and ignore the rest of the file.** Also
  defensible, on the theory that later records may depend on the ones in the gap.

For a write-ahead log, (b) is right because a crash most often damages only the
tail, and the tail was never acknowledged. The honest consequence, stated rather
than glossed over: if corruption lands in the *middle* of a log, recovery can
produce a state that skips some writes while keeping later ones. That is
strictly better than losing the whole log, and the `Reporter` interface is how
an operator finds out it happened.

**Crucially, a truncated tail is not reported as corruption.** A header with no
payload, or a `FIRST` fragment with no `LAST`, is the normal signature of a
crash during a write. Reporting it would cry wolf on every single crash and make
the signal worthless. Three tests cover this distinction:
`TruncatedPayloadAtEofIsNotCorruption`,
`TruncatedHeaderAtEofIsNotCorruption`, `TruncatedFragmentedRecordIsDropped`.

---

## 7. The gate: does the durability claim hold?

Asserting durability is easy. Testing it is the point of
`tools/crash_test.py`.

1. Launch `crash_writer`, which writes continuously from several threads and
   prints one line per write to stdout — **after** `Put()` returned, which under
   `kEveryBatch` means after `fsync` returned.
2. Read those lines into memory **in the parent**. They are the record of what
   the engine promised, and keeping them in the parent is what makes that record
   survive the child's death with no disk involved.
3. `SIGKILL` the child at a random time. `SIGKILL` cannot be caught, blocked or
   handled: no destructor runs, no buffer is flushed, no file is closed. This is
   as close to a process-level power cut as userspace can get.
4. Reopen the database and check every promised write is present with exactly
   the right bytes.

Two phases. **Independent rounds** use a fresh database each time.
**Chained rounds** reuse one database, so each round recovers a log that already
contains recovered data from every previous round, and verification is
cumulative over all rounds. A bug in resuming the block grid or in replay
idempotence compounds there instead of being reset away.

```
$ tools/crash_test.py --rounds 100 --chain-rounds 15 --threads 2

== 100 independent kill -9 rounds (2 writer threads, sync=every)
  round   0  ok    (killed after 143 ms, 1130 acked)
  round  50  ok    (killed after 330 ms, 3283 acked)
  round  99  ok    (killed after  94 ms,  846 acked)

== 15 chained rounds against a single database
  round   0  ok    (wal 0.8 MiB, 2 writer threads tracked)
  round  14  ok    (wal 8.6 MiB, 30 writer threads tracked)

PASS: 115 rounds, 0 failures, 234340 acknowledged writes verified
```

### What this proves, and what it does not

**Proves:** the log format, the write ordering, and recovery are correct against
abrupt process death. Acknowledging before `fsync`, a torn record accepted as
good, or a wrong block offset on resume would all fail here.

**Does not prove:** survival of actual power loss. `SIGKILL` leaves the kernel
page cache intact, so data that reached `write(2)` but not the device still comes
back. Testing that needs a device-mapper `flakey` target, a VM whose power you
cut, or a filesystem fault injector.

That distinction is worth stating plainly rather than hiding. Anyone who knows
storage will ask, and *"we tested process death, not power loss, and here is the
difference"* is the right answer. Real power-loss testing is listed as future
work in the README.

---

## 8. Reading the code

Suggested order:

| File | What to look for |
|---|---|
| `include/lsm/slice.h` | why the hot path passes `(ptr, len)` and never a `std::string` |
| `include/lsm/status.h` | the 8-byte `Status` with a packed heap block, so success allocates nothing |
| `src/util/coding.h` | the varint bit diagram and the streaming-vs-seeking rule |
| `src/util/crc32c.h` | the polynomial, and why we mask before storing |
| `src/util/env.h` | the four places a byte can live, and the directory trap |
| `src/db/log_format.h` | the layout contract |
| `src/db/log_writer.cpp` | fragmentation and padding, ~40 lines of real logic |
| `src/db/log_reader.cpp` | the state machine, and the resync decision |
| `src/db/db_impl.cpp` | the write-path ordering comment at the top |

---

## 9. Phase 2 preview

What this phase deliberately left simple, and what replaces it:

| Phase 1 | Phase 2 |
|---|---|
| memtable is a `std::map` | skip list over encoded internal keys (`user_key` + packed 8-byte seq/type) |
| memtable grows without bound | flush to an immutable on-disk SSTable at a size threshold |
| one fixed log file, `000001.log` | numbered log files tracked by a `MANIFEST` |
| every read is from memory | reads descend through SSTables, gated by a bloom filter per file |
| iterator copies a snapshot | merging iterator over memtable plus every level |

The read path is where the LSM bill arrives, and bloom filters and block
indexes are how it gets paid down. That is the next document.
