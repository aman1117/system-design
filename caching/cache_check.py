"""
Correctness checks for everything in caching/: each fast or clever implementation is compared
with a brute-force reference, a closed-form formula or an invariant, over seeded random trials.

  1. FIFO, LRU, CLOCK and LFU (O(1) versions) == naive O(n) references, access by access
  2. invariants for every policy (size <= capacity, hit <=> resident, ARC list bounds)
  3. Belady == exhaustive search for the optimum; Belady >= every online policy
  4. LRU inclusion property and Mattson's one-pass curve; FIFO's Belady anomaly (negative control)
  5. Che's approximation, bucketed Zipf and the Euler-Maclaurin harmonic numbers
  6. scan and loop resistance: ARC, W-TinyLFU, S3-FIFO vs LRU; count-min sketch never undercounts
  7. stampedes: 1 + lambda*delta calls with no protection, exactly 1 with singleflight, XFetch's
     lead time and e^(1/beta) calls per refresh, zero blocked clients with stale-while-revalidate,
     TTL jitter flattens an avalanche
  8. races: exhaustive interleavings - cache-aside goes stale (negative control), leases and
     versioned deletes never do
  9. hot keys and the latency formula
 10. Redis-style expiry (expiry.py): lazy expiry never serves an expired key; the stale fraction
     matches E / (hz * k); expiry CPU matches E * cost / stale; lazy-only keeps expired keys
     (negative control); an expiry storm hits the 25 ms budget, TTL jitter avoids it

Run:
    python caching/cache_check.py
"""
from __future__ import annotations

import math
import random
import time
from collections import Counter
from functools import lru_cache

from expiry import ExpiringStore, expected_stale_fraction, mean, storm
from expiry import simulate as expiry_sim
from cache_sim import (che_lru_hit_ratio, hit_ratio, lru_curve, mean_latency, sample_latencies,
                       stack_distances)
from hot_keys import shard_loads
from policies import ARC, CLOCK, FIFO, LFU, LRU, ONLINE, Belady, CountMinSketch, S3FIFO, WTinyLFU
from races import CONFIGS, explore
from stampede import expected_none_calls_per_expiry, expected_xfetch, simulate
from workloads import (harmonic, partial_sum, scan_polluted, zipf_buckets, zipf_probs,
                       zipf_trace, loop_trace)

RESULTS = []


def report(name, ok, detail=""):
    RESULTS.append(ok)
    print(f"  {'OK  ' if ok else 'FAIL'} {name}" + (f"  ({detail})" if detail else ""))


# ---------------------------------------------------------------------------------------------
# Naive references: obviously correct, O(n) per access
# ---------------------------------------------------------------------------------------------

class NaiveFIFO:
    def __init__(self, c):
        self.c, self.items = c, []

    def access(self, k):
        if k in self.items:
            return True
        if len(self.items) >= self.c:
            self.items.pop(0)
        self.items.append(k)
        return False

    def keys(self):
        return set(self.items)


class NaiveLRU:
    def __init__(self, c):
        self.c, self.last, self.t = c, {}, 0

    def access(self, k):
        self.t += 1
        hit = k in self.last
        if not hit and len(self.last) >= self.c:
            del self.last[min(self.last, key=self.last.get)]
        self.last[k] = self.t
        return hit

    def keys(self):
        return set(self.last)


class NaiveSecondChance:
    """CLOCK restated as 'second-chance FIFO': a queue of [key, bit]."""

    def __init__(self, c):
        self.c, self.q = c, []

    def access(self, k):
        for item in self.q:
            if item[0] == k:
                item[1] = 1
                return True
        if len(self.q) >= self.c:
            while True:
                head = self.q.pop(0)
                if head[1]:
                    head[1] = 0
                    self.q.append(head)
                else:
                    break
        self.q.append([k, 0])
        return False

    def keys(self):
        return {k for k, _ in self.q}


class NaiveLFU:
    def __init__(self, c):
        self.c, self.meta, self.t = c, {}, 0

    def access(self, k):
        self.t += 1
        if k in self.meta:
            f, _ = self.meta[k]
            self.meta[k] = (f + 1, self.t)
            return True
        if len(self.meta) >= self.c:
            del self.meta[min(self.meta, key=self.meta.get)]
        self.meta[k] = (1, self.t)
        return False

    def keys(self):
        return set(self.meta)


def random_trace(rng, length, alphabet):
    if rng.random() < 0.5:
        return [rng.randrange(alphabet) for _ in range(length)]
    return zipf_trace(alphabet, rng.choice([0.6, 1.0, 1.4]), length, seed=rng.randrange(10**6))


def check_references():
    print("\n1. O(1) policies == naive references (every access, every resident set)")
    rng = random.Random(1)
    pairs = [(FIFO, NaiveFIFO), (LRU, NaiveLRU), (CLOCK, NaiveSecondChance), (LFU, NaiveLFU)]
    for fast_cls, ref_cls in pairs:
        trials = mismatches = 0
        for _ in range(150):
            cap, alphabet = rng.randint(1, 12), rng.randint(2, 30)
            trace = random_trace(rng, rng.randint(1, 300), alphabet)
            fast, ref = fast_cls(cap), ref_cls(cap)
            for k in trace:
                if fast.access(k) != ref.access(k) or fast.keys() != ref.keys():
                    mismatches += 1
                    break
            trials += 1
        report(f"{fast_cls.name:5s} == naive reference", mismatches == 0,
               f"{trials} random traces, capacities 1-12, {mismatches} mismatches")
    lru, ref = LRU(5), NaiveLRU(5)
    ok = True
    for k in random_trace(rng, 500, 12):
        lru.access(k)
        ref.access(k)
        ok &= lru.order() == sorted(ref.last, key=ref.last.get, reverse=True)
    report("LRU linked list order == recency order", ok, "500 accesses")


def check_invariants():
    print("\n2. Invariants for every policy (random traces)")
    rng = random.Random(2)
    for cls in ONLINE:
        ok, steps = True, 0
        for _ in range(60):
            cap = rng.randint(1, 40)
            cache = cls(cap)
            for k in random_trace(rng, 400, rng.randint(2, 120)):
                was_in = k in cache
                hit = cache.access(k)
                steps += 1
                ok &= hit == was_in and k in cache and len(cache) <= cap
                if cls is ARC:
                    c = cache.capacity
                    ok &= (len(cache.t1) + len(cache.t2) <= c
                           and len(cache.t1) + len(cache.b1) <= c
                           and len(cache.t1) + len(cache.t2) + len(cache.b1) + len(cache.b2) <= 2 * c
                           and 0 <= cache.p <= c
                           and set(cache.t1) | set(cache.t2) == cache.keys())
            if not ok:
                break
        report(f"{cls.name:9s} hit <=> resident, size <= capacity"
               + (", ARC list bounds" if cls is ARC else ""), ok, f"{steps:,} accesses")


def optimal_misses(trace, cap):
    """Exhaustive search over every eviction choice (memoized): the true optimum."""
    trace = tuple(trace)

    @lru_cache(maxsize=None)
    def best(i, resident):
        if i == len(trace):
            return 0
        k = trace[i]
        if k in resident:
            return best(i + 1, resident)
        if len(resident) < cap:
            return 1 + best(i + 1, resident | {k})
        return 1 + min(best(i + 1, (resident - {v}) | {k}) for v in resident)

    return best(0, frozenset())


def check_belady():
    print("\n3. Belady's MIN")
    rng = random.Random(3)
    ok, n = True, 0
    for _ in range(200):
        cap = rng.randint(1, 4)
        trace = [rng.randrange(rng.randint(2, 7)) for _ in range(rng.randint(1, 16))]
        b = Belady(cap, trace)
        misses = sum(not b.access(k) for k in trace)
        ok &= misses == optimal_misses(trace, cap)
        n += 1
    report("Belady misses == exhaustive-search optimum", ok, f"{n} traces up to 16 accesses")
    worst_gap, ok = 1.0, True
    for _ in range(40):
        cap = rng.randint(2, 30)
        trace = random_trace(rng, 2000, rng.randint(10, 300))
        b = Belady(cap, trace)
        best = sum(b.access(k) for k in trace)
        for cls in ONLINE:
            c = cls(cap)
            hits = sum(c.access(k) for k in trace)
            ok &= hits <= best
            worst_gap = min(worst_gap, (best - hits) / max(1, best))
    report("Belady hits >= every online policy", ok,
           f"40 traces x {len(ONLINE)} policies, smallest margin {worst_gap:.1%}")


def check_inclusion():
    print("\n4. LRU is a stack algorithm; FIFO is not")
    rng = random.Random(4)
    ok = True
    for _ in range(40):
        trace = random_trace(rng, 400, rng.randint(5, 60))
        caches = [LRU(c) for c in range(1, 16)]
        for k in trace:
            for c in caches:
                c.access(k)
            ok &= all(a.keys() <= b.keys() for a, b in zip(caches, caches[1:]))
    report("LRU(C) contents subset of LRU(C+1) at every step", ok, "40 traces, C = 1..15")
    trace = zipf_trace(2000, 0.9, 20_000, seed=5)
    sizes = [1, 10, 50, 100, 400, 1000]
    one_pass = lru_curve(trace, sizes, warmup=0.0)
    direct = [hit_ratio("LRU", c, trace, warmup=0.0) for c in sizes]
    report("Mattson one-pass curve == LRU simulated at each size", one_pass == direct,
           ", ".join(f"C={c}: {h:.1%}" for c, h in zip(sizes, one_pass)))
    d = stack_distances(list("abcab"))
    report("stack distances of a b c a b", d == [None, None, None, 3, 3], f"{d}")
    anomaly = [1, 2, 3, 4, 1, 2, 5, 1, 2, 3, 4, 5]
    faults = {c: sum(not f.access(k) for k in anomaly) for c, f in ((3, FIFO(3)), (4, FIFO(4)))}
    lru_faults = {c: sum(not f.access(k) for k in anomaly) for c, f in ((3, LRU(3)), (4, LRU(4)))}
    report("negative control: FIFO has Belady's anomaly (more memory, MORE misses)",
           faults[4] > faults[3] and lru_faults[4] <= lru_faults[3],
           f"FIFO 3 frames {faults[3]} misses, 4 frames {faults[4]}; "
           f"LRU {lru_faults[3]} -> {lru_faults[4]}")


def check_formulas():
    print("\n5. Closed forms: Che's approximation, Zipf sums")
    n, alpha = 3000, 0.8
    trace = zipf_trace(n, alpha, 100_000, seed=6)
    probs = zipf_probs(n, alpha)
    sizes = [25, 250, 1000]
    sim = lru_curve(trace, sizes, warmup=0.2)
    errs = [abs(s - che_lru_hit_ratio(probs, c)) for c, s in zip(sizes, sim)]
    report("Che's approximation == simulated LRU (Zipf 0.8)", max(errs) < 0.01,
           f"max |error| {max(errs):.2%} at C = {sizes}")
    big = 200_000
    exact = math.fsum(r ** -0.9 for r in range(1, big + 1))
    report("Euler-Maclaurin H(n, 0.9) == exact sum", abs(harmonic(big, 0.9) / exact - 1) < 1e-9,
           f"n = {big:,}: rel. error {abs(harmonic(big, 0.9) / exact - 1):.1e}")
    buckets = zipf_buckets(n, alpha, buckets=300)
    mass = sum(c * p for c, p in buckets)
    diff = max(abs(che_lru_hit_ratio(buckets, c, bucketed=True) - che_lru_hit_ratio(probs, c))
               for c in sizes)
    report("bucketed Zipf (300 buckets) reproduces Che on all keys", diff < 0.002
           and abs(mass - 1) < 1e-9 and sum(c for c, _ in buckets) == n,
           f"max diff {diff:.3%}, total mass {mass:.12f}")
    report("partial sums add up", abs(partial_sum(1, 30_000, 1.0) - partial_sum(1, 9_999, 1.0)
                                      - partial_sum(10_000, 30_000, 1.0)) < 1e-12)


def check_scan_resistance():
    print("\n6. Scan/loop resistance and the count-min sketch")
    trace = scan_polluted(5000, 1.0, 40_000, seed=7)
    lru = hit_ratio("LRU", 300, trace)
    detail = [f"LRU {lru:.1%}"]
    ok = True
    for name in ("ARC", "W-TinyLFU", "S3-FIFO"):
        h = hit_ratio(name, 300, trace)
        detail.append(f"{name} {h:.1%}")
        ok &= h > lru + 0.03
    report("ARC, W-TinyLFU, S3-FIFO beat LRU by > 3 points on a scan-polluted trace", ok,
           ", ".join(detail))
    loop = loop_trace(550, 11_000)
    lru_l, tiny_l = hit_ratio("LRU", 500, loop), hit_ratio("W-TinyLFU", 500, loop)
    report("loop over 550 keys, cache 500: LRU gets 0%, W-TinyLFU keeps most",
           lru_l == 0.0 and tiny_l > 0.8, f"LRU {lru_l:.1%}, W-TinyLFU {tiny_l:.1%}")
    cms = CountMinSketch(width=256, depth=4, cap=10**9)
    stream = zipf_trace(3000, 1.0, 20_000, seed=8)
    for k in stream:
        cms.add(k)
    true = Counter(stream)
    under = sum(cms.estimate(k) < c for k, c in true.items())
    bound = math.e / 256 * len(stream)
    within = sum(cms.estimate(k) - c <= bound for k, c in true.items()) / len(true)
    report("count-min never undercounts; 99% of keys within (e/w) * N", under == 0
           and within >= 0.99, f"{len(true):,} keys, bound {bound:.0f}, within {within:.1%}")


def check_stampede():
    print("\n7. Stampedes, coalescing, XFetch, stale-while-revalidate, jitter")
    rate, ttl, delta = 2000.0, 5.0, 0.2
    runs = [simulate("none", rate, ttl, delta, duration=40.0, seed=s) for s in (21, 22, 23)]
    episodes = sum(r.episodes for r in runs)
    per = sum(len(r.calls) for r in runs) / episodes
    expect = expected_none_calls_per_expiry(rate, delta)
    report("no protection: calls per expiry == 1 + lambda * delta", abs(per / expect - 1) < 0.05,
           f"{per:.0f} measured vs {expect:.0f}, {episodes} expiries over 3 seeds")
    sf = simulate("singleflight", rate, ttl, delta, duration=60.0, seed=21)
    report("singleflight: exactly 1 backend call per key per expiry",
           len(sf.calls) == sf.episodes and sf.max_inflight_per_key == 1
           and max(sf.waits) <= delta + 1e-12,
           f"{len(sf.calls)} calls / {sf.episodes} expiries, max wait {max(sf.waits) * 1000:.0f} ms")
    xf = simulate("xfetch", 500.0, 2.0, delta, duration=300.0, beta=1.0, seed=22)
    lead_expect, calls_expect = expected_xfetch(500.0, delta, 1.0)
    lead = sum(xf.early_leads) / len(xf.early_leads)
    cpe = len(xf.calls) / xf.episodes
    misses = sum(1 for _, _, why in xf.calls if why == "miss")
    report("XFetch: first early recompute lead == delta*beta*(ln(lambda*delta*beta) + gamma)",
           abs(lead / lead_expect - 1) < 0.08, f"{lead:.2f} s vs {lead_expect:.2f} s, "
           f"{len(xf.early_leads)} refreshes at 500 req/s")
    report("XFetch: calls per refresh == e^(1/beta); the key never actually expires",
           abs(cpe / calls_expect - 1) < 0.2 and misses == 0, f"{cpe:.2f} vs {calls_expect:.2f}; "
           f"{misses} blocking misses")
    swr = simulate("swr", rate, ttl, delta, duration=60.0, seed=21)
    report("stale-while-revalidate: no client ever waits, 1 call per refresh",
           max(swr.waits) == 0.0 and len(swr.calls) == swr.episodes,
           f"{swr.stale_served:,} stale responses, {len(swr.calls)} calls")
    kw = dict(rate=10_000, ttl=20.0, compute=0.05, duration=25.0, n_keys=1000, alpha=0.8,
              seed=11, preload=True)
    flat = simulate("singleflight", **kw).calls_per_bucket(0.1, 25.0)
    jit = simulate("singleflight", jitter=0.2, **kw).calls_per_bucket(0.1, 25.0)
    report("TTL jitter +-20% cuts the avalanche peak by > 10x", max(flat) > 10 * max(jit),
           f"peak {max(flat) * 10:,} QPS -> {max(jit) * 10:,} QPS")


def check_races():
    print("\n8. Cache-consistency races (exhaustive interleavings)")
    a = explore("aside", 1, 1)
    report("negative control: cache-aside has a stale-set interleaving", a["stale"] > 0,
           f"{a['stale']} of {a['interleavings']} interleavings end stale")
    s = explore("set_on_write", 1, 2)
    report("negative control: set-on-write races between two writers", s["stale"] > 0,
           f"{s['stale']} of {s['interleavings']}")
    for proto in ("lease", "versioned"):
        rows = [explore(proto, r, w) for r, w in CONFIGS]
        report(f"{proto}: zero stale outcomes in every interleaving",
               all(x["stale"] == 0 for x in rows),
               ", ".join(f"{x['readers']}R+{x['writers']}W: {x['stale']:,} stale of "
                         f"{x['interleavings']:,}" for x in rows))


def check_hot_and_latency():
    print("\n9. Hot keys and the latency formula")
    kw = dict(n_keys=20_000, requests=60_000, seed=3)
    base = shard_loads("baseline", **kw)
    l1 = shard_loads("l1_local", **kw)
    rep = shard_loads("replicate_hot", **kw)
    report("hot key: L1 and hot-key replication cut the hottest shard's load",
           l1["max_shard_qps"] < base["max_shard_qps"] / 2
           and rep["max_shard_qps"] < base["max_shard_qps"] * 0.7,
           f"max/mean {base['max_over_mean']:.2f} -> L1 {l1['max_over_mean']:.2f}, "
           f"replicated {rep['max_over_mean']:.2f}")
    h = 0.95
    lats = sample_latencies(h, n=40_000, seed=9)
    sim = sum(lats) / len(lats)
    formula = mean_latency(h, 0.5, 10.5)
    report("mean latency == h * t_hit + (1 - h) * t_miss", abs(sim / formula - 1) < 0.03,
           f"simulated {sim:.3f} ms vs formula {formula:.3f} ms at h = 95%")


def check_expiry():
    print("\n10. Redis-style expiry: lazy + active sampling (expiry.py)")
    rng = random.Random(31)
    st, ref, bad, now = ExpiringStore(seed=31), {}, 0, 0.0
    for _ in range(20000):
        now += rng.expovariate(50.0)
        k, r = rng.randrange(300), rng.random()
        if r < 0.4:
            ttl = rng.uniform(0.5, 20)
            st.set(k, now, ttl)
            ref[k] = now + ttl
        elif r < 0.9:
            bad += st.get(k, now) != (k in ref and now < ref[k])
        else:
            st.active_cycle(now, fast=rng.random() < 0.5)
            bad += any(k2 not in st.expire_at for k2, e in ref.items() if e > now)
    report("GET never serves an expired key, active cycles never delete a live one",
           bad == 0, f"20,000 random set/get/cycle ops, {bad} wrong; {st.deleted_lazy} lazy and "
                     f"{st.deleted_active:,} active deletions")
    low = expiry_sim(1500, 5.0, lambda r: r.uniform(200, 600), measure_from=700, measure_every=5.0)
    got, want = mean(low["stale_frac"]), expected_stale_fraction(5.0)
    report("low expiry rate: stale fraction == E / (hz * k)", abs(got / want - 1) < 0.15,
           f"{got:.2%} measured vs {want:.2%}, ~{mean(low['keys']):,.0f} keys, 5 expiries/s")
    runs = {fast: expiry_sim(120, 500.0, lambda r: r.uniform(20, 60), measure_from=70,
                           fast_cycles=fast) for fast in (False, True)}
    errs = []
    for h in runs.values():
        s, cpu = mean(h["stale_frac"]), mean(h["cycle_ms"][700:]) / 100
        errs.append(abs(cpu / (500e-6 / s) - 1))
    s_slow, s_fast = mean(runs[False]["stale_frac"]), mean(runs[True]["stale_frac"])
    report("high rate: expiry CPU == E * cost / stale; fast cycles cut the stale share",
           max(errs) < 0.1 and s_fast < s_slow,
           f"stale {s_slow:.1%} slow-only -> {s_fast:.1%} with fast cycles; CPU vs formula "
           f"within {max(errs):.1%}")
    lazy = expiry_sim(120, 500.0, lambda r: r.uniform(20, 60), measure_from=70, active=False)
    report("negative control: lazy expiry alone keeps expired, never-read keys in memory",
           lazy["stale_frac"][-1] > 0.5, f"{lazy['stale_frac'][-1]:.0%} of resident keys are "
                                         f"expired after 120 s vs {s_fast:.0%} with active expiry")
    same, jit = storm(50_000, 60.0), storm(50_000, lambda r: r.uniform(48, 72))
    report("expiry storm: one TTL hits the 25 ms budget; TTL jitter keeps cycles short",
           same["worst_block_ms"] >= same["budget_ms"] - 1e-9
           and jit["worst_block_ms"] < same["budget_ms"] / 5,
           f"50,000 keys: longest block {same['worst_block_ms']:.1f} ms, peak expiry share "
           f"{same['peak_cpu']:.0%} -> with +-20% jitter {jit['worst_block_ms']:.2f} ms, "
           f"{jit['peak_cpu']:.0%}")


def main():
    t0 = time.time()
    check_references()
    check_invariants()
    check_belady()
    check_inclusion()
    check_formulas()
    check_scan_resistance()
    check_stampede()
    check_races()
    check_hot_and_latency()
    check_expiry()
    ok = all(RESULTS)
    print(f"\n{len(RESULTS)} checks in {time.time() - t0:.1f} s")
    print("Caching check", "PASSED" if ok else "FAILED")
    return ok


if __name__ == "__main__":
    raise SystemExit(0 if main() else 1)
