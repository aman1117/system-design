"""
Correctness checks for everything in estimation/: every formula in the README is compared with
a simulation or a brute-force computation, over seeded random trials, and the negative controls
show that the tests catch the classic mistakes (averages instead of percentiles, independence
that isn't there, hedging without a budget).

  1. units: formatters round-trip through the parser; rules of thumb within their stated error;
     servers_needed == brute-force search; USL peak == brute-force argmax; the worked examples
     == hand arithmetic
  2. queueing: fast FCFS recursion == discrete-event simulator; M/M/1 mean wait and p99 vs
     formula; M/M/c vs Erlang C; M/D/1 = half of M/M/1 (Pollaczek-Khinchine); M/G/1 with cv = 2;
     Kingman for G/G/1; pooling; the "max load for a p99 SLO" inverse
  3. Little's law L = lambda W (and Lq = lambda Wq) in every simulation, FIFO and LIFO;
     LIFO keeps the mean but wrecks the tail
  4. tail latency: fan-out formula vs simulation; quantile of the max; hedged requests; the
     hedging storm and the hedge budget; negative control: p99 from the mean
  5. availability and durability: composition == brute force over all states; shared
     dependency breaks the formula (negative control); k-of-n; renewal simulation; MTTDL exact vs
     Monte Carlo vs approximation; data loss under random vs copyset placement

Run:
    python estimation/estimation_check.py
"""
from __future__ import annotations

import math
import random
import time

import availability as av
import estimate as est
import queue_sim as qs
import tail

RESULTS = []


def report(name, ok, detail=""):
    RESULTS.append(ok)
    print(f"  {'OK  ' if ok else 'FAIL'} {name}" + (f"  ({detail})" if detail else ""))


def rel(a, b):
    return abs(a - b) / abs(b)


def check_units():
    print("\n1. Units, rules of thumb and the worked examples")
    rng = random.Random(1)
    worst = 0.0
    for _ in range(3_000):
        for fmt, value in ((est.human_bytes, 10 ** rng.uniform(0, 21)),
                           (est.human_time, 10 ** rng.uniform(-9, 12)),
                           (est.human_count, 10 ** rng.uniform(0, 15))):
            worst = max(worst, rel(est.parse_quantity(fmt(value), fmt is est.human_count), value))
    report("parse_quantity(human_*(x)) == x for bytes, times, counts", worst < 0.006,
           f"9,000 random values from 1 ns to 10^21 B, worst error {worst:.2%} "
           f"(3 significant digits)")
    errs = {name: (a - e) / e for name, a, e in est.rules_of_thumb()}
    report("rules of thumb within their stated error", max(abs(v) for v in errs.values()) < 0.16,
           ", ".join(f"{k.split(' ~')[0]} {v:+.1%}" for k, v in list(errs.items())[:4]))

    ok, cases = True, 0
    for _ in range(500):
        peak, per = rng.uniform(1, 1e6), rng.uniform(10, 1e4)
        util, zones, spares = rng.choice((0.5, 0.6, 0.7, 0.8)), rng.choice((1, 2, 3, 4)), 2
        got = est.servers_needed(peak, per, util, zones, spares) - spares
        n = 1
        while True:  # smallest multiple of `zones` that still serves peak after losing a zone
            if n % zones == 0 and (n - (n // zones if zones > 1 else 0)) * per * util >= peak:
                break
            n += 1
        ok &= got == n
        cases += 1
    report("servers_needed() == brute-force search (zone loss + utilization target)", ok,
           f"{cases} random cases")
    ok, cases = True, 0
    for _ in range(500):
        peak, per = rng.uniform(1, 1e6), rng.uniform(10, 1e4)
        util, zones = rng.choice((0.5, 0.6, 0.7)), rng.choice((2, 3, 4))
        eu = rng.choice((0.8, 0.85, 0.9))
        n = zones  # smallest even-across-zones fleet meeting both policy-B constraints
        while not ((n - 2) * per * util >= peak and (n - n // zones) * per * eu >= peak):
            n += zones
        ok &= est.servers_needed(peak, per, util, zones, 2, emergency_util=eu) == n
        cases += 1
    a = est.servers_needed(50_000, 1_000, 0.6, 3)
    b = est.servers_needed(50_000, 1_000, 0.6, 3, emergency_util=0.85)
    report("servers_needed(emergency_util=u) == brute force; policy A vs B on one example",
           ok and (a, b) == (128, 90),
           f"{cases} random cases; 50k QPS, 1k/server, 60%, 3 zones, N+2: A (survivors stay at "
           f"60%) {a}, B (survivors may reach 85%) {b}, {50_000 / ((b - b // 3) * 1_000):.0%} busy after a "
           f"zone loss")
    ok, worst_amdahl = True, 0.0
    for _ in range(300):
        sigma, kappa = rng.uniform(0.001, 0.3), 10 ** rng.uniform(-5, -1)
        best = max(range(1, 3_001), key=lambda n: est.usl(n, sigma, kappa))
        star = est.usl_peak(sigma, kappa)
        ok &= best in (math.floor(star), math.ceil(star)) or star > 3_000
        worst_amdahl = max(worst_amdahl, rel(est.usl(1e9, sigma, 0.0), 1 / sigma))
    report("USL peak sqrt((1-sigma)/kappa) == brute-force argmax; kappa = 0 -> Amdahl 1/sigma",
           ok and worst_amdahl < 1e-6,
           f"300 random (sigma, kappa); sigma 0.05, kappa 0.001: peak "
           f"{est.usl_peak(0.05, 0.001):.1f} nodes, {est.usl(31, 0.05, 0.001):.1f}x one node")
    t, c, v = est.twitter_like(), est.chat_app(), est.video_site()
    hand = [(t["avg read QPS"], 2e9 / 86_400), (t["storage/year (x3 replicas)"],
            (100e6 * 300 + 100e6 * 0.2 * 1e6) * 365 * 3),
            (c["storage/year (x3 replicas)"], 20e9 * 200 * 365 * 3),
            (v["avg concurrent streams"], 1e9 / 24), (v["avg egress"], 1e9 / 24 * 2.5e6 / 8)]
    report("worked examples == hand arithmetic", all(rel(a, b) < 1e-12 for a, b in hand),
           f"Twitter-like read QPS {t['avg read QPS']:,.0f}, chat storage "
           f"{est.human_bytes(c['storage/year (x3 replicas)'])}/yr, video egress "
           f"{est.human_bits(v['avg egress'])}")


def mm1_mean_wait(rho, n, seeds):
    sims = [qs.fcfs_sim(qs.exponential(1 / rho), qs.exponential(1.0), 1, n, s) for s in seeds]
    return (sum(r["wait"]["mean"] for r in sims) / len(sims),
            sum(r["sojourn"]["p99"] for r in sims) / len(sims))


def check_queues():
    print("\n2. Queueing: simulation vs closed forms")
    worst = 0.0
    for c, arr, svc in ((1, qs.exponential(1.25), qs.exponential(1.0)),
                        (3, qs.erlang(0.4, 2), qs.lognormal(1.0, 1.5)),
                        (2, qs.deterministic(0.6), qs.hyperexp(1.0, 2.0))):
        arrivals, services = qs.generate(arr, svc, 20_000, seed=c)
        fast = qs.fcfs_waits(arrivals, services, c)
        ev = qs.event_sim(arrivals, services, c, "fifo")
        worst = max(worst, max(abs(f - (s - a)) for f, s, a in zip(fast, ev["start"], arrivals)))
    report("fast FCFS recursion == discrete-event simulator", worst < 1e-9,
           f"M/M/1, E2/LN/3, D/H2/2; 20k customers each; max |diff| {worst:.1e}")

    lines = []
    ok_mean = ok_p99 = True
    for rho in (0.5, 0.7, 0.8):
        w, p99 = mm1_mean_wait(rho, {0.5: 60_000, 0.7: 100_000, 0.8: 150_000}[rho], (11,))
        f = qs.mm1(rho, 1.0)
        ok_mean &= rel(w, f["Wq"]) < 0.05
        ok_p99 &= rel(p99, f["p99_W"]) < 0.05
        lines.append(f"rho {rho}: Wq {w:.2f} vs {f['Wq']:.2f}, p99 {p99:.1f} vs {f['p99_W']:.1f}")
    report("M/M/1 mean wait == rho/(mu - lambda) within 5%", ok_mean, "; ".join(
        x.split(", p99")[0] for x in lines))
    report("M/M/1 p99 sojourn == ln(100)/(mu - lambda) within 5%", ok_p99, "; ".join(
        "rho " + x.split(": ")[0][4:] + ": p99" + x.split("p99")[1] for x in lines))

    r = qs.fcfs_sim(qs.exponential(1 / 3.2), qs.exponential(1.0), 4, 100_000, 21)
    w, pw = r["wait"]["mean"], r["p_wait"]
    f, pc = qs.mmc_wq(3.2, 1.0, 4), qs.erlang_c(4, 3.2)
    report("M/M/4 at rho 0.8: mean wait and P(wait) == Erlang C", rel(w, f) < 0.05 and
           abs(pw - pc) < 0.02, f"Wq {w:.3f} vs {f:.3f}, P(wait) {pw:.3f} vs {pc:.3f}")

    # the same seed gives both queues the same arrival stream (common random numbers)
    md1 = qs.fcfs_sim(qs.exponential(1.25), qs.deterministic(1.0), 1, 150_000, 31)["wait"]["mean"]
    mm = qs.fcfs_sim(qs.exponential(1.25), qs.exponential(1.0), 1, 150_000, 31)["wait"]["mean"]
    report("M/D/1 wait == half of M/M/1 (Pollaczek-Khinchine)", abs(md1 / mm - 0.5) < 0.03 and
           rel(md1, qs.mg1_wq(0.8, 1.0, 0.0)) < 0.05,
           f"rho 0.8: M/D/1 {md1:.2f}, M/M/1 {mm:.2f}, ratio {md1 / mm:.3f}")

    w = qs.fcfs_sim(qs.exponential(1 / 0.7), qs.hyperexp(1.0, 2.0), 1, 200_000, 41)["wait"]["mean"]
    report("M/G/1 with service cv = 2 == P-K formula within 7%", rel(w, qs.mg1_wq(0.7, 1, 2)) < 0.07,
           f"rho 0.7: Wq {w:.2f} vs {qs.mg1_wq(0.7, 1, 2):.2f} (2.5x the M/M/1 wait)")

    rows, ok = [], True
    for arr, svc, ca, cs in ((qs.erlang(1 / 0.9, 4), qs.lognormal(1.0, 0.5), 0.5, 0.5),
                             (qs.hyperexp(1 / 0.9, 1.5), qs.exponential(1.0), 1.5, 1.0)):
        w = qs.fcfs_sim(arr, svc, 1, 100_000, 51)["wait"]["mean"]
        k = qs.kingman_wq(0.9, 1.0, ca, cs)
        ok &= rel(w, k) < 0.15
        rows.append(f"ca {ca} cs {cs}: {w:.2f} vs {k:.2f}")
    report("G/G/1 at rho 0.9 == Kingman's approximation within 15%", ok, "; ".join(rows))

    sep = qs.fcfs_sim(qs.exponential(1.25), qs.exponential(1.0), 1, 80_000, 61)["wait"]["mean"]
    pooled = qs.fcfs_sim(qs.exponential(1.25 / 8), qs.exponential(1.0), 8, 80_000, 61)
    report("pooling: one M/M/8 waits >10x less than 8 separate M/M/1 at the same rho",
           sep / pooled["wait"]["mean"] > 10 and
           rel(pooled["wait"]["mean"], qs.mmc_wq(6.4, 1.0, 8)) < 0.08,
           f"rho 0.8: separate {sep:.2f}, pooled {pooled['wait']['mean']:.3f} "
           f"(formula {qs.mmc_wq(6.4, 1.0, 8):.3f})")

    lam = qs.max_load_for_slo(8, 1.0, 2.0, 0.99)
    r = qs.fcfs_sim(qs.exponential(1 / lam), qs.exponential(1.0), 8, 120_000, 71)
    report("max_load_for_slo(): simulated p99 queueing delay == the SLO at that load",
           rel(r["wait"]["p99"], 2.0) < 0.10,
           f"8 servers, p99 wait <= 2 x E[S] -> max util {lam / 8:.1%}, sim p99 "
           f"{r['wait']['p99']:.2f}")


def check_little():
    print("\n3. Little's law")
    worst, configs = 0.0, []
    for c, arr, svc, disc in ((1, qs.exponential(1.25), qs.exponential(1.0), "fifo"),
                              (1, qs.exponential(1.25), qs.exponential(1.0), "lifo"),
                              (3, qs.deterministic(0.4), qs.lognormal(1.0, 2.0), "fifo"),
                              (4, qs.hyperexp(0.3, 2.0), qs.erlang(1.0, 3), "lifo")):
        arrivals, services = qs.generate(arr, svc, 20_000, seed=c * 7)
        r = qs.littles_law(arrivals, services, c, disc)
        worst = max(worst, rel(r["L"], r["lamW"]), rel(r["Lq"], r["lamWq"]))
        configs.append(f"L {r['L']:.2f}")
    report("L == lambda W and Lq == lambda Wq in every simulation", worst < 1e-9,
           f"M/M/1 fifo+lifo, D/LN/3, H2/E3/4 lifo: {', '.join(configs)}, max rel err {worst:.0e}")
    arrivals, services = qs.generate(qs.exponential(1.25), qs.exponential(1.0), 50_000, 81)
    f = qs.littles_law(arrivals, services, 1, "fifo")
    lf = qs.littles_law(arrivals, services, 1, "lifo")
    report("LIFO: same mean (and L) as FIFO, much worse p99", rel(lf["W"], f["W"]) < 0.03 and
           lf["p99"] > 2 * f["p99"], f"W {f['W']:.2f} vs {lf['W']:.2f}; p99 {f['p99']:.1f} vs "
           f"{lf['p99']:.1f}")


def check_tail():
    print("\n4. Tail latency: fan-out and hedging")
    leaf = tail.Leaf(p_slow=0.01)
    rows, ok = [], True
    for n in (1, 10, 100):
        lat = tail.fanout_sim(leaf, n, 3_000, seed=n)
        sim = sum(1 for x in lat if x > 300) / len(lat)
        ok &= abs(sim - tail.p_any_slow(0.01, n)) < 0.025
        rows.append(f"n={n}: {sim:.1%} vs {tail.p_any_slow(0.01, n):.1%}")
    report("P(fan-out hits a slow leaf) == 1 - (1 - p)^n", ok, "; ".join(rows))

    body = tail.Leaf(p_slow=0.0)
    rows, ok = [], True
    for n in (10, 50):
        lat = sorted(tail.fanout_sim(body, n, 4_000, seed=100 + n))
        exact = tail.fanout_quantile(lambda p: tail.lognormal_quantile(body.body, p), n, 0.99)
        sim = qs.percentile(lat, 99)
        ok &= rel(sim, exact) < 0.06
        rows.append(f"n={n}: {sim:.1f} vs {exact:.1f} ms")
    report("p99 of max over n leaves == leaf quantile at 0.99^(1/n)", ok, "; ".join(rows))

    leaf2 = tail.Leaf(p_slow=0.02)
    base, _ = tail.hedged_sim(leaf2, float("inf"), 60_000, 9)
    base.sort()
    d = qs.percentile(base, 95)
    hedged, extra = tail.hedged_sim(leaf2, d, 60_000, 9)
    hedged.sort()
    b99, h99 = qs.percentile(base, 99), qs.percentile(hedged, 99)
    report("hedging at the p95 delay: ~5% extra requests, p99 cut by >10x",
           abs(extra - 0.05) < 0.005 and b99 / h99 > 10,
           f"p99 {b99:.0f} -> {h99:.1f} ms, extra {extra:.1%}")

    svc = qs.lognormal(1.0, 2.0)
    lo = tail.cluster_sim(20, 0.3, svc, 20_000, 3)
    lo_h = tail.cluster_sim(20, 0.3, svc, 20_000, 3, hedge_delay=lo["p95"])
    hi = tail.cluster_sim(20, 0.85, svc, 50_000, 3)
    hi_h = tail.cluster_sim(20, 0.85, svc, 50_000, 3, hedge_delay=hi["p95"], windows=10)
    hi_b = tail.cluster_sim(20, 0.85, svc, 50_000, 3, hedge_delay=hi["p95"], budget=0.05,
                            windows=10)
    report("cluster with queues: hedging helps at 30% load", lo_h["p99"] < 0.7 * lo["p99"],
           f"p99 {lo['p99']:.1f} -> {lo_h['p99']:.1f} ms, +{lo_h['extra']:.1%} load")
    grow = hi_h["window_mean"][-1] / hi_h["window_mean"][1]
    report("negative control: unbudgeted hedging at 85% load is unstable (rho_eff > 1, the "
           "backlog grows for the whole run)",
           hi_h["window_rho_eff"][-1] > 1 and grow > 5,
           f"last-tenth rho_eff = 0.85 x {hi_h['window_rho_eff'][-1] / 0.85:.2f} = "
           f"{hi_h['window_rho_eff'][-1]:.2f}; mean latency {hi_h['window_mean'][1]:.0f} -> "
           f"{hi_h['window_mean'][-1]:,.0f} ms from the 2nd to the 10th tenth (x{grow:.0f})")
    bgrow = hi_b["window_mean"][-1] / hi_b["window_mean"][1]
    report("...and a 5% hedge budget keeps it stable", hi_b["extra"] <= 0.051 and
           hi_b["window_rho_eff"][-1] < 1 and bgrow < 2 and hi_b["p99"] < 2 * hi["p99"],
           f"run-average rho_eff {hi_b['rho_eff']:.2f}, latency x{bgrow:.1f} over the run, p99 "
           f"{hi_b['p99']:.0f} ms vs {hi['p99']:.0f} without hedging, +{hi_b['extra']:.1%} load")

    train, _ = tail.hedged_sim(leaf2, float("inf"), 20_000, 10)
    truth = qs.percentile(base, 99)
    est_pct = qs.percentile(sorted(train), 99)
    est_mean, est_norm = tail.naive_p99_from_mean(train), tail.normal_p99(train)
    report("empirical p99 from a 20k sample predicts p99 of fresh traffic within 20%",
           rel(est_pct, truth) < 0.2, f"{est_pct:.0f} vs {truth:.0f} ms")
    report("negative control: 'p99 ~ mean' and 'mean + 2.33 sd' fail the same test",
           rel(est_mean, truth) > 0.2 and rel(est_norm, truth) > 0.2,
           f"mean says {est_mean:.0f} ms ({truth / est_mean:.0f}x too low), normal says "
           f"{est_norm:.0f} ms")


def random_struct(rng, names, depth=0):
    if depth >= 3 or len(names) == 1 or rng.random() < 0.25:
        if len(names) == 1:
            return names[0]
    k = rng.randint(2, min(4, len(names)))
    cuts = sorted(rng.sample(range(1, len(names)), k - 1))
    parts = [names[a:b] for a, b in zip([0] + cuts, cuts + [len(names)])]
    kids = [random_struct(rng, p, depth + 1) for p in parts]
    kind = rng.choice("SPK")
    if kind == "K":
        return ("K", rng.randint(1, len(kids)), kids)
    return (kind, kids)


def check_availability():
    print("\n5. Availability and durability")
    rng = random.Random(5)
    worst = 0.0
    for _ in range(200):
        names = [f"c{i}" for i in range(rng.randint(2, 8))]
        s = random_struct(rng, names)
        a = {n: rng.uniform(0.9, 0.9999) for n in names}
        worst = max(worst, abs(av.availability(s, a) - av.brute_force(s, a)))
    report("series/parallel/k-of-n composition == brute force over all 2^n states",
           worst < 1e-12, f"200 random block diagrams, 2-8 components, max |diff| {worst:.1e}")
    shared = ("P", [("S", ["app1", "db"]), ("S", ["app2", "db"])])
    a = {"app1": 0.99, "app2": 0.99, "db": 0.999}
    f, b = av.availability(shared, a), av.brute_force(shared, a)
    report("negative control: shared DB behind 2 app replicas breaks the formula",
           (1 - b) / (1 - f) > 5, f"formula {f:.4%}, truth {b:.4%}: unavailability "
           f"{(1 - b) / (1 - f):.0f}x higher than claimed")
    ok = all(abs(av.k_of_n(k, n, 0.97) -
                 av.brute_force(("K", k, [f"x{i}" for i in range(n)]),
                                {f"x{i}": 0.97 for i in range(n)})) < 1e-12
             for n in range(1, 8) for k in range(1, n + 1))
    report("k_of_n() == brute force (n = 1..7, all k)", ok,
           f"2-of-3 at 99%: {av.k_of_n(2, 3, 0.99):.4%}")

    up = av.simulate_uptime(100.0, 1.0, 2e5, 6)
    report("renewal simulation uptime == MTTF / (MTTF + MTTR)",
           abs(up - av.steady_state(100, 1)) < 0.001,
           f"MTTF 100 h, MTTR 1 h: {up:.4%} vs {av.steady_state(100, 1):.4%}")
    exact = av.mttdl_exact(3, 5.0, 1.0)
    sim = av.simulate_mttdl(3, 5.0, 1.0, 5_000, 7)
    report("MTTDL: absorbing Markov chain == Monte Carlo", rel(sim, exact) < 0.05,
           f"r=3, MTTF 5, MTTR 1 (accelerated): {exact:.1f} vs {sim:.1f}")
    mttf = av.HOURS_PER_YEAR / 0.02
    e, ap = av.mttdl_exact(3, mttf, 24), av.mttdl_approx(3, mttf, 24)
    report("MTTDL ~ MTTF^3 / (3 MTTR^2) when MTTF >> MTTR", rel(ap, e) < 0.01,
           f"AFR 2%, MTTR 24 h: {e / av.HOURS_PER_YEAR:.3g} vs {ap / av.HOURS_PER_YEAR:.3g} years,"
           f" annual loss {av.annual_loss_probability(e):.1e}")
    rows, ok = [], True
    for chunks, cs in ((50, False), (300, False), (0, True)):
        f = (av.p_loss_copysets(30, 3, 5) if cs else av.p_loss_random(30, chunks, 3, 5))
        s = av.simulate_placement_loss(30, chunks, 3, 5, 2_000, 8, copysets=cs)
        ok &= abs(f - s) < 0.03
        rows.append(f"{'copysets' if cs else f'{chunks} chunks'}: {s:.3f} vs {f:.3f}")
    report("P(data loss | 5 of 30 nodes fail): formula == simulation", ok, "; ".join(rows))


def main():
    t0 = time.time()
    check_units()
    check_queues()
    check_little()
    check_tail()
    check_availability()
    ok = all(RESULTS)
    print(f"\n{len(RESULTS)} checks in {time.time() - t0:.1f} s")
    print("Estimation check", "PASSED" if ok else "FAILED")
    return ok


if __name__ == "__main__":
    raise SystemExit(0 if main() else 1)
