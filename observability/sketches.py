"""
Percentiles from scratch: exact, fixed-bucket (Prometheus-style), HDR-like and DDSketch.

A latency SLO is a statement about a percentile ("99% of requests under 300 ms"), but a
monitoring system cannot keep every latency of every request on every host. It keeps a
*summary* that is small, cheap to update, and - the property that decides everything at
scale - **mergeable**: the summary of host A plus the summary of host B must equal the
summary of A and B together, otherwise you cannot aggregate across hosts, regions or time.

  exact_quantile(xs, q)      sort and index: the reference every sketch is checked against
  FixedBucketHistogram       Prometheus `le` buckets + histogram_quantile() interpolation:
                             mergeable, but the error depends on where your buckets are
  HDRHistogram               log2 "magnitudes" x 2^p linear sub-buckets: relative error
                             <= 2^-(p+1), fixed memory for a fixed value range
  DDSketch                   buckets of geometric width gamma = (1+a)/(1-a): relative error
                             <= a for EVERY quantile, mergeable bucket by bucket, and a
                             "collapse the lowest buckets" rule to cap memory
  average_of_quantiles()     the classic mistake: the mean of per-host p99s is not a p99

Key idea: a guarantee on *relative* error (the value is within 1% of the truth) is what
latency needs, because latencies span 6 orders of magnitude (50 us cache hit, 30 s timeout).
Log-spaced buckets give it with ~1,000 buckets for that whole range.

Run:
    python observability/sketches.py
"""
from __future__ import annotations

import bisect
import math
import random
from typing import Dict, List, Optional, Sequence

PROMETHEUS_DEFAULT_BUCKETS = (0.005, 0.01, 0.025, 0.05, 0.1, 0.25, 0.5, 1.0, 2.5, 5.0, 10.0)


def exact_quantile(xs: Sequence[float], q: float) -> float:
    """Lower quantile: the element of 0-based rank floor(q * (n - 1)) of the sorted data.
    This is the definition DDSketch's guarantee is stated against."""
    s = sorted(xs)
    return s[int(math.floor(q * (len(s) - 1)))]


def average_of_quantiles(groups: Sequence[Sequence[float]], q: float) -> float:
    """What a dashboard computes when it averages each host's p99: NOT a quantile of anything."""
    return sum(exact_quantile(g, q) for g in groups) / len(groups)


# --------------------------------------------------------------------------------------
# Fixed buckets (Prometheus histogram)
# --------------------------------------------------------------------------------------

class FixedBucketHistogram:
    """Cumulative `le` buckets, like a Prometheus histogram: counts[i] = #obs <= bounds[i],
    plus an implicit +Inf bucket. Merging = adding bucket counts (exact, any order)."""

    def __init__(self, bounds: Sequence[float] = PROMETHEUS_DEFAULT_BUCKETS):
        self.bounds = list(bounds)
        self.counts = [0] * (len(self.bounds) + 1)  # non-cumulative; last = (max bound, +Inf)
        self.sum = 0.0
        self.count = 0

    def add(self, x: float, n: int = 1) -> None:
        self.counts[bisect.bisect_left(self.bounds, x)] += n
        self.sum += x * n
        self.count += n

    def merge(self, other: "FixedBucketHistogram") -> None:
        assert self.bounds == other.bounds, "only histograms with identical buckets merge"
        self.counts = [a + b for a, b in zip(self.counts, other.counts)]
        self.sum += other.sum
        self.count += other.count

    def cumulative(self) -> List[int]:
        out, run = [], 0
        for c in self.counts:
            run += c
            out.append(run)
        return out

    def quantile(self, q: float) -> float:
        """Prometheus histogram_quantile(): find the bucket holding rank q*count and
        interpolate linearly inside it (assumes observations spread evenly in the bucket)."""
        if self.count == 0:
            return float("nan")
        rank = q * self.count
        cum = self.cumulative()
        i = 0
        while cum[i] < rank:
            i += 1
        if i == len(self.bounds):            # rank falls in +Inf: best answer is the top bound
            return self.bounds[-1]
        lower = self.bounds[i - 1] if i > 0 else 0.0
        upper = self.bounds[i]
        below = cum[i - 1] if i > 0 else 0
        in_bucket = cum[i] - below
        return lower + (upper - lower) * (rank - below) / in_bucket


def exponential_bounds(start: float, factor: float, count: int) -> List[float]:
    """Prometheus ExponentialBuckets(start, factor, count)."""
    return [start * factor ** i for i in range(count)]


def linear_bounds(start: float, width: float, count: int) -> List[float]:
    """Prometheus LinearBuckets(start, width, count)."""
    return [start + width * i for i in range(count)]


# --------------------------------------------------------------------------------------
# HDR-like histogram
# --------------------------------------------------------------------------------------

class HDRHistogram:
    """HdrHistogram's layout for non-negative integers (e.g. microseconds).

    Values below 2^(p+1) get their own bucket (exact). Above, a value v with bit length L
    keeps its top p+1 bits: bucket = (shift, v >> shift) with shift = L - (p+1). Every bucket
    is [m * 2^shift, (m+1) * 2^shift) with m in [2^p, 2^(p+1)), so its width / lower edge
    <= 2^-p and reporting the midpoint gives relative error <= 2^-(p+1).
    """

    def __init__(self, precision_bits: int = 7, highest: int = 3_600_000_000):
        self.p = precision_bits
        self.highest = highest
        self.counts: Dict[int, int] = {}
        self.count = 0

    def _index(self, v: int) -> int:
        if v < (1 << (self.p + 1)):
            return v
        shift = v.bit_length() - (self.p + 1)
        return ((shift + 1) << self.p) + (v >> shift) - (1 << self.p)

    def _bucket_range(self, idx: int):
        if idx < (1 << (self.p + 1)):
            return idx, idx + 1
        shift = (idx >> self.p) - 1
        m = (idx & ((1 << self.p) - 1)) + (1 << self.p)
        return m << shift, (m + 1) << shift

    def add(self, v: int, n: int = 1) -> None:
        v = max(0, min(int(v), self.highest))
        i = self._index(v)
        self.counts[i] = self.counts.get(i, 0) + n
        self.count += n

    def merge(self, other: "HDRHistogram") -> None:
        for i, c in other.counts.items():
            self.counts[i] = self.counts.get(i, 0) + c
        self.count += other.count

    def quantile(self, q: float) -> float:
        rank = int(math.floor(q * (self.count - 1)))
        run = 0
        for i in sorted(self.counts):
            run += self.counts[i]
            if run > rank:
                lo, hi = self._bucket_range(i)
                return lo if hi - lo == 1 else (lo + hi - 1) / 2
        raise ValueError("empty histogram")

    def allocated_buckets(self) -> int:
        """Real HdrHistogram allocates the whole array for [1, highest] up front."""
        return self._index(self.highest) + 1


# --------------------------------------------------------------------------------------
# DDSketch
# --------------------------------------------------------------------------------------

class DDSketch:
    """DDSketch (Masson, Rim & Lee, VLDB 2019) for non-negative values.

    gamma = (1 + alpha) / (1 - alpha). A positive x goes to bucket k = ceil(log_gamma(x)),
    which covers (gamma^(k-1), gamma^k]. Answering with 2 * gamma^k / (gamma + 1) is within
    a relative error alpha of every value in the bucket. Zeros (and anything below
    `min_value`) are counted separately. If more than `max_buckets` buckets are in use, the
    lowest ones are collapsed into one: low quantiles lose accuracy, high ones never do.
    """

    def __init__(self, alpha: float = 0.01, max_buckets: Optional[int] = None,
                 min_value: float = 1e-9):
        self.alpha = alpha
        self.gamma = (1 + alpha) / (1 - alpha)
        self.log_gamma = math.log(self.gamma)
        self.max_buckets = max_buckets
        self.min_value = min_value
        self.bins: Dict[int, int] = {}
        self.zero_count = 0
        self.count = 0
        self.collapsed = False

    def key(self, x: float) -> int:
        return int(math.ceil(math.log(x) / self.log_gamma))

    def value(self, k: int) -> float:
        return 2 * self.gamma ** k / (self.gamma + 1)

    def add(self, x: float, n: int = 1) -> None:
        """Record n copies of a value x >= 0 (raise ValueError if negative). Below `min_value`:
        zero_count += n. Otherwise bins[key(x)] += n, with key(x) = ceil(log_gamma(x)), then
        collapse the lowest bins if more than max_buckets are in use. Keeps self.count equal to
        the total added. README section 5. Graded by observability_check.py section 2:
        "DDSketch: |estimate - exact| <= alpha * exact ...", "merge ...", "collapsing ..."."""
        if x < 0:
            raise ValueError("this DDSketch stores non-negative values (use two for signed data)")
        self.count += n
        if x < self.min_value:
            self.zero_count += n
            return
        k = self.key(x)
        self.bins[k] = self.bins.get(k, 0) + n
        self._maybe_collapse()

    def _maybe_collapse(self) -> None:
        if self.max_buckets is None or len(self.bins) <= self.max_buckets:
            return
        keys = sorted(self.bins)
        excess = len(keys) - self.max_buckets
        target = keys[excess]
        moved = sum(self.bins.pop(k) for k in keys[:excess])
        self.bins[target] += moved
        self.collapsed = True

    def merge(self, other: "DDSketch") -> None:
        assert abs(self.gamma - other.gamma) < 1e-15, "sketches must share alpha to merge"
        for k, c in other.bins.items():
            self.bins[k] = self.bins.get(k, 0) + c
        self.zero_count += other.zero_count
        self.count += other.count
        self._maybe_collapse()

    def quantile(self, q: float) -> float:
        """Value at quantile q in [0, 1] (nan if empty), lower-rank convention:
        rank = floor(q (count - 1)). Walk zero_count, then bins in increasing key order; return
        0.0 if the rank falls among the zeros, else value(k) = 2 gamma^k / (gamma + 1) of the
        first bin whose running count exceeds rank: within alpha of the exact order statistic.
        README section 5. Graded by observability_check.py section 2 (the DDSketch lines)."""
        if self.count == 0:
            return float("nan")
        rank = int(math.floor(q * (self.count - 1)))
        if rank < self.zero_count:
            return 0.0
        run = self.zero_count
        for k in sorted(self.bins):
            run += self.bins[k]
            if run > rank:
                return self.value(k)
        return self.value(max(self.bins))

    def num_buckets(self) -> int:
        return len(self.bins) + (1 if self.zero_count else 0)

    @staticmethod
    def buckets_for_range(alpha: float, lo: float, hi: float) -> int:
        gamma = (1 + alpha) / (1 - alpha)
        return int(math.ceil(math.log(hi / lo) / math.log(gamma)))


# --------------------------------------------------------------------------------------
# Data and demo
# --------------------------------------------------------------------------------------

def latency_sample(rng: random.Random, n: int, kind: str = "lognormal") -> List[float]:
    """Synthetic latencies in seconds. lognormal: median 50 ms, a realistic long tail."""
    if kind == "lognormal":
        return [math.exp(rng.gauss(math.log(0.05), 0.8)) for _ in range(n)]
    if kind == "exponential":
        return [rng.expovariate(1 / 0.03) for _ in range(n)]
    if kind == "uniform":
        return [rng.uniform(0.001, 1.0) for _ in range(n)]
    if kind == "pareto":
        return [0.01 * rng.paretovariate(1.5) for _ in range(n)]
    if kind == "bimodal":   # cache hits at ~0.5 ms, misses at ~40 ms, a few 1 s timeouts
        out = []
        for _ in range(n):
            u = rng.random()
            if u < 0.80:
                out.append(math.exp(rng.gauss(math.log(0.0005), 0.3)))
            elif u < 0.995:
                out.append(math.exp(rng.gauss(math.log(0.04), 0.4)))
            else:
                out.append(1.0 + rng.random() * 0.01)
        return out
    raise ValueError(kind)


def fleet_latencies(seed: int = 7, hosts: int = 10, per_host: int = 2000,
                    bad_hosts: int = 1, bad_share: float = 0.3) -> List[List[float]]:
    """Healthy hosts plus `bad_hosts` slow ones that serve a smaller share of traffic
    (a degraded host typically gets fewer requests: the load balancer backs off it)."""
    rng = random.Random(seed)
    groups = []
    for h in range(hosts):
        if h < bad_hosts:
            n = int(per_host * bad_share)
            groups.append([math.exp(rng.gauss(math.log(0.4), 0.7)) for _ in range(n)])
        else:
            groups.append(latency_sample(rng, per_host))
    return groups


def relative_error(est: float, true: float) -> float:
    return abs(est - true) / true if true else abs(est)


def _demo() -> None:
    rng = random.Random(1)
    xs = latency_sample(rng, 100_000, "lognormal")
    dd = DDSketch(alpha=0.01)
    prom = FixedBucketHistogram()
    hdr = HDRHistogram(precision_bits=7)
    for x in xs:
        dd.add(x)
        prom.add(x)
        hdr.add(int(x * 1e6))
    print("100,000 lognormal latencies (median 50 ms)")
    print(f"  {'q':>6} {'exact ms':>10} {'Prometheus':>11} {'err':>7} {'HDR(p=7)':>9} {'err':>7}"
          f" {'DDSketch':>9} {'err':>7}")
    for q in (0.5, 0.9, 0.99, 0.999):
        t = exact_quantile(xs, q)
        p, h, d = prom.quantile(q), hdr.quantile(q) / 1e6, dd.quantile(q)
        print(f"  {q:>6} {t * 1e3:>10.2f} {p * 1e3:>11.2f} {relative_error(p, t):>7.1%}"
              f" {h * 1e3:>9.2f} {relative_error(h, t):>7.2%} {d * 1e3:>9.2f}"
              f" {relative_error(d, t):>7.2%}")
    print(f"  buckets: Prometheus {len(prom.counts)}, HDR used {len(hdr.counts)} "
          f"(allocates {hdr.allocated_buckets()}), DDSketch {dd.num_buckets()}")
    print(f"  DDSketch(1%) buckets to cover 1 us .. 1 h: "
          f"{DDSketch.buckets_for_range(0.01, 1e-6, 3600)}")
    groups = fleet_latencies()
    union = [x for g in groups for x in g]
    print("\nFleet: 9 healthy hosts x 2,000 requests + 1 slow host x 600 requests")
    print(f"  average of per-host p99s: {average_of_quantiles(groups, 0.99) * 1e3:7.1f} ms")
    print(f"  true p99 of all requests: {exact_quantile(union, 0.99) * 1e3:7.1f} ms")
    merged = DDSketch(0.01)
    for g in groups:
        s = DDSketch(0.01)
        for x in g:
            s.add(x)
        merged.merge(s)
    print(f"  p99 of merged DDSketches: {merged.quantile(0.99) * 1e3:7.1f} ms")


if __name__ == "__main__":
    _demo()
