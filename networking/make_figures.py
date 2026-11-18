"""
Draw every figure in networking/README.md from the module's own simulations and formulas.
Deterministic (seeded); about half a minute.

  lb_p99.png           p50 / p99 per load-balancing algorithm with one 5x slow backend
  lb_slow_queue.png    requests held by the slow backend over time, per algorithm
  balls_bins.png       max load: random vs two/three choices vs n; stale load info and herding
  bounded_loads.png    consistent hashing with bounded loads: max/avg load and keys moved vs eps
  setup_latency.png    time to last byte vs RTT per protocol; where the time goes
  hol_blocking.png     stream completion vs packet loss, HTTP/2 (TCP) vs HTTP/3 (QUIC)
  cdn_origin.png       origin load vs TTL and number of PoPs, with and without an origin shield
  ws_servers.png       connection servers needed vs concurrent users; pub/sub copies per message
  reconnect_storm.png  reconnect attempts/s after a connection server dies: lockstep vs jitter
  rtc_topologies.png   mesh vs SFU vs MCU: per-participant and server bandwidth vs call size
  rtc_media.png        jitter buffer trade-off; delay-based vs loss-based congestion control

Run:
    python networking/make_figures.py
"""
from __future__ import annotations

import os
import random

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402

from cdn import origin_rate_analytic, simulate_cdn, zipf_weights  # noqa: E402
from lb_sim import (balls_into_bins, bounded_load_experiment, run_all,  # noqa: E402
                    stale_herding, theory_d_choice, theory_random)
from request_timeline import PROTOCOLS, hol_experiment, timeline, total_ms  # noqa: E402
from ws_fanout import (ConnServerSpec, fanout_experiment, reconnect_storm,  # noqa: E402
                       servers_needed)
import rtc  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
IMG = os.path.join(HERE, "images")
LOAD_AWARE = {"least outstanding", "P2C", "peak EWMA", "CH bounded loads"}
N_LB = 20_000  # requests in the load-balancer simulation


def save(fig, name: str) -> None:
    fig.tight_layout()
    path = os.path.join(IMG, name)
    fig.savefig(path, dpi=120)
    plt.close(fig)
    print(f"  wrote images/{name} ({os.path.getsize(path) // 1024} KB)")


def fig_lb(results, healthy) -> None:
    rows = [healthy] + sorted(results, key=lambda r: r["p99"])
    names = [r["name"] for r in rows]
    p50 = [r["p50"] for r in rows]
    p99 = [r["p99"] for r in rows]
    colors = ["#2ca02c"] + ["#1f77b4" if r["name"] in LOAD_AWARE else "#d62728"
                            for r in rows[1:]]
    fig, ax = plt.subplots(figsize=(11, 5))
    x = np.arange(len(rows))
    ax.bar(x - 0.2, p50, 0.4, color="#bbbbbb", label="p50")
    ax.bar(x + 0.2, p99, 0.4, color=colors, label="p99 (blue: load-aware, red: load-blind)")
    for xi, v in zip(x, p99):
        ax.text(xi + 0.2, v * 1.15, f"{v:,.0f}", ha="center", fontsize=8)
    ax.set_yscale("log")
    ax.set_xticks(x)
    ax.set_xticklabels(names, rotation=25, ha="right")
    ax.set_ylabel("latency (ms, log scale)")
    ax.set_title("10 backends, one silently 5x slower, 60% load with bursts, 20,000 requests")
    from matplotlib.patches import Patch
    handles = [Patch(color="#bbbbbb", label="p50"),
               Patch(color="#1f77b4", label="p99, load-aware algorithm"),
               Patch(color="#d62728", label="p99, load-blind algorithm"),
               plt.Line2D([], [], color="#2ca02c", ls="--",
                          label=f"healthy fleet p99 = {healthy['p99']:.0f} ms")]
    ax.axhline(healthy["p99"], color="#2ca02c", ls="--", lw=1)
    ax.legend(handles=handles, loc="upper left")
    save(fig, "lb_p99.png")

    fig, (a1, a2) = plt.subplots(1, 2, figsize=(12, 4.6), gridspec_kw={"width_ratios": [3, 2]})
    for r in results:
        if r["name"] in ("round robin", "random", "least outstanding", "P2C", "peak EWMA",
                         "CH bounded loads"):
            t = [s[0] / 1000 for s in r["samples"]]
            q = [max(s[1], 0.5) for s in r["samples"]]
            a1.plot(t, q, lw=1.2, label=r["name"])
    a1.set_yscale("log")
    a1.set_xlabel("simulated time (s)")
    a1.set_ylabel("requests held by the slow backend (log)")
    a1.set_title("Slow backend: 4 workers, capacity 40 req/s")
    a1.axvline(results[0]["last_arrival"] / 1000, color="k", ls=":", lw=1)
    a1.text(results[0]["last_arrival"] / 1000, 1.0, " arrivals stop", fontsize=8)
    a1.legend(fontsize=8)
    names = [r["name"] for r in results]
    share = [100 * r["share"][-1] for r in results]
    colors = ["#1f77b4" if n in LOAD_AWARE else "#d62728" for n in names]
    a2.barh(names, share, color=colors)
    rate = N_LB / (results[0]["last_arrival"] / 1000)  # mean arrivals/s, bursts included
    a2.axvline(100 * 40 / rate, color="k", ls="--", lw=1)
    a2.text(100 * 40 / rate + 0.2, -0.6, "slow backend's\ncapacity share", fontsize=8)
    a2.set_xlabel("% of requests sent to the slow backend")
    a2.set_title("Traffic share of the slow backend")
    save(fig, "lb_slow_queue.png")


def fig_balls() -> None:
    rng = random.Random(11)
    ns = [10, 30, 100, 300, 1000, 3000, 10000, 30000, 100000]
    fig, (a1, a2) = plt.subplots(1, 2, figsize=(12, 4.6))
    for d, color in ((1, "#d62728"), (2, "#1f77b4"), (3, "#2ca02c")):
        trials = 10
        ys = [sum(balls_into_bins(n, n, d, rng) for _ in range(trials)) / trials for n in ns]
        label = "random (d = 1)" if d == 1 else f"best of d = {d}"
        a1.plot(ns, ys, "o-", color=color, label=f"{label}, simulated")
    xs = np.array(ns, dtype=float)
    a1.plot(xs, [theory_random(n) for n in ns], "--", color="#d62728", lw=1,
            label="ln n / ln ln n")
    a1.plot(xs, [theory_d_choice(n, 2) for n in ns], "--", color="#1f77b4", lw=1,
            label="ln ln n / ln 2")
    a1.set_xscale("log")
    a1.set_xlabel("n bins = n balls")
    a1.set_ylabel("maximum load (mean of 10 trials)")
    a1.set_title("Balls into bins: two choices are exponentially better")
    a1.legend(fontsize=8)

    batches = [1, 2, 5, 10, 20, 50, 100, 200]
    for policy, color in (("random", "#d62728"), ("least loaded", "#ff7f0e"),
                          ("P2C", "#1f77b4")):
        ys = [stale_herding(50, 20000, b, policy, random.Random(5)) / 25 for b in batches]
        a2.plot(batches, ys, "o-", color=color, label=policy)
    a2.set_xscale("log")
    a2.set_xlabel("placements between load snapshots (staleness)")
    a2.set_ylabel("worst backend load / mean load")
    a2.set_title("Stale load info: 'least loaded' herds, P2C degrades gracefully")
    a2.legend()
    save(fig, "balls_bins.png")


def fig_bounded() -> None:
    eps_values = [0.05, 0.1, 0.25, 0.5, 1.0, 2.0]
    fig, (a1, a2) = plt.subplots(1, 2, figsize=(12, 4.4))
    for alpha, color, label in ((0.0, "#1f77b4", "uniform keys"),
                                (1.0, "#ff7f0e", "Zipf(1.0) keys")):
        rows = [bounded_load_experiment(e, alpha) for e in eps_values]
        plain = bounded_load_experiment(None, alpha)
        a1.plot(eps_values, [r["worst_ratio"] for r in rows], "o-", color=color,
                label=f"bounded loads, {label}")
        a1.axhline(plain["worst_ratio"], color=color, ls=":",
                   label=f"plain ring, {label}: {plain['worst_ratio']:.2f}")
        a2.plot(eps_values, [100 * r["off_home"] for r in rows], "o-", color=color, label=label)
    a1.plot(eps_values, [1 + e for e in eps_values], "k--", lw=1, label="bound 1 + eps")
    a1.set_xscale("log")
    a1.set_xlabel("eps (capacity = ceil((1 + eps) x average))")
    a1.set_ylabel("worst max load / average load")
    a1.set_title("10 backends, ~400 requests in flight, 2,000 keys")
    a1.legend(fontsize=8)
    a2.set_xscale("log")
    a2.set_xlabel("eps")
    a2.set_ylabel("% of requests not sent to their home backend")
    a2.set_title("Price of the bound: lost cache affinity")
    a2.legend()
    save(fig, "bounded_loads.png")

def fig_setup() -> None:
    rtts = np.linspace(5, 300, 60)
    fig, (a1, a2) = plt.subplots(1, 2, figsize=(12.5, 4.8), gridspec_kw={"width_ratios": [3, 2]})
    for key in ("h1-tls12", "h2-tls13", "h2-tls13-0rtt", "h3", "h3-0rtt", "warm"):
        ys = [total_ms(timeline(key, r, response_bytes=50_000, server_ms=20.0)) for r in rtts]
        style = "--" if key in ("h2-tls13-0rtt", "warm") else "-"
        a1.plot(rtts, ys, style, label=PROTOCOLS[key][0])
    a1.set_xlabel("round-trip time (ms)")
    a1.set_ylabel("time to last byte (ms)")
    a1.set_title("50 KB response, 20 ms server, DNS cached (dashed overlaps solid)")
    a1.legend(fontsize=8)
    steps = timeline("h2-tls13", 100.0, dns="recursive", response_bytes=100_000, server_ms=30.0)
    left = 0.0
    colors = ["#9467bd", "#8c564b", "#e377c2", "#1f77b4", "#2ca02c", "#ff7f0e"]
    for s, c in zip(steps, colors):
        a2.barh([0], [s.ms], left=left, color=c, label=f"{s.name} ({s.ms:.0f} ms)")
        left += s.ms
    a2.set_yticks([])
    a2.set_xlabel("ms")
    a2.set_title(f"Cold request at RTT 100 ms: {left:.0f} ms total")
    a2.legend(fontsize=7, loc="upper center", bbox_to_anchor=(0.5, -0.18), ncol=1)
    a2.set_ylim(-0.6, 0.6)
    save(fig, "setup_latency.png")


def fig_hol() -> None:
    losses = [0.0, 0.0025, 0.005, 0.01, 0.02, 0.03, 0.05, 0.08]
    rows = [hol_experiment(p, trials=300, seed=13) for p in losses]
    x = [100 * p for p in losses]
    fig, ax = plt.subplots(figsize=(10, 4.8))
    ax.plot(x, [r["h2_mean"] for r in rows], "o-", color="#d62728", label="HTTP/2 over TCP, mean")
    ax.plot(x, [r["h3_mean"] for r in rows], "o-", color="#1f77b4", label="HTTP/3 over QUIC, mean")
    ax.plot(x, [r["h2_p95"] for r in rows], "s--", color="#d62728", label="HTTP/2, p95")
    ax.plot(x, [r["h3_p95"] for r in rows], "s--", color="#1f77b4", label="HTTP/3, p95")
    ax.plot(x, [r["page"] for r in rows], ":", color="k", label="whole page (same for both)")
    ax.set_xlabel("packet loss (%)")
    ax.set_ylabel("stream completion time (ms)")
    ax.set_title("10 streams x 10 packets multiplexed on one connection, RTT 50 ms")
    ax.legend(fontsize=8)
    save(fig, "hol_blocking.png")


def fig_cdn() -> None:
    weights = zipf_weights(20_000, 0.9)
    ttls = np.logspace(0, np.log10(3600), 25)
    fig, (a1, a2) = plt.subplots(1, 2, figsize=(12, 4.6))
    for pops, color in ((1, "#2ca02c"), (10, "#1f77b4"), (100, "#d62728")):
        ys = [origin_rate_analytic(500.0, weights, pops, t)["no_shield"] for t in ttls]
        a1.plot(ttls, ys, color=color, label=f"{pops} PoP(s), no shield (formula)")
    for ttl in (10.0, 60.0, 300.0):
        for pops, marker in ((10, "o"), (100, "s")):
            s = simulate_cdn(500.0, weights, pops, ttl, 4 * ttl + 240, True, seed=int(ttl) + pops,
                             warmup=2 * ttl + 60)
            a1.plot([ttl], [s["origin_rate"]], marker, color="k", ms=6,
                    label=f"{pops} PoPs + shield (sim)" if ttl == 10.0 else None)
    a1.set_xscale("log")
    a1.set_yscale("log")
    a1.set_xlabel("TTL (s)")
    a1.set_ylabel("origin requests/s (of 500 req/s total)")
    a1.set_title("20,000 objects, Zipf 0.9")
    a1.legend(fontsize=8)
    pops_list = [1, 2, 5, 10, 20, 50, 100, 200, 500]
    for ttl, color in ((60.0, "#1f77b4"), (600.0, "#ff7f0e")):
        hr = [100 * origin_rate_analytic(500.0, weights, p, ttl)["edge_hit_ratio"]
              for p in pops_list]
        a2.plot(pops_list, hr, "o-", color=color, label=f"TTL {ttl:.0f} s")
    a2.set_xscale("log")
    a2.set_xlabel("number of PoPs sharing the traffic")
    a2.set_ylabel("edge hit ratio (%)")
    a2.set_title("More PoPs = less traffic per cache = lower hit ratio")
    a2.legend()
    save(fig, "cdn_origin.png")


def fig_ws() -> None:
    users = np.logspace(5, 8.3, 30)
    spec = ConnServerSpec()
    fig, (a1, a2) = plt.subplots(1, 2, figsize=(12, 4.6))
    for rate, color in ((0.1, "#2ca02c"), (0.5, "#1f77b4"), (2.0, "#d62728")):
        ys = [servers_needed(u, rate, spec)["servers"] for u in users]
        a1.plot(users, ys, color=color, label=f"{rate} msg/s delivered per user")
    mem_only = [servers_needed(u, 0.0, spec)["servers"] for u in users]
    a1.plot(users, mem_only, "k:", lw=2, label="memory / fds only (0.1 msg/s lies on it)")
    a1.set_xscale("log")
    a1.set_yscale("log")
    a1.set_xlabel("concurrent connected users")
    a1.set_ylabel("connection servers (incl. N+2)")
    a1.set_title("64 GB boxes, 32 KB/conn, 200k frames/s, 70% util")
    a1.legend(fontsize=8)
    sizes = [2, 5, 10, 20, 50, 100, 200, 500, 1000]
    for servers, color in ((50, "#1f77b4"), (500, "#d62728")):
        sim = [fanout_experiment(servers, g, n_groups=max(15, 1500 // g), seed=g)["topic"]
               for g in sizes]
        a2.plot(sizes, sim, "o", color=color, label=f"{servers} servers, topic routing (sim)")
        a2.plot(sizes, [servers * (1 - (1 - 0.6 / servers) ** g) for g in sizes], "-",
                color=color, lw=1, label="S(1 - (1 - p/S)^g)")
        a2.axhline(servers, color=color, ls=":", lw=1)
    a2.text(2, 560, "broadcast: every message to all 500 servers", fontsize=8)
    a2.text(2, 56, "broadcast: 50 servers", fontsize=8)
    a2.set_xscale("log")
    a2.set_yscale("log")
    a2.set_xlabel("group / channel size (members, 60% online)")
    a2.set_ylabel("pub/sub copies per message")
    a2.set_title("Fan-out cost: route only to servers with members")
    a2.legend(fontsize=7, loc="lower right")
    save(fig, "ws_servers.png")


def fig_storm() -> None:
    fig, ax = plt.subplots(figsize=(11, 4.6))
    for policy, label, color in (("fixed", "retry every 1 s (lockstep)", "#d62728"),
                                 ("jitter", "exponential backoff + full jitter", "#1f77b4")):
        r = reconnect_storm(50_000, 5_000, policy)
        per_s = [n / r["step_s"] for n in r["per_step"]]
        t = [i * r["step_s"] for i in range(len(per_s))]
        ax.plot(t, per_s, lw=1, color=color,
                label=f"{label}: {r['attempts']:,} attempts, median reconnect "
                      f"{r['p50_reconnect_s']:.1f} s")
    ax.axhline(5000, color="k", ls="--", lw=1, label="fleet can accept 5,000 handshakes/s")
    ax.set_yscale("log")
    ax.set_xlim(0, 120)
    ax.set_xlabel("seconds after the connection server died")
    ax.set_ylabel("reconnect attempts per second (log)")
    ax.set_title("50,000 clients reconnect after one connection server dies (100 ms buckets)")
    ax.legend(fontsize=8)
    save(fig, "reconnect_storm.png")


def fig_rtc() -> None:
    fig, axes = plt.subplots(1, 2, figsize=(13, 5))
    ns = list(range(2, 51))
    ax = axes[0]
    lay_sum = sum(k for _, k in rtc.LAYERS)
    mesh = [rtc.topology_load(n, "mesh", 1500) for n in ns]
    sfu = [rtc.topology_load(n, "sfu", 1500) for n in ns]
    sim = [rtc.topology_load(n, "sfu", lay_sum, recv_kbps=rtc.LAYERS[0][1]) for n in ns]
    ax.plot(ns, [x["client_up"] / 1000 for x in mesh], color="tab:red", lw=4, alpha=0.5,
            label="mesh: up (and down), (n-1) x 1.5 Mb/s")
    ax.plot(ns, [x["client_down"] / 1000 for x in sfu], color="tab:blue",
            label="SFU, 720p from everyone: down")
    ax.plot(ns, [x["client_down"] / 1000 for x in sim], color="tab:cyan",
            label="SFU + simulcast, 180p tiles: down")
    ax.plot(ns, [x["client_up"] / 1000 for x in sim], color="tab:cyan", ls="--",
            label="SFU + simulcast: up (all 3 layers, 2.15 Mb/s)")
    ax.plot(ns, [1.5] * len(ns), color="tab:green", ls="--",
            label="SFU up without simulcast; MCU up and down (1.5 Mb/s)")
    ax.axhline(10, color="grey", ls=":", lw=1)
    ax.text(30, 11, "a 10 Mb/s home uplink", fontsize=8, color="grey")
    ax.set_yscale("log")
    ax.set_xlabel("participants on camera")
    ax.set_ylabel("per-participant bandwidth (Mb/s, log)")
    ax.set_title("What each participant sends and receives")
    ax.legend(fontsize=7, loc="lower right")
    ax.grid(True, which="both", alpha=0.3)
    ax = axes[1]
    for mode, col, lab, kw in (("sfu", "tab:blue", "SFU, 720p to all", {}),
                               ("sfu", "tab:cyan", "SFU + simulcast, 180p tiles",
                                {"recv_kbps": rtc.LAYERS[0][1]}),
                               ("mcu", "tab:green", "MCU", {})):
        send = lay_sum if "simulcast" in lab else 1500
        ax.plot(ns, [rtc.topology_load(n, mode, send, **kw)["server_out"] / 1000 for n in ns],
                color=col, label=f"{lab}: egress")
    ax.plot(ns, [rtc.topology_load(n, "mcu", 1500)["transcodes"] for n in ns], color="tab:green",
            ls=":", label="MCU: decodes + encodes (count, same axis)")
    ax.set_yscale("log")
    ax.set_xlabel("participants on camera")
    ax.set_ylabel("server egress (Mb/s, log)")
    ax.set_title("Server cost: SFU egress grows as n(n-1), MCU pays in CPU")
    ax.legend(fontsize=8)
    ax.grid(True, which="both", alpha=0.3)
    save(fig, "rtc_topologies.png")

    fig, axes = plt.subplots(1, 3, figsize=(13, 4.4))
    ax = axes[0]
    tr = rtc.jitter_trace(90, seed=2)
    ds = list(range(0, 121, 5))
    ax.plot(ds, [100 * rtc.fixed_buffer(tr, d)[0] for d in ds], "o-", ms=3, color="tab:red",
            label="fixed playout delay")
    late, mean_d, _ = rtc.adaptive_buffer(tr)
    ax.scatter([mean_d], [100 * late], s=80, marker="*", color="tab:green", zorder=3,
               label=f"adaptive (p95 of last 5 s): {late:.1%} at {mean_d:.0f} ms")
    ax.set_yscale("log")
    ax.set_xlabel("added playout delay (ms)")
    ax.set_ylabel("packets late (%, log)")
    ax.set_title("Jitter buffer: delay vs late packets", fontsize=10)
    ax.legend(fontsize=7)
    ax.grid(True, which="both", alpha=0.3)
    traces = {c: rtc.cc_sim(c) for c in ("delay", "loss")}
    ax = axes[1]
    t = traces["delay"]["t"]
    ax.plot(t, [c / 1000 for c in traces["delay"]["cap"]], color="black", lw=1.5,
            label="bottleneck capacity")
    ax.plot(t, [r / 1000 for r in traces["delay"]["rate"]], color="tab:green",
            label="delay-based (GCC-like)")
    ax.plot(t, [r / 1000 for r in traces["loss"]["rate"]], color="tab:red", alpha=0.7,
            label="loss-based AIMD")
    ax.set_xlabel("time (s)")
    ax.set_ylabel("sending rate (Mb/s)")
    ax.set_title("Sending rate vs capacity", fontsize=10)
    ax.legend(fontsize=7)
    ax.grid(True, alpha=0.3)
    ax = axes[2]
    ax.plot(t, traces["loss"]["qdelay_ms"], color="tab:red", alpha=0.7, label="loss-based AIMD")
    ax.plot(t, traces["delay"]["qdelay_ms"], color="tab:green", label="delay-based (GCC-like)")
    ax.axhline(150, color="grey", ls=":", lw=1)
    ax.text(1, 170, "150 ms: conversation starts to feel laggy", fontsize=7, color="grey")
    ax.set_xlabel("time (s)")
    ax.set_ylabel("queueing delay at the bottleneck (ms)")
    ax.set_title("1 s drop-tail buffer: who keeps it empty?", fontsize=10)
    ax.legend(fontsize=7, loc="upper right")
    ax.grid(True, alpha=0.3)
    save(fig, "rtc_media.png")


def main() -> None:
    os.makedirs(IMG, exist_ok=True)
    print("Simulating load balancers...")
    results, healthy = run_all(N_LB)
    fig_lb(results, healthy)
    fig_balls()
    fig_bounded()
    fig_setup()
    fig_hol()
    fig_cdn()
    fig_ws()
    fig_storm()
    fig_rtc()


if __name__ == "__main__":
    main()
