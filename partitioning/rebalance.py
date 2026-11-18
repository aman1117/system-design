"""
Rebalancing: how data moves when the cluster changes, and how clients keep finding it.

Three mechanisms, each the toy version of a real system:

  1. FIXED PARTITIONS (Riak, Elasticsearch, Couchbase vBuckets, Redis Cluster's 16,384 slots):
     create many more partitions than nodes up front (P >> N); a key's partition never changes
     (hash(key) mod P); only whole partitions move between nodes. `rebalance()` computes the
     assignment that is balanced (every node holds floor(P/N) or ceil(P/N)) with the MINIMUM
     number of partition moves.
  2. DYNAMIC RANGE SPLITTING (Bigtable tablets, HBase regions, Spanner splits, CockroachDB
     ranges): keys are kept sorted; a range that grows past a size threshold splits at its
     median. Range scans stay cheap, but monotonically increasing keys (timestamps, auto-
     increment IDs) send every write to the last range: a hot spot no split can fix.
  3. REQUEST ROUTING with a versioned map: a client caches the partition -> node map; a node
     that no longer owns a partition answers MOVED(new_owner) (Redis Cluster style) and the
     client fixes its cache and retries. Stale maps cost one extra hop, never a wrong answer.

Run:
    python partitioning/rebalance.py
"""
from __future__ import annotations

import bisect
from typing import Dict, List, Optional, Sequence, Tuple

from hashing import h64

# ---------------------------------------------------------------------------------------------
# 1. Fixed number of partitions, minimal-move rebalancing
# ---------------------------------------------------------------------------------------------


def partition_of(key: str, num_partitions: int) -> int:
    """The key -> partition step never changes, so resizing never rehashes a key."""
    return h64(key) % num_partitions


def targets(current: Dict[str, int], nodes: Sequence[str], p: int) -> Dict[str, int]:
    """Balanced target counts: floor(P/N) each, and the P mod N extra partitions go to the
    nodes that already hold the most (so they have to give away the least)."""
    base, extra = divmod(p, len(nodes))
    ranked = sorted(nodes, key=lambda n: (-current.get(n, 0), n))
    return {n: base + (1 if i < extra else 0) for i, n in enumerate(ranked)}


def rebalance(assignment: Dict[int, str], nodes: Sequence[str]) -> Tuple[Dict[int, str], int]:
    """Return (new_assignment, moves) for a new node list. Orphans (partitions of removed nodes)
    and the excess of over-full nodes go to under-full nodes; nothing else moves."""
    p = len(assignment)
    owned: Dict[str, List[int]] = {n: [] for n in nodes}
    orphans: List[int] = []
    for part in sorted(assignment):
        node = assignment[part]
        (owned[node] if node in owned else orphans).append(part)
    tgt = targets({n: len(v) for n, v in owned.items()}, nodes, p)
    pool = list(orphans)
    for n in nodes:
        while len(owned[n]) > tgt[n]:
            pool.append(owned[n].pop())          # give away the highest-numbered partitions
    moves = 0
    new = {}
    for n in nodes:
        while len(owned[n]) < tgt[n]:
            owned[n].append(pool.pop())
            moves += 1
        for part in owned[n]:
            new[part] = n
    return new, moves


def initial_assignment(p: int, nodes: Sequence[str]) -> Dict[int, str]:
    return {part: nodes[part % len(nodes)] for part in range(p)}


# ---------------------------------------------------------------------------------------------
# 2. Range partitioning with split-on-size
# ---------------------------------------------------------------------------------------------

class RangePartitioner:
    """Sorted key ranges [lo_i, lo_{i+1}). lows[0] is '' (the minimum string), so every key has
    exactly one range. A range with more than `max_keys` keys splits at its median key."""

    def __init__(self, max_keys: int = 1000):
        self.max_keys = max_keys
        self.lows: List[str] = [""]
        self.data: List[List[str]] = [[]]
        self.splits = 0

    def range_index(self, key: str) -> int:
        return bisect.bisect_right(self.lows, key) - 1

    def insert(self, key: str) -> int:
        i = self.range_index(key)
        rows = self.data[i]
        j = bisect.bisect_left(rows, key)
        if j < len(rows) and rows[j] == key:
            return i
        rows.insert(j, key)
        if len(rows) > self.max_keys:
            mid = len(rows) // 2
            self.data[i:i + 1] = [rows[:mid], rows[mid:]]
            self.lows.insert(i + 1, rows[mid])
            self.splits += 1
        return i

    def scan(self, lo: str, hi: str) -> Tuple[List[str], int]:
        """Range scan [lo, hi): returns (keys, number of partitions touched)."""
        out: List[str] = []
        first, last = self.range_index(lo), self.range_index(hi)
        for i in range(first, last + 1):
            rows = self.data[i]
            out.extend(rows[bisect.bisect_left(rows, lo):bisect.bisect_left(rows, hi)])
        return out, last - first + 1


def hot_spot_share(keys: Sequence[str], num_partitions: int, by: str, window: int) -> float:
    """Share of the LAST `window` writes that land on the busiest partition, for keys written
    in order. by='range': ranges were split on the history (~num_partitions ranges); every new
    key is larger than all of them, so it lands in the last range (if that range splits, the
    writes simply follow the new last range: the hot spot moves, it never spreads).
    by='hash': hash(key) mod P."""
    tail = keys[-window:]
    counts: Dict[int, int] = {}
    if by == "hash":
        for k in tail:
            p = partition_of(k, num_partitions)
            counts[p] = counts.get(p, 0) + 1
    else:
        history = keys[:-window]
        rp = RangePartitioner(max(2, 2 * len(history) // num_partitions))
        for k in history:
            rp.insert(k)
        for k in tail:
            p = rp.range_index(k)
            counts[p] = counts.get(p, 0) + 1
    return max(counts.values()) / len(tail)


# ---------------------------------------------------------------------------------------------
# 3. Request routing: stale client maps + MOVED redirects
# ---------------------------------------------------------------------------------------------

class Cluster:
    """Nodes that own partitions. A request for a partition a node does not own is answered
    with ('MOVED', owner) instead of data."""

    def __init__(self, assignment: Dict[int, str]):
        self.assignment = dict(assignment)
        self.store: Dict[int, Dict[str, str]] = {p: {} for p in assignment}
        self.epoch = 1

    def apply(self, new_assignment: Dict[int, str]) -> None:
        self.assignment = dict(new_assignment)
        self.epoch += 1

    def request(self, node: str, part: int, op: str, key: str,
                value: Optional[str] = None) -> Tuple[str, Optional[str]]:
        owner = self.assignment[part]
        if owner != node:
            return "MOVED", owner
        if op == "put":
            self.store[part][key] = value or ""
            return "OK", None
        return "OK", self.store[part].get(key)


class Client:
    """Caches the partition map; learns about moves lazily from MOVED replies."""

    def __init__(self, cluster: Cluster, num_partitions: int):
        self.cluster = cluster
        self.p = num_partitions
        self.map = dict(cluster.assignment)
        self.redirects = 0

    def call(self, op: str, key: str, value: Optional[str] = None) -> Optional[str]:
        part = partition_of(key, self.p)
        node = self.map[part]
        for _ in range(3):
            status, payload = self.cluster.request(node, part, op, key, value)
            if status == "OK":
                return payload
            self.redirects += 1
            node = self.map[part] = payload  # type: ignore[assignment]
        raise RuntimeError("too many redirects")


def main() -> None:
    p = 256
    nodes = [f"n{i}" for i in range(4)]
    a = initial_assignment(p, nodes)
    print(f"Fixed partitions: P = {p}")
    for new_nodes, label in ((nodes + ["n4"], "add n4 (4 -> 5 nodes)"),
                             (nodes + ["n4", "n5"], "add n4, n5 (4 -> 6 nodes)"),
                             (nodes[:3], "remove n3 (4 -> 3 nodes)")):
        b, moves = rebalance(a, new_nodes)
        counts = sorted({n: list(b.values()).count(n) for n in new_nodes}.values())
        print(f"  {label:<28} moved {moves:>3} of {p} partitions ({moves / p:.1%}); "
              f"per-node counts {counts}")
    keys = [f"event:{t:012d}" for t in range(20000)]
    print("\nMonotonic keys (timestamps), 16 partitions, share of last 1,000 writes on the "
          "busiest partition:")
    print(f"  range partitioning: {hot_spot_share(keys, 16, 'range', 1000):.1%}   "
          f"hash partitioning: {hot_spot_share(keys, 16, 'hash', 1000):.1%}")
    cluster = Cluster(a)
    client = Client(cluster, p)
    for i in range(2000):
        client.call("put", f"k{i}", str(i))
    b, _ = rebalance(a, nodes + ["n4"])
    for part in range(p):
        if a[part] != b[part]:
            cluster.store[part] = dict(cluster.store[part])  # the data moves with the partition
    cluster.apply(b)
    wrong = sum(1 for i in range(2000) if client.call("get", f"k{i}") != str(i))
    print(f"\nRouting after a rebalance with a stale client map: {wrong} wrong answers, "
          f"{client.redirects} MOVED redirects for 2,000 reads (one per moved partition)")


if __name__ == "__main__":
    main()
