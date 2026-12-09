#!/usr/bin/env python3
"""
The Phase 1 gate: kill the engine with SIGKILL at unpredictable moments and
prove that nothing acknowledged was lost.

HOW IT WORKS
    1. Launch crash_writer, which writes continuously from several threads and
       prints one line per write to stdout -- but only AFTER Put() returned,
       which under the kEveryBatch policy means only after fsync returned.
    2. Read those lines into memory here, in the parent. They are the record of
       what the engine PROMISED. Keeping them in the parent is what makes the
       record survive the child's death without any disk involvement.
    3. SIGKILL the child at a random time. SIGKILL cannot be caught, blocked or
       handled, so no destructor runs, no buffer is flushed and no file is
       closed. This is as close to a process-level power cut as a userspace
       test can get.
    4. Reopen the database and check that every promised write is there with
       exactly the right bytes.

WHAT THIS DOES AND DOES NOT PROVE
    PROVES: the log format, the write ordering (log before memtable), and
    recovery are correct against abrupt process death. A torn record, a wrong
    block offset on resume, or acknowledging before fsync would all fail here.

    DOES NOT PROVE: survival of actual power loss. SIGKILL leaves the kernel
    page cache intact, so data that reached write(2) but not the device still
    comes back. Testing that properly needs either a device-mapper 'flakey'
    target, a VM you cut the power to, or a filesystem fault injector. That
    distinction is worth stating in the README rather than glossing over --
    an interviewer who knows storage will ask, and "we tested process death,
    not power loss, and here is the difference" is the right answer.

Usage:
    tools/crash_test.py [--rounds 100] [--threads 2] [--build-dir build]
                        [--chain-rounds 15] [--min-ms 60] [--max-ms 350]
"""

import argparse
import os
import random
import shutil
import signal
import subprocess
import sys
import threading
import time

def drain(stream, sink):
    """Read the child's ack stream until it closes. Runs on its own thread so
    the child never blocks on a full pipe, which would skew the timing."""
    try:
        for line in stream:
            sink.append(line)
    except Exception:
        pass

def run_round(bin_dir, db_path, threads, thread_base, policy, kill_after_s):
    writer = os.path.join(bin_dir, "crash_writer")
    proc = subprocess.Popen(
        [writer, db_path, str(threads), policy, str(thread_base)],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        text=True, bufsize=1)

    # Wait for the child to finish opening (and replaying) the database, so the
    # kill timer measures writing time rather than recovery time.
    ready_deadline = time.time() + 30
    while time.time() < ready_deadline:
        line = proc.stderr.readline()
        if not line:
            break
        if line.strip() == "ready":
            break

    acks = []
    t = threading.Thread(target=drain, args=(proc.stdout, acks), daemon=True)
    t.start()

    time.sleep(kill_after_s)
    try:
        proc.send_signal(signal.SIGKILL)
    except ProcessLookupError:
        pass
    proc.wait()
    t.join(timeout=5)

    # Highest acknowledged index per thread id.
    high = {}
    for line in acks:
        parts = line.split()
        if len(parts) != 2:
            continue            # a line torn in half by the kill; ignore it
        try:
            tid, idx = int(parts[0]), int(parts[1])
        except ValueError:
            continue
        if idx > high.get(tid, -1):
            high[tid] = idx
    return high

def verify(bin_dir, db_path, high):
    args = [os.path.join(bin_dir, "crash_verify"), db_path]
    args += [f"{tid}:{idx}" for tid, idx in sorted(high.items())]
    r = subprocess.run(args, capture_output=True, text=True)
    return r.returncode == 0, (r.stdout + r.stderr).strip()

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rounds", type=int, default=100)
    ap.add_argument("--chain-rounds", type=int, default=15)
    ap.add_argument("--threads", type=int, default=2)
    ap.add_argument("--build-dir", default="build")
    ap.add_argument("--scratch", default="/tmp/lsm_crash_scratch")
    ap.add_argument("--min-ms", type=int, default=60)
    ap.add_argument("--max-ms", type=int, default=350)
    ap.add_argument("--policy", default="every",
                    choices=["every", "never", "interval"])
    ap.add_argument("--seed", type=int, default=None)
    args = ap.parse_args()

    rng = random.Random(args.seed)
    bin_dir = os.path.abspath(args.build_dir)
    for exe in ("crash_writer", "crash_verify"):
        if not os.path.exists(os.path.join(bin_dir, exe)):
            print(f"missing {exe} in {bin_dir}; build first", file=sys.stderr)
            return 2

    failures = 0
    total_acked = 0

    # ---- Phase A: independent rounds, a fresh database each time ----------
    print(f"== {args.rounds} independent kill -9 rounds "
          f"({args.threads} writer threads, sync={args.policy})")
    for r in range(args.rounds):
        db = os.path.join(args.scratch, f"round{r}")
        shutil.rmtree(db, ignore_errors=True)
        os.makedirs(args.scratch, exist_ok=True)

        kill_after = rng.uniform(args.min_ms / 1000.0, args.max_ms / 1000.0)
        high = run_round(bin_dir, db, args.threads, 0, args.policy, kill_after)
        acked = sum(v + 1 for v in high.values())
        total_acked += acked
        ok, msg = verify(bin_dir, db, high)
        if not ok:
            failures += 1
            print(f"  round {r:3d}  FAIL  (killed after {kill_after*1000:.0f} ms, "
                  f"{acked} acked)\n    {msg}")
        elif r % 10 == 0 or r == args.rounds - 1:
            print(f"  round {r:3d}  ok    (killed after {kill_after*1000:.0f} ms, "
                  f"{acked} acked)")
        shutil.rmtree(db, ignore_errors=True)

    # ---- Phase B: chained rounds against ONE database ---------------------
    # Harder than Phase A: each round recovers a log that already contains
    # recovered data from every previous round, so a bug in resuming the block
    # grid or in replay idempotence compounds instead of being reset away.
    if args.chain_rounds > 0:
        print(f"\n== {args.chain_rounds} chained rounds against a single database")
        db = os.path.join(args.scratch, "chained")
        shutil.rmtree(db, ignore_errors=True)
        os.makedirs(args.scratch, exist_ok=True)
        cumulative = {}
        for r in range(args.chain_rounds):
            kill_after = rng.uniform(args.min_ms / 1000.0, args.max_ms / 1000.0)
            high = run_round(bin_dir, db, args.threads,
                             r * args.threads, args.policy, kill_after)
            cumulative.update(high)
            total_acked += sum(v + 1 for v in high.values())
            # Verify EVERY round so far, not just this one.
            ok, msg = verify(bin_dir, db, cumulative)
            status = "ok  " if ok else "FAIL"
            if not ok:
                failures += 1
            size = 0
            wal = os.path.join(db, "000001.log")
            if os.path.exists(wal):
                size = os.path.getsize(wal)
            print(f"  round {r:3d}  {status}  (wal {size/1024/1024:.1f} MiB, "
                  f"{len(cumulative)} writer threads tracked)")
            if not ok:
                print(f"    {msg}")
        shutil.rmtree(db, ignore_errors=True)

    print(f"\n{'PASS' if failures == 0 else 'FAIL'}: "
          f"{args.rounds + args.chain_rounds} rounds, {failures} failures, "
          f"{total_acked} acknowledged writes verified")
    return 0 if failures == 0 else 1

if __name__ == "__main__":
    sys.exit(main())
