"""
Hit-ratio curves and the math around them: what a cache of size C buys you, in hits, latency
and dollars.

  hit_ratio()            replay a trace through a policy, count hits (after a warm-up)
  lru_curve()            Mattson's stack algorithm: the LRU hit ratio for EVERY size in one
                         pass (LRU is a "stack algorithm": a bigger LRU always holds a superset)
  che_lru_hit_ratio()    Che's approximation: LRU hit ratio under Zipf in closed form, no trace
  mean_latency()         h * t_hit + (1 - h) * t_miss, and a sampled latency distribution
  cost_per_month()       RAM dollars vs database dollars: the cache size that minimizes the bill

The one number to remember: backend load is proportional to the MISS ratio. Going from 90%
to 95% hits halves the database load; going from 99% to 99.5% halves it again.

Run:
    python caching/cache_sim.py           hit-ratio tables, Che vs simulation, latency, cost (~30 s)
"""
from __future__ import annotations

import math
import random

from policies import ONLINE, Belady
from workloads import (harmonic, loop_trace, scan_polluted, shifting_hot_set, top_k_share,
                       zipf_buckets, zipf_probs, zipf_trace)

POLICY_NAMES = [cls.name for cls in ONLINE] + ["Belady"]


def make_cache(name: str, capacity: int, trace):
    if name == "Belady":
        return Belady(capacity, trace)
    for cls in ONLINE:
        if cls.name == name:
            return cls(capacity)
    raise KeyError(name)


def hit_ratio(name: str, capacity: int, trace, warmup: float = 0.5) -> float:
    """Hits / requests over the part of the trace after the first `warmup` fraction."""
    cache = make_cache(name, capacity, trace)
    start = int(len(trace) * warmup)
    hits = 0
    for i, key in enumerate(trace):
        if cache.access(key) and i >= start:
            hits += 1
    return hits / max(1, len(trace) - start)


def windowed_hit_ratio(name: str, capacity: int, trace, window: int) -> list:
    """Hit ratio in consecutive windows of `window` requests (to watch adaptation over time)."""
    cache = make_cache(name, capacity, trace)
    out, hits = [], 0
    for i, key in enumerate(trace, 1):
        hits += cache.access(key)
        if i % window == 0:
            out.append(hits / window)
            hits = 0
    return out


# ---------------------------------------------------------------------------------------------
# Mattson's stack algorithm (1970): every LRU size from one pass
# ---------------------------------------------------------------------------------------------

class Fenwick:
    def __init__(self, n):
        self.n, self.tree = n, [0] * (n + 1)

    def add(self, i, delta):
        i += 1
        while i <= self.n:
            self.tree[i] += delta
            i += i & -i

    def prefix(self, i):
        """Sum of positions 0..i-1."""
        s = 0
        while i > 0:
            s += self.tree[i]
            i -= i & -i
        return s


def stack_distances(trace) -> list:
    """For each access, the number of DISTINCT keys touched since the previous access to the
    same key (+1), or None for a first access. An LRU of size C hits exactly when the stack
    distance is <= C. A Fenwick tree over 'positions of each key's latest access' counts the
    distinct keys in between in O(log n): total O(n log n), not O(n * C).
    """
    tree = Fenwick(len(trace))
    last, out = {}, []
    for i, key in enumerate(trace):
        prev = last.get(key)
        if prev is None:
            out.append(None)                                      # cold miss
        else:
            out.append(tree.prefix(i) - tree.prefix(prev + 1) + 1)  # distinct keys since prev
            tree.add(prev, -1)
        tree.add(i, 1)
        last[key] = i
    return out


def lru_curve(trace, sizes, warmup: float = 0.5) -> list:
    """LRU hit ratio at every size in `sizes`, from a single pass over the trace."""
    dists = stack_distances(trace)
    start = int(len(trace) * warmup)
    counted = dists[start:]
    n = max(1, len(counted))
    return [sum(1 for d in counted if d is not None and d <= c) / n for c in sizes]


# ---------------------------------------------------------------------------------------------
# Che's approximation (Che, Tung & Wang 2002; Fricker, Robert & Roberts 2012)
# ---------------------------------------------------------------------------------------------

def che_lru_hit_ratio(probs_or_buckets, capacity: int, bucketed: bool = False) -> float:
    """LRU under independent requests behaves as if every key stayed in the cache for the
    same 'characteristic time' T after its last request. T solves

        sum_i (1 - exp(-p_i T)) = C          (expected number of distinct keys seen in T = C)

    and then hit ratio = sum_i p_i (1 - exp(-p_i T)). Accepts per-key probabilities, or
    (count, p) buckets from workloads.zipf_buckets() for billion-key catalogues.
    """
    items = probs_or_buckets if bucketed else [(1, p) for p in probs_or_buckets]
    n_keys = sum(c for c, _ in items)
    if capacity >= n_keys:
        return 1.0

    def occupancy(t):
        return math.fsum(c * -math.expm1(-p * t) for c, p in items)

    lo, hi = 1e-9, 1.0
    while occupancy(hi) < capacity:
        hi *= 2.0
    for _ in range(60):
        mid = math.sqrt(lo * hi)
        if occupancy(mid) < capacity:
            lo = mid
        else:
            hi = mid
    t = math.sqrt(lo * hi)
    return math.fsum(c * p * -math.expm1(-p * t) for c, p in items)


# ---------------------------------------------------------------------------------------------
# Latency and cost
# ---------------------------------------------------------------------------------------------

def mean_latency(h: float, t_hit: float, t_miss: float) -> float:
    """Expected latency. A miss usually pays t_hit too (the cache lookup) - include it in t_miss."""
    return h * t_hit + (1 - h) * t_miss


def sample_latencies(h: float, n: int = 20_000, seed: int = 0, hit_ms: float = 0.5,
                     miss_ms: float = 10.0, sigma: float = 0.5) -> list:
    """Per-request latencies (ms): lognormal around hit_ms with probability h, else around
    miss_ms (a database read, which also paid the cache lookup)."""
    rng = random.Random(seed)
    mu_shift = -sigma * sigma / 2
    out = []
    for _ in range(n):
        lat = hit_ms * math.exp(rng.gauss(mu_shift, sigma))
        if rng.random() >= h:
            lat += miss_ms * math.exp(rng.gauss(mu_shift, sigma))
        out.append(lat)
    return out


def percentile(values, q: float) -> float:
    s = sorted(values)
    if not s:
        return float("nan")
    k = (len(s) - 1) * q / 100
    f = math.floor(k)
    c = min(f + 1, len(s) - 1)
    return s[f] + (s[c] - s[f]) * (k - f)


# Assumptions for the cost model (round numbers you can defend; change them for your cloud).
COST = {
    "qps": 300_000,              # peak read requests per second
    "n_objects": 10 ** 9,        # catalogue size
    "object_kb": 4.0,            # value size
    "overhead_kb": 0.1,          # key + metadata + allocator slack per item
    "alpha": 0.9,                # Zipf skew
    "ram_usd_per_gb_month": 10.0,  # in-memory cache capacity, all-in (assumption)
    "db_qps_per_node": 5_000,    # point reads one database node serves at the latency SLO
    "db_usd_per_node_month": 1_500.0,
}


def cost_per_month(cache_objects: int, hit: float, cfg=COST) -> dict:
    gb = cache_objects * (cfg["object_kb"] + cfg["overhead_kb"]) / 1e6
    ram = gb * cfg["ram_usd_per_gb_month"]
    miss_qps = cfg["qps"] * (1 - hit)
    db_nodes = max(1, math.ceil(miss_qps / cfg["db_qps_per_node"]))
    db = db_nodes * cfg["db_usd_per_node_month"]
    return {"gb": gb, "ram": ram, "db_nodes": db_nodes, "db": db, "total": ram + db,
            "miss_qps": miss_qps}


def cost_table(cfg=COST, fractions=(0.001, 0.01, 0.03, 0.1, 0.2, 0.3, 0.5, 0.7, 1.0)):
    buckets = zipf_buckets(cfg["n_objects"], cfg["alpha"])
    rows = []
    for f in fractions:
        c = int(cfg["n_objects"] * f)
        h = che_lru_hit_ratio(buckets, c, bucketed=True)
        rows.append((f, c, h, cost_per_month(c, h, cfg)))
    return rows


def cost_optimum(cfg=COST, buckets=None) -> tuple:
    """The exact minimum of the cost curve. Database capacity comes in whole nodes, so for each
    node count n the cheapest cache is the smallest one whose hit ratio keeps the misses within
    n nodes (found by bisection); the optimum sits just right of a step in the staircase.
    Returns (fraction, objects, hit ratio, cost dict)."""
    buckets = buckets or zipf_buckets(cfg["n_objects"], cfg["alpha"])
    grid = [che_lru_hit_ratio(buckets, int(cfg["n_objects"] * f / 100), bucketed=True)
            for f in range(1, 101)]
    coarse = min(range(100), key=lambda i: cost_per_month(
        int(cfg["n_objects"] * (i + 1) / 100), grid[i], cfg)["total"])
    n_mid = cost_per_month(int(cfg["n_objects"] * (coarse + 1) / 100), grid[coarse],
                           cfg)["db_nodes"]
    best = None
    for n in range(max(1, n_mid - 4), n_mid + 5):
        need = 1 - n * cfg["db_qps_per_node"] / cfg["qps"]
        lo, hi = 0, cfg["n_objects"]
        while hi - lo > cfg["n_objects"] // 4096:
            mid = (lo + hi) // 2
            if che_lru_hit_ratio(buckets, mid, bucketed=True) >= need:
                hi = mid
            else:
                lo = mid
        h = che_lru_hit_ratio(buckets, hi, bucketed=True)
        row = (hi / cfg["n_objects"], hi, h, cost_per_month(hi, h, cfg))
        if best is None or row[3]["total"] < best[3]["total"]:
            best = row
    return best


def main():
    n_keys, length = 10_000, 60_000
    sizes = [10, 50, 100, 250, 500, 1000, 2000]
    for alpha in (0.8, 1.0, 1.2):
        trace = zipf_trace(n_keys, alpha, length, seed=1)
        print(f"\nZipf alpha={alpha}, {n_keys:,} keys, {length:,} requests "
              f"(hit ratio over the second half)")
        print("  " + f"{'size':>9s}" + "".join(f"{n:>10s}" for n in POLICY_NAMES))
        for c in sizes:
            row = [hit_ratio(n, c, trace) for n in POLICY_NAMES]
            print(f"  {c:>9d}" + "".join(f"{h:10.1%}" for h in row))

    print("\nScan-polluted Zipf (alpha 1.0; a 1,000-key one-time scan every 2,000 requests), "
          "cache = 500")
    trace = scan_polluted(n_keys, 1.0, length, seed=2)
    for n in POLICY_NAMES:
        print(f"  {n:10s} {hit_ratio(n, 500, trace):6.1%}")

    print("\nLoop over 1,100 keys, cache = 1,000 (LRU and FIFO evict exactly the key needed next)")
    trace = loop_trace(1100, 22_000)
    for n in POLICY_NAMES:
        print(f"  {n:10s} {hit_ratio(n, 1000, trace):6.1%}")

    print("\nShifting hot set (alpha 1.0, 4 phases), cache = 500")
    trace = shifting_hot_set(n_keys, 1.0, length, phases=4, seed=3)
    for n in POLICY_NAMES:
        print(f"  {n:10s} {hit_ratio(n, 500, trace, warmup=0.0):6.1%}")

    print("\nChe's approximation vs simulated LRU (alpha 0.8, 10,000 keys, 200,000 requests)")
    trace = zipf_trace(n_keys, 0.8, 200_000, seed=4)
    probs = zipf_probs(n_keys, 0.8)
    sim = lru_curve(trace, sizes)
    for c, s in zip(sizes, sim):
        che = che_lru_hit_ratio(probs, c)
        ideal = top_k_share(n_keys, 0.8, c)
        print(f"  C={c:5d}  simulated {s:6.2%}  Che {che:6.2%}  ideal top-C {ideal:6.2%}")

    print("\nThe value of a hit-ratio point (100,000 req/s; hit 0.5 ms, miss 10.5 ms)")
    for h in (0.80, 0.90, 0.95, 0.99, 0.995):
        lats = sample_latencies(h, seed=5)
        print(f"  h={h:6.1%}  backend {100_000 * (1 - h):8,.0f} QPS  mean "
              f"{mean_latency(h, 0.5, 10.5):5.2f} ms  sim p50 {percentile(lats, 50):5.2f}  "
              f"p99 {percentile(lats, 99):5.2f} ms")

    cfg = COST
    print(f"\nCost model: {cfg['qps']:,} reads/s over {cfg['n_objects']:,} objects of "
          f"{cfg['object_kb']} KB, Zipf {cfg['alpha']}, ${cfg['ram_usd_per_gb_month']}/GB-month "
          f"RAM, {cfg['db_qps_per_node']:,} QPS per ${cfg['db_usd_per_node_month']:,.0f}/month DB node")
    print(f"  (H(10^9, 0.9) = {harmonic(cfg['n_objects'], cfg['alpha']):.2f}; "
          "LRU hit ratio from Che over 2,000 log buckets)")
    for f, c, h, cost in cost_table(cfg):
        print(f"  cache {f:7.2%} = {c:>11,} objects {cost['gb']:8.1f} GB  hit {h:6.1%}  "
              f"RAM ${cost['ram']:>9,.0f}  DB {cost['db_nodes']:3d} nodes ${cost['db']:>8,.0f}"
              f"  total ${cost['total']:>9,.0f}/month")
    f, c, h, cost = cost_optimum(cfg)
    print(f"  optimum (exact, whole DB nodes): cache {f:.1%} = {c:,} objects {cost['gb']:,.0f} GB"
          f"  hit {h:6.1%}  RAM ${cost['ram']:,.0f}  DB {cost['db_nodes']} nodes "
          f"${cost['db']:,.0f}  total ${cost['total']:,.0f}/month")


if __name__ == "__main__":
    main()
