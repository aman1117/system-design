"""
Bloom filters: "definitely not in the set" or "probably in the set" in ~10 bits per item.

Builds three filters from scratch:

  BloomFilter          m bits, k hash positions per item (Kirsch-Mitzenmacher double
                       hashing); add / might_contain; sizing from (n, target FPR); the
                       expected FPR formula (1 - e^(-kn/m))^k; cardinality estimate from
                       the fill ratio; union by OR
  CountingBloomFilter  4-bit saturating counters instead of bits, so items can be removed
  ScalableBloomFilter  a growing chain of filters with geometrically tighter FPRs
                       (Almeida et al. 2007) for when you don't know n in advance
  BrokenBloomFilter    the negative control: a classic bug (the same hash for all k
                       positions), which silently turns k = 7 into k = 1

Key idea: a Bloom filter never says "no" to an item it has seen (no false negatives), and
says "yes" to an unseen item with probability p = (1 - e^(-kn/m))^k. Choosing
k = (m/n) ln 2 minimizes p, giving m/n = -ln p / (ln 2)^2 = 1.44 log2(1/p) bits per item:
9.6 bits for 1%, 14.4 bits for 0.1%, whatever the size of the items.

Run:
    python probabilistic/bloom.py      sizing table + measured vs predicted FPR
"""
from __future__ import annotations

import math

from hashing import hash64, hash_pair

LN2 = math.log(2)


def optimal_parameters(n: int, fpr: float):
    """(m bits, k hashes) for n items at a target false-positive rate."""
    m = math.ceil(-n * math.log(fpr) / (LN2 * LN2))
    k = max(1, round(m / n * LN2))
    return m, k


def expected_fpr(n: int, m: int, k: int) -> float:
    """P(false positive) after n inserts: every one of the k probed bits is already set."""
    return (1.0 - math.exp(-k * n / m)) ** k


class BloomFilter:
    def __init__(self, m: int, k: int, seed: int = 0):
        self.m, self.k, self.seed = m, k, seed
        self.bits = bytearray((m + 7) // 8)
        self.count = 0

    @classmethod
    def for_capacity(cls, n: int, fpr: float, seed: int = 0) -> "BloomFilter":
        m, k = optimal_parameters(n, fpr)
        return cls(m, k, seed)

    def positions(self, item):
        h1, h2 = hash_pair(item, self.seed)
        m = self.m
        return [(h1 + i * h2) % m for i in range(self.k)]

    def add(self, item) -> None:
        bits, m = self.bits, self.m
        h1, h2 = hash_pair(item, self.seed)
        for i in range(self.k):
            p = (h1 + i * h2) % m
            bits[p >> 3] |= 1 << (p & 7)
        self.count += 1

    def might_contain(self, item) -> bool:
        """Membership query: True if all k bits (h1 + i*h2) mod m for i in 0..k-1 are set.
        Must use exactly the positions `add` sets (same seed, Kirsch-Mitzenmacher double
        hashing) and never return False for an added item; read-only, no side effects.
        README section 3. Graded by probabilistic_check.py section 2: "no false negatives over
        15,000 inserted keys", "measured FPR within 4 sigma ...", "scalable Bloom: ...".
        """
        bits, m = self.bits, self.m
        h1, h2 = hash_pair(item, self.seed)
        for i in range(self.k):
            p = (h1 + i * h2) % m
            if not bits[p >> 3] & (1 << (p & 7)):
                return False  # one clear bit is proof of absence
        return True

    __contains__ = might_contain

    def bits_set(self) -> int:
        return sum(bin(b).count("1") for b in self.bits)

    def estimated_count(self) -> float:
        """Invert the fill ratio: E[bits set] = m (1 - e^(-kn/m))  =>  n ~ -(m/k) ln(1 - X/m)."""
        x = self.bits_set()
        if x >= self.m:
            return float("inf")
        return -self.m / self.k * math.log(1.0 - x / self.m)

    def current_fpr(self) -> float:
        """FPR implied by the actual fill ratio (what a monitoring endpoint should report)."""
        return (self.bits_set() / self.m) ** self.k

    def union(self, other: "BloomFilter") -> "BloomFilter":
        if (self.m, self.k, self.seed) != (other.m, other.k, other.seed):
            raise ValueError("can only OR filters with identical m, k and seed")
        out = BloomFilter(self.m, self.k, self.seed)
        out.bits = bytearray(a | b for a, b in zip(self.bits, other.bits))
        out.count = self.count + other.count
        return out

    def size_bytes(self) -> int:
        return len(self.bits)


class BrokenBloomFilter(BloomFilter):
    """Negative control: the loop forgets to vary the hash, so all k positions coincide.

    The filter still has no false negatives, looks fine in a unit test with a few items,
    and has the FPR of a k = 1 filter: 1 - e^(-n/m) instead of (1 - e^(-kn/m))^k."""

    def positions(self, item):
        return [hash64(item, self.seed) % self.m for _ in range(self.k)]

    def add(self, item) -> None:
        for p in self.positions(item):
            self.bits[p >> 3] |= 1 << (p & 7)
        self.count += 1

    def might_contain(self, item) -> bool:
        return all(self.bits[p >> 3] & (1 << (p & 7)) for p in self.positions(item))

    __contains__ = might_contain


class CountingBloomFilter:
    """Bloom filter with a small counter per cell, so remove() is possible.

    Counters are 4 bits (max 15) as in Fan et al. (2000); a counter that reaches 15 sticks
    there forever (decrementing it could create a false negative later). Costs 4x the
    memory of a plain Bloom filter for the same FPR."""

    MAX = 15

    def __init__(self, m: int, k: int, seed: int = 0):
        self.m, self.k, self.seed = m, k, seed
        self.counters = bytearray(m)  # one byte per counter for clarity; real ones pack 2/byte
        self.saturated = 0

    def positions(self, item):
        h1, h2 = hash_pair(item, self.seed)
        return [(h1 + i * h2) % self.m for i in range(self.k)]

    def add(self, item) -> None:
        for p in self.positions(item):
            if self.counters[p] < self.MAX:
                self.counters[p] += 1
                if self.counters[p] == self.MAX:
                    self.saturated += 1

    def remove(self, item) -> bool:
        """Remove an item that WAS added. Removing a never-added item corrupts the filter
        (it can create false negatives), so we refuse when the filter says 'absent'."""
        ps = self.positions(item)
        if any(self.counters[p] == 0 for p in ps):
            return False
        for p in ps:
            if self.counters[p] < self.MAX:
                self.counters[p] -= 1
        return True

    def might_contain(self, item) -> bool:
        return all(self.counters[p] > 0 for p in self.positions(item))

    __contains__ = might_contain

    def size_bytes(self) -> int:
        return (self.m + 1) // 2  # what 4-bit packing would take


def parameters_meeting(n: int, fpr: float):
    """(m, k) whose at-capacity expected FPR, after rounding k to an integer, is <= fpr.

    optimal_parameters assumes the real-valued k* = (m/n) ln 2; rounding k (6.64 -> 7) moves
    the filter off the optimum and its FPR slightly above the target. Grow m until the
    formula, evaluated with the integer k, meets the target."""
    m, k = optimal_parameters(n, fpr)
    while expected_fpr(n, m, k) > fpr:
        m += max(1, m // 1000)
    return m, k


class ScalableBloomFilter:
    """A chain of Bloom filters: filter i has capacity c * growth^i and FPR p0 * r^i.

    Each sub-filter is sized so that its expected FPR when full (with the integer k it really
    uses) is at most p0 r^i. A query checks every filter, so the chain's EXPECTED FPR is at
    most 1 - prod(1 - p_i) <= sum_i p0 r^i = p0 / (1 - r) = the target. It is a bound on the
    expectation, not on every measurement: a finite set of queries (or one unlucky set of
    hashes) can measure above it by sampling noise, about sqrt(bound / n_queries)."""

    def __init__(self, initial_capacity: int = 1000, fpr: float = 0.01, growth: int = 2,
                 tightening: float = 0.5, seed: int = 0):
        self.initial_capacity, self.growth, self.tightening = initial_capacity, growth, tightening
        self.p0 = fpr * (1 - tightening)  # so that the whole chain's expected FPR stays <= fpr
        self.seed = seed
        self.filters = []
        self.capacities = []
        self.full_fprs = []  # expected FPR of each sub-filter at capacity, from its real (m, k)
        self._grow()

    def _grow(self) -> None:
        i = len(self.filters)
        cap = self.initial_capacity * self.growth ** i
        m, k = parameters_meeting(cap, self.p0 * self.tightening ** i)
        self.filters.append(BloomFilter(m, k, seed=self.seed + i))
        self.capacities.append(cap)
        self.full_fprs.append(expected_fpr(cap, m, k))

    def add(self, item) -> None:
        if item in self:
            return
        if self.filters[-1].count >= self.capacities[-1]:
            self._grow()
        self.filters[-1].add(item)

    def might_contain(self, item) -> bool:
        return any(item in f for f in self.filters)

    __contains__ = might_contain

    def fpr_bound(self) -> float:
        """Upper bound on the EXPECTED FPR: every sub-filter treated as full."""
        miss = 1.0
        for p in self.full_fprs:
            miss *= 1.0 - p
        return 1.0 - miss

    def size_bytes(self) -> int:
        return sum(f.size_bytes() for f in self.filters)


def measure_fpr(bf, n_queries: int, offset: int = 10**9) -> float:
    """Fraction of never-inserted integer keys the filter claims to contain."""
    hits = 0
    for q in range(offset, offset + n_queries):
        if bf.might_contain(q):
            hits += 1
    return hits / n_queries


def main():
    print("Sizing: bits per item and hash count for a target FPR (independent of item size)")
    print(f"  {'target FPR':>10}  {'bits/item':>9}  {'k':>3}  {'1e9 items':>10}")
    for p in (0.1, 0.01, 0.001, 0.0001, 1e-6):
        m, k = optimal_parameters(1_000_000, p)
        print(f"  {p:>10g}  {m / 1e6:>9.2f}  {k:>3}  {m * 1000 / 8 / 2**30:>8.2f} GiB")

    n, queries = 20_000, 100_000
    print(f"\nMeasured FPR: insert {n:,} keys, query {queries:,} unseen keys")
    for p in (0.1, 0.01, 0.001):
        bf = BloomFilter.for_capacity(n, p)
        for i in range(n):
            bf.add(i)
        got = measure_fpr(bf, queries)
        print(f"  target {p:<6}  m={bf.m:>7,} bits  k={bf.k:>2}  predicted "
              f"{expected_fpr(n, bf.m, bf.k):.4%}  measured {got:.4%}  "
              f"estimated n = {bf.estimated_count():,.0f}")
    broken = BrokenBloomFilter(*optimal_parameters(n, 0.01))
    for i in range(n):
        broken.add(i)
    print(f"  broken (same hash for all k): measured {measure_fpr(broken, queries):.3%}"
          f"  (k=1 formula {1 - math.exp(-n / broken.m):.3%})")

    sbf = ScalableBloomFilter(initial_capacity=1000, fpr=0.01)
    for i in range(50_000):
        sbf.add(i)
    print(f"\nScalable filter after 50,000 adds: {len(sbf.filters)} filters, "
          f"{sbf.size_bytes() / 1024:.1f} KiB, FPR bound {sbf.fpr_bound():.3%}, "
          f"measured {measure_fpr(sbf, 30_000):.3%}")


if __name__ == "__main__":
    main()
