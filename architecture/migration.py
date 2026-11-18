"""
Online data migration from an old store to a new one while the application keeps writing,
simulated tick by tick. Two strategies, the same workload, and a count of every key on
which the two stores disagree.

What it builds:
  - Store: key -> (value, version). Deletes are kept as tombstones (value None) so that a
    late, stale copy cannot resurrect a deleted key. The old store also keeps a change log
    (CDC: every committed write with a log sequence number, LSN).
  - NAIVE: dual write (the app writes the old store, then the new one; a failed second
    write is logged and dropped) + a blind backfill job (read a batch from the old store,
    write it to the new one). Races: the backfill reads v1, the app writes v2 to both
    stores, the backfill then writes v1 over v2. Deletes get resurrected the same way.
  - CDC: the app keeps writing ONLY the old store (one writer, no dual write). The
    migration takes a consistent snapshot at LSN s, copies it in batches, and tails the
    change log from s. Every write into the new store is conditional on the version
    (apply only if newer), so the order in which backfill and CDC arrive does not matter.
    A failed apply is retried and only adds lag, never loss. Then: verify (compare range
    hashes, repair), cut over (stop writes for a moment, drain the lag, switch), and keep
    a reverse CDC stream new -> old so you can roll back.
  - Shadow (dark) reads: a sample of reads is served from both stores and compared, which
    is how you find divergence before you cut over. A mismatch on a key that still has a
    change in the CDC backlog is "explained by lag" and is not counted as a bug.

Key idea: one ordered log + idempotent, version-conditional apply turns failures into
*delay*. Two independent writes turn failures into *divergence*.

Run:
    python architecture/migration.py
"""
from __future__ import annotations

import hashlib
import random
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Tuple

Entry = Tuple[Optional[str], int]   # (value or None for a tombstone, version)


class Store:
    def __init__(self, name: str) -> None:
        self.name = name
        self.data: Dict[int, Entry] = {}
        self.changelog: List[Tuple[int, int, Optional[str], int]] = []  # (lsn, key, val, ver)

    def put(self, key: int, value: Optional[str], version: int) -> None:
        """Unconditional write (what a naive dual write or blind backfill does)."""
        self.data[key] = (value, version)
        self.changelog.append((len(self.changelog), key, value, version))

    def put_if_newer(self, key: int, value: Optional[str], version: int) -> bool:
        """Conditional write: the version check makes apply idempotent and order-free."""
        cur = self.data.get(key)
        if cur is not None and cur[1] >= version:
            return False
        self.put(key, value, version)
        return True

    def get(self, key: int) -> Optional[str]:
        e = self.data.get(key)
        return None if e is None else e[0]

    def range_hash(self, lo: int, hi: int) -> str:
        h = hashlib.sha256()
        for k in range(lo, hi):
            h.update(f"{k}={self.get(k)};".encode())
        return h.hexdigest()


def divergence(a: Store, b: Store, keys: int) -> int:
    """Number of keys whose visible value differs (a tombstone equals a missing key)."""
    return sum(1 for k in range(keys) if a.get(k) != b.get(k))


@dataclass
class Config:
    keys: int = 2000
    writes_per_tick: int = 20
    delete_fraction: float = 0.1
    hot_fraction: float = 0.8       # 80% of writes go to the hottest 20% of keys
    start: int = 10                 # tick at which the migration starts
    backfill_batch: int = 40
    cdc_batch: int = 40             # CDC apply throughput per tick (> write rate, so lag drains)
    cdc_pause: Tuple[int, int] = (65, 73)   # the CDC consumer is down (a deploy, a stuck task)
    p_fail: float = 0.01            # probability that a write to the NEW store fails
    shadow_reads: int = 50
    verify_ranges: int = 20
    ticks: int = 120
    cutover: int = 90


@dataclass
class Result:
    strategy: str
    timeline: List[int] = field(default_factory=list)
    lag: List[int] = field(default_factory=list)   # CDC changes not yet applied, per tick
    lost_writes: int = 0            # dual writes that failed on the new store
    stale_overwrites: int = 0       # backfill wrote an older version over a newer one
    resurrected: int = 0            # backfill re-created a key deleted meanwhile
    cdc_retries: int = 0
    max_lag: int = 0
    shadow_reads: int = 0
    shadow_mismatches: int = 0      # unexplained: a real divergence
    shadow_lagging: int = 0         # explained: the key still has a change in the CDC backlog
    repaired: int = 0
    final_divergence: int = 0
    backfill_done_tick: int = -1


class Workload:
    """The application's write stream: same seed, same writes, whatever the strategy."""

    def __init__(self, cfg: Config, seed: int) -> None:
        self.cfg, self.rng, self.version = cfg, random.Random(seed), 0

    def next_write(self) -> Tuple[int, Optional[str], int]:
        cfg = self.cfg
        hot = int(cfg.keys * 0.2)
        k = self.rng.randrange(hot) if self.rng.random() < cfg.hot_fraction else \
            self.rng.randrange(cfg.keys)
        self.version += 1
        value = None if self.rng.random() < cfg.delete_fraction else f"v{self.version}"
        return k, value, self.version


def seed_old_store(cfg: Config, work: Workload) -> Store:
    old = Store("old")
    for k in range(cfg.keys):
        work.version += 1
        old.put(k, f"v{work.version}", work.version)
    return old


def shadow_read(old: Store, new: Store, res: Result, rng: random.Random, cfg: Config,
                in_flight: frozenset = frozenset()) -> None:
    for _ in range(cfg.shadow_reads):
        k = rng.randrange(cfg.keys)
        res.shadow_reads += 1
        if old.get(k) != new.get(k):
            if k in in_flight:
                res.shadow_lagging += 1
            else:
                res.shadow_mismatches += 1


def run_naive(cfg: Config, seed: int) -> Result:
    res = Result("naive dual write + blind backfill")
    work = Workload(cfg, seed)
    fail_rng, read_rng = random.Random(seed + 1), random.Random(seed + 2)
    old, new = seed_old_store(cfg, work), Store("new")
    cursor = 0
    for t in range(cfg.ticks):
        migrating = t >= cfg.start
        batch: List[Tuple[int, Entry]] = []
        if migrating and cursor < cfg.keys:
            for k in range(cursor, min(cursor + cfg.backfill_batch, cfg.keys)):
                if k in old.data:
                    batch.append((k, old.data[k]))      # read from old ...
            cursor += cfg.backfill_batch
            if cursor >= cfg.keys:
                res.backfill_done_tick = t
        for _ in range(cfg.writes_per_tick):            # ... app writes happen meanwhile ...
            k, v, ver = work.next_write()
            old.put(k, v, ver)
            if migrating:
                if fail_rng.random() < cfg.p_fail:
                    res.lost_writes += 1                # logged and dropped
                else:
                    new.put(k, v, ver)
        for k, (v, ver) in batch:                       # ... then the blind write to new
            cur = new.data.get(k)
            if cur is not None and cur[1] > ver:
                res.stale_overwrites += 1
                if cur[0] is None and v is not None:
                    res.resurrected += 1
            new.put(k, v, ver)
        if res.backfill_done_tick >= 0 and t < cfg.cutover:
            shadow_read(old, new, res, read_rng, cfg)
        res.timeline.append(divergence(old, new, cfg.keys))
    res.final_divergence = res.timeline[-1]
    return res


def run_cdc(cfg: Config, seed: int) -> Result:
    res = Result("CDC + versioned backfill + verify")
    work = Workload(cfg, seed)
    fail_rng, read_rng = random.Random(seed + 1), random.Random(seed + 2)
    old, new = seed_old_store(cfg, work), Store("new")
    snapshot: List[Tuple[int, Entry]] = []
    cdc_pos = reverse_pos = 0
    cursor, primary, verified = 0, old, False
    for t in range(cfg.ticks):
        if t == cfg.start:
            cdc_pos = len(old.changelog)                # snapshot at LSN s, tail from s
            snapshot = sorted(old.data.items())
        frozen = t == cfg.cutover                        # one tick of write freeze
        if not frozen:
            for _ in range(cfg.writes_per_tick):
                k, v, ver = work.next_write()
                primary.put(k, v, ver)                   # a single writer, no dual write
        if t >= cfg.start and cursor < len(snapshot):
            for k, (v, ver) in snapshot[cursor:cursor + cfg.backfill_batch]:
                new.put_if_newer(k, v, ver)
            cursor += cfg.backfill_batch
            if cursor >= len(snapshot):
                res.backfill_done_tick = t
        paused = cfg.cdc_pause[0] <= t < cfg.cdc_pause[1]
        if t >= cfg.start and primary is old and not paused:
            budget = cfg.cdc_batch if not frozen else 10 ** 9   # drain fully at cutover
            while budget and cdc_pos < len(old.changelog):
                if fail_rng.random() < cfg.p_fail:
                    res.cdc_retries += 1                 # not acknowledged: retry it; the
                    budget -= 1                          # retry costs a slot, never a change
                    continue
                _, k, v, ver = old.changelog[cdc_pos]
                new.put_if_newer(k, v, ver)
                cdc_pos += 1
                budget -= 1
        if t >= cfg.start and primary is old:
            res.max_lag = max(res.max_lag, len(old.changelog) - cdc_pos)
        res.lag.append(len(old.changelog) - cdc_pos if primary is old and t >= cfg.start else 0)
        if res.backfill_done_tick >= 0 and not verified and cdc_pos == len(old.changelog):
            res.repaired = verify_and_repair(old, new, cfg)
            verified = True
        if res.backfill_done_tick >= 0 and t < cfg.cutover:
            backlog = frozenset(k for _, k, _, _ in old.changelog[cdc_pos:])
            shadow_read(old, new, res, read_rng, cfg, backlog)
        if frozen:
            assert cdc_pos == len(old.changelog)
            primary = new                                # cutover: the app now writes new
            reverse_pos = len(new.changelog)
        if primary is new:                               # reverse CDC keeps old for rollback
            for _, k, v, ver in new.changelog[reverse_pos:]:
                old.put_if_newer(k, v, ver)
            reverse_pos = len(new.changelog)
        res.timeline.append(divergence(old, new, cfg.keys))
    res.final_divergence = res.timeline[-1]
    return res


def verify_and_repair(old: Store, new: Store, cfg: Config) -> int:
    """Compare per-range hashes (cheap when equal), then key by key in mismatching ranges;
    repair from the source of truth with a version-conditional write."""
    repaired, step = 0, cfg.keys // cfg.verify_ranges
    for lo in range(0, cfg.keys, step):
        hi = min(lo + step, cfg.keys)
        if old.range_hash(lo, hi) == new.range_hash(lo, hi):
            continue
        for k in range(lo, hi):
            if old.get(k) != new.get(k):
                v, ver = old.data[k]
                new.put_if_newer(k, v, ver)
                repaired += 1
    return repaired


def main() -> None:
    cfg = Config()
    print(f"{cfg.keys:,} keys, {cfg.writes_per_tick} writes/tick (10% deletes, 80% to hot "
          f"20%), migration starts at tick {cfg.start}, cutover at tick {cfg.cutover}, "
          f"new-store write failure rate {cfg.p_fail:.0%}\n")
    for run in (run_naive, run_cdc):
        r = run(cfg, seed=5)
        print(f"{r.strategy}:")
        print(f"   backfill finished at tick {r.backfill_done_tick}; divergent keys at ticks "
              f"20/60/72/89/119 (CDC consumer down 65-72): {r.timeline[20]}/{r.timeline[60]}/"
              f"{r.timeline[72]}/{r.timeline[89]}/{r.timeline[119]}")
        print(f"   lost dual writes {r.lost_writes}, stale backfill overwrites "
              f"{r.stale_overwrites} (resurrected deletes {r.resurrected}), CDC retries "
              f"{r.cdc_retries}, max CDC lag {r.max_lag}")
        rate = r.shadow_mismatches / max(1, r.shadow_reads)
        print(f"   shadow reads {r.shadow_reads:,}: unexplained mismatches "
              f"{r.shadow_mismatches} ({rate:.2%}), explained by CDC lag {r.shadow_lagging}; "
              f"verification repaired {r.repaired}; final divergence {r.final_divergence}\n")


if __name__ == "__main__":
    main()
