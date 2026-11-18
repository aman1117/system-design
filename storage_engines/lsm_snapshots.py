"""
Snapshots and sequence numbers in an LSM-tree: how RocksDB-style engines give a reader a
consistent point-in-time view without locks, and why an open snapshot pins old versions
through compaction. This is the mechanism under MVCC on LSM engines (MyRocks' consistent
reads, CockroachDB on Pebble, TiKV on RocksDB).

Key idea. Every write gets a global, increasing sequence number; the engine stores internal
keys (user key, seq). A snapshot is just a sequence number S: a read at S returns the newest
version with seq <= S. Compaction must keep every version some open snapshot can still see.
Sort the open snapshots s1 < s2 < ... < sk: they cut the sequence space into stripes
(0, s1], (s1, s2], ..., (sk, inf). Inside one stripe only the newest version of a key is
visible to any reader, so compaction keeps exactly one version per (key, stripe) and drops the
rest (RocksDB's compaction iterator does this). A tombstone can go only in a compaction that
includes the oldest data (the bottommost level) and only if no older version survives.

`ignore_snapshots=True` is the negative control: compaction keeps only the newest version, and
reads at old snapshots silently return the wrong value.

Run:
    python storage_engines/lsm_snapshots.py
"""
from __future__ import annotations

import bisect
import random
from itertools import groupby

TOMB = None          # a deletion marker (a value of None)
LATEST = float("inf")


class SnapshotLSM:
    """In-memory LSM with sequence numbers: memtable + sorted runs (newest first)."""

    def __init__(self, memtable_limit: int = 64, ignore_snapshots: bool = False):
        self.seq = 0
        self.mem = []                 # (key, seq, value), in arrival order
        self.runs = []                # newest first; each sorted by (key, -seq)
        self.open = {}                # snapshot seq -> reference count
        self.memtable_limit = memtable_limit
        self.ignore_snapshots = ignore_snapshots
        self.dropped = 0

    # ---------------------------------------------------------------- writes
    def put(self, key: str, value) -> int:
        self.seq += 1
        self.mem.append((key, self.seq, value))
        if len(self.mem) >= self.memtable_limit:
            self.flush()
        return self.seq

    def delete(self, key: str) -> int:
        return self.put(key, TOMB)

    # ---------------------------------------------------------------- snapshots
    def snapshot(self) -> int:
        self.open[self.seq] = self.open.get(self.seq, 0) + 1
        return self.seq

    def release(self, snap: int) -> None:
        self.open[snap] -= 1
        if not self.open[snap]:
            del self.open[snap]

    # ---------------------------------------------------------------- reads
    def get(self, key: str, snap=LATEST):
        best = None
        for k, s, v in self.mem:      # newer than every run
            if k == key and s <= snap and (best is None or s > best[0]):
                best = (s, v)
        if best is not None:
            return best[1]
        for run in self.runs:         # newer runs hold larger sequence numbers
            i = bisect.bisect_left(run, (key, -snap))
            if i < len(run) and run[i][0] == key:
                return run[i][2]
        return None

    # ---------------------------------------------------------------- GC rule
    def _gc(self, entries: list, bottommost: bool) -> list:
        """entries sorted by (key, -seq). Keep the newest version per (key, stripe)."""
        snaps = [] if self.ignore_snapshots else sorted(self.open)
        out = []
        for _, group in groupby(entries, key=lambda e: e[0]):
            kept, last_stripe = [], None
            for e in group:                               # newest first
                stripe = bisect.bisect_left(snaps, -e[1])  # first snapshot >= seq
                if stripe == last_stripe:
                    self.dropped += 1                     # invisible to every reader
                    continue
                last_stripe = stripe
                kept.append(e)
            while bottommost and kept and kept[-1][2] is TOMB:
                kept.pop()                                # nothing older survives anywhere
                self.dropped += 1
            out.extend(kept)
        return out

    def flush(self) -> None:
        if self.mem:
            run = sorted(((k, -s, v) for k, s, v in self.mem), key=lambda e: (e[0], e[1]))
            self.runs.insert(0, self._gc(run, bottommost=not self.runs))
            self.mem = []

    def compact(self, i: int, j: int) -> None:
        """Merge the adjacent runs i..j (0 = newest) into one."""
        merged = sorted((e for r in self.runs[i:j + 1] for e in r), key=lambda e: (e[0], e[1]))
        bottom = j == len(self.runs) - 1
        self.runs[i:j + 1] = [self._gc(merged, bottommost=bottom)]

    def compact_all(self) -> None:
        self.flush()
        if self.runs:
            self.compact(0, len(self.runs) - 1)

    def versions(self) -> int:
        return len(self.mem) + sum(len(r) for r in self.runs)


def main() -> None:
    rng = random.Random(1)
    n_keys, rounds = 1000, 20
    for hold in (False, True):
        db = SnapshotLSM(memtable_limit=256)
        for k in range(n_keys):
            db.put("k%04d" % k, "v0")
        snap = db.snapshot() if hold else None
        for r in range(1, rounds + 1):
            for k in range(n_keys):
                db.put("k%04d" % k, "v%d" % r)
            if r % 5 == 0:
                db.compact_all()
        db.compact_all()
        old = db.get("k0042", snap) if hold else "-"
        print(f"{'one snapshot held' if hold else 'no snapshot':18s}: {rounds * n_keys + n_keys:,} "
              f"writes of {n_keys:,} keys -> {db.versions():,} versions after full compaction "
              f"({db.dropped:,} dropped); read k0042 latest={db.get('k0042')!r} at snapshot={old!r}")
    db = SnapshotLSM(memtable_limit=8)
    db.put("a", "1")
    s1 = db.snapshot()
    db.delete("a")
    s2 = db.snapshot()
    db.put("a", "3")
    db.compact_all()
    print(f"\nput a=1, snapshot s1, delete a, snapshot s2, put a=3, compact: "
          f"s1 sees {db.get('a', s1)!r}, s2 sees {db.get('a', s2)!r}, latest {db.get('a')!r}; "
          f"{db.versions()} versions kept (the tombstone stays: s2 needs it)")
    bad = SnapshotLSM(memtable_limit=8, ignore_snapshots=True)
    bad.put("a", "1")
    s = bad.snapshot()
    bad.put("a", "2")
    bad.compact_all()
    print(f"ignore_snapshots: snapshot taken when a=1 now reads {bad.get('a', s)!r}")


if __name__ == "__main__":
    main()
