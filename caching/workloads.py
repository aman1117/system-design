"""
Synthetic access traces: the workloads that make eviction policies win or lose.

Real cache traffic is skewed: a few keys get most requests. The standard model is Zipf: the
key of popularity rank r is requested with probability

    p(r) = r^(-alpha) / H(N, alpha),      H(N, alpha) = sum_{i=1..N} i^(-alpha)

alpha ~ 0.6-1.2 fits web, CDN, key-value and database traffic in most published traces.
On top of that, real traffic has *patterns* that break naive policies:

  zipf_trace          independent draws (the "independent reference model", IRM)
  scan_polluted       Zipf plus periodic one-time sequential scans (batch jobs, crawlers, backups)
  shifting_hot_set    Zipf whose hot keys change every phase (news, trends, deploys)
  loop_trace          a cyclic loop over slightly more keys than the cache holds (LRU's worst case)

Also here: the exact and approximate generalized harmonic number H(N, alpha), and a
log-bucketed Zipf so you can reason about catalogues of 10^9 keys without 10^9 floats.

Run:
    python caching/workloads.py           popularity tables for alpha = 0.8, 1.0, 1.2
"""
from __future__ import annotations

import bisect
import math
import random


def zipf_probs(n_keys: int, alpha: float) -> list:
    weights = [r ** -alpha for r in range(1, n_keys + 1)]
    total = sum(weights)
    return [w / total for w in weights]


class ZipfSampler:
    """Draw ranks 0..n-1 with P(rank r) proportional to (r + 1)^(-alpha), via the CDF + bisect."""

    def __init__(self, n_keys: int, alpha: float, rng: random.Random):
        self.rng = rng
        self.cdf = []
        acc = 0.0
        for p in zipf_probs(n_keys, alpha):
            acc += p
            self.cdf.append(acc)
        self.cdf[-1] = 1.0

    def draw(self) -> int:
        return bisect.bisect_left(self.cdf, self.rng.random())


def zipf_trace(n_keys: int, alpha: float, length: int, seed: int = 0) -> list:
    """Independent Zipf draws. Key ids are popularity ranks (0 = most popular)."""
    sampler = ZipfSampler(n_keys, alpha, random.Random(seed))
    return [sampler.draw() for _ in range(length)]


def scan_polluted(n_keys: int, alpha: float, length: int, scan_every: int = 2000,
                  scan_len: int = 1000, seed: int = 0) -> list:
    """Zipf traffic, but every `scan_every` requests a scan reads `scan_len` never-reused keys.

    Scan keys are negative integers, so they never collide with the Zipf keys.
    """
    sampler = ZipfSampler(n_keys, alpha, random.Random(seed))
    trace, next_scan_key = [], -1
    while len(trace) < length:
        trace.extend(sampler.draw() for _ in range(scan_every))
        for _ in range(scan_len):
            trace.append(next_scan_key)
            next_scan_key -= 1
    return trace[:length]


def shifting_hot_set(n_keys: int, alpha: float, length: int, phases: int = 4,
                     seed: int = 0) -> list:
    """Zipf whose rank -> key mapping is reshuffled at the start of each phase."""
    rng = random.Random(seed)
    sampler = ZipfSampler(n_keys, alpha, rng)
    per_phase = length // phases
    trace = []
    for _ in range(phases):
        mapping = list(range(n_keys))
        rng.shuffle(mapping)
        trace.extend(mapping[sampler.draw()] for _ in range(per_phase))
    return trace


def loop_trace(n_keys: int, length: int) -> list:
    return [i % n_keys for i in range(length)]


# ---------------------------------------------------------------------------------------------
# Zipf math for big catalogues
# ---------------------------------------------------------------------------------------------

EXACT_UPTO = 10_000


def partial_sum(lo: int, hi: int, alpha: float) -> float:
    """sum_{r=lo..hi} r^-alpha: exact for small ranks, the midpoint-rule integral beyond.

    sum_{r=lo..hi} r^-a ~ integral_{lo-1/2}^{hi+1/2} x^-a dx; for r > 10^4 the relative error
    of each term is ~ a(a+1)/(24 r^2) < 10^-8, so the approximation is exact for our purposes.
    """
    if hi < lo:
        return 0.0
    if hi <= EXACT_UPTO:
        return math.fsum(r ** -alpha for r in range(lo, hi + 1))
    if lo <= EXACT_UPTO:
        return partial_sum(lo, EXACT_UPTO, alpha) + partial_sum(EXACT_UPTO + 1, hi, alpha)
    a, b = lo - 0.5, hi + 0.5
    if abs(alpha - 1.0) < 1e-12:
        return math.log(b / a)
    return (b ** (1 - alpha) - a ** (1 - alpha)) / (1 - alpha)


def harmonic(n: int, alpha: float) -> float:
    """H(n, alpha) = sum_{r=1..n} r^-alpha, the Zipf normalizing constant."""
    return partial_sum(1, n, alpha)


def top_k_share(n: int, alpha: float, k: int) -> float:
    """Fraction of requests that go to the k most popular keys = H(k) / H(n).

    This is also the hit ratio of a *perfect* static cache of the top k keys (the best any
    cache of size k can do under the independent reference model, ignoring Belady's
    clairvoyance about the order of requests).
    """
    return harmonic(k, alpha) / harmonic(n, alpha)


def zipf_buckets(n: int, alpha: float, buckets: int = 2000) -> list:
    """Group ranks 1..n into log-spaced buckets: [(count, probability of each key), ...].

    Keys in a bucket have nearly equal popularity, so formulas that sum over keys (like Che's
    approximation in cache_sim.py) can sum over buckets instead: 10^9 keys -> 2,000 terms.
    """
    total = harmonic(n, alpha)
    edges = sorted({1, n + 1} | {int(round(n ** (i / buckets))) for i in range(buckets + 1)})
    out = []
    for lo, hi in zip(edges, edges[1:]):
        count = hi - lo
        if count > 0:
            out.append((count, partial_sum(lo, hi - 1, alpha) / total / count))
    return out


def main():
    n = 100_000
    print(f"Zipf popularity over N = {n:,} keys: share of requests going to the top keys\n")
    print(f"  {'alpha':>5s} {'top 0.1%':>9s} {'top 1%':>8s} {'top 10%':>8s} {'p(rank 1)':>10s}")
    for alpha in (0.6, 0.8, 1.0, 1.2):
        shares = [top_k_share(n, alpha, int(n * f)) for f in (0.001, 0.01, 0.1)]
        p1 = 1 / harmonic(n, alpha)
        print(f"  {alpha:5.1f} " + " ".join(f"{s:8.1%}" for s in shares) + f" {p1:10.2%}")
    print("\nAt N = 10^9 keys (the same formula, Euler-Maclaurin tail):")
    for alpha in (0.8, 1.0):
        n9 = 10 ** 9
        print(f"  alpha {alpha}: top 0.1% of keys (10^6) get {top_k_share(n9, alpha, 10**6):.1%}"
              f" of requests, top 1% get {top_k_share(n9, alpha, 10**7):.1%}")
    t = scan_polluted(1000, 1.0, 10_000, seed=1)
    print(f"\nscan_polluted(1000 keys, 10,000 requests): {sum(1 for k in t if k < 0):,} scan "
          f"requests, {len(set(t)):,} distinct keys")


if __name__ == "__main__":
    main()
