"""
Correctness checks for everything in networking/: every algorithm is compared with a brute-force
reference, a closed-form formula or an invariant, over seeded random trials, and two
deliberately bad designs must FAIL the same tests they are compared with (negative controls).

  1. smooth weighted round robin: exact shares in every window; least-outstanding picks a minimum
  2. balls into bins: P2C max load ~ ln ln n / ln 2, far below random's ~ ln n / ln ln n
  3. consistent hashing: removal moves only the removed backend's keys; bounded loads never
     exceed ceil((1 + eps) * average) (plain ring hashing does: control)
  4. Maglev: entries per backend differ by at most 1; removing a backend disturbs few others
  5. load-balancer simulation: Little's law holds exactly; load-aware algorithms keep p99 near
     the healthy fleet's; NEGATIVE CONTROL: round robin with one slow backend blows up p99
     and the slow backend's queue grows without bound; stale "least loaded" herds (control)
  6. request timeline: RTT counts per protocol == the hand-derived values; slow-start rounds ==
     a brute-force congestion-window simulation
  7. head-of-line blocking: QUIC per-stream delivery is never later than TCP's, equal with no loss
  8. CDN: TTL-cache hit ratio == lam*T/(1+lam*T); the origin shield caps origin fetches at one per
     object per TTL
  9. WebSocket fan-out: every online member gets every message exactly once; pub/sub copies ==
     distinct servers == S(1-(1-p/S)^g); jittered reconnects cut the peak and the total attempts
 10. real-time media: mesh/SFU/MCU and cascaded-SFU bandwidth == flow enumeration; simulcast
     picks the best fitting layer (forwarding 720p to all overloads: control); jitter-buffer late
     fraction == exp(-D/mean), adaptive beats fixed; delay-based congestion control keeps the
     queue short (loss-based fills the buffer: control); TURN extra billed egress == a flow
     enumeration with a relay inserted: (1 + (n - 1)) streams per relayed participant through a
     third-party TURN, 0 when co-located with the SFU, 2 for P2P 1:1 (billing the internal
     SFU<->relay legs: control)

Run:
    python networking/networking_check.py
"""
from __future__ import annotations

import math
import random
import time

from cdn import TTLCache, simulate_cdn, ttl_hit_ratio, zipf_weights
from lb import (BoundedLoadHash, ConsistentHash, LeastOutstanding, WeightedRoundRobin,
                maglev_table)
from lb_sim import (balls_into_bins, run_all, stale_herding, theory_d_choice, theory_random)
from request_timeline import (PROTOCOLS, dns_ms, hol_trial, slow_start_rounds, timeline,
                              total_ms, total_rtts)
from ws_fanout import Cluster, fanout_experiment, reconnect_storm, servers_needed, ConnServerSpec
import rtc

RESULTS = []


def report(name, ok, detail=""):
    RESULTS.append(ok)
    print(f"  {'OK  ' if ok else 'FAIL'} {name}" + (f"  ({detail})" if detail else ""))


def check_simple_balancers():
    print("\n1. Weighted round robin and least outstanding")
    rng = random.Random(1)
    worst = 0
    for _ in range(50):
        weights = [rng.randint(1, 9) for _ in range(rng.randint(2, 8))]
        wrr = WeightedRoundRobin(weights)
        total = sum(weights)
        for _ in range(5):
            window = [wrr.pick() for _ in range(total)]
            worst = max(worst, max(abs(window.count(i) - w) for i, w in enumerate(weights)))
    report("smooth WRR: every window of sum(weights) picks has exactly the weights", worst == 0,
           f"50 random weight vectors x 5 windows, max deviation {worst}")
    bad = 0
    for _ in range(2000):
        n = rng.randint(2, 12)
        lb = LeastOutstanding(n, seed=rng.randrange(10 ** 6))
        lb.outstanding = [rng.randint(0, 6) for _ in range(n)]
        bad += lb.outstanding[lb.pick()] != min(lb.outstanding)
    report("least outstanding always picks a least-loaded backend", bad == 0,
           f"2,000 random load vectors, {bad} wrong picks")


def check_balls_into_bins():
    print("\n2. Balls into bins: the power of two choices")
    rng = random.Random(2)
    n, trials = 10000, 10
    rnd = sum(balls_into_bins(n, n, 1, rng) for _ in range(trials)) / trials
    two = sum(balls_into_bins(n, n, 2, rng) for _ in range(trials)) / trials
    report("P2C max load <= ln ln n / ln 2 + 1", two <= theory_d_choice(n) + 1,
           f"n = m = 10,000: P2C {two:.1f}, bound {theory_d_choice(n) + 1:.2f}")
    report("random max load >= ln n / ln ln n and > 1.8x P2C", rnd >= theory_random(n)
           and rnd > 1.8 * two, f"random {rnd:.1f} vs ln n/ln ln n = {theory_random(n):.2f}, "
           f"ratio {rnd / two:.2f}x")


def check_consistent_hashing():
    print("\n3. Consistent hashing and bounded loads")
    names = [f"backend-{i}" for i in range(10)]
    full = ConsistentHash(10, names=names)
    less = ConsistentHash(9, names=names[:9])
    keys = [f"user-{i}" for i in range(20000)]
    moved_other = sum(1 for k in keys if full.pick(k) != 9 and less.pick(k) != full.pick(k))
    owned = sum(1 for k in keys if full.pick(k) == 9)
    report("ring: removing a backend moves only that backend's keys", moved_other == 0,
           f"{owned:,} of 20,000 keys moved (all owned by the removed one), {moved_other} others")

    rng = random.Random(3)
    eps = 0.25
    for label, cls, expect_ok in (("bounded loads", BoundedLoadHash, True),
                                  ("plain ring (control)", ConsistentHash, False)):
        lb = cls(10, seed=3) if cls is ConsistentHash else cls(10, seed=3, eps=eps)
        live = []
        worst_ratio, violations = 0.0, 0
        for step in range(20000):
            if live and (len(live) > 400 or rng.random() < 0.45):
                i = live.pop(rng.randrange(len(live)))
                lb.on_finish(i, 0.0)
                continue
            i = lb.pick(f"client-{rng.randrange(300)}")
            lb.on_start(i)
            live.append(i)
            total = sum(lb.outstanding)
            cap = math.ceil((1 + eps) * total / lb.n)
            violations += lb.outstanding[i] > cap
            if total >= 100:
                worst_ratio = max(worst_ratio, max(lb.outstanding) / (total / lb.n))
        ok = (violations == 0) if expect_ok else (violations > 0)
        report(f"{label}: load <= ceil(1.25 x average) after every placement"
               + ("" if expect_ok else " is VIOLATED"), ok,
               f"{violations} violations in 20,000 ops, worst max/avg {worst_ratio:.2f}")


def check_maglev():
    print("\n4. Maglev lookup table")
    spread_ok, worst_disrupt = True, 0.0
    for n, m in ((5, 251), (10, 4099), (37, 4099), (100, 65537)):
        names = [f"b{i}" for i in range(n)]
        table = maglev_table(names, m)
        counts = [table.count(i) for i in range(n)]
        spread_ok &= max(counts) - min(counts) <= 1
        if n >= 10:
            smaller = maglev_table(names[:-1], m)
            survivors = m - counts[-1]
            moved = sum(1 for a, b in zip(table, smaller) if a != n - 1 and a != b)
            worst_disrupt = max(worst_disrupt, moved / survivors)
    report("entries per backend differ by at most 1", spread_ok,
           "N = 5, 10, 37, 100 backends; M = 251 .. 65,537")
    report("removing one backend changes < 3% of the other backends' entries",
           worst_disrupt < 0.03, f"worst {100 * worst_disrupt:.2f}% (mod-N would move ~90%)")


def check_lb_sim():
    print("\n5. Load-balancer simulation: 10 backends, one 5x slow, bursts, 60% load")
    results, healthy = run_all(n_requests=12000)
    by = {r["name"]: r for r in results}
    little = max(abs(r["area"] - r["mean"] * r["count"]) / r["area"] for r in results)
    report("Little's law: time-integral of requests in system == sum of latencies",
           little < 1e-9, f"max relative error {little:.1e} over 9 runs")
    base = healthy["p99"]
    for name in ("least outstanding", "P2C", "peak EWMA", "CH bounded loads"):
        r = by[name]
        report(f"{name}: p99 within 3x of the healthy fleet", r["p99"] < 3 * base,
               f"p99 {r['p99']:.0f} ms vs healthy {base:.0f} ms, {100 * r['share'][-1]:.1f}% "
               f"to slow")
    rr = by["round robin"]
    end = rr["last_arrival"]
    q_half = max(n for t, n in rr["samples"] if t <= end / 2)
    q_end = max(n for t, n in rr["samples"] if t <= end)
    report("NEGATIVE CONTROL round robin: p99 > 20x healthy, slow queue keeps growing",
           rr["p99"] > 20 * base and q_end > 1.8 * q_half,
           f"p99 {rr['p99']:,.0f} ms = {rr['p99'] / base:.0f}x healthy; slow backend holds "
           f"{q_half:,} requests at half time, {q_end:,} at the end")
    worst_blind = min(by[n]["p99"] for n in ("random", "weighted RR", "consistent hash",
                                              "Maglev"))
    report("every load-blind algorithm (random, WRR, ring, Maglev) also blows up",
           worst_blind > 20 * base, f"best of them p99 {worst_blind:,.0f} ms")
    lr = [stale_herding(50, 10000, 50, p, random.Random(5)) for p in ("least loaded", "P2C")]
    report("NEGATIVE CONTROL stale info: 'least loaded' herds, P2C does not", lr[0] > 1.5 * lr[1],
           f"worst backend {lr[0]} vs {lr[1]} requests (mean 25), snapshot every 50 picks")


def brute_rounds(nbytes):
    cwnd, sent, rounds = 10, 0, 0
    while sent < nbytes:
        sent += cwnd * 1460
        cwnd *= 2
        rounds += 1
    return max(rounds, 1)


def check_timeline():
    print("\n6. Request timeline (RTT = 50 ms, 14.6 KB response, DNS cached)")
    hand = {"h1-tls12": 4, "h1-tls12-resume": 3, "h2-tls13": 3, "h2-tls13-0rtt": 2,
            "h3": 2, "h3-0rtt": 1, "warm": 1}
    got = {k: total_rtts(timeline(k, 50.0)) for k in PROTOCOLS}
    ms_ok = all(total_ms(timeline(k, 50.0)) == 50.0 * hand[k] for k in PROTOCOLS)
    report("RTTs to last byte match the hand derivation", got == hand and ms_ok,
           ", ".join(f"{k} {int(v)}" for k, v in got.items()))
    rng = random.Random(6)
    sizes = [rng.randint(1, 5_000_000) for _ in range(2000)] + [14600, 14601, 43800, 43801]
    bad = sum(slow_start_rounds(s) != brute_rounds(s) for s in sizes)
    report("slow-start rounds == brute-force cwnd doubling", bad == 0,
           f"2,004 sizes, 14,600 B -> {slow_start_rounds(14600)}, 14,601 B -> "
           f"{slow_start_rounds(14601)}, 1 MB -> {slow_start_rounds(1_000_000)} rounds")
    cold = total_ms(timeline("h2-tls13", 100.0, dns="recursive", response_bytes=100_000,
                             server_ms=30.0))
    expect = dns_ms("recursive") + 3 * 100 + 30 + 2 * 100
    report("cold request = DNS + 3 RTT + server + 2 extra slow-start RTTs", cold == expect,
           f"RTT 100 ms, 100 KB: {cold:.0f} ms (hand: {expect:.0f} ms)")


def check_hol():
    print("\n7. Head-of-line blocking: HTTP/2 over TCP vs HTTP/3 over QUIC")
    rng = random.Random(7)
    h2, h3 = hol_trial(10, 10, 0.0, 50.0, 1.0, rng)
    report("no loss: identical stream completion times", h2 == h3,
           f"last stream done at {max(h2):.0f} ms")
    later, h2_sum, h3_sum, page_diff = 0, 0.0, 0.0, 0.0
    for _ in range(400):
        h2, h3 = hol_trial(10, 10, 0.02, 50.0, 1.0, rng)
        later += sum(b > a + 1e-9 for a, b in zip(h2, h3))
        h2_sum += sum(h2)
        h3_sum += sum(h3)
        page_diff = max(page_diff, abs(max(h2) - max(h3)))
    report("2% loss: no QUIC stream ever completes after its TCP twin", later == 0,
           f"4,000 streams, mean {h2_sum / 4000:.1f} ms (h2) vs {h3_sum / 4000:.1f} ms (h3)")
    report("...but the whole page finishes at the same time", page_diff < 1e-9,
           "HOL blocking delays streams, not the last byte")


def check_cdn():
    print("\n8. CDN: TTL caches and the origin shield")
    rng = random.Random(8)
    worst = 0.0
    for rate, ttl in ((0.2, 10.0), (1.0, 5.0), (5.0, 2.0)):
        cache, t = TTLCache(ttl), 0.0
        while t < 40000.0 / rate:
            t += rng.expovariate(rate)
            cache.get(0, t)
        sim = cache.hits / (cache.hits + cache.misses)
        worst = max(worst, abs(sim - ttl_hit_ratio(rate, ttl)))
    report("TTL cache hit ratio == lam*T / (1 + lam*T)", worst < 0.01,
           f"3 (rate, TTL) pairs, 40k requests each, max |error| {worst:.4f}")
    weights = zipf_weights(2000, 0.9)
    duration, ttl = 300.0, 30.0
    no = simulate_cdn(100.0, weights, 20, ttl, duration, shield=False, seed=8)
    yes = simulate_cdn(100.0, weights, 20, ttl, duration, shield=True, seed=8)
    cap = math.floor(duration / ttl) + 1
    worst_obj = max(yes["origin_per_obj"].values())
    worst_no = max(no["origin_per_obj"].values())
    report("shield: <= one origin fetch per object per TTL, whatever the PoP count",
           worst_obj <= cap < worst_no,
           f"20 PoPs, 300 s, TTL 30 s: max {worst_obj} fetches/object with shield (cap {cap}),"
           f" {worst_no} without")


def check_ws():
    print("\n9. WebSocket connection servers and pub/sub fan-out")
    rng = random.Random(9)
    cluster = Cluster(12, seed=9)
    users = [f"u{i}" for i in range(400)]
    channels = [f"c{i}" for i in range(60)]
    for _ in range(1500):
        cluster.join(rng.choice(users), rng.choice(channels))
    online = set()
    bad, copies_bad = 0, 0
    for step in range(3000):
        u = rng.choice(users)
        if u in online and rng.random() < 0.5:
            cluster.disconnect(u)
            online.discard(u)
        elif u not in online:
            cluster.connect(u)
            online.add(u)
        ch = rng.choice(channels)
        before = cluster.broker_msgs
        got = cluster.publish(ch)
        want = sorted(m for m in cluster.members[ch] if m in online)
        bad += sorted(got) != want or len(got) != len(set(got))
        servers = {cluster.server_of[m] for m in want}
        copies_bad += cluster.broker_msgs - before != len(servers)
    report("every online member receives each message exactly once (brute force)", bad == 0,
           f"3,000 publishes with random connects/disconnects, {bad} mismatches")
    report("pub/sub copies == distinct servers hosting online members", copies_bad == 0,
           f"{copies_bad} mismatches")
    worst = 0.0
    for size in (3, 20, 150):
        r = fanout_experiment(100, size, n_groups=max(40, 2000 // size), seed=size)
        worst = max(worst, abs(r["topic"] - r["expected"]) / r["expected"])
    report("mean copies per message == S(1 - (1 - p/S)^g)", worst < 0.05,
           f"S = 100, g = 3/20/150, worst relative error {100 * worst:.1f}%")
    r = servers_needed(10e6, 1.0, ConnServerSpec())
    hand_mem = 10e6 / (min(64 * 2 ** 20 * 0.5 / 32, 1e6) * 0.7)
    hand_cpu = 10e6 * 1.0 / (200_000 * 0.7)
    report("servers_needed == hand arithmetic (max of constraints + 2 spare)",
           r["servers"] == math.ceil(max(hand_mem, hand_cpu)) + 2,
           f"10 M users x 1 msg/s: {hand_mem:.1f} by memory, {hand_cpu:.1f} by fan-out -> "
           f"{r['servers']}")
    fixed = reconnect_storm(20000, 2000, "fixed")
    jit = reconnect_storm(20000, 2000, "jitter")
    report("NEGATIVE CONTROL lockstep retries: jitter cuts peak and total attempts",
           jit["peak_per_s"] < fixed["peak_per_s"] / 3 and jit["attempts"] < fixed["attempts"] / 3,
           f"peak {fixed['peak_per_s']:,.0f}/s -> {jit['peak_per_s']:,.0f}/s, attempts "
           f"{fixed['attempts']:,} -> {jit['attempts']:,}, median reconnect "
           f"{fixed['p50_reconnect_s']:.1f} s -> {jit['p50_reconnect_s']:.1f} s")


def check_rtc():
    print("\n10. Real-time media: topologies, simulcast, jitter buffers, congestion control")
    rng = random.Random(10)
    bad = 0
    for _ in range(200):
        n, mode = rng.randint(2, 60), rng.choice(("mesh", "sfu", "mcu"))
        send, recv, mix = rng.uniform(50, 3000), rng.uniform(50, 1500), rng.uniform(300, 3000)
        f = rtc.topology_load(n, mode, send, recv, mix)
        b = rtc.load_from_flows(rtc.flows(n, mode, send, recv, mix))
        bad += any(abs(f[k] - b[k]) > 1e-6 for k in b)
    f50 = rtc.topology_load(50, "sfu", 1500)
    report("mesh / SFU / MCU bandwidth formulas == enumeration of every flow", bad == 0,
           f"200 random calls, {bad} mismatches; 50 people at 1.5 Mb/s: SFU egress "
           f"{f50['server_out'] / 1000:,.0f} Mb/s = n(n-1)b")
    bad, worst = 0, 0.0
    for _ in range(200):
        sizes = [rng.randint(0, 12) for _ in range(rng.randint(1, 5))]
        sizes[0] = max(1, sizes[0])
        for cascaded in (False, True):
            bad += abs(rtc.cascade_cross_region(sizes, 1000, cascaded) -
                       rtc.cascade_brute_force(sizes, 1000, cascaded)) > 1e-6
        c, s = rtc.cascade_cross_region(sizes, 1, True), rtc.cascade_cross_region(sizes, 1, False)
        worst = max(worst, c - s)
    report("cascaded SFUs: cross-region formula == per-stream brute force, never above one "
           "central SFU", bad == 0 and worst <= 0,
           f"200 random region splits; 20/5/5 at 1.5 Mb/s: "
           f"{rtc.cascade_cross_region((20, 5, 5), 1500, False) / 1000:.0f} -> "
           f"{rtc.cascade_cross_region((20, 5, 5), 1500, True) / 1000:.0f} Mb/s")
    res, bws = rtc.simulcast_experiment(2_000, seed=1)
    ok = True
    for bw in bws:
        want = max((lay for lay in rtc.LAYERS if lay[1] <= bw), key=lambda x: x[1], default=None)
        ok &= rtc.best_layer(bw) == want
    low = rtc.LAYERS[0][1]
    report("simulcast: each receiver gets the best layer that fits; only receivers below the "
           "lowest layer are overloaded", ok and abs(res["simulcast"]["overloaded"] -
                                                     sum(b < low for b in bws) / len(bws)) < 1e-12,
           f"2,000 receivers: {res['simulcast']['smooth_kbps']:.0f} kb/s smooth video each, "
           f"{res['simulcast']['overloaded']:.1%} overloaded")
    report("negative control: no simulcast (forward 720p to all) overloads the slow half",
           res["forward top"]["overloaded"] > 0.3,
           f"{res['forward top']['overloaded']:.1%} overloaded, "
           f"{res['forward top']['smooth_kbps']:.0f} kb/s smooth video each")
    tr = rtc.jitter_trace(120, seed=3, phases=((120, 10.0),))
    worst = max(abs(rtc.fixed_buffer(tr, d)[0] / math.exp(-d / 10.0) - 1) for d in (10, 20, 30))
    report("fixed jitter buffer: late fraction == P(jitter > D) = exp(-D / mean)", worst < 0.1,
           f"6,000 packets, exponential jitter mean 10 ms, D = 10/20/30 ms, worst rel. err "
           f"{worst:.1%}")
    tr = rtc.jitter_trace(90, seed=2)
    late, mean_d, _ = rtc.adaptive_buffer(tr)
    fixed_d = next(d for d in range(1, 500) if rtc.fixed_buffer(tr, d)[0] <= late)
    report("adaptive jitter buffer: same late fraction as the best fixed buffer at lower delay",
           mean_d < fixed_d, f"jitter mean 5 -> 25 -> 5 ms: adaptive {late:.1%} late at "
           f"{mean_d:.0f} ms mean delay; fixed needs {fixed_d} ms for the same")
    d, lo = rtc.cc_summary(rtc.cc_sim("delay")), rtc.cc_summary(rtc.cc_sim("loss"))
    report("delay-based congestion control keeps the bottleneck queue short", d["p95_ms"] < 100
           and d["util"] > 0.75, f"utilization {d['util']:.0%}, queueing delay p95 "
           f"{d['p95_ms']:.0f} ms, worst {d['max_ms']:.0f} ms (capacity drop)")
    report("negative control: loss-based AIMD fills a deep buffer (bufferbloat)",
           lo["p95_ms"] > 500, f"utilization {lo['util']:.0%}, queueing delay p50 "
           f"{lo['p50_ms']:.0f} ms, p95 {lo['p95_ms']:,.0f} ms")
    bad, worst_naive = 0, 1.0
    for n in range(2, 31):
        for dep in ("third_party", "colocated"):
            brute = rtc.turn_extra_egress_kbps_from_flows(n, 1000, dep)
            cost = rtc.turn_cost_per_month(1e6, n, 1000, 0.1, 0.05, dep)
            expect = 1e6 * 30 * n * 0.1 * brute * 60 / 8 / 1e6 * 0.05
            bad += abs(cost - expect) > 1e-6 * max(expect, 1.0)
        bad += rtc.turn_extra_egress_kbps_from_flows(n, 1000, "third_party") != \
            rtc.turn_relayed_kbps_from_flows(n, 1000)
        worst_naive = min(worst_naive, 2 * 1000 / rtc.turn_relayed_kbps_from_flows(n, 1000))
    c5, c20 = (rtc.turn_cost_per_month(1e6, 4, 1000, f, 0.05) for f in (0.05, 0.2))
    co = rtc.turn_cost_per_month(1e6, 4, 1000, 0.2, 0.05, "colocated")
    p2p = rtc.turn_cost_per_month(1e6, 2, 1000, 0.2, 0.05, "colocated")
    report("TURN extra egress == flow enumeration with a relay: third-party (1 + (n-1)) streams, "
           "co-located with the SFU 0, P2P 1:1 2; 'up + down = 2 streams' undercounts third-party",
           bad == 0 and worst_naive < 0.1 and co == 0 and p2p > 0,
           f"n = 2..30 x 2 deployments, {bad} mismatches; 2-stream model is {worst_naive:.2f}x "
           f"the truth at n=30; 1 M meeting-min/day, 4 people, 1 Mb/s: third-party ${c5:,.0f} at "
           f"5% relayed, ${c20:,.0f} at 20%; co-located ${co:,.0f}; P2P 1:1 at 20% ${p2p:,.0f}")
    leak = rtc.turn_extra_egress_kbps_from_flows(4, 1000, "colocated", bill_internal=True)
    report("negative control: billing the co-located SFU<->relay legs as internet egress "
           "double-counts the relayed participant", leak == 4000.0,
           f"4-person call: {leak / 1000:.0f} Mb/s extra (= the third-party figure) instead of 0")

def main():
    t0 = time.time()
    check_simple_balancers()
    check_balls_into_bins()
    check_consistent_hashing()
    check_maglev()
    check_lb_sim()
    check_timeline()
    check_hol()
    check_cdn()
    check_ws()
    check_rtc()
    ok = all(RESULTS)
    print(f"\n{len(RESULTS)} checks in {time.time() - t0:.1f} s")
    print("Networking check", "PASSED" if ok else "FAILED")
    return ok


if __name__ == "__main__":
    raise SystemExit(0 if main() else 1)
