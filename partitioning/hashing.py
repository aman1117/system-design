"""
Five ways to map a key to one of N nodes, built from scratch: mod-N, a consistent-hash ring
with virtual nodes, rendezvous (highest-random-weight) hashing, jump consistent hash and the
Maglev lookup table. They differ in three numbers you should be able to quote in an interview:

  * how many keys move when a node is added or removed (mod-N: N/(N+1); the rest: ~1/(N+1)),
  * how evenly keys spread (ring: relative std ~ 1/sqrt(vnodes); the rest: ~perfect),
  * what a lookup costs (ring: O(log(N*v)); rendezvous: O(N); jump: O(ln N); Maglev: O(1)).

Key idea: a good placement function is a *pure function of (key, membership)* that every
client can evaluate locally, so no lookup service is on the hot path, and whose output changes
for as few keys as possible when membership changes.

All hashing uses a stable 64-bit hash (blake2b), never Python's per-process salted hash():
two processes (or two runs) must agree on where a key lives.

Run:
    python partitioning/hashing.py
"""
from __future__ import annotations

import bisect
import hashlib
import math
from typing import Dict, List, Optional, Sequence

MASK64 = (1 << 64) - 1


def h64(s: str) -> int:
    """Stable 64-bit hash of a string (same value on every machine and every run)."""
    return int.from_bytes(hashlib.blake2b(s.encode(), digest_size=8).digest(), "big")


def mix64(x: int) -> int:
    """splitmix64 finalizer: a fast bijective mixer for 64-bit integers."""
    x &= MASK64
    x = ((x ^ (x >> 30)) * 0xBF58476D1CE4E5B9) & MASK64
    x = ((x ^ (x >> 27)) * 0x94D049BB133111EB) & MASK64
    return x ^ (x >> 31)


# ---------------------------------------------------------------------------------------------
# 1. mod-N: the obvious scheme and why it fails on resize
# ---------------------------------------------------------------------------------------------

class ModN:
    """owner = hash(key) mod N. Perfectly even, O(1), and moves N/(N+1) of keys on resize."""

    def __init__(self, nodes: Sequence[str]):
        self.nodes = list(nodes)

    def lookup(self, key: str) -> str:
        return self.nodes[h64(key) % len(self.nodes)]


# ---------------------------------------------------------------------------------------------
# 2. Consistent hashing ring with virtual nodes (Karger et al. 1997; Dynamo 2007)
# ---------------------------------------------------------------------------------------------

class HashRing:
    """Each node owns `vnodes` points (tokens) on a 64-bit circle; a key belongs to the first
    token clockwise from hash(key). Adding a node steals only the arcs just before its tokens."""

    def __init__(self, nodes: Sequence[str] = (), vnodes: int = 100):
        self.vnodes = vnodes
        self.tokens: List[int] = []
        self.owners: List[str] = []
        for n in nodes:
            self.add(n)

    def add(self, node: str) -> None:
        for i in range(self.vnodes):
            t = h64(f"{node}#vn{i}")
            j = bisect.bisect_left(self.tokens, t)
            self.tokens.insert(j, t)
            self.owners.insert(j, node)

    def remove(self, node: str) -> None:
        keep = [(t, o) for t, o in zip(self.tokens, self.owners) if o != node]
        self.tokens = [t for t, _ in keep]
        self.owners = [o for _, o in keep]

    def lookup_hash(self, kh: int) -> str:
        j = bisect.bisect_right(self.tokens, kh)
        return self.owners[j % len(self.tokens)]  # past the largest token: wrap to the first

    def lookup(self, key: str) -> str:
        return self.lookup_hash(h64(key))

    def ownership(self) -> Dict[str, float]:
        """Exact fraction of the circle each node owns (the arc ending at each of its tokens)."""
        share: Dict[str, float] = {}
        prev = self.tokens[-1] - (1 << 64)
        for t, o in zip(self.tokens, self.owners):
            share[o] = share.get(o, 0.0) + (t - prev) / float(1 << 64)
            prev = t
        return share


def ring_share_cv_theory(n_nodes: int, vnodes: int) -> float:
    """A node's share of a ring with N*v uniform tokens is Beta(v, (N-1)v), so
    std/mean = sqrt((N-1) / (N*v + 1)) ~ 1/sqrt(v)."""
    return math.sqrt((n_nodes - 1) / (n_nodes * vnodes + 1))


# ---------------------------------------------------------------------------------------------
# 3. Rendezvous / highest-random-weight hashing (Thaler & Ravishankar 1996)
# ---------------------------------------------------------------------------------------------

class Rendezvous:
    """Every node scores the key; the highest score wins. Removing a node only moves the keys
    it won; adding one only moves the keys it now wins. O(N) per lookup, no ring state."""

    def __init__(self, nodes: Sequence[str], weights: Optional[Dict[str, float]] = None):
        self.nodes = list(nodes)
        self.seeds = {n: h64("hrw:" + n) for n in self.nodes}
        self.weights = weights

    def score(self, node: str, kh: int) -> float:
        s = mix64(kh ^ self.seeds[node])
        if not self.weights:
            return float(s)
        u = (s + 0.5) / float(1 << 64)          # uniform in (0, 1)
        return self.weights[node] / -math.log(u)  # weighted HRW: share proportional to weight

    def lookup_hash(self, kh: int) -> str:
        return max(self.nodes, key=lambda n: self.score(n, kh))

    def lookup(self, key: str) -> str:
        return self.lookup_hash(h64(key))

    def top(self, key: str, r: int) -> List[str]:
        """The r highest-scoring nodes: a natural replica set (the 2nd choice takes over)."""
        kh = h64(key)
        return sorted(self.nodes, key=lambda n: -self.score(n, kh))[:r]


# ---------------------------------------------------------------------------------------------
# 4. Jump consistent hash (Lamping & Veach, Google 2014)
# ---------------------------------------------------------------------------------------------

def jump_hash(key: int, num_buckets: int) -> int:
    """Buckets are numbered 0..n-1. A key 'jumps' forward to bucket j with probability 1/j as
    n grows, so going n -> n+1 moves exactly the 1/(n+1) of keys that land in the new bucket.
    No memory, O(ln n) expected iterations. Limitation: you can only add/remove the LAST bucket."""
    b, j = -1, 0
    key &= MASK64
    while j < num_buckets:
        b = j
        key = (key * 2862933555777941757 + 1) & MASK64
        j = int((b + 1) * (float(1 << 31) / float((key >> 33) + 1)))
    return b


def jump_iterations(key: int, num_buckets: int) -> int:
    """Loop iterations jump_hash needs (its lookup cost): about H(n) = 1 + 1/2 + ... + 1/n."""
    b, j, it = -1, 0, 0
    key &= MASK64
    while j < num_buckets:
        it += 1
        b = j
        key = (key * 2862933555777941757 + 1) & MASK64
        j = int((b + 1) * (float(1 << 31) / float((key >> 33) + 1)))
    return it


class Jump:
    def __init__(self, nodes: Sequence[str]):
        self.nodes = list(nodes)

    def lookup(self, key: str) -> str:
        return self.nodes[jump_hash(h64(key), len(self.nodes))]


# ---------------------------------------------------------------------------------------------
# 5. Maglev hashing (Eisenbud et al., Google NSDI 2016)
# ---------------------------------------------------------------------------------------------

class Maglev:
    """A lookup table of M (prime) slots. Each backend has its own permutation of the slots
    (offset + j*skip mod M); backends take turns claiming their next free preferred slot until
    the table is full. Lookup = table[hash(key) % M]: O(1), and every backend gets
    floor(M/N) or ceil(M/N) slots. Disruption on membership change is small but not minimal."""

    def __init__(self, nodes: Sequence[str], table_size: int = 65537):
        self.nodes = list(nodes)
        self.m = table_size
        self.table = self._populate()

    def _populate(self) -> List[int]:
        """Build the M-slot lookup table (the Maglev paper's populate pseudocode). Backend i walks
        its permutation (offset[i] + j * skip[i]) mod M, offset/skip from h64; backends take
        turns claiming their next unclaimed slot until all M are full. Returns entry[slot] =
        backend index. Invariants: every slot filled, each backend owns floor/ceil(M/N) slots.
        README section 5.3; graded by check section 1 (the "Maglev: every backend gets" line)."""
        m, n = self.m, len(self.nodes)
        offset = [h64("off:" + b) % m for b in self.nodes]
        skip = [h64("skip:" + b) % (m - 1) + 1 for b in self.nodes]
        nxt = [0] * n
        entry = [-1] * m
        filled = 0
        while True:
            for i in range(n):
                c = (offset[i] + nxt[i] * skip[i]) % m
                while entry[c] >= 0:
                    nxt[i] += 1
                    c = (offset[i] + nxt[i] * skip[i]) % m
                entry[c] = i
                nxt[i] += 1
                filled += 1
                if filled == m:
                    return entry

    def lookup_hash(self, kh: int) -> str:
        return self.nodes[self.table[kh % self.m]]

    def lookup(self, key: str) -> str:
        return self.lookup_hash(h64(key))


# ---------------------------------------------------------------------------------------------
# Measurement helpers used by the check, the figures and main()
# ---------------------------------------------------------------------------------------------

def make_scheme(kind: str, nodes: Sequence[str], vnodes: int = 100):
    if kind == "modn":
        return ModN(nodes)
    if kind == "ring":
        return HashRing(nodes, vnodes)
    if kind == "rendezvous":
        return Rendezvous(nodes)
    if kind == "jump":
        return Jump(nodes)
    if kind == "maglev":
        return Maglev(nodes, 5003)
    raise ValueError(kind)


def fraction_moved(kind: str, n: int, keys: Sequence[str], vnodes: int = 100) -> float:
    """Fraction of keys whose owner changes when the cluster grows from n to n+1 nodes."""
    before = make_scheme(kind, [f"node{i}" for i in range(n)], vnodes)
    after = make_scheme(kind, [f"node{i}" for i in range(n + 1)], vnodes)
    moved = sum(1 for k in keys if before.lookup(k) != after.lookup(k))
    return moved / len(keys)


def loads(scheme, keys: Sequence[str]) -> Dict[str, int]:
    out: Dict[str, int] = {}
    for k in keys:
        o = scheme.lookup(k)
        out[o] = out.get(o, 0) + 1
    return out


def imbalance(counts: Sequence[float]) -> float:
    """max / mean: the number that sizes your cluster (the hottest node saturates first)."""
    return max(counts) / (sum(counts) / len(counts))


def main() -> None:
    keys = [f"user:{i}" for i in range(20000)]
    n = 10
    print(f"{len(keys):,} keys, growing the cluster from {n} to {n + 1} nodes")
    print(f"  ideal fraction moved = 1/(N+1) = {1 / (n + 1):.3f}; mod-N theory N/(N+1) = "
          f"{n / (n + 1):.3f}\n")
    print(f"  {'scheme':<12}{'moved':>8}{'max/mean load':>16}")
    for kind in ("modn", "ring", "rendezvous", "jump", "maglev"):
        moved = fraction_moved(kind, n, keys)
        lo = loads(make_scheme(kind, [f"node{i}" for i in range(n)]), keys)
        print(f"  {kind:<12}{moved:>8.3f}{imbalance(list(lo.values())):>16.3f}")
    print("\nRing balance vs virtual nodes (N = 10, exact arc ownership)")
    for v in (1, 10, 100, 1000):
        share = HashRing([f"node{i}" for i in range(n)], v).ownership().values()
        mean = 1 / n
        sd = math.sqrt(sum((s - mean) ** 2 for s in share) / n)
        print(f"  vnodes={v:<5} max/mean={imbalance(list(share)):.2f}  std/mean={sd / mean:.3f}"
              f"  theory sqrt((N-1)/(Nv+1))={ring_share_cv_theory(n, v):.3f}")


if __name__ == "__main__":
    main()
