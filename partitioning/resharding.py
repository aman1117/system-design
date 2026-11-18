"""
Resharding a live system: moving data to a new set of shards while writes keep arriving.

You cannot stop the world to copy terabytes, so every real migration (Vitess MoveTables /
Reshard, Notion's 2021 Postgres resharding, Stripe's and Figma's online migrations) is a
variant of: COPY the existing rows while CAPTURING the writes that happen during the copy, then
CATCH UP, VERIFY, and CUT OVER in a short pause. This file simulates four strategies tick by
tick against the same random write workload and counts the keys that end up wrong:

  1. copy_then_switch     copy rows in batches, then switch.  Writes to already-copied rows
                          during the copy are LOST.                         (negative control)
  2. double_write_blind   turn on double writes (source AND target) first, then backfill with
                          blind puts. A backfill batch read before a concurrent write but
                          applied after it overwrites the newer value.      (negative control)
  3. double_write_versioned  same, but the backfill only writes if its version is newer
                          (INSERT ... ON CONFLICT DO NOTHING / compare-and-set): correct.
  4. snapshot_plus_log    copy a consistent snapshot taken at log position L, then replay the
                          change log (binlog/WAL/CDC) from L; pause writes only to drain the
                          last few entries, then switch. Correct; this is how Vitess
                          VReplication works.

Run:
    python partitioning/resharding.py
"""
from __future__ import annotations

import random
from typing import Dict, List, Tuple

Row = Tuple[str, int]  # (value, version)


class Workload:
    """Random writes over `n_keys` keys; versions are a global commit counter (like an LSN)."""

    def __init__(self, n_keys: int, seed: int):
        self.n_keys = n_keys
        self.rng = random.Random(seed)
        self.version = 0

    def initial(self) -> Dict[str, Row]:
        rows = {}
        for i in range(self.n_keys):
            self.version += 1
            rows[f"k{i:05d}"] = (f"v{self.version}", self.version)
        return rows

    def writes(self, n: int) -> List[Tuple[str, Row]]:
        out = []
        for _ in range(n):
            self.version += 1
            key = f"k{self.rng.randrange(self.n_keys):05d}"
            out.append((key, (f"v{self.version}", self.version)))
        return out


def put_if_newer(store: Dict[str, Row], key: str, row: Row) -> None:
    cur = store.get(key)
    if cur is None or cur[1] < row[1]:
        store[key] = row


def migrate(strategy: str, n_keys: int = 5000, batch: int = 100, writes_per_tick: int = 20,
            seed: int = 1) -> Dict[str, int]:
    """Run one migration; return {'wrong': keys that differ after cutover, 'ticks': duration,
    'paused_ticks': ticks during which writes were blocked, 'copied': rows copied}."""
    wl = Workload(n_keys, seed)
    source = wl.initial()
    target: Dict[str, Row] = {}
    keys = sorted(source)
    log: List[Tuple[str, Row]] = []
    double_write = strategy.startswith("double_write")
    snapshot = dict(source) if strategy == "snapshot_plus_log" else None
    log_start = 0
    in_flight: List[Tuple[str, Row]] = []
    ticks = copied = paused = 0
    cursor = 0
    while cursor < len(keys) or in_flight:
        ticks += 1
        # the backfill batch read LAST tick lands now (copy jobs read, then write: a gap)
        for key, row in in_flight:
            if strategy == "double_write_versioned":
                put_if_newer(target, key, row)
            else:
                target[key] = row
        copied += len(in_flight)
        in_flight = []
        reader = snapshot if snapshot is not None else source
        for key in keys[cursor:cursor + batch]:
            in_flight.append((key, reader[key]))
        cursor += batch
        for key, row in wl.writes(writes_per_tick):     # the application keeps writing
            source[key] = row
            log.append((key, row))
            if double_write:
                target[key] = row
    if strategy == "snapshot_plus_log":
        # catch up from the log while writes continue, until the lag is small...
        pos = log_start
        while len(log) - pos > writes_per_tick:
            ticks += 1
            for key, row in log[pos:pos + 2 * batch]:
                put_if_newer(target, key, row)
            pos = min(len(log), pos + 2 * batch)
            for key, row in wl.writes(writes_per_tick):
                source[key] = row
                log.append((key, row))
        # ...then block writes for one tick, drain the tail, and cut over
        ticks += 1
        paused += 1
        for key, row in log[pos:]:
            put_if_newer(target, key, row)
    wrong = sum(1 for k in keys if target.get(k) != source[k])
    return {"wrong": wrong, "ticks": ticks, "paused_ticks": paused, "copied": copied}


STRATEGIES = ("copy_then_switch", "double_write_blind", "double_write_versioned",
              "snapshot_plus_log")


def main() -> None:
    print("Migrating 5,000 rows in batches of 100 while the app writes 20 rows per tick\n")
    print(f"  {'strategy':<24}{'wrong rows':>11}{'ticks':>7}{'write pause':>13}")
    for s in STRATEGIES:
        r = migrate(s)
        print(f"  {s:<24}{r['wrong']:>11}{r['ticks']:>7}{r['paused_ticks']:>10} tick")


if __name__ == "__main__":
    main()
