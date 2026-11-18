"""
Count-Min sketch and Count sketch: approximate frequencies of every item in O(1/eps) memory.

Builds, from scratch:

  CountMinSketch(width w, depth d)   d rows of w counters; each row has its own hash.
      update(x, c): add c to one counter per row.      estimate(x): MIN over the rows.
      Guarantee (Cormode & Muthukrishnan 2005): with w = ceil(e / eps), d = ceil(ln 1/delta),
          f(x) <= estimate(x) <= f(x) + eps * N   with probability >= 1 - delta
      (N = total count). It never underestimates: every row's counter holds f(x) plus
      whatever collided with x, and collisions only add.
  conservative=True                  "conservative update" (Estan & Varghese 2002): only
      raise the counters that are below the new lower bound est(x) + c. Still never
      underestimates, never worse than plain CMS, usually several times more accurate.
  CountSketch(width, depth)          (Charikar, Chen, Farach-Colton 2002) each row also has
      a +-1 sign hash; estimate = MEDIAN of sign * counter. Unbiased, can underestimate,
      error ~ eps * ||f||_2 with w = 3/eps^2: much better than eps * N on skewed streams.
  merge()                            sketches with the same (w, d, seed) add cell by cell,
      so per-shard / per-minute sketches can be combined later (ad clicks, trending).

Key idea: a hash table with collisions you refuse to resolve. Each row overestimates by the
mass that collided with you, about N/w on average; the MIN over d independent rows makes a
large overestimate exponentially unlikely.

Run:
    python probabilistic/cms.py      error vs eps*N on a Zipf stream, CMS vs CU vs Count sketch
"""
from __future__ import annotations

import math
import random

from hashing import MASK64, hash64, hash_pair
from streams import exact_counts, zipf_stream


def row_coefficients(depth: int, seed: int):
    """(a_r, b_r) per row for multiply-shift hashing; a_r odd. Same seed => same rows, which
    is what makes two sketches mergeable."""
    rng = random.Random(seed * 1_000_003 + depth)
    return [(rng.getrandbits(64) | 1, rng.getrandbits(64)) for _ in range(depth)]


def _row_hashes(item, coeffs, seed: int):
    """An independent-looking 32-bit hash per row: ((a_r * h + b_r) mod 2^64) >> 32, the
    multiply-shift family (Dietzfelbinger et al.), applied to one 64-bit base hash h.

    Not g_r = h1 + r*h2 (the Bloom filter trick): with that, two items that agree on
    (h1 mod w, h2 mod w), probability ~1/w^2, collide in EVERY row, and the min over rows no
    longer helps. CorrelatedRowsCMS below does exactly that; main() shows its max error."""
    h = hash64(item, seed)
    return [((a * h + b) & MASK64) >> 32 for a, b in coeffs]


class CountMinSketch:
    def __init__(self, width: int, depth: int, seed: int = 0, conservative: bool = False):
        self.w, self.d, self.seed, self.conservative = width, depth, seed, conservative
        self.coeffs = row_coefficients(depth, seed)
        self.table = [[0] * width for _ in range(depth)]
        self.total = 0

    @classmethod
    def from_error(cls, eps: float, delta: float, seed: int = 0,
                   conservative: bool = False) -> "CountMinSketch":
        return cls(math.ceil(math.e / eps), math.ceil(math.log(1.0 / delta)), seed, conservative)

    def _columns(self, item):
        w = self.w
        return [h % w for h in _row_hashes(item, self.coeffs, self.seed)]

    def update(self, item, count: int = 1) -> None:
        """Add `count` occurrences of item: one counter per row (column from `_columns`).
        Plain: add count to all d counters. Conservative (self.conservative): raise each counter
        only up to min(row counters) + count. Keeps self.total = N, and never lets an estimate
        fall below the true count. README section 6. Graded by probabilistic_check.py section 4:
        "CMS and CU never underestimate", "P(error > eps N) <= delta", "conservative update is
        never worse ...", "merge (cell-wise sum) == sketch of the concatenated stream".
        """
        self.total += count
        rows = list(zip(self.table, self._columns(item)))
        if not self.conservative:
            for row, j in rows:
                row[j] += count
            return
        target = min(row[j] for row, j in rows) + count  # new lower bound on f(item)
        for row, j in rows:
            if row[j] < target:
                row[j] = target

    def estimate(self, item) -> int:
        return min(row[j] for row, j in zip(self.table, self._columns(item)))

    def merge(self, other: "CountMinSketch") -> "CountMinSketch":
        if (self.w, self.d, self.seed) != (other.w, other.d, other.seed):
            raise ValueError("can only merge sketches with identical width, depth and seed")
        if self.conservative or other.conservative:
            raise ValueError("conservative-update sketches are not exactly mergeable")
        out = CountMinSketch(self.w, self.d, self.seed)
        out.table = [[a + b for a, b in zip(ra, rb)] for ra, rb in zip(self.table, other.table)]
        out.total = self.total + other.total
        return out

    def eps(self) -> float:
        return math.e / self.w

    def delta(self) -> float:
        return math.exp(-self.d)

    def size_bytes(self, counter_bytes: int = 4) -> int:
        return self.w * self.d * counter_bytes


class CorrelatedRowsCMS(CountMinSketch):
    """Pitfall: rows from double hashing, column_r = (h1 + r*h2) mod w. Items that collide
    in h1 and h2 modulo w collide in every row, so the MIN cannot rescue them."""

    def _columns(self, item):
        h1, h2 = hash_pair(item, self.seed)
        w = self.w
        return [((h1 + r * h2) & MASK64) % w for r in range(self.d)]


class CountSketch:
    def __init__(self, width: int, depth: int, seed: int = 0):
        self.w, self.d, self.seed = width, depth, seed
        self.coeffs = row_coefficients(depth, seed)
        self.table = [[0] * width for _ in range(depth)]

    def _cells(self, item):
        w = self.w
        # column from the high bits, sign from the lowest bit of the 32-bit row hash
        return [(r, (h >> 1) % w, 1 if h & 1 else -1)
                for r, h in enumerate(_row_hashes(item, self.coeffs, self.seed))]

    def update(self, item, count: int = 1) -> None:
        for r, j, sign in self._cells(item):
            self.table[r][j] += sign * count

    def estimate(self, item) -> float:
        values = sorted(sign * self.table[r][j] for r, j, sign in self._cells(item))
        mid = len(values) // 2
        return values[mid] if len(values) % 2 else (values[mid - 1] + values[mid]) / 2


def build(stream, sketch):
    for x in stream:
        sketch.update(x)
    return sketch


def error_summary(sketch, counts, n_total: int):
    errors = [sketch.estimate(x) - c for x, c in counts.items()]
    abs_err = [abs(e) for e in errors]
    return {
        "mean_abs": sum(abs_err) / len(abs_err),
        "max_abs": max(abs_err),
        "min_signed": min(errors),
        "frac_over_epsN": None if not hasattr(sketch, "eps")
        else sum(e > sketch.eps() * n_total for e in errors) / len(errors),
    }


def main():
    stream = zipf_stream(100_000, universe=50_000, s=1.0, rng=random.Random(3))
    counts = exact_counts(stream)
    n = len(stream)
    l2 = math.sqrt(sum(c * c for c in counts.values()))
    print(f"Zipf stream: N = {n:,} events, {len(counts):,} distinct, ||f||_2 = {l2:,.0f}")
    print(f"  {'sketch':<26} {'cells':>6} {'mean |err|':>10} {'max |err|':>9} "
          f"{'min err':>8} {'P(err > eps N)':>14}")
    for eps in (0.01, 0.001):
        for cu in (False, True):
            cms = build(stream, CountMinSketch.from_error(eps, 0.01, seed=1, conservative=cu))
            s = error_summary(cms, counts, n)
            name = f"{'CU' if cu else 'CMS'} eps={eps} (w={cms.w}, d={cms.d})"
            print(f"  {name:<26} {cms.w * cms.d:>6} {s['mean_abs']:>10.1f} {s['max_abs']:>9} "
                  f"{s['min_signed']:>8} {s['frac_over_epsN']:>14.4f}   eps*N = {eps * n:,.0f}")
        cs = build(stream, CountSketch(math.ceil(math.e / eps), 5, seed=1))
        s = error_summary(cs, counts, n)
        name = f"CountSketch w={cs.w}, d=5"
        print(f"  {name:<26} {cs.w * cs.d:>6} {s['mean_abs']:>10.1f} {s['max_abs']:>9.0f} "
              f"{s['min_signed']:>8.0f}")
    print("  (CMS and CU never go below the truth: min err >= 0. Count sketch does, and is"
          " unbiased.)")
    print("\nPitfall: rows from double hashing (h1 + r*h2) are correlated (w = 272, d = 5):")
    for seed in (1, 2, 3):
        good = error_summary(build(stream, CountMinSketch(272, 5, seed=seed)), counts, n)
        bad = error_summary(build(stream, CorrelatedRowsCMS(272, 5, seed=seed)), counts, n)
        print(f"  seed {seed}: max |err| independent rows {good['max_abs']:>5}, "
              f"correlated rows {bad['max_abs']:>5}")


if __name__ == "__main__":
    main()
