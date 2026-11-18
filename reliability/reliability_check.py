"""
Correctness checks for everything in reliability/: each limiter against a brute-force window
count or a closed-form invariant, each resilience pattern against its promise, and the
metastable and shuffle-sharding simulations against their formulas, over seeded random trials.

  1. token bucket == leaky bucket (meter) == GCRA, decision for decision, in exact arithmetic
  2. token bucket invariant: any interval of length d admits <= burst + rate * d (all pairs)
  3. sliding log == brute-force reference; never more than N in any window
  4. fixed window: <= N per aligned window, but 2N in a sliding window (negative control)
  5. sliding window counter: within its documented bound N + prev * f; small error vs exact on
     bursty traffic, but ~2N on an adversarial ramp
  6. leaky bucket queue: output spaced >= 1/rate, queue <= capacity, delay <= capacity/rate
  7. distributed limiting: central is exact; local sync overshoots more as sync slows
  8. backoff formulas stay in range; jitter de-synchronises retries (no jitter = control)
  9. retry budgets cap amplification: k^depth without, within (1 + ratio) per layer with
 10. retry math: 1 - p^k and (1 - p^k)/(1 - p) vs Monte Carlo
 11. circuit breaker: exact transitions on a scripted sequence; calls saved in an outage
 12. bulkhead and adaptive throttling (Google SRE: backend sees ~K x accepted)
 13. hedged requests: hedging at the p95 costs ~5% extra load and cuts the p99
 14. metastable failure: stuck without mitigation, recovers with each mitigation
 15. shuffle sharding: overlap distribution == hypergeometric; blast radius == formulas
 16. graceful shutdown: refusals == rate x propagation delay; lame duck fails nothing; abrupt
     kill, a too-short preStop and a too-short grace period FAIL
 17. fair queueing: DRR's service gap <= quantum + 2 max cost (brute force over intervals);
     max-min fair against a flooder; weights respected; a shared FIFO starves (control)

Run:
    python reliability/reliability_check.py
"""
from __future__ import annotations

import random
import time
from fractions import Fraction
from math import comb

from draining import POLICIES, pre_stop_sweep, rolling_deploy
from fair_queue import (NOISY, DRRQueue, FifoQueue, max_unfairness, service_trace,
                        simulate_tenants)
from metastable import goodput_curve, recovered, simulate
from rate_limiters import (GCRA, FixedWindow, LeakyBucketMeter, LeakyBucketQueue, SlidingLog,
                           SlidingWindowCounter, TokenBucket, boundary_attack, bursty_trace,
                           max_in_window, poisson_trace, ramp_attack, run, simulate_distributed)
from resilience import (CLOSED, HALF_OPEN, OPEN, CircuitBreaker, backoff, percentile, retry_math,
                        simulate_breaker, simulate_bulkhead, simulate_contention,
                        simulate_hedging, simulate_throttle, stack_amplification)
from shuffle_sharding import overlap_histogram, overlap_pmf, simulate as shard_sim

RESULTS = []


def report(name, ok, detail=""):
    RESULTS.append(ok)
    print(f"  {'OK  ' if ok else 'FAIL'} {name}" + (f"  ({detail})" if detail else ""))


def random_trace(rng, n=300, exact=False):
    """Sorted arrival times with bursts and gaps; Fractions (exact) or floats."""
    times, t = [], 0
    for _ in range(n):
        t += rng.choice([0, 0, 1, 1, 2, 5, 20, 80, 300])
        times.append(Fraction(t, 1000) if exact else t / 1000)
    return times


def brute_max_window(admitted, window):
    """Brute force: for every admitted t, count admitted in (t - W, t]."""
    return max((sum(1 for u in admitted if t - window < u <= t) for t in admitted), default=0)


def check_token_family():
    print("\n1. Token bucket == leaky bucket (meter) == GCRA (exact arithmetic with Fractions)")
    rng = random.Random(1)
    same, total = 0, 0
    for _ in range(40):
        rate = Fraction(rng.randint(1, 50), rng.randint(1, 5))
        burst = rng.randint(1, 10)
        trace = random_trace(rng, exact=True)
        tb, lm, g = TokenBucket(rate, burst), LeakyBucketMeter(rate, burst), GCRA(rate, burst)
        a = [tb.allow(t) for t in trace]
        b = [lm.allow(t) for t in trace]
        c = [g.allow(t) for t in trace]
        total += len(trace)
        same += sum(1 for x, y, z in zip(a, b, c) if x == y == z)
    report("identical decisions on 40 random traces", same == total,
           f"{same:,}/{total:,} decisions agree")


def check_token_invariant():
    print("\n2. Token bucket invariant: admitted in [t_i, t_j] <= burst + rate * (t_j - t_i)")
    rng = random.Random(2)
    worst, ok = 0.0, True
    for _ in range(30):
        rate, burst = rng.uniform(5, 100), rng.randint(1, 20)
        adm = run(TokenBucket(rate, burst), random_trace(rng))
        for i in range(len(adm)):
            for j in range(i, len(adm)):
                bound = burst + rate * (adm[j] - adm[i])
                worst = max(worst, (j - i + 1) / bound)
                ok &= j - i + 1 <= bound + 1e-9
    report("holds for every pair of admitted requests, 30 traces", ok,
           f"tightest interval uses {worst:.3f} of the bound")
    adm = run(TokenBucket(100, 100), poisson_trace(200, 30.0, random.Random(3)))
    m = max_in_window(adm, 1.0)
    report("so a sliding 1-s window can see up to burst + rate*1 = 2N", 100 < m <= 200,
           f"limit 100/s, burst 100: max {m} in one second")


def check_sliding_log():
    print("\n3. Sliding log: exact")
    rng = random.Random(4)
    ok_ref, ok_max = True, True
    for _ in range(30):
        n, w = rng.randint(1, 15), rng.choice([0.05, 0.1, 0.5])
        trace = random_trace(rng)
        got = run(SlidingLog(n, w), trace)
        ref = []
        for t in trace:
            if sum(1 for u in ref if u > t - w) < n:
                ref.append(t)
        ok_ref &= got == ref
        brute = brute_max_window(got, w)
        ok_max &= brute <= n and max_in_window(got, w) == brute
    report("decisions == brute-force reference; never more than N in any window", ok_ref and ok_max,
           "30 traces; two-pointer window count == brute force")


def check_fixed_window():
    print("\n4. Fixed window: per-window limit holds, sliding windows see 2N")
    rng = random.Random(5)
    ok = True
    for _ in range(30):
        n, w = rng.randint(1, 15), rng.choice([0.05, 0.1, 0.5])
        adm = run(FixedWindow(n, w), random_trace(rng))
        counts = {}
        for t in adm:
            counts[int(t // w)] = counts.get(int(t // w), 0) + 1
        ok &= max(counts.values()) <= n
    report("<= N in every aligned window, 30 traces", ok)
    adm = run(FixedWindow(100, 1.0), boundary_attack(100, 1.0))
    m = max_in_window(adm, 1.0)
    report("negative control: boundary attack admits 2N within 2 ms", m == 200,
           f"limit 100, max {m} in a sliding 1-s window")


def check_sliding_counter():
    print("\n5. Sliding window counter: bounded error")
    rng = random.Random(6)
    ok, worst = True, 0.0
    for _ in range(30):
        n, w = rng.randint(2, 20), rng.choice([0.05, 0.1, 0.5])
        lim = SlidingWindowCounter(n, w)
        adm = []
        for t in random_trace(rng):
            if lim.allow(t):
                adm.append(t)
                f = (t - int(t // w) * w) / w
                count = sum(1 for u in adm if u > t - w)
                ok &= count <= n + lim.prev * f + 1e-9
                worst = max(worst, count / n)
    report("every admitted request: count in (t-W, t] <= N + prev * f", ok,
           f"worst window {worst:.2f} x N")
    m = max_in_window(run(SlidingWindowCounter(100, 1.0), boundary_attack(100, 1.0)), 1.0)
    report("boundary attack: holds the line where fixed window doubled", m <= 100, f"max {m}")
    trace = bursty_trace(60, 30.0, random.Random(1))
    exact = set(run(SlidingLog(100, 1.0), trace))
    got = set(run(SlidingWindowCounter(100, 1.0), trace))
    wrong = len(exact ^ got) / len(trace)
    report("bursty trace: decisions differ from exact log on < 5% of requests", wrong < 0.05,
           f"{wrong * 100:.2f}% of {len(trace):,}")
    lim, adm, bound_ok = SlidingWindowCounter(100, 1.0), [], True
    for t in ramp_attack(100, 1.0):
        if lim.allow(t):
            adm.append(t)
            f = t - int(t)
            bound_ok &= sum(1 for u in adm if u > t - 1.0) <= 100 + lim.prev * f + 1e-9
    m = max_in_window(adm, 1.0)
    report("ramp attack: within N + prev * f, but that bound is ~2N, not 'small'",
           bound_ok and 150 < m <= 200, f"max {m} in a 1-s window = {m / 100:.2f} x N")


def check_leaky_queue():
    print("\n6. Leaky bucket as a queue (shaper)")
    rng = random.Random(7)
    ok_space, ok_delay = True, True
    for _ in range(30):
        rate, cap = rng.uniform(5, 100), rng.randint(1, 20)
        q = LeakyBucketQueue(rate, cap)
        out = []
        for t in random_trace(rng):
            leave = q.offer(t)
            if leave is not None:
                out.append(leave)
                ok_delay &= leave - t <= cap / rate + 1e-9
        ok_space &= all(b - a >= 1 / rate - 1e-9 for a, b in zip(out, out[1:]))
    report("departures spaced >= 1/rate and queueing delay <= capacity / rate",
           ok_space and ok_delay, "30 traces")


def check_distributed():
    print("\n7. Distributed limiting: 10 nodes, limit 100 req/s, demand 300 req/s")
    adm, rt = simulate_distributed("central", 10, 100, 300, 30.0, random.Random(7))
    report("central counter is exact", max(adm) == 100, f"max {max(adm)}/s, {rt:,} round trips")
    over = []
    for s in (0.01, 0.1, 0.5):
        a, _ = simulate_distributed("sync", 10, 100, 300, 30.0, random.Random(7), sync=s)
        over.append(sum(a) / len(a) / 100)
    report("local + sync overshoots more as the sync interval grows", over[0] < over[1] < over[2],
           " / ".join(f"S={s}: {o:.2f}x" for s, o in zip((0.01, 0.1, 0.5), over)))
    a, _ = simulate_distributed("split", 10, 100, 150, 30.0, random.Random(7), skew=0.5)
    report("static split under-admits when traffic is skewed", sum(a) / len(a) < 85,
           f"{sum(a) / len(a):.1f}/s admitted of a 100/s limit")


def check_backoff():
    print("\n8. Backoff and jitter")
    rng = random.Random(8)
    ok, prev = True, None
    for attempt in range(1, 2000):
        a = attempt % 12 + 1
        exp = min(10.0, 0.01 * 2 ** a)
        ok &= 0 <= backoff("full", a, 0.01, 10.0, rng) <= exp
        ok &= exp / 2 <= backoff("equal", a, 0.01, 10.0, rng) <= exp
        d = backoff("decorrelated", a, 0.01, 10.0, rng, prev)
        ok &= 0.01 <= d <= min(10.0, 3 * (prev or 0.01))
        prev = d
    report("full in [0, exp], equal in [exp/2, exp], decorrelated in [base, 3*prev]", ok)
    plain = simulate_contention("exponential")
    full = simulate_contention("full")
    report("control: exponential backoff without jitter keeps retries synchronised",
           plain["peak_retry"] >= 80, f"peak {plain['peak_retry']} retries in one 10-ms slot")
    report("full jitter cuts the peak and the total work",
           full["peak_retry"] * 2 < plain["peak_retry"] and full["calls"] * 2 < plain["calls"],
           f"peak {plain['peak_retry']} -> {full['peak_retry']}, calls {plain['calls']} -> "
           f"{full['calls']}, done {plain['done_at']:.1f} s -> {full['done_at']:.2f} s")


def check_retry_budget():
    print("\n9. Retry amplification and budgets (deepest layer always fails, 3 attempts)")
    exact = all(stack_amplification(d, 3, requests=50) == 3 ** d for d in range(1, 6))
    report("no budget: load on the deepest layer == 3^depth", exact, "3^5 = 243x at depth 5")
    ok, detail = True, []
    for depth in (1, 3, 5):
        got = stack_amplification(depth, 3, ratio=0.1)
        bound = 1000.0
        for _ in range(depth):
            bound = bound * 1.1 + 10
        ok &= got <= bound / 1000 + 1e-9
        detail.append(f"depth {depth}: {got:.3f}x <= {bound / 1000:.3f}x")
    report("10% budget: each layer forwards <= 1.1x + 10 initial tokens", ok, ", ".join(detail))


def check_retry_math():
    print("\n10. Retries vs independent failures: closed form vs Monte Carlo")
    rng = random.Random(10)
    ok, detail = True, []
    for p, k in ((0.1, 3), (0.5, 2), (0.3, 4)):
        n, succ, load = 40000, 0, 0
        for _ in range(n):
            for _ in range(k):
                load += 1
                if rng.random() >= p:
                    succ += 1
                    break
        s, l = retry_math(p, k)
        ok &= abs(succ / n - s) < 0.01 and abs(load / n - l) < 0.02
        detail.append(f"p={p},k={k}: {succ / n:.4f} vs {s:.4f}, {load / n:.3f}x vs {l:.3f}x")
    report("success 1-p^k and load (1-p^k)/(1-p)", ok, "; ".join(detail))


def check_breaker():
    print("\n11. Circuit breaker")
    cb = CircuitBreaker(window=10, min_calls=5, failure_rate=0.5, open_for=5.0, probes=2)
    for t in range(5):
        cb.allow(t)
        cb.record(t, True)
    for t in range(5, 10):
        cb.allow(t)
        cb.record(t, False)
    script = [cb.allow(10), cb.allow(13.9), cb.allow(14.5), cb.allow(14.6), cb.allow(14.7)]
    cb.record(14.8, False)
    script += [cb.allow(19.0), cb.allow(20.0)]
    cb.record(20.1, True)
    script.append(cb.allow(20.2))
    cb.record(20.3, True)
    script.append(cb.allow(20.4))
    expected = [(9, CLOSED, OPEN), (14.5, OPEN, HALF_OPEN), (14.8, HALF_OPEN, OPEN),
                (20.0, OPEN, HALF_OPEN), (20.3, HALF_OPEN, CLOSED)]
    report("transitions on a scripted sequence", cb.transitions == expected,
           " -> ".join(f"{b}@{t}" for t, _, b in cb.transitions))
    report("allow() answers: fail fast while open, limited probes while half-open",
           script == [False, False, True, True, False, False, True, True, True], str(script))
    off, on = simulate_breaker(False), simulate_breaker(True)
    a, b = sum(off["sent"][20:50]), sum(on["sent"][20:50])
    report("30-s outage: breaker stops hammering the dead dependency", b * 10 < a,
           f"{a:,} calls without, {b} with; thread-seconds {sum(off['busy'][20:50]):.0f} -> "
           f"{sum(on['busy'][20:50]):.0f}")


def check_isolation():
    print("\n12. Bulkheads and adaptive throttling")
    shared, isolated = simulate_bulkhead(None), simulate_bulkhead(10)
    report("negative control: without a bulkhead the sick dependency starves the healthy one",
           shared["A"] < 0.8, f"healthy endpoint success {shared['A']:.3f}")
    report("bulkhead of 10 threads for the sick dependency isolates it",
           isolated["A"] > 0.999, f"healthy endpoint success {isolated['A']:.3f}")
    plain, k2 = simulate_throttle(None), simulate_throttle(2.0)
    ratio = k2["received"] / k2["accepted"]
    report("adaptive throttling K=2: backend receives ~2x what it accepts", 1.8 < ratio < 2.2,
           f"{plain['received']:.0f}/s -> {k2['received']:.0f}/s received, ratio {ratio:.2f}")


def check_hedging():
    print("\n13. Hedged requests")
    base, _ = simulate_hedging(None)
    p95 = percentile(base, 95)
    lat, extra = simulate_hedging(p95)
    report("hedging at the p95 sends ~5% extra requests", 0.045 < extra < 0.055,
           f"{extra * 100:.1f}% extra")
    b99, h99 = percentile(base, 99), percentile(lat, 99)
    report("and cuts the p99 by > 5x, p50 unchanged",
           h99 * 5 < b99 and abs(percentile(lat, 50) - percentile(base, 50)) < 1e-3,
           f"p99 {b99 * 1000:.0f} ms -> {h99 * 1000:.1f} ms")


def check_metastable():
    print("\n14. Metastable failure (trigger: capacity 40% for 10 s, then back to 100%)")
    stuck = simulate("none")
    report("no mitigation: overload persists after the trigger is gone",
           recovered(stuck) < 0.1, f"goodput in the last 30 s = {recovered(stuck):.0%} of demand,"
           f" queue {stuck['queue'][-1]:,.0f}")
    rec = {m: recovered(simulate(m)) for m in ("no_retries", "budget", "shed", "lifo")}
    report("no retries / retry budget / load shedding / adaptive LIFO: each recovers",
           all(r > 0.9 for r in rec.values()),
           "goodput in the last 30 s: " + ", ".join(f"{m} {r:.0%}" for m, r in rec.items()))
    plain, shed = goodput_curve([150], "none", duration=25.0)[0], \
        goodput_curve([150], "shed", duration=25.0)[0]
    report("congestion collapse at 1.5x capacity: FIFO goodput ~0, shedding keeps ~capacity",
           plain < 10 and shed > 80, f"{plain:.1f} vs {shed:.1f} req/s (capacity 100)")


def check_shuffle():
    print("\n15. Shuffle sharding")
    ok, worst = True, 0.0
    for n, k in ((8, 2), (20, 4), (50, 5)):
        emp = overlap_histogram(n, k, 30000, seed=n)
        diff = max(abs(a - b) for a, b in zip(emp, overlap_pmf(n, k)))
        worst = max(worst, diff)
        ok &= diff < 0.01
    report("overlap of two shards == hypergeometric C(k,m)C(n-k,k-m)/C(n,k)", ok,
           f"max |simulated - formula| = {worst:.4f}")
    down, _ = shard_sim("shuffle", 8, 2, customers=2000, trials=40)
    report("n=8, k=2: fraction of customers fully down == 1/C(8,2) = 1/28",
           abs(down - 1 / 28) < 0.004, f"{down:.4f} vs {1 / 28:.4f}")
    cells, _ = shard_sim("cells", 100, 5)
    sh_down, sh_deg = shard_sim("shuffle", 100, 5)
    deg = 1 - comb(95, 5) / comb(100, 5)
    report("n=100, k=5: cells lose k/n, shuffle loses ~nobody, degrades 1-C(95,5)/C(100,5)",
           abs(cells - 0.05) < 0.01 and sh_down == 0 and abs(sh_deg - deg) < 0.01,
           f"cells {cells:.3f}, shuffle down {sh_down}, degraded {sh_deg:.3f} vs {deg:.3f}")


def check_draining():
    print("\n16. Graceful shutdown during a rolling deploy (LB learns 1-3 s late)")
    runs = {name: [rolling_deploy(pol, seed=s) for s in range(5)] for name, pol in POLICIES}
    tot = lambda name, key: sum(r[key] for r in runs[name])
    conserved = all(r["served"] + r["refused"] + r["killed"] == r["total"]
                    for rs in runs.values() for r in rs)
    exp = tot("drain only", "expected_refused")
    got = tot("drain only", "refused")
    report("drain only: refusals == rate share x propagation delay; nothing killed",
           conserved and abs(got - exp) / exp < 0.1 and tot("drain only", "killed") == 0,
           f"{got} refused vs {exp:.0f} expected over 5 deploys")
    report("negative control: kill on SIGTERM fails in-flight AND newly routed requests",
           tot("kill on SIGTERM", "killed") > 0 and tot("kill on SIGTERM", "refused") > 0,
           f"{tot('kill on SIGTERM', 'killed')} killed + {tot('kill on SIGTERM', 'refused')} "
           f"refused over 5 deploys")
    report("LB retry of refused connections (never started) rescues drain-only",
           tot("drain + LB retries refused", "failed") == 0,
           f"{tot('drain + LB retries refused', 'retried')} retried, 0 failed")
    report("lame duck (preStop 5 s >= propagation, grace 30 s): zero failed requests",
           tot("lame duck, preStop 5 s", "failed") == 0,
           f"{tot('lame duck, preStop 5 s', 'total'):,} requests over 5 deploys")
    report("negative control: preStop shorter than propagation, or grace too short, fails",
           tot("lame duck, preStop 1 s", "refused") > 0
           and tot("lame duck, grace 6 s", "killed") > 0,
           f"preStop 1 s: {tot('lame duck, preStop 1 s', 'refused')} refused; grace 6 s: "
           f"{tot('lame duck, grace 6 s', 'killed')} long requests killed")
    sweep = pre_stop_sweep([0.0, 1.0, 2.0, 3.0, 4.0], (1.0, 3.0))
    report("failures fall monotonically with preStop and hit 0 at the max propagation (3 s)",
           all(a >= b for a, b in zip(sweep, sweep[1:])) and sweep[3] == 0 == sweep[4],
           "failed per deploy at preStop 0-4 s: " + ", ".join(f"{v:.0f}" for v in sweep))


def check_fair_queueing():
    print("\n17. Per-tenant fair queueing (deficit round robin) vs a shared FIFO")
    rng = random.Random(17)
    worst, bound_ok, pairs = 0.0, True, 0
    for trial in range(40):
        weights = {t: float(rng.choice((1, 2, 3))) for t in "abc"}
        mix = "".join(t * rng.randint(1, 4) for t in "abc")       # skewed arrival shares
        arrivals = [(rng.choice(mix), float(rng.randint(1, 3))) for _ in range(900)]
        trace = service_trace(DRRQueue(3.0, weights), arrivals, 600, random.Random(trial))
        for a, b in (("a", "b"), ("a", "c"), ("b", "c")):
            gap = max_unfairness(trace, a, b, weights[a], weights[b])
            worst = max(worst, gap)
            bound_ok &= gap <= 3.0 + 2 * 3.0
            pairs += 1
    report("DRR: weighted service gap of two backlogged tenants <= quantum + 2 x max cost",
           bound_ok, f"worst {worst:.1f} vs bound 9 over {pairs} tenant pairs in 40 random "
           f"traces (brute force over every interval)")
    fifo = service_trace(FifoQueue(), [(rng.choice("aaab"), float(rng.randint(1, 3)))
                                       for _ in range(900)], 600, random.Random(1))
    gap = max_unfairness(fifo, "a", "b")
    report("negative control: a shared FIFO's gap grows with the arrival skew", gap > 9,
           f"{gap:.0f} units with a sending 3x as much as b")
    drr, fifo_res = simulate_tenants("drr", NOISY), simulate_tenants("fifo", NOISY)
    small = ("a", "b", "c")
    drr_share = min(drr[t]["served"] / drr[t]["offered"] for t in small)
    fifo_share = max(fifo_res[t]["served"] / fifo_res[t]["offered"] for t in small)
    flooder = drr["flooder"]["served"]
    fair = 100.0 - sum(drr[t]["offered"] for t in small)
    report("DRR: max-min fair, quiet tenants get all they ask while a flooder sends 400/s",
           drr_share > 0.99 and abs(flooder - fair) / fair < 0.05,
           f"quiet tenants served >= {drr_share:.0%}, p99 <= "
           f"{max(drr[t]['p99'] for t in small) * 1000:.0f} ms; flooder {flooder:.1f}/s vs "
           f"{fair:.1f} left over")
    report("negative control: a shared FIFO lets the flooder starve the quiet tenants",
           fifo_share < 0.3, f"quiet tenants served <= {fifo_share:.0%} of demand, p99 "
           f"{max(fifo_res[t]['p99'] for t in small) * 1000:.0f} ms")
    w = {"a": 1.0, "b": 1.0, "c": 2.0, "d": 4.0}
    res = simulate_tenants("drr", {t: 400.0 for t in w}, weights=w)
    total = sum(s["served"] for s in res.values())
    err = max(abs(res[t]["served"] / total - w[t] / 8) for t in w)
    report("DRR weights 1/1/2/4 with everyone flooding: shares 12.5/12.5/25/50%", err < 0.02,
           ", ".join(f"{t} {res[t]['served'] / total:.1%}" for t in w))


def main():
    t0 = time.time()
    check_token_family()
    check_token_invariant()
    check_sliding_log()
    check_fixed_window()
    check_sliding_counter()
    check_leaky_queue()
    check_distributed()
    check_backoff()
    check_retry_budget()
    check_retry_math()
    check_breaker()
    check_isolation()
    check_hedging()
    check_metastable()
    check_shuffle()
    check_draining()
    check_fair_queueing()
    ok = all(RESULTS)
    print(f"\n{len(RESULTS)} checks in {time.time() - t0:.1f} s")
    print("Reliability check", "PASSED" if ok else "FAILED")
    return ok


if __name__ == "__main__":
    raise SystemExit(0 if main() else 1)
