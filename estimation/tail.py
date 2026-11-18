"""
Tail latency: percentiles, fan-out amplification and hedged requests ("The Tail at Scale").

What it builds:
  - leaf latency models: a lognormal body plus a rare slow mode (GC pause, compaction, a noisy
    neighbour), with exact quantiles where a closed form exists;
  - fan-out: a request waits for ALL n leaves, so its latency is the max of n samples.
    P(at least one slow leaf) = 1 - (1 - p)^n, and the q-quantile of the max is the
    q^(1/n)-quantile of one leaf (p99 of a 100-way fan-out = p99.99 of a leaf);
  - hedged requests: if the first copy hasn't answered after delay d, send a second copy to
    another replica and take whichever finishes first. Cheap model (independent copies) and a
    cluster model with real queues, where the extra load of hedging feeds back into latency:
    near saturation, hedges slow the servers, which triggers more hedges (a hedge storm): the
    effective load rho_eff = util x (1 + hedges per request) exceeds 1, there is no steady state
    and every percentile grows with the length of the run, unless a hedge budget caps them;
  - the negative control used by the check: estimating p99 from the mean.

Run:
    python estimation/tail.py
"""
from __future__ import annotations

import heapq
import math
import random
from statistics import NormalDist

from queue_sim import Dist, lognormal, percentile


class Leaf:
    """Latency of one backend call (ms): lognormal body; with probability p_slow, a slow mode."""

    def __init__(self, mean: float = 10.0, cv: float = 0.5, p_slow: float = 0.01,
                 slow_mean: float = 1000.0):
        self.body = lognormal(mean, cv)
        self.slow = lognormal(slow_mean, 0.3)
        self.p_slow = p_slow

    def sample(self, rng: random.Random) -> float:
        if self.p_slow and rng.random() < self.p_slow:
            return self.slow.sample(rng)
        return self.body.sample(rng)

    @property
    def mean(self) -> float:
        return (1 - self.p_slow) * self.body.mean + self.p_slow * self.slow.mean


def lognormal_quantile(d: Dist, q: float) -> float:
    return math.exp(d.mu + d.sigma * NormalDist().inv_cdf(q))


def p_any_slow(p: float, n: int) -> float:
    """Probability that at least one of n independent leaves is slow."""
    return 1 - (1 - p) ** n


def fanout_quantile(leaf_quantile, n: int, q: float) -> float:
    """q-quantile of max(L_1..L_n) for n iid leaves, given the leaf's quantile function F^-1.
    P(max <= x) = F(x)^n = q  =>  x = F^-1(q^(1/n)): returns a latency in the leaf's units.
    Exact for independent leaves only (no shared slow cause); n = 1 must return F^-1(q).
    Graded by README section 9.2 and the check line "p99 of max over n leaves == leaf
    quantile at 0.99^(1/n)" (compared with fanout_sim over 4,000 trials)."""
    return leaf_quantile(q ** (1 / n))


def fanout_sim(leaf, n: int, trials: int, seed: int):
    rng = random.Random(seed)
    return [max(leaf.sample(rng) for _ in range(n)) for _ in range(trials)]


def hedged_sim(leaf, delay: float, trials: int, seed: int):
    """Independent-copies model: latency = min(L1, delay + L2). Returns (latencies, extra load)."""
    rng = random.Random(seed)
    out, hedges = [], 0
    for _ in range(trials):
        first = leaf.sample(rng)
        if first > delay:
            hedges += 1
            first = min(first, delay + leaf.sample(rng))
        out.append(first)
    return out, hedges / trials


def cluster_sim(n_servers: int, util: float, service: Dist, n_requests: int, seed: int,
                hedge_delay=None, budget=None, warmup: float = 0.05, windows: int = 0):
    """N FCFS servers, Poisson arrivals at `util` of total capacity, each request sent to a random
    server. With hedging, a copy goes to a different random server if the first copy has not
    finished `hedge_delay` after arrival. Copies are NOT cancelled, so hedges add real load.
    `budget` caps hedges at that fraction of requests seen so far (a token-bucket-style hedge budget).
    Events are processed in time order, so assigning a copy to a server is exact FCFS.

    The offered load including hedges is rho_eff = util * (1 + extra). If rho_eff > 1 there is no
    steady state: the backlog, and every percentile, grows with the length of the run. With
    `windows` = k > 0 the result also holds, per k equal slices of the arrivals, the mean latency,
    the hedge fraction and rho_eff, so you can watch the backlog grow inside one run. out["rho_eff"]
    is the run average; a storm that starts mid-run shows up fully only in window_rho_eff[-1]."""
    rng = random.Random(seed)
    lam = util * n_servers / service.mean
    free = [0.0] * n_servers
    events, t = [], 0.0
    for i in range(n_requests):
        t += rng.expovariate(lam)
        events.append((t, 0, i))
    heapq.heapify(events)
    arrival, first_server, done = [0.0] * n_requests, [0] * n_requests, [0.0] * n_requests
    hedged = [False] * n_requests
    hedges = 0

    def assign(server, now):
        start = max(now, free[server])
        free[server] = start + service.sample(rng)
        return free[server]

    while events:
        now, kind, i = heapq.heappop(events)
        if kind == 0:
            arrival[i] = now
            first_server[i] = rng.randrange(n_servers)
            done[i] = assign(first_server[i], now)
            if hedge_delay is not None and done[i] > now + hedge_delay:
                heapq.heappush(events, (now + hedge_delay, 1, i))
        else:
            if budget is not None and hedges >= budget * (i + 1):
                continue
            other = rng.randrange(n_servers - 1)
            other += other >= first_server[i]
            hedges += 1
            hedged[i] = True
            done[i] = min(done[i], assign(other, now))
    skip = int(n_requests * warmup)
    lat = sorted(d - a for d, a in zip(done[skip:], arrival[skip:]))
    out = {"p50": percentile(lat, 50), "p95": percentile(lat, 95), "p99": percentile(lat, 99),
           "p999": percentile(lat, 99.9), "mean": sum(lat) / len(lat),
           "extra": hedges / n_requests, "rho_eff": util * (1 + hedges / n_requests)}
    if windows:
        size = n_requests // windows
        out["window_end_s"], out["window_mean"], out["window_rho_eff"] = [], [], []
        for w in range(windows):
            lo, hi = w * size, (w + 1) * size
            out["window_end_s"].append(arrival[hi - 1] / 1000)
            out["window_mean"].append(sum(done[j] - arrival[j] for j in range(lo, hi)) / size)
            out["window_rho_eff"].append(util * (1 + sum(hedged[lo:hi]) / size))
    return out


def naive_p99_from_mean(samples) -> float:
    """What a capacity plan built on averages implicitly assumes: 'p99 ~ the mean'."""
    return sum(samples) / len(samples)


def normal_p99(samples) -> float:
    """Slightly less naive: assume a normal distribution, p99 = mean + 2.33 sigma."""
    m = sum(samples) / len(samples)
    sd = math.sqrt(sum((x - m) ** 2 for x in samples) / (len(samples) - 1))
    return m + NormalDist().inv_cdf(0.99) * sd


def main() -> None:
    leaf = Leaf(p_slow=0.01)
    print("1. Fan-out: each leaf is slow (~1 s) with p = 1%, otherwise ~10 ms")
    print("   leaves   P(>=1 slow) formula   simulated   p50 (ms)   p99 (ms)")
    for n in (1, 10, 50, 100, 500):
        lat = sorted(fanout_sim(leaf, n, 4_000, seed=n))
        sim = sum(1 for x in lat if x > 300) / len(lat)
        print(f"   {n:5d}     {p_any_slow(0.01, n):8.1%}          {sim:8.1%}   "
              f"{percentile(lat, 50):8.0f}   {percentile(lat, 99):8.0f}")

    print("\n2. Quantile of the max: p99 of an n-way fan-out = leaf quantile at 0.99^(1/n)")
    body = lognormal(10.0, 0.5)
    for n in (1, 10, 100):
        q = fanout_quantile(lambda p: lognormal_quantile(body, p), n, 0.99)
        print(f"   n = {n:3d}: leaf quantile {100 * 0.99 ** (1 / n):.4f}%  ->  p99 = {q:5.1f} ms")

    print("\n3. Hedged requests (independent copies), leaf with 2% slow mode")
    leaf2 = Leaf(p_slow=0.02)
    base = sorted(hedged_sim(leaf2, float("inf"), 100_000, 7)[0])
    print(f"   no hedge:            p99 {percentile(base, 99):7.1f} ms   "
          f"p99.9 {percentile(base, 99.9):7.1f} ms")
    for pct in (90, 95, 99):
        d = percentile(base, pct)
        lat, extra = hedged_sim(leaf2, d, 100_000, 7)
        lat.sort()
        print(f"   hedge at p{pct} ({d:5.1f} ms): p99 {percentile(lat, 99):7.1f} ms   "
              f"p99.9 {percentile(lat, 99.9):7.1f} ms   extra requests {extra:.1%}")

    print("\n4. Hedging in a cluster with queues (20 servers, lognormal service cv = 2, E[S] = 1 ms)")
    print("   hedge delay = the no-hedge p95 at that load; 'budget' caps hedges at 5% of requests;")
    print("   rho_eff = utilization x (1 + hedges per request), measured on the last tenth of the run")
    svc = lognormal(1.0, 2.0)
    for util in (0.3, 0.5, 0.7, 0.75, 0.85):
        b = cluster_sim(20, util, svc, 60_000, seed=3)
        h = cluster_sim(20, util, svc, 60_000, seed=3, hedge_delay=b["p95"], windows=10)
        g = cluster_sim(20, util, svc, 60_000, seed=3, hedge_delay=b["p95"], budget=0.05)
        late = h["window_rho_eff"][-1]
        hedged = (f"{h['p99']:7.1f} ms" if late < 1 else
                  f"unbounded (p99 {h['p99']:,.0f} ms and growing)")
        print(f"   util {util:.0%}: p99 {b['p99']:5.1f} ms | hedged {hedged} "
              f"(extra load (whole run) +{h['extra']:.0%}, rho_eff (last tenth) {late:.2f}) | "
              f"hedged + budget {g['p99']:5.1f} ms (+{g['extra']:.0%})")
    print("   Where it tips: 5 seeds x 100,000 requests per load, hedge at the no-hedge p95 of a")
    print("   40k-request run (seed 1), no budget; a run tips when rho_eff (last tenth) > 1")
    for util in (0.65, 0.7, 0.75):
        d = cluster_sim(20, util, svc, 40_000, seed=1)["p95"]
        last = [cluster_sim(20, util, svc, 100_000, seed=s, hedge_delay=d,
                            windows=10)["window_rho_eff"][-1] for s in range(1, 6)]
        print(f"   util {util:.0%}: {sum(r > 1 for r in last)} of 5 seeds tip; rho_eff (last tenth) "
              + ", ".join(f"{r:.2f}" for r in last))

    print("\n5. The hedge storm has no steady state: util 85%, hedge at a fixed 43.6 ms (the no-hedge")
    print("   p95 of a 60k-request run), no budget. Longer run = bigger backlog = higher p99")
    for n in (20_000, 60_000, 120_000, 240_000):
        h = cluster_sim(20, 0.85, svc, n, seed=3, hedge_delay=43.6)
        g = cluster_sim(20, 0.85, svc, n, seed=3, hedge_delay=43.6, budget=0.05)
        print(f"   {n:>7,} requests ({n / 17_000:4.1f} s simulated): p99 {h['p99']:7,.0f} ms, "
              f"run-average rho_eff {h['rho_eff']:.2f} | with budget p99 {g['p99']:5.1f} ms, "
              f"run-average rho_eff {g['rho_eff']:.2f}")

    print("\n6. Negative control: estimating p99 from averages (leaf with 2% slow mode)")
    s = base
    print(f"   true p99 {percentile(s, 99):.0f} ms; 'p99 ~ mean' says {naive_p99_from_mean(s):.0f} ms;"
          f" normal approximation says {normal_p99(s):.0f} ms")


if __name__ == "__main__":
    main()
