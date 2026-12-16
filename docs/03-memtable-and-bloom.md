# Phase 2a — Internal keys, the skip list, and the bloom filter

Phase 1 made writes durable. This phase replaces the placeholder memtable with
the structures an LSM tree actually needs, and builds the filter that makes the
read path survivable.

Three pieces, in dependency order:

1. **Internal keys** — folding the sequence number and operation type into the
   sort order itself.
2. **The skip list** — an ordered structure that allows lock-free reads
   concurrent with a writer.
3. **The bloom filter** — answering "definitely not in this file" without
   touching the file.

Nothing on disk changed. That is next.

---

## 1. Why the Phase 1 memtable had to go

It was `std::map<user_key, Entry>`, with the sequence number and type in a side
field. That works in memory and collapses the instant data reaches a file:

**An SSTable is a sorted sequence of records.** There is nowhere to put a side
table saying "and by the way, this key's sequence number is 47". The metadata
has to live *in* the key, because the key is all the file format has.

**One user key has many live versions at once.** `x=1 at seq 10`, `x=2 at
seq 20`, `x deleted at seq 30` all coexist. A map keyed by user key cannot even
represent that, and both compaction (which must see every version to decide
what to discard) and snapshot reads (which need the version current at a past
moment) depend on it.

So the key became:

```
internal_key = user_key || PackSequenceAndType(seq, type)
```

where the 8-byte tag is a little-endian `uint64`:

```
bits 63..8   sequence number (56 bits, ~7.2e16 writes)
bits  7..0   value type: 0x00 deletion, 0x01 value
```

`"key"` at sequence 47 with a value:

```
6b 65 79 | 2f 01 00 00 00 00 00 00
<-key-->   <------ tag ---------->
            ^  ^
            |  '-- 0x01 = kTypeValue, in the LOW byte
            '----- 0x2f = 47, the sequence, shifted up 8
```

---

## 2. The comparator, which is the whole trick

Internal keys sort:

1. by **user key ascending** (bytewise, so range scans behave normally)
2. then by **sequence number DESCENDING — newest first**
3. then by type descending

Rule 2 is the one that matters. All versions of a key sit together, newest at
the front:

```
("user:1", seq 30, DEL)    <- newest
("user:1", seq 20, VAL)
("user:1", seq 10, VAL)    <- oldest
("user:2", seq 15, VAL)
```

Three things fall out of that single decision, each of which would otherwise
need machinery of its own:

**A point lookup becomes a seek, not a search.** To read `user:1` as of now,
seek to `("user:1", kMaxSequenceNumber)`. That sorts before every real entry
for that user key, so the iterator lands on the newest one and the *first*
record you touch is the answer. In `MemTable::Get` the entire lookup is:

```cpp
iter.Seek(memkey.data());
```

**A snapshot read is the same seek with a different number.** To read as of
sequence 15, seek to `("user:1", 15)` — you land on the newest entry with
`seq <= 15`, which is exactly what was current then. Snapshots cost one
integer, and `test_recovery.cpp:SnapshotSequenceReconstructsAnEarlierState`
already passes, before any snapshot API exists.

**Compaction becomes a linear scan.** Walking a merged stream, the first record
for each user key is the keeper and everything after it is shadowed. No
lookahead, no sorting by sequence.

And one detail that is easy to get backwards: **the type byte is the LOW byte of
the tag**. That is what lets a *single* 64-bit integer comparison implement a
two-level ordering — sequence first, type as tiebreak. Put the type in the high
byte and the comparator silently orders by type first, which is a catastrophic
and completely quiet bug. `test_dbformat.cpp:TagLayoutIsSequenceShiftedWithTypeInLowByte`
pins the layout down so a future refactor cannot drift.

### The visible consequence

Writing the same key ten times now stores ten entries where Phase 1 stored one.
The demo's recovery line changed accordingly:

```
Phase 1: recovered 8 log records -> 8 memtable entries
Phase 2: recovered 8 log records -> 9 memtable entries (tombstones included)
```

The ninth entry is `city`'s tombstone, which Phase 1 collapsed into the same
map slot as `city`'s value. Keeping both is the point.

---

## 3. The skip list

### What it is

A sorted linked list, plus sparser lists above it. Searching starts at the top,
moves right while the next key is smaller than the target, and drops down when
it is not:

```
level 3  HEAD ------------------------------------------> 51 --------> NIL
level 2  HEAD ----------> 17 ----------------------------> 51 -------> NIL
level 1  HEAD ----> 9 --> 17 ------> 25 ------------------> 51 -------> NIL
level 0  HEAD -> 6 -> 9 -> 17 -> 19 -> 25 -> 26 -> 31 -> 42 -> 51 ---> NIL
```

Each node's height is chosen **randomly at insert** — height 1 with probability
3/4, height 2 with probability 3/16, and so on with a branching factor of 4.
**Nothing is ever rebalanced.**

The structure is correct for *any* assignment of heights; only the speed is
probabilistic. That is a much weaker thing to have to trust than it first
sounds — a bad layout costs time, never correctness.

### Why not a red-black tree or a B-tree

Both give a worst-case rather than expected bound, and a B-tree has better
cache behaviour. The deciding factor is **concurrency**:

> A balanced tree maintains its invariant by **rotating** — physically moving
> nodes and repointing parents. A reader walking the tree during a rotation can
> be standing on a node being relocated. Making that safe needs locks, hazard
> pointers, or RCU.
>
> A skip list **never moves a node**. An insert only allocates a new node and
> splices it in by publishing a pointer. A reader following the old pointers
> sees a consistent, slightly stale list; one following the new pointer sees
> the new node. Both are correct, because nodes do not move.

That gives: **one writer** serialised by the database mutex, and **any number
of concurrent readers with no locking at all**, safe during an insert. Phase 3's
background compaction thread depends on exactly this.

### The memory ordering, which is the easy part to get wrong

`Insert` does three things in order:

1. Allocate the node and fill in its key. *(private, unobservable)*
2. Point the new node's forward pointers at its successors. *(`NoBarrier_`)*
3. Point its predecessors' pointers at it. *(**release** store)*

Step 3 is a release store; every reader load is an acquire load. The pairing
guarantees a reader that observes the new pointer also observes everything
written before it. Without it, on a weakly-ordered CPU (ARM, POWER) a reader
could see the pointer published while the key bytes it points at are still in
the writer's store buffer, and read garbage.

Step 2 needs no barrier: those stores go to a node no reader can reach, and the
release in step 3 is what makes them visible. Ordering them individually would
be paying twice.

**On x86 the annotations are free** — the hardware already orders loads and
stores this way, and the annotations only stop the *compiler* reordering. On
ARM they emit real instructions. That asymmetry is why
`test_skiplist.cpp:ConcurrentReadsDuringWrites` runs under ThreadSanitizer in
CI *and* on macOS arm64: on x86 without TSan, a missing barrier passes the test
anyway.

The test checks the strong invariant — after the writer publishes progress with
a release store, any reader observing that progress with an acquire load must
be able to find every key up to it.

### Is it actually faster? No, and that is worth knowing

`tools/bench_memtable` runs the real `MemTable` against `std::map` on 200,000
shuffled 19-byte keys with 100-byte values:

| operation | skip list | std::map | ratio |
|---|---|---|---|
| insert | 1120 ns | 810 ns | **0.72×** |
| point lookup | 1382 ns | 824 ns | **0.60×** |
| full scan | 86 ns | 128 ns | 1.50× |

*Arena: 30.1 MiB for 200,000 keys (158 bytes/key).*

**The skip list loses on point lookups by about 40%, and the reason is
arithmetic rather than implementation quality.** Expected search cost for a
skip list with promotion probability *p* is

```
(1/p) · log_(1/p)(n)
```

With p = 1/4 and n = 200,000 that is 4 × 8.8 ≈ **35 node visits**. A red-black
tree averages about log₂(200,000) ≈ **17.6 comparisons**. Roughly twice the
work, and the measurement lands almost exactly where the formula says it
should.

A nice corollary: that cost formula is **invariant in p**. At p = 1/2 it is
2 × log₂(n) = 35.2; at p = 1/4 it is 4 × log₄(n) = 35.2 — identical. What *does*
change with p is memory, since expected pointers per node is 1/(1−p): two
pointers at p = 1/2 against 1.33 at p = 1/4. So the branching factor of 4 is
chosen to **save memory at equal search cost**, not to go faster.

The scan going the other way (1.5× faster) is the arena earning its keep:
nodes allocated near each other in time are adjacent in memory, and a
sequential walk is bound by cache misses rather than instructions.

**So the skip list was not adopted to win a single-threaded race.** It was
adopted because it supports lock-free concurrent reads, which `std::map` cannot
do at any speed, and because it holds multiple versions of a key. The
single-threaded numbers are the price paid for those, and quoting them honestly
is a better answer in an interview than a benchmark that flatters the choice.

### The arena

Every node and every key comes from a bump-pointer allocator: allocation is a
pointer increment, there is no per-object free, and the whole memtable is
released in a handful of `free` calls when it is flushed. The trade is that you
cannot free an individual object and the arena holds its peak until it dies —
exactly the right bargain for a structure built up and thrown away whole, and a
leak for anything with mixed lifetimes.

It also makes "is the memtable full?" an exact number rather than an estimate
of per-object overhead, which is what the flush threshold will key off next
phase.

---

## 4. The bloom filter

### The problem

A key can be in the memtable or in **any** sorted file on disk. With 20 files, a
`get` for a key that does not exist reads 20 files before it can say "not
found" — and "not found" is a very common answer (every uniqueness check, every
cache miss, every lookup of a key never written).

A bloom filter answers one question very cheaply: **is this key definitely NOT
in this file?** When the answer is yes, the file is skipped without a disk read.

### How it works

An array of *m* bits. To insert, hash the key *k* ways and set those bits. To
query, check the same *k* bits: if **any** is zero the key was never inserted.

```
insert("cat")  -> bits 3, 11, 20            m = 24, k = 3
insert("dog")  -> bits 7, 11, 22

0 0 0 1 0 0 0 1 0 0 0 1 0 0 0 0 0 0 0 0 1 0 1 0
      ^     ^     ^                   ^   ^
     cat   dog  both                 cat dog

query("cow") -> bits 3, 7, 22 -> all set -> "maybe"   <- FALSE POSITIVE
query("emu") -> bits 1, 9, 15 -> bit 1 clear -> "NO"  <- certain
```

### The asymmetry that makes it safe

**False positives are possible. False negatives are not.** This is the
correctness argument, not a tuning detail.

A false positive costs one wasted disk read — we open the file, search, find
nothing, move on, and the answer is still right. A false negative would mean
skipping a file that genuinely holds the key, and the engine would report "not
found" for data it is storing: **silent data loss**.

The structure cannot produce a false negative, because insertion only ever sets
bits and never clears them. That is why it is safe on a storage engine's read
path at all, and `test_bloom.cpp:NoFalseNegativesEver` checks it exhaustively
across 8 bit-rates × 6 key counts rather than statistically.

It is also why **deletion is impossible**: clearing a key's bits could clear a
bit another key relies on, manufacturing the one error we cannot tolerate. An
LSM tree does not need deletion — filters are built once per immutable file and
discarded with it.

### The math

With *n* keys in *m* bits and *k* hashes, the chance a given bit is still zero
is (1 − 1/m)^(kn) ≈ e^(−kn/m), so the false positive rate is

```
p ≈ (1 − e^(−kn/m))^k
```

Differentiating gives the optimum `k = (m/n) · ln 2 ≈ 0.693 · bits_per_key`,
and substituting back gives `p ≈ 0.6185^(m/n)`.

Measured against prediction, 10,000 keys inserted and 10,000 never-inserted
keys probed:

| bits/key | probes | predicted | **measured** |
|---|---|---|---|
| 4 | 2 | 15.482% | **14.880%** |
| 8 | 5 | 2.168% | **2.180%** |
| 10 | 6 | 0.844% | **0.940%** |
| 16 | 11 | 0.046% | **0.030%** |

Theory and measurement agree closely, which is the point of running it: it
confirms that *this* implementation's hash is well enough distributed and that
double hashing (below) is a good enough approximation. Taking the theorem on
faith would not have told us that.

**Why 10 bits per key is the usual default:** the curve is knee-shaped there.
Going 4 → 10 buys an 18× reduction for 6 bits; going 10 → 16 buys 16× for
another 6 bits, but the absolute change (0.82% → 0.05%) no longer alters how
many disk reads you do. Past the knee you are spending memory to avoid reads
you were barely doing.

Note what is *absent* from that table: the key count. The rate depends only on
the ratio m/n, so a filter at 10 bits per key is equally accurate over a
thousand keys or a billion.

### Double hashing

Computing 6 independent hashes per key would cost 6×. Instead we compute one
hash `h` and a derived stride, then walk `bit_i = (h + i·delta) mod m`. Kirsch
and Mitzenmacher (2006) proved this has asymptotically the same false positive
rate as *k* independent hashes, so *k* probes cost one hash and *k* additions.

The stride is a **rotation** of the hash, not a shift, so all 32 bits stay in
play and delta is never zero — a zero stride would send all *k* probes to one
bit and collapse accuracy to that of k = 1.

### One format decision worth copying

The probe count *k* is stored in the **last byte of the filter**, not held in
the reader's configuration. A file written at 10 bits per key therefore stays
readable by a build configured for 16, because the filter carries the parameter
it was built with. Without that, changing the default would silently invalidate
every existing file.

And a filter claiming a probe count we do not understand returns **"maybe
present"**, never "definitely absent" — the safe direction, because the unsafe
one is data loss.

---

## 5. The benchmark that lied

Worth recording, because it is the most portable lesson here.

The first run of `bench_memtable` reported `std::map` scanning 200,000 entries
in **0 ns**. Not "fast" — zero. The scan loop accumulated into a variable
nothing ever read, so the optimiser deleted the entire loop and the timer
measured nothing.

**A benchmark that measures nothing reports zero, not an error.** It looks like
a spectacular result.

The fix is to make the result escape — here, both scans accumulate into a sum
that is printed at the end. The general rule: if the compiler can prove your
benchmark's work is unobservable, it will remove it, and the faster your
"result" looks the more suspicious you should be.

This is the same lesson as [exercise 9](02-exercises.md#exercise-9-prove-the-crash-test-has-a-blind-spot),
arriving from the other direction: there, a test passed for the wrong reason;
here, a benchmark succeeded by doing nothing. Both manufacture confidence, and
both are caught the same way — by asking what the number would look like if the
code were broken.

---

## 6. What this phase did not do

Deliberately out of scope, and all of it is next:

| Still placeholder | What replaces it |
|---|---|
| The memtable grows without bound | Flush to an immutable SSTable at a size threshold |
| One memtable | A second, immutable one during flush — which is what `Ref`/`Unref` is already there for |
| Every read is from memory | Reads descend into SSTables, gated by these bloom filters |
| The bloom filter is tested but unused | One filter per SSTable, consulted before any block read |
| One fixed log file | Numbered logs tracked by a `MANIFEST` |
| `DBIter` wraps one memtable iterator | It wraps a `MergingIterator` over the memtable plus every level — and `DBIter` itself does not change, which is the payoff for separating the layers now |

The read path is where the LSM bill arrives. The next document is about paying
it.

---

## Exercises

Building on [02-exercises.md](02-exercises.md). Predict before you run.

1. **Break the comparator.** In `InternalKeyComparator::Compare`, swap the
   `anum > bnum` and `anum < bnum` branches so sequences sort ascending.
   Predict which tests fail — then check whether `test_recovery` catches it,
   and why or why not.

2. **Move the type into the high byte.** Change `PackSequenceAndType` to
   `(t << 56) | seq` and fix `ExtractSequence` to match. Everything still
   compiles. Which test catches it, and what would have happened on disk if
   none did?

3. **Remove the release barrier.** Change `Node::SetNext` to use
   `memory_order_relaxed`. Run `test_skiplist` normally — it passes. Now run it
   under TSan (`cmake -DLSM_TSAN=ON`). Explain the difference in one sentence.

4. **Change the branching factor.** Set `kBranching` to 2, rebuild, and run
   `bench_memtable`. Predict from the formula in §3 what happens to lookup time
   and to `bytes/key` before you look.

5. **Find the bloom filter's worst case.** The measured table uses dense
   integer keys. Construct a key set that makes the false positive rate much
   worse than predicted — or convince yourself you cannot, and say why.

6. **Make a false negative.** Modify `CreateFilter` so it is possible, then
   write the test that catches it. This is the error the structure is designed
   to make impossible; producing one deliberately is the fastest way to
   understand why.
