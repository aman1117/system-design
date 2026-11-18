"""
A CDN in miniature: edge PoPs with TTL caches in front of an origin, optionally with an origin
shield (one mid-tier cache that every PoP fills from). Objects have Zipf popularity, requests
are Poisson. It answers the two questions an interviewer asks about a CDN: "what hit ratio will
you get?" and "how much traffic still reaches the origin?".

Key idea: for a TTL cache (every miss fetches the object and keeps it for T seconds) fed by
Poisson requests at rate lam, each miss opens a window of length T that serves on average
lam * T hits, so

    hit ratio = lam * T / (1 + lam * T),   misses per second = lam / (1 + lam * T)

Splitting traffic over P PoPs divides each PoP's lam by P and multiplies misses; a shield
collapses them back: the origin sees at most one fetch per object per TTL, whatever P is.
The same formula is the DNS cache hit ratio (T = the record's TTL) and explains why lowering a
DNS TTL before a migration multiplies the load on your authoritative servers.

Run:
    python networking/cdn.py
"""
from __future__ import annotations

import bisect
import random
from typing import Dict, List, Sequence


def ttl_hit_ratio(rate: float, ttl: float) -> float:
    """Exact for Poisson arrivals and a TTL cache with no capacity limit."""
    return rate * ttl / (1.0 + rate * ttl)


def ttl_miss_rate(rate: float, ttl: float) -> float:
    return rate / (1.0 + rate * ttl)


def zipf_weights(n: int, alpha: float) -> List[float]:
    raw = [1.0 / (k ** alpha) for k in range(1, n + 1)]
    total = sum(raw)
    return [w / total for w in raw]


def origin_rate_analytic(total_rate: float, weights: Sequence[float], pops: int,
                         ttl: float) -> Dict[str, float]:
    """Origin requests per second without a shield (exact for Poisson requests), and an upper
    bound with a shield: per object, never more than the PoPs' misses and never more than one
    fetch per TTL. (The PoPs' miss streams are not Poisson, a miss is followed by at least T
    seconds of hits, so the TTL formula does not apply at the shield; simulate_cdn is exact.)"""
    no_shield, shield_bound = 0.0, 0.0
    for w in weights:
        misses = pops * ttl_miss_rate(total_rate * w / pops, ttl)
        no_shield += misses
        shield_bound += min(misses, 1.0 / ttl)
    return {"no_shield": no_shield, "shield_bound": shield_bound,
            "edge_hit_ratio": 1.0 - no_shield / total_rate}


class TTLCache:
    """Object -> expiry time. A miss (absent or expired) fetches from the next tier."""

    def __init__(self, ttl: float):
        self.ttl = ttl
        self.expires: Dict[int, float] = {}
        self.hits = 0
        self.misses = 0

    def get(self, obj: int, now: float) -> bool:
        if self.expires.get(obj, -1.0) > now:
            self.hits += 1
            return True
        self.misses += 1
        self.expires[obj] = now + self.ttl
        return False


def simulate_cdn(total_rate: float, weights: Sequence[float], pops: int, ttl: float,
                 duration: float, shield: bool, seed: int = 0, warmup: float = 0.0) -> Dict:
    """Poisson requests for Zipf objects, spread uniformly over PoPs. Rates and hit ratios are
    measured after `warmup` seconds (a cold cache misses everything at first); the per-object
    origin fetch counts cover the whole run."""
    rng = random.Random(seed)
    cum: List[float] = []
    acc = 0.0
    for w in weights:
        acc += w
        cum.append(acc)
    edges = [TTLCache(ttl) for _ in range(pops)]
    mid = TTLCache(ttl)
    origin_per_obj: Dict[int, int] = {}
    t, measured, edge_hits, origin_measured = 0.0, 0, 0, 0
    while True:
        t += rng.expovariate(total_rate)
        if t >= duration:
            break
        counted = t >= warmup
        measured += counted
        obj = min(bisect.bisect_left(cum, rng.random()), len(cum) - 1)
        pop = rng.randrange(pops)
        if edges[pop].get(obj, t):
            edge_hits += counted
            continue
        if shield and mid.get(obj, t):
            continue
        origin_per_obj[obj] = origin_per_obj.get(obj, 0) + 1
        origin_measured += counted
    window = duration - warmup
    return {"requests": measured, "origin_rate": origin_measured / window,
            "edge_hit_ratio": edge_hits / max(measured, 1), "origin_per_obj": origin_per_obj}


def _main() -> None:
    print("TTL cache hit ratio: formula vs simulation (one object, Poisson requests)")
    rng = random.Random(1)
    for rate, ttl in ((0.1, 10.0), (1.0, 10.0), (10.0, 60.0)):
        cache, t = TTLCache(ttl), 0.0
        while t < 20000.0:
            t += rng.expovariate(rate)
            cache.get(0, t)
        sim = cache.hits / (cache.hits + cache.misses)
        print(f"  rate {rate:5.1f}/s TTL {ttl:4.0f} s: formula {ttl_hit_ratio(rate, ttl):.4f}"
              f"  simulated {sim:.4f}")

    weights = zipf_weights(20_000, 0.9)
    print("\n500 req/s over 20,000 Zipf(0.9) objects, TTL 60 s: origin load in req/s")
    print("(formula = exact no-shield rate; sims = 360 s with 120 s warm-up, 120k requests)")
    print(f"  {'PoPs':>5s} {'edge hit':>9s} {'formula':>8s} {'sim':>7s} {'shield sim':>11s} "
          f"{'shield bound':>13s}")
    for pops in (1, 10, 100):
        a = origin_rate_analytic(500.0, weights, pops, 60.0)
        s0 = simulate_cdn(500.0, weights, pops, 60.0, 360.0, False, seed=pops, warmup=120.0)
        s1 = simulate_cdn(500.0, weights, pops, 60.0, 360.0, True, seed=pops, warmup=120.0)
        print(f"  {pops:5d} {100 * a['edge_hit_ratio']:8.1f}% {a['no_shield']:8.1f} "
              f"{s0['origin_rate']:7.1f} {s1['origin_rate']:11.1f} {a['shield_bound']:13.1f}")


if __name__ == "__main__":
    _main()
