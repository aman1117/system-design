"""
Cache stampedes (thundering herds) and avalanches, simulated: what happens to the database
at the instant a hot key expires, and four ways to stop it.

When a key that serves lambda requests/s expires and recomputing it takes delta seconds,
every request that arrives during those delta seconds also misses. With no protection the
backend receives about 1 + lambda * delta identical queries per expiry (2,000 req/s and a
200 ms query: ~400 copies of the same query, all at once). Protections:

  none            every miss queries the backend                          (the stampede)
  singleflight    the first miss queries; concurrent misses wait for it   (request coalescing,
                  Go's singleflight, Facebook's memcache leases, Instagram's promise cache)
  xfetch          each hit recomputes EARLY with probability exp(-gap / (delta * beta)),
                  gap = time left before expiry (Vattani, Chierichetti & Lowenstein, VLDB 2015)
  swr             stale-while-revalidate: after the soft TTL serve the stale value instantly
                  and refresh once in the background (RFC 5861 for HTTP caches)

An *avalanche* is the many-key version: thousands of keys written at the same moment (a
deploy, a cache flush, a cold start) expire at the same moment. The fix is TTL jitter.

Everything runs on simulated time with seeded Poisson arrivals: no sleeps, deterministic.

Run:
    python caching/stampede.py            one hot key under each strategy, then an avalanche
"""
from __future__ import annotations

import heapq
import math
import random

from workloads import ZipfSampler

STRATEGIES = ["none", "singleflight", "xfetch", "swr"]


class Entry:
    __slots__ = ("expiry", "hard_expiry", "delta")

    def __init__(self, expiry, hard_expiry, delta):
        self.expiry, self.hard_expiry, self.delta = expiry, hard_expiry, delta


class Result:
    def __init__(self):
        self.calls = []            # (start time, key, reason) of every backend query
        self.waits = []            # per request: seconds the client waited (0 for a hit)
        self.refreshes = 0         # completed backend queries that (re)filled the cache
        self.episodes = 0          # refresh episodes: calls started while none was in flight
        self.stale_served = 0
        self.early_leads = []      # xfetch: seconds before expiry of each episode's first call
        self.max_inflight_per_key = 0

    def calls_per_bucket(self, width: float, duration: float) -> list:
        counts = [0] * int(math.ceil(duration / width))
        for t, _, _ in self.calls:
            idx = int(t / width)
            if idx < len(counts):
                counts[idx] += 1
        return counts


def poisson_arrivals(rate: float, duration: float, rng: random.Random) -> list:
    out, t = [], 0.0
    while True:
        t += rng.expovariate(rate)
        if t >= duration:
            return out
        out.append(t)


def simulate(strategy: str, rate: float = 2000.0, ttl: float = 5.0, compute: float = 0.2,
             duration: float = 30.0, n_keys: int = 1, alpha: float = 1.0, jitter: float = 0.0,
             beta: float = 1.0, stale_window: float = 30.0, preload: bool = True,
             seed: int = 0) -> Result:
    """Replay Poisson requests (total `rate`/s, keys Zipf over n_keys) against a TTL cache.

    jitter: each TTL is multiplied by a uniform factor in [1 - jitter, 1 + jitter].
    preload: every key is in the cache at t=0 (written at the same instant: an avalanche
    waiting to happen); otherwise the cache starts cold.
    """
    if strategy not in STRATEGIES:
        raise ValueError(strategy)
    rng = random.Random(seed)
    ttl_rng = random.Random(seed + 1)
    sampler = ZipfSampler(n_keys, alpha, random.Random(seed + 2)) if n_keys > 1 else None
    res = Result()
    cache, inflight, inflight_count = {}, {}, {}

    def new_ttl():
        return ttl * (1.0 + jitter * (2.0 * ttl_rng.random() - 1.0)) if jitter else ttl

    def store(key, now):
        exp = now + new_ttl()
        cache[key] = Entry(exp, exp + stale_window, compute)

    if preload:
        for key in range(n_keys):
            store(key, 0.0)

    events = []                    # completions: (time, seq, key)
    seq = 0

    def start_call(key, now, reason):
        nonlocal seq
        res.calls.append((now, key, reason))
        if not inflight_count.get(key):
            res.episodes += 1
            if reason == "early":
                res.early_leads.append(cache[key].expiry - now)
        done = now + compute
        heapq.heappush(events, (done, seq, key))
        seq += 1
        inflight_count[key] = inflight_count.get(key, 0) + 1
        res.max_inflight_per_key = max(res.max_inflight_per_key, inflight_count[key])
        if strategy in ("singleflight", "swr"):
            inflight[key] = done
        return done

    for now in poisson_arrivals(rate, duration, rng):
        while events and events[0][0] <= now:
            done, _, key = heapq.heappop(events)
            store(key, done)
            res.refreshes += 1
            inflight_count[key] -= 1
            if inflight.get(key) == done:
                del inflight[key]
        key = sampler.draw() if sampler else 0
        e = cache.get(key)
        fresh = e is not None and now < e.expiry
        if strategy == "none":
            res.waits.append(0.0 if fresh else start_call(key, now, "miss") - now)
        elif strategy == "singleflight":
            if fresh:
                res.waits.append(0.0)
            elif key in inflight:
                res.waits.append(inflight[key] - now)
            else:
                res.waits.append(start_call(key, now, "miss") - now)
        elif strategy == "xfetch":
            if fresh:
                gap = e.expiry - now
                if -e.delta * beta * math.log(1.0 - rng.random()) >= gap:
                    res.waits.append(start_call(key, now, "early") - now)   # refresh before expiry
                else:
                    res.waits.append(0.0)
            else:
                res.waits.append(start_call(key, now, "miss") - now)
        else:  # swr
            if fresh:
                res.waits.append(0.0)
            elif e is not None and now < e.hard_expiry:
                res.stale_served += 1
                res.waits.append(0.0)
                if key not in inflight:
                    start_call(key, now, "background")
            elif key in inflight:
                res.waits.append(inflight[key] - now)
            else:
                res.waits.append(start_call(key, now, "miss") - now)
    return res


def expected_none_calls_per_expiry(rate: float, compute: float) -> float:
    """The first miss plus every Poisson arrival during the recompute window."""
    return 1.0 + rate * compute


def expected_xfetch(rate: float, compute: float, beta: float) -> tuple:
    """(mean lead time before expiry of the first early recompute, mean calls per refresh).

    A request at gap g triggers with probability exp(-g / (delta beta)), so triggers form a
    Poisson process of intensity rate * exp(-g / (delta beta)). The gap G of the first one is
    Gumbel: E[G] = delta beta (ln(rate delta beta) + 0.5772). Requests that arrive while it
    recomputes can trigger too: on average e^(1/beta) - 1 of them, so e^(1/beta) calls total.
    """
    db = compute * beta
    return db * (math.log(rate * db) + 0.5772156649), math.exp(1.0 / beta)


def summarize(name: str, res: Result, duration: float) -> str:
    waits = sorted(res.waits)
    blocked = sum(1 for w in waits if w > 0)
    p99 = waits[int(0.99 * (len(waits) - 1))] if waits else 0.0
    return (f"  {name:13s} backend calls {len(res.calls):6,d}  "
            f"episodes {res.episodes:4d}  calls/episode {len(res.calls) / max(1, res.episodes):6.1f}  "
            f"clients blocked {blocked:6,d}  p99 wait {p99 * 1000:6.1f} ms  "
            f"stale served {res.stale_served:5,d}")


def main():
    rate, ttl, compute, duration = 2000.0, 5.0, 0.2, 30.0
    print(f"One hot key: {rate:,.0f} req/s, TTL {ttl:.0f} s, recompute {compute * 1000:.0f} ms, "
          f"{duration:.0f} s simulated")
    print(f"  expected calls per expiry with no protection = 1 + lambda*delta = "
          f"{expected_none_calls_per_expiry(rate, compute):.0f}")
    lead, per = expected_xfetch(rate, compute, 1.0)
    print(f"  XFetch (beta 1) expected lead {lead:.2f} s before expiry, {per:.2f} calls per "
          f"refresh\n")
    for s in STRATEGIES:
        res = simulate(s, rate, ttl, compute, duration, seed=7)
        print(summarize(s, res, duration))
        if s == "xfetch":
            leads = res.early_leads
            print(f"  {'':13s} early recomputations happened {sum(leads) / len(leads):.2f} s "
                  f"before expiry on average ({len(leads)} of them)")
            long = simulate(s, rate, ttl, compute, 300.0, seed=7)
            print(f"  {'':13s} only {res.episodes} refresh episodes: noisy. Over 300 s: "
                  f"{len(long.calls) / long.episodes:.2f} calls per episode ({long.episodes} "
                  f"episodes) vs e^(1/beta) = {per:.2f}")

    print("\nAvalanche: 2,000 keys (Zipf 0.8), 20,000 req/s, TTL 20 s, singleflight per key, "
          "60 s simulated")
    for label, kw in (("cold start", dict(preload=False)),
                      ("preloaded, no jitter", dict(preload=True)),
                      ("preloaded, +-20% jitter", dict(preload=True, jitter=0.2))):
        res = simulate("singleflight", rate=20_000, ttl=20.0, compute=0.05, duration=60.0,
                       n_keys=2000, alpha=0.8, seed=11, **kw)
        b = res.calls_per_bucket(0.1, 60.0)
        peak = max(b)
        print(f"  {label:24s} backend calls {len(res.calls):5,d}  peak {peak * 10:6,d} QPS "
              f"(at t = {b.index(peak) / 10:4.1f} s)  peak after t=10 s "
              f"{max(b[100:]) * 10:6,d} QPS")


if __name__ == "__main__":
    main()
