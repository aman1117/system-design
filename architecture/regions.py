"""
Multi-region writes: what asynchronous replication costs you, measured.

What it builds:
  - Active-passive with asynchronous replication: each write reaches the passive region
    after a random delay with mean `lag`. If the active region dies and you fail over,
    every write still in flight is gone. Expected loss = write rate x mean lag (the RPO in
    writes), whatever the shape of the delay distribution.
  - Active-active with last-writer-wins (LWW): both regions accept writes to the same key;
    each write reaches the other region after `delay` seconds. Two writes are CONCURRENT if
    neither had seen the other: |t_a - t_b| < delay. LWW keeps the one with the larger
    timestamp and silently drops the other (a lost update).
      expected concurrent pairs per second  = 2 * lam_a * lam_b * delay
      expected lost writes per second       = lam_a (1 - e^{-lam_b d}) + lam_b (1 - e^{-lam_a d})
    (an A write is lost iff some B write lands in the next d seconds, a Poisson event)
  - Single-home per key (each key is written only in its home region): zero conflicts, but a
    user far from the key's home pays the cross-region round trip on every write.

Key idea: asynchronous replication buys local latency with a number you can compute: lost
writes on failover, or silently merged/overwritten writes in active-active.

Run:
    python architecture/regions.py
"""
from __future__ import annotations

import bisect
import math
import random
from typing import List, Tuple


def poisson_times(rate: float, horizon: float, rng: random.Random) -> List[float]:
    out, t = [], 0.0
    while True:
        t += rng.expovariate(rate)
        if t >= horizon:
            return out
        out.append(t)


def failover_loss(rate: float, lag: float, trials: int, seed: int) -> Tuple[float, float]:
    """Mean writes lost and P(at least one lost) when the active region dies at time F.
    Each write needs its own replication delay (exponential, mean `lag`): it is lost iff
    t + delay > F. Expected loss = rate * E[delay] = rate * lag for ANY delay distribution,
    because the integral of P(delay > F - t) over t is E[delay]."""
    rng = random.Random(seed)
    lost_total = any_lost = 0
    window = 12 * lag            # older writes are replicated with probability 1 - e^-12
    for _ in range(trials):
        n = sum(1 for t in poisson_times(rate, window, rng)
                if t + rng.expovariate(1 / lag) > window)
        lost_total += n
        any_lost += n > 0
    return lost_total / trials, any_lost / trials


def lww_sim(rate_a: float, rate_b: float, delay: float, horizon: float,
            seed: int) -> Tuple[int, int]:
    """Count concurrent cross-region pairs and writes silently lost under LWW."""
    rng = random.Random(seed)
    a, b = poisson_times(rate_a, horizon, rng), poisson_times(rate_b, horizon, rng)
    pairs = 0
    for t in a:
        pairs += bisect.bisect_left(b, t + delay) - bisect.bisect_right(b, t - delay)
    lost = sum(1 for t in a if bisect.bisect_left(b, t + delay) > bisect.bisect_right(b, t))
    lost += sum(1 for t in b if bisect.bisect_left(a, t + delay) > bisect.bisect_right(a, t))
    return pairs, lost


def lww_expected(rate_a: float, rate_b: float, delay: float, horizon: float
                 ) -> Tuple[float, float]:
    pairs = 2 * rate_a * rate_b * delay * horizon
    lost = horizon * (rate_a * (1 - math.exp(-rate_b * delay))
                      + rate_b * (1 - math.exp(-rate_a * delay)))
    return pairs, lost


def write_latency(strategy: str, local_ms: float, rtt_ms: float, home_fraction: float) -> float:
    """Expected write latency for a user, given the fraction of their writes whose key is
    homed in their own region."""
    if strategy == "active-passive (user in the passive region)":
        return local_ms + rtt_ms
    if strategy == "active-active (LWW)":
        return local_ms
    return local_ms + (1 - home_fraction) * rtt_ms


def main() -> None:
    print("1. Active-passive failover: writes lost = rate x lag")
    for rate, lag in ((10, 0.1), (100, 0.5), (1000, 0.5)):
        mean, p_any = failover_loss(rate, lag, 400, 1)
        print(f"   {rate:5d} writes/s, mean lag {lag:3.1f} s: expected loss {rate * lag:6.1f},"
              f" measured {mean:6.1f}; P(any loss) {p_any:.3f} (formula "
              f"{1 - math.exp(-rate * lag):.3f})")

    print("\n2. Active-active LWW on ONE hot key (0.5 writes/s per region), 10 hours")
    for delay in (0.05, 0.2, 1.0):
        pairs, lost = lww_sim(0.5, 0.5, delay, 36000, 2)
        e_pairs, e_lost = lww_expected(0.5, 0.5, delay, 36000)
        print(f"   delay {delay * 1000:5.0f} ms: concurrent pairs {pairs:4d} (formula "
              f"{e_pairs:6.1f}), lost writes {lost:4d} (formula {e_lost:6.1f})")

    print("\n3. Write latency for a user in region B, local 5 ms, cross-region RTT 70 ms")
    for s in ("active-passive (user in the passive region)", "active-active (LWW)",
              "single-home per key (90% of keys homed locally)"):
        print(f"   {s:48s} {write_latency(s, 5, 70, 0.9):5.1f} ms")


if __name__ == "__main__":
    main()
