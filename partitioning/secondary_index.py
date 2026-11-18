"""
Secondary indexes on a partitioned table: local (document-partitioned) vs global (term-
partitioned), and why scatter-gather queries get slower as you add shards.

  LOCAL index: every shard indexes only its own rows. A write touches ONE shard (row + index in
  one local transaction). A query by the secondary attribute must ask EVERY shard and merge
  ("scatter-gather"), so its latency is the MAX of P shard latencies. (MongoDB, Elasticsearch,
  Cassandra local secondary indexes, DynamoDB LSIs.)

  GLOBAL index: the index itself is partitioned by the indexed TERM. A query reads ONE index
  partition. A write must update the row's shard AND the index partition of every term it adds
  or removes, usually asynchronously, so a read right after a write can miss the new row.
  (DynamoDB GSIs, Spanner/CockroachDB global indexes are synchronous but cost a distributed
  transaction.)

The tail-latency arithmetic (Dean & Barroso, "The Tail at Scale", 2013): if each shard is slow
with probability q, a fan-out to n shards is slow with probability 1 - (1 - q)^n. With q = 1%
and n = 100 that is 63%: the rare slow shard becomes the common case.

Run:
    python partitioning/secondary_index.py
"""
from __future__ import annotations

import math
import random
from typing import Dict, List, Sequence, Set, Tuple

from hashing import h64

FIELDS = {"color": ["red", "blue", "green", "black", "white", "silver"],
          "make": ["audi", "bmw", "ford", "honda", "kia", "tesla", "toyota", "vw"],
          "city": [f"city{i}" for i in range(40)]}


def make_rows(n: int, seed: int) -> Dict[int, Dict[str, str]]:
    rng = random.Random(seed)
    return {i: {f: rng.choice(vals) for f, vals in FIELDS.items()} for i in range(n)}


def terms(row: Dict[str, str]) -> List[str]:
    return [f"{f}={v}" for f, v in sorted(row.items())]


class LocalIndexTable:
    """Rows sharded by id; each shard keeps an index of its own rows only."""

    def __init__(self, shards: int):
        self.p = shards
        self.rows: List[Dict[int, Dict[str, str]]] = [{} for _ in range(shards)]
        self.index: List[Dict[str, Set[int]]] = [{} for _ in range(shards)]

    def shard(self, row_id: int) -> int:
        return h64(f"row:{row_id}") % self.p

    def put(self, row_id: int, row: Dict[str, str]) -> int:
        """Returns the number of partitions this write touched (always 1)."""
        s = self.shard(row_id)
        old = self.rows[s].get(row_id)
        if old:
            for t in terms(old):
                self.index[s][t].discard(row_id)
        self.rows[s][row_id] = dict(row)
        for t in terms(row):
            self.index[s].setdefault(t, set()).add(row_id)
        return 1

    def query(self, term: str) -> Tuple[Set[int], int]:
        """Scatter to every shard, gather the union. Returns (ids, shards contacted)."""
        out: Set[int] = set()
        for s in range(self.p):
            out |= self.index[s].get(term, set())
        return out, self.p


class GlobalIndexTable:
    """Rows sharded by id; the index is sharded by term. Index updates go through a queue that
    is applied `lag` writes later (lag=0: synchronous, like a distributed transaction)."""

    def __init__(self, shards: int, lag: int = 0):
        self.p = shards
        self.lag = lag
        self.rows: List[Dict[int, Dict[str, str]]] = [{} for _ in range(shards)]
        self.index: List[Dict[str, Set[int]]] = [{} for _ in range(shards)]
        self.pending: List[Tuple[str, str, int]] = []

    def shard(self, row_id: int) -> int:
        return h64(f"row:{row_id}") % self.p

    def index_shard(self, term: str) -> int:
        return h64(f"term:{term}") % self.p

    def put(self, row_id: int, row: Dict[str, str]) -> int:
        """Returns the number of partitions this write touched (row shard + index shards)."""
        s = self.shard(row_id)
        old = self.rows[s].get(row_id)
        self.rows[s][row_id] = dict(row)
        old_t = set(terms(old)) if old else set()
        new_t = set(terms(row))
        touched = {("row", s)}
        for t in sorted(old_t - new_t):
            self.pending.append(("del", t, row_id))
            touched.add(("idx", self.index_shard(t)))
        for t in sorted(new_t - old_t):
            self.pending.append(("add", t, row_id))
            touched.add(("idx", self.index_shard(t)))
        self._drain(keep=self.lag)
        return len(touched)

    def _drain(self, keep: int) -> None:
        while len(self.pending) > keep:
            op, t, rid = self.pending.pop(0)
            bucket = self.index[self.index_shard(t)].setdefault(t, set())
            (bucket.add if op == "add" else bucket.discard)(rid)

    def flush(self) -> None:
        self._drain(keep=0)

    def query(self, term: str) -> Tuple[Set[int], int]:
        return set(self.index[self.index_shard(term)].get(term, set())), 1


def brute_force(rows: Dict[int, Dict[str, str]], term: str) -> Set[int]:
    f, v = term.split("=")
    return {i for i, r in rows.items() if r[f] == v}


# ---------------------------------------------------------------------------------------------
# Scatter-gather tail latency
# ---------------------------------------------------------------------------------------------

def shard_latency(rng: random.Random, slow_p: float = 0.01) -> float:
    """One shard's response time in ms: lognormal around 2 ms, and with probability slow_p a
    'hiccup' (GC pause, compaction, noisy neighbour) of 50-150 ms."""
    if rng.random() < slow_p:
        return rng.uniform(50.0, 150.0)
    return 2.0 * math.exp(rng.gauss(0.0, 0.35))


def scatter_gather(fanout: int, trials: int, seed: int, slow_p: float = 0.01) -> List[float]:
    """Latency of a query that must wait for ALL `fanout` shards (the max)."""
    rng = random.Random(seed)
    return [max(shard_latency(rng, slow_p) for _ in range(fanout)) for _ in range(trials)]


def percentile(xs: Sequence[float], q: float) -> float:
    s = sorted(xs)
    return s[min(len(s) - 1, int(math.ceil(q / 100.0 * len(s))) - 1)]


def main() -> None:
    rows = make_rows(20000, seed=3)
    p = 16
    local, glob = LocalIndexTable(p), GlobalIndexTable(p)
    lw = sum(local.put(i, r) for i, r in rows.items())
    gw = sum(glob.put(i, r) for i, r in rows.items())
    print(f"{len(rows):,} rows (fields color/make/city), {p} shards")
    print(f"  partitions touched per write: local {lw / len(rows):.2f}, global {gw / len(rows):.2f}")
    for term in ("color=red", "city=city7"):
        ids_l, fan_l = local.query(term)
        ids_g, fan_g = glob.query(term)
        print(f"  query {term:<12} -> {len(ids_l):5d} rows; shards contacted: local {fan_l}, "
              f"global {fan_g}  (same answer: {ids_l == ids_g == brute_force(rows, term)})")
    print("\nScatter-gather latency (each shard: ~2 ms, 1% chance of a 50-150 ms hiccup)")
    print(f"  {'fan-out':>8}{'p50 ms':>9}{'p99 ms':>9}{'P(slow) sim':>13}{'1-(0.99)^n':>12}")
    for n in (1, 4, 16, 64, 100, 256):
        lat = scatter_gather(n, 4000, seed=n)
        slow = sum(1 for x in lat if x >= 50.0) / len(lat)
        print(f"  {n:>8}{percentile(lat, 50):>9.1f}{percentile(lat, 99):>9.1f}{slow:>13.3f}"
              f"{1 - 0.99 ** n:>12.3f}")


if __name__ == "__main__":
    main()
