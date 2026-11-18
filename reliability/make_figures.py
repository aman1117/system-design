"""
Draws every figure in reliability/README.md from the module's own simulations.

  retry_jitter.png          retry waves with and without jitter; calls and completion time
  goodput_vs_load.png       congestion collapse: goodput vs offered load, with/without shedding
  metastable_timeline.png   a trigger, a retry storm that outlives it, and four mitigations
  limiter_accuracy.png      what each rate limiter really lets through in a sliding window
  distributed_limiter.png   overshoot vs sync interval for a limit shared by 10 gateways
  shuffle_sharding.png      blast radius vs shard size; overlap distribution vs the formula
  circuit_breaker.png       a 30-s outage with and without a breaker
  retry_amplification.png   success vs load of k attempts; amplification through a call stack
  hedged_requests.png       tail latency vs hedge delay and the extra load it costs
  graceful_shutdown.png     failed requests per rolling deploy by shutdown policy; preStop sweep

Uses matplotlib + numpy (the only file in this folder that does). ~30 s.

Run:
    python reliability/make_figures.py
"""
from __future__ import annotations

import os
import random
import time
from math import comb

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402

from draining import pre_stop_sweep, table  # noqa: E402
from metastable import MITIGATIONS, goodput_curve, simulate  # noqa: E402
from rate_limiters import accuracy_table, simulate_distributed  # noqa: E402
from resilience import (BACKOFFS, percentile, retry_math, simulate_breaker,  # noqa: E402
                        simulate_contention, simulate_hedging, stack_amplification)
from shuffle_sharding import overlap_histogram, overlap_pmf, simulate as shard_sim  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
IMAGES = os.path.join(HERE, "images")
COLORS = {"none": "#d62728", "exponential": "#ff7f0e", "full": "#2ca02c", "equal": "#9467bd",
          "decorrelated": "#1f77b4", "no_retries": "#7f7f7f", "budget": "#1f77b4",
          "shed": "#2ca02c", "lifo": "#9467bd"}


def save(fig, name):
    fig.tight_layout()
    path = os.path.join(IMAGES, name)
    fig.savefig(path, dpi=120)
    plt.close(fig)
    print(f"  wrote images/{name} ({os.path.getsize(path) / 1024:.0f} KB)")


def fig_retry_jitter():
    fig, axes = plt.subplots(1, 3, figsize=(13, 4.2))
    ax = axes[0]
    for kind in ("exponential", "full"):
        arr = simulate_contention(kind)["arrivals"]
        slots = np.arange(0, 100)
        ax.step(slots * 10, [arr.get(int(s), 0) for s in slots], where="post", color=COLORS[kind],
                label=f"{kind}" + (" (no jitter)" if kind == "exponential" else " jitter"))
    ax.axhline(5, color="k", ls=":", lw=1, label="server capacity (5 per slot)")
    ax.set_xlabel("time since the outage ended (ms)")
    ax.set_ylabel("attempts per 10-ms slot")
    ax.set_title("100 clients retry at once")
    ax.set_ylim(0, 105)
    ax.legend(fontsize=8)
    clients = [10, 25, 50, 100, 150, 200]
    for kind in BACKOFFS:
        runs = [simulate_contention(kind, clients=c) for c in clients]
        axes[1].plot(clients, [r["calls"] for r in runs], "o-", color=COLORS[kind], label=kind)
        axes[2].plot(clients, [max(r["done_at"], 1e-3) for r in runs], "o-", color=COLORS[kind],
                     label=kind)
    axes[1].set_xlabel("contending clients")
    axes[1].set_ylabel("total calls (work)")
    axes[1].set_title("Work: jitter cuts calls 2-3x")
    axes[1].legend(fontsize=8)
    axes[2].set_xlabel("contending clients")
    axes[2].set_ylabel("time until the last client succeeds (s)")
    axes[2].set_yscale("log")
    axes[2].set_title("Completion time (cap 10 s)")
    axes[2].legend(fontsize=8)
    save(fig, "retry_jitter.png")


def fig_goodput():
    loads = [20, 40, 60, 80, 90, 100, 110, 120, 150, 200, 250, 300]
    fig, ax = plt.subplots(figsize=(10, 4.8))
    ax.plot(loads, [min(x, 100) for x in loads], "k:", label="ideal: min(offered, capacity)")
    labels = {"none": "FIFO (with or without client retries: identical)",
              "shed": "deadline drop + admission control", "lifo": "adaptive LIFO"}
    for m in ("none", "shed", "lifo"):
        g = goodput_curve(loads, m)
        ax.plot(loads, g, "o-", color=COLORS[m], label=labels[m])
        print(f"    goodput {m}: " + ", ".join(f"{x}:{y:.0f}" for x, y in zip(loads, g)))
    ax.axvline(100, color="gray", lw=0.8)
    ax.set_xlabel("offered load (new requests/s); capacity = 100 req/s, timeout 1 s")
    ax.set_ylabel("goodput (replies within the timeout / s)")
    ax.set_title("Congestion collapse: past capacity, an unprotected server does only useless work")
    ax.legend()
    save(fig, "goodput_vs_load.png")


def fig_metastable():
    fig, axes = plt.subplots(1, 3, figsize=(13, 4.2))
    runs = {m: simulate(m) for m in MITIGATIONS}
    t = np.arange(len(runs["none"]["goodput"]))
    for ax in axes:
        ax.axvspan(20, 30, color="orange", alpha=0.2, label="trigger: capacity 40%")
    for m, s in runs.items():
        axes[0].plot(t, s["goodput"], color=COLORS[m], label=m, lw=1.2)
    axes[0].set_title("Goodput (offered: 70 req/s)")
    axes[0].set_ylabel("successful replies / s")
    for m in ("none", "budget", "shed"):
        axes[1].plot(t, runs[m]["arrivals"], color=COLORS[m], label=m, lw=1.2)
    axes[1].axhline(100, color="k", ls=":", lw=1, label="capacity")
    axes[1].set_title("Attempts reaching the server")
    axes[1].set_ylabel("attempts / s (new + retries)")
    for m, s in runs.items():
        axes[2].plot(t, np.maximum(s["queue"], 0.5), color=COLORS[m], label=m, lw=1.2)
    axes[2].set_yscale("log")
    axes[2].set_title("Queue length")
    axes[2].set_ylabel("requests waiting")
    for ax in axes:
        ax.set_xlabel("time (s)")
        ax.legend(fontsize=7)
    save(fig, "metastable_timeline.png")


def fig_limiters():
    rows = accuracy_table()
    names = [r["limiter"] for r in rows]
    fig, axes = plt.subplots(1, 2, figsize=(13, 4.5), gridspec_kw={"width_ratios": [3, 2]})
    x = np.arange(len(rows))
    for i, trace in enumerate(["boundary attack", "ramp attack", "bursty", "poisson 2x"]):
        axes[0].bar(x + (i - 1.5) * 0.2, [r[trace] for r in rows], 0.2, label=trace)
    axes[0].axhline(1, color="k", ls=":", lw=1)
    axes[0].set_xticks(x)
    axes[0].set_xticklabels(names, rotation=20, fontsize=8)
    axes[0].set_ylabel("max admitted in any 1-s window / limit")
    axes[0].set_ylim(0, 2.4)
    axes[0].set_title("Same headline policy (100 req/s), different promises")
    axes[0].legend(fontsize=8, ncol=4, loc="upper center")
    axes[1].bar(x, [r["false allow %"] for r in rows], 0.6, label="allowed, exact log would deny",
                color="#d62728")
    axes[1].bar(x, [r["false deny %"] for r in rows], 0.6,
                bottom=[r["false allow %"] for r in rows],
                label="denied, exact log would allow", color="#1f77b4")
    axes[1].set_xticks(x)
    axes[1].set_xticklabels(names, rotation=20, fontsize=8)
    axes[1].set_ylabel("% of requests (bursty trace)")
    axes[1].set_title("Disagreement with the exact sliding log")
    axes[1].legend(fontsize=8)
    save(fig, "limiter_accuracy.png")


def fig_distributed():
    syncs = [0.005, 0.01, 0.02, 0.05, 0.1, 0.2, 0.5, 1.0]
    fig, axes = plt.subplots(1, 2, figsize=(12, 4.3))
    for demand in (150, 300, 600):
        over, rts = [], []
        for s in syncs:
            adm, rt = simulate_distributed("sync", 10, 100, demand, 30.0, random.Random(7), sync=s)
            over.append(sum(adm) / len(adm) / 100)
            rts.append(rt / 30.0)
        axes[0].plot(syncs, over, "o-", label=f"local + sync, demand {demand}/s")
        axes[0].plot(syncs, [min(demand / 100, 1 + demand * s / 100) for s in syncs], ":",
                     color=axes[0].lines[-1].get_color(), lw=1)
        if demand == 300:
            axes[1].plot(syncs, rts, "o-", color="#2ca02c", label="local + sync (10 nodes)")
            axes[1].axhline(demand, color="#d62728", ls="--",
                            label="central counter (demand 300/s)")
    axes[0].axhline(1, color="k", lw=1, label="central counter (exact)")
    axes[0].set_xscale("log")
    axes[0].set_xlabel("sync interval S (s)")
    axes[0].set_ylabel("admitted / limit (limit 100 req/s)")
    axes[0].set_title("Overshoot ~ 1 + demand x S / limit (dotted)")
    axes[0].legend(fontsize=8)
    axes[1].set_xscale("log")
    axes[1].set_yscale("log")
    axes[1].set_xlabel("sync interval S (s)")
    axes[1].set_ylabel("round trips to the shared store / s")
    axes[1].set_title("Coordination cost")
    axes[1].legend(fontsize=8)
    save(fig, "distributed_limiter.png")


def fig_shuffle():
    n = 100
    ks = list(range(1, 11))
    fig, axes = plt.subplots(1, 2, figsize=(12, 4.3))
    axes[0].plot(ks, [1.0] * len(ks), "s-", color="#d62728", label="no sharding: all down")
    axes[0].plot(ks, [k / n for k in ks], "o-", color="#ff7f0e", label="cells of k: k/n down")
    axes[0].plot(ks, [1 / comb(n, k) for k in ks], "o-", color="#2ca02c",
                 label="shuffle shards: 1/C(n,k) down")
    axes[0].plot(ks, [1 - comb(n - k, k) / comb(n, k) for k in ks], "--", color="#2ca02c",
                 label="shuffle shards: degraded (>=1 worker lost)")
    sim = [shard_sim("cells", n, k, trials=10)[0] for k in (2, 5, 10)]
    axes[0].plot([2, 5, 10], sim, "kx", ms=9, label="simulated (cells)")
    axes[0].set_yscale("log")
    axes[0].set_xlabel("shard size k (workers per customer), n = 100 workers")
    axes[0].set_ylabel("fraction of other customers affected")
    axes[0].set_title("Blast radius of one poison customer")
    axes[0].legend(fontsize=8)
    k = 5
    m = np.arange(k + 1)
    axes[1].bar(m - 0.2, overlap_pmf(n, k), 0.4, label="formula C(k,m)C(n-k,k-m)/C(n,k)")
    emp = overlap_histogram(n, k, 200000)
    axes[1].bar(m + 0.2, [max(e, 1e-9) for e in emp], 0.4, label="200,000 random pairs")
    axes[1].set_yscale("log")
    axes[1].set_ylim(1e-9, 2)
    axes[1].set_xlabel("workers shared with another customer (n = 100, k = 5)")
    axes[1].set_ylabel("probability")
    axes[1].set_title("Overlap of two shuffle shards")
    axes[1].legend(fontsize=8)
    save(fig, "shuffle_sharding.png")


def fig_breaker():
    off, on = simulate_breaker(False), simulate_breaker(True)
    t = np.arange(len(off["sent"]))
    fig, axes = plt.subplots(2, 1, figsize=(11, 5.6), sharex=True)
    for ax in axes:
        ax.axvspan(20, 50, color="orange", alpha=0.15, label="dependency hangs")
        for tt, _, b in on["transitions"]:
            ax.axvline(tt, color={"open": "#d62728", "half_open": "#ff7f0e",
                                  "closed": "#2ca02c"}[b], lw=0.8, ls="--")
    axes[0].plot(t, off["sent"], color="#d62728", label="no breaker")
    axes[0].plot(t, on["sent"], color="#2ca02c",
                 label="with breaker (dashed: open/half-open/closed)")
    axes[0].set_ylabel("calls sent / s")
    axes[0].set_title("Calls to the dependency (50 req/s, 1 s timeout; breaker: 50% of last 20, "
                      "open 5 s, 3 probes)")
    axes[0].set_ylim(-3, 85)
    axes[0].legend(fontsize=8, loc="upper center", ncol=3)
    axes[1].plot(t, off["busy"], color="#d62728", label="no breaker")
    axes[1].plot(t, on["busy"], color="#2ca02c", label="with breaker")
    axes[1].set_ylabel("caller thread-seconds / s")
    axes[1].set_xlabel("time (s)")
    axes[1].set_title("Threads the caller ties up waiting (≈ concurrency by Little's law)")
    axes[1].legend(fontsize=8, loc="upper right")
    save(fig, "circuit_breaker.png")


def fig_amplification():
    fig, axes = plt.subplots(1, 3, figsize=(13, 4.2))
    p = np.linspace(0.0, 0.9, 91)
    for k in (1, 2, 3, 4):
        axes[0].plot(p, [retry_math(x, k)[0] for x in p], label=f"k={k} attempts")
        axes[1].plot(p, [retry_math(x, k)[1] for x in p], label=f"k={k} attempts")
    axes[0].set_xlabel("probability an attempt fails (independent)")
    axes[0].set_ylabel("P(success) = 1 - p^k")
    axes[0].set_title("Retries buy availability...")
    axes[0].legend(fontsize=8)
    axes[1].set_xlabel("probability an attempt fails (independent)")
    axes[1].set_ylabel("attempts per request = (1 - p^k)/(1 - p)")
    axes[1].set_title("...with load, worst exactly when overloaded")
    axes[1].legend(fontsize=8)
    depths = [1, 2, 3, 4, 5]
    axes[2].plot(depths, [stack_amplification(d, 3, requests=50) for d in depths], "o-",
                 color="#d62728", label="3 attempts per layer (3^depth)")
    axes[2].plot(depths, [stack_amplification(d, 2, requests=50) for d in depths], "o-",
                 color="#ff7f0e", label="2 attempts per layer (2^depth)")
    axes[2].plot(depths, [stack_amplification(d, 3, requests=50, edge_only=True) for d in depths],
                 "s--", color="#1f77b4", label="3 attempts at the edge only")
    axes[2].plot(depths, [stack_amplification(d, 3, ratio=0.1) for d in depths], "o-",
                 color="#2ca02c", label="3 attempts + 10% budget per layer")
    axes[2].set_yscale("log")
    axes[2].set_xticks(depths)
    axes[2].set_xlabel("depth of the call stack")
    axes[2].set_ylabel("calls reaching the failing layer per request")
    axes[2].set_title("Amplification when the bottom is down")
    axes[2].legend(fontsize=8)
    save(fig, "retry_amplification.png")


def fig_hedging():
    base, _ = simulate_hedging(None)
    fig, axes = plt.subplots(1, 2, figsize=(12, 4.3))
    p95 = percentile(base, 95)
    for d, label in ((None, "no hedging"), (p95, f"hedge at p95 = {p95 * 1000:.0f} ms"),
                     (0.05, "hedge at 50 ms")):
        lat, extra = simulate_hedging(d)
        s = np.sort(lat) * 1000
        ccdf = 1 - np.arange(len(s)) / len(s)
        axes[0].plot(s, ccdf, label=label + (f" (+{extra * 100:.1f}% load)" if d else ""))
    axes[0].set_xscale("log")
    axes[0].set_yscale("log")
    axes[0].set_xlabel("latency (ms)")
    axes[0].set_ylabel("P(latency > x)")
    axes[0].set_title("Latency tail (2% of calls hit a 100-500 ms hiccup)")
    axes[0].legend(fontsize=8)
    delays = [0.012, 0.015, 0.02, 0.03, 0.05, 0.1, 0.2, 0.4]
    p99, p999, extras = [], [], []
    for d in delays:
        lat, extra = simulate_hedging(d)
        p99.append(percentile(lat, 99) * 1000)
        p999.append(percentile(lat, 99.9) * 1000)
        extras.append(extra * 100)
    ms = [d * 1000 for d in delays]
    axes[1].plot(ms, p99, "o-", label="p99")
    axes[1].plot(ms, p999, "s-", label="p99.9")
    axes[1].axhline(percentile(base, 99) * 1000, color="gray", ls=":", label="p99 without hedging")
    axes[1].set_xscale("log")
    axes[1].set_xticks([10, 20, 50, 100, 200, 400])
    axes[1].set_xticklabels(["10", "20", "50", "100", "200", "400"])
    axes[1].minorticks_off()
    axes[1].set_xlabel("hedge delay (ms)")
    axes[1].set_ylabel("latency (ms)")
    twin = axes[1].twinx()
    twin.plot(ms, extras, "^--", color="#d62728", label="extra load")
    twin.set_ylabel("extra requests sent (%)", color="#d62728")
    axes[1].set_title("Earlier hedge: shorter tail, more load")
    h1, l1 = axes[1].get_legend_handles_labels()
    h2, l2 = twin.get_legend_handles_labels()
    axes[1].legend(h1 + h2, l1 + l2, fontsize=8, loc="upper center")
    save(fig, "hedged_requests.png")


def fig_draining():
    rows = table()
    names = [r[0] for r in rows]
    fig, axes = plt.subplots(1, 2, figsize=(13, 4.6), gridspec_kw={"width_ratios": [3, 2]})
    x = np.arange(len(rows))
    axes[0].bar(x, [r[1] for r in rows], 0.6, color="#d62728",
                label="refused: routed to an instance that stopped accepting")
    axes[0].bar(x, [r[2] for r in rows], 0.6, bottom=[r[1] for r in rows], color="#ff7f0e",
                label="killed in flight: process exited first")
    for xi, r in zip(x, rows):
        axes[0].text(xi, r[1] + r[2] + 5, f"{r[1] + r[2]:.0f}", ha="center", fontsize=9)
    axes[0].set_xticks(x)
    axes[0].set_xticklabels([n.replace(", ", ",\n").replace(" + ", " +\n") for n in names],
                            fontsize=8)
    axes[0].set_ylabel("failed requests per rolling deploy")
    axes[0].set_title("Replacing 4 instances at 200 req/s; the LB learns 1-3 s late")
    axes[0].legend(fontsize=8, loc="upper right")
    pre = [0.0, 0.25, 0.5, 1.0, 1.5, 2.0, 2.5, 3.0, 4.0]
    for prop, color in (((0.5, 1.0), "#2ca02c"), ((1.0, 3.0), "#1f77b4")):
        vals = pre_stop_sweep(pre, prop)
        axes[1].plot(pre, vals, "o-", color=color,
                     label=f"LB propagation {prop[0]:g}-{prop[1]:g} s")
        axes[1].axvline(prop[1], color=color, ls=":", lw=1)
        print(f"    preStop sweep {prop}: "
              + ", ".join(f"{p}:{v:.1f}" for p, v in zip(pre, vals)))
    axes[1].set_xlabel("preStop delay: keep serving after termination starts (s)")
    axes[1].set_ylabel("failed requests per rolling deploy")
    axes[1].set_title("Lame duck: wait out the propagation delay")
    axes[1].legend(fontsize=9)
    axes[1].grid(alpha=0.3)
    for r in rows:
        print(f"    {r[0]}: refused {r[1]:.1f}, killed {r[2]:.1f} of {r[3]:.0f}")
    save(fig, "graceful_shutdown.png")


def main():
    t0 = time.time()
    os.makedirs(IMAGES, exist_ok=True)
    for f in (fig_retry_jitter, fig_goodput, fig_metastable, fig_limiters, fig_distributed,
              fig_shuffle, fig_breaker, fig_amplification, fig_hedging, fig_draining):
        f()
    print(f"done in {time.time() - t0:.0f} s")


if __name__ == "__main__":
    main()
