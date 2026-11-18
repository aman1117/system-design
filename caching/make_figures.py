"""
Draws every figure in caching/README.md from this folder's own simulations (no hand-drawn
numbers). Deterministic; ~60-90 s.

Run:
    python caching/make_figures.py                 writes caching/images/*.png
    python caching/make_figures.py stampede cost   only the figures whose function names match
"""
from __future__ import annotations

import os
import sys

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402

from cache_sim import (COST, POLICY_NAMES, che_lru_hit_ratio,  # noqa: E402
                       cost_optimum, cost_per_month, hit_ratio, lru_curve, percentile,
                       sample_latencies, windowed_hit_ratio)
from expiry import simulate as expiry_sim  # noqa: E402
from hot_keys import shard_loads  # noqa: E402
from stampede import simulate  # noqa: E402
from workloads import (harmonic, loop_trace, scan_polluted,  # noqa: E402
                       shifting_hot_set, top_k_share, zipf_buckets, zipf_probs, zipf_trace)

HERE = os.path.dirname(os.path.abspath(__file__))
IMG = os.path.join(HERE, "images")
COLORS = {"FIFO": "#9e9e9e", "LRU": "#1f77b4", "CLOCK": "#17becf", "LFU": "#8c564b",
          "ARC": "#ff7f0e", "W-TinyLFU": "#2ca02c", "S3-FIFO": "#d62728", "Belady": "black"}


def save(fig, name):
    fig.tight_layout()
    path = os.path.join(IMG, name)
    fig.savefig(path, dpi=120)
    plt.close(fig)
    print(f"  wrote images/{name} ({os.path.getsize(path) / 1024:.0f} KB)")


def fig_zipf():
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.6))
    n = 100_000
    ranks = np.arange(1, n + 1)
    for alpha in (0.6, 0.8, 1.0, 1.2):
        p = ranks ** -alpha / harmonic(n, alpha)
        a.loglog(ranks, p, label=f"alpha = {alpha}")
        fr = np.logspace(-5, 0, 60)
        b.semilogx(fr * 100, [top_k_share(n, alpha, max(1, int(f * n))) * 100 for f in fr],
                   label=f"alpha = {alpha}")
    a.set_xlabel("popularity rank r")
    a.set_ylabel("P(request is for key r)")
    a.set_title("Zipf: p(r) = r^-alpha / H(N, alpha), N = 100,000")
    a.grid(True, which="major", alpha=0.3)
    a.legend()
    b.axvline(1, color="gray", ls=":")
    b.set_xlabel("top keys cached (% of the catalogue, log scale)")
    b.set_ylabel("% of requests they receive")
    b.set_title("Best-case hit ratio of a cache holding the top k keys")
    b.grid(True, alpha=0.3)
    b.legend()
    save(fig, "zipf_popularity.png")


def fig_hit_curves():
    n_keys, length = 10_000, 60_000
    sizes = [10, 25, 50, 100, 250, 500, 1000, 2000]
    fig, axes = plt.subplots(1, 3, figsize=(13, 4.6), sharey=True)
    for ax, alpha in zip(axes, (0.8, 1.0, 1.2)):
        trace = zipf_trace(n_keys, alpha, length, seed=1)
        for name in POLICY_NAMES:
            hs = [hit_ratio(name, c, trace) * 100 for c in sizes]
            ax.semilogx([c / n_keys * 100 for c in sizes], hs, marker="o", ms=3,
                        label=name, color=COLORS[name], ls="--" if name == "Belady" else "-")
        ax.set_title(f"Zipf alpha = {alpha} (10,000 keys)")
        ax.set_xlabel("cache size (% of keys, log scale)")
        ax.grid(True, alpha=0.3)
    axes[0].set_ylabel("hit ratio (%), warm cache")
    axes[0].legend(fontsize=8, loc="upper left")
    save(fig, "hit_ratio_curves.png")


def fig_scan_shift():
    n_keys, length, cache = 10_000, 60_000, 500
    traces = {"scan-polluted": (scan_polluted(n_keys, 1.0, length, seed=2), 0.5),
              "loop (1,100 keys, C=1,000)": (loop_trace(1100, 22_000), 0.5),
              "shifting hot set": (shifting_hot_set(n_keys, 1.0, length, phases=4, seed=3), 0.0)}
    fig, (a, b) = plt.subplots(1, 2, figsize=(13, 4.8), gridspec_kw={"width_ratios": [1.2, 1]})
    width = 0.8 / len(POLICY_NAMES)
    for j, name in enumerate(POLICY_NAMES):
        vals = []
        for label, (trace, warm) in traces.items():
            c = 1000 if label.startswith("loop") else cache
            vals.append(hit_ratio(name, c, trace, warmup=warm) * 100)
        bars = a.bar(np.arange(3) + (j - 3.5) * width, vals, width, label=name,
                     color=COLORS[name])
        a.text(bars[1].get_x() + width / 2, vals[1] + 1, f"{vals[1]:.0f}", ha="center",
               fontsize=7)
    a.set_ylim(0, 118)
    a.set_xticks(range(3))
    a.set_xticklabels(list(traces))
    a.set_ylabel("hit ratio (%)")
    a.set_title("Patterns that break naive policies (cache = 500 unless noted)")
    a.legend(fontsize=8, ncol=4)
    a.grid(True, axis="y", alpha=0.3)
    trace = traces["shifting hot set"][0]
    window = 1500
    for name in ("LRU", "LFU", "ARC", "W-TinyLFU", "S3-FIFO"):
        hs = windowed_hit_ratio(name, cache, trace, window)
        b.plot(np.arange(1, len(hs) + 1) * window / 1000, np.array(hs) * 100, label=name,
               color=COLORS[name])
    for k in range(1, 4):
        b.axvline(k * length / 4 / 1000, color="gray", ls=":")
    b.set_xlabel("requests (thousands); dotted = hot set changes")
    b.set_ylabel(f"hit ratio per {window:,} requests (%)")
    b.set_title("Shifting hot set: LFU's stale counts never recover")
    b.legend(fontsize=8)
    b.grid(True, alpha=0.3)
    save(fig, "scan_and_shift.png")


def fig_che():
    n_keys = 10_000
    sizes = [5, 10, 25, 50, 100, 250, 500, 1000, 2500, 5000]
    fig, axes = plt.subplots(1, 2, figsize=(12, 4.6))
    for ax, alpha in zip(axes, (0.8, 1.0)):
        trace = zipf_trace(n_keys, alpha, 200_000, seed=4)
        sim = lru_curve(trace, sizes)
        probs = zipf_probs(n_keys, alpha)
        dense = np.unique(np.logspace(0, np.log10(n_keys - 1), 40).astype(int))
        ax.semilogx(dense / n_keys * 100, [che_lru_hit_ratio(probs, int(c)) * 100 for c in dense],
                    color=COLORS["LRU"], label="Che's approximation (LRU)")
        ax.semilogx(np.array(sizes) / n_keys * 100, np.array(sim) * 100, "o",
                    color=COLORS["LRU"], label="simulated LRU (Mattson, one pass)")
        ax.semilogx(dense / n_keys * 100, [top_k_share(n_keys, alpha, int(c)) * 100
                                           for c in dense],
                    color=COLORS["W-TinyLFU"], ls="--", label="ideal: top-C keys pinned")
        ax.set_title(f"Zipf alpha = {alpha}: LRU vs the frequency ideal")
        ax.set_xlabel("cache size (% of keys, log scale)")
        ax.set_ylabel("hit ratio (%)")
        ax.grid(True, alpha=0.3)
        ax.legend(fontsize=9)
    save(fig, "lru_che.png")


def fig_stampede():
    rate, ttl, compute, duration = 2000.0, 5.0, 0.2, 21.0
    fig, axes = plt.subplots(2, 2, figsize=(12, 6.4), sharex=True)
    width = 0.05
    t = np.arange(int(duration / width)) * width
    for ax, s in zip(axes.flat, ("none", "singleflight", "xfetch", "swr")):
        res = simulate(s, rate, ttl, compute, duration, seed=7)
        calls = np.array(res.calls_per_bucket(width, duration))
        blocked = sum(1 for w in res.waits if w > 0)
        ax.plot(t, calls, color="#d62728", drawstyle="steps-post")
        ax.set_title(f"{s}: {len(res.calls):,} backend calls, {blocked:,} clients waited, "
                     f"{res.stale_served:,} stale", fontsize=10)
        ax.set_ylabel("backend queries per 50 ms")
        ax.grid(True, alpha=0.3)
    for ax in axes[1]:
        ax.set_xlabel("time (s); one hot key, 2,000 req/s, TTL 5 s, recompute 200 ms")
    save(fig, "stampede.png")


def fig_avalanche():
    fig, ax = plt.subplots(figsize=(12, 4.6))
    width, duration = 0.1, 60.0
    t = np.arange(int(duration / width)) * width
    for label, kw, color in (("cold start (empty cache)", dict(preload=False), "#7f7f7f"),
                             ("all written at t=0, same TTL", dict(preload=True), "#d62728"),
                             ("all written at t=0, TTL +-20% jitter",
                              dict(preload=True, jitter=0.2), "#2ca02c")):
        res = simulate("singleflight", rate=20_000, ttl=20.0, compute=0.05, duration=duration,
                       n_keys=2000, alpha=0.8, seed=11, **kw)
        b = np.array(res.calls_per_bucket(width, duration)) / width
        ax.plot(t, b, label=f"{label}: peak {b.max():,.0f}/s", color=color, lw=1.2,
                drawstyle="steps-post")
    ax.set_yscale("symlog", linthresh=100)
    ax.set_xlabel("time (s); 2,000 keys (Zipf 0.8), 20,000 req/s, TTL 20 s, singleflight per key")
    ax.set_ylabel("backend queries/s (symlog)")
    ax.set_title("Cache avalanche: synchronized expiry vs TTL jitter")
    ax.legend(loc="upper right", fontsize=9)
    ax.grid(True, alpha=0.3)
    save(fig, "avalanche.png")


def fig_latency():
    hs = [0.5, 0.7, 0.8, 0.9, 0.95, 0.97, 0.98, 0.99, 0.995, 0.999]
    mean, p50, p99 = [], [], []
    for h in hs:
        lat = sample_latencies(h, n=40_000, seed=5)
        mean.append(sum(lat) / len(lat))
        p50.append(percentile(lat, 50))
        p99.append(percentile(lat, 99))
    miss = [(1 - h) * 100 for h in hs]
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.6))
    a.plot(miss, mean, "o-", label="mean")
    a.plot(miss, p50, "s-", label="p50")
    a.plot(miss, p99, "^-", label="p99")
    a.axvline(1.0, color="gray", ls=":")
    a.set_xscale("log")
    a.invert_xaxis()
    a.set_xlabel("miss ratio (%) - log scale, better to the right")
    a.set_ylabel("latency (ms)")
    a.set_title("Hit 0.5 ms, miss +10 ms: p99 only drops once misses < 1%")
    a.legend()
    a.grid(True, alpha=0.3)
    qps = 100_000
    b.plot([h * 100 for h in hs], [qps * (1 - h) for h in hs], "o-", color="#d62728")
    b.set_yscale("log")
    b.set_xlabel("hit ratio (%)")
    b.set_ylabel("database QPS (log scale)")
    b.set_title("Backend load = QPS x miss ratio (100,000 req/s)")
    for h in (0.9, 0.99, 0.999):
        b.annotate(f"{qps * (1 - h):,.0f}/s", (h * 100, qps * (1 - h)), textcoords="offset points",
                   xytext=(-75, -4))
    b.set_ylim(50, 1e5)
    b.grid(True, which="both", alpha=0.3)
    save(fig, "latency_vs_hit_ratio.png")


def fig_cost():
    cfg = COST
    buckets = zipf_buckets(cfg["n_objects"], cfg["alpha"])
    opt_f, opt_c, opt_h, opt = cost_optimum(cfg, buckets)
    table = [0.001, 0.01, 0.1, 0.2, 0.3, 0.5, 1.0]          # the README table's rows
    fr = np.array(sorted(set(np.logspace(-4, 0, 81)) | set(np.linspace(0.1, 0.6, 201))
                         | set(table) | {opt_f}))
    rows = []
    for f in fr:
        c = int(cfg["n_objects"] * f)
        h = che_lru_hit_ratio(buckets, c, bucketed=True)
        rows.append(cost_per_month(c, h, cfg))
    ram = [r["ram"] for r in rows]
    db = [r["db"] for r in rows]
    total = [r["total"] for r in rows]
    i = int(np.argmin(np.abs(fr - opt_f)))                  # the exact optimum (cost_optimum)
    fig, ax = plt.subplots(figsize=(11, 4.8))
    x = fr * 100
    ax.plot(x, ram, label="cache RAM", color="#1f77b4")
    ax.plot(x, db, label="database nodes for the misses", color="#d62728", drawstyle="steps-mid")
    ax.plot(x, total, label="total", color="black", lw=2)
    tx = [k for k, f in enumerate(fr) if f in table]
    ax.plot(x[tx], [total[k] for k in tx], "s", color="#7f7f7f", ms=5,
            label="rows of the README table")
    ax.plot(x[i], total[i], "o", color="black")
    ax.annotate(f"minimum \${total[i]:,.0f}/month at {x[i]:.1f}% of the catalogue\n"
                f"({rows[i]['gb']:,.0f} GB, LRU hit ratio "
                f"{1 - rows[i]['miss_qps'] / cfg['qps']:.1%}, {rows[i]['db_nodes']} DB nodes)",
                (x[i], total[i]), textcoords="axes fraction", xytext=(0.40, 0.30),
                arrowprops=dict(arrowstyle="->"))
    ax.set_xscale("log")
    ax.set_xlabel("cache size (% of 10^9 objects of 4 KB, log scale)")
    ax.set_ylabel("\$ per month")
    ax.set_title("Cost model: 300k reads/s, Zipf 0.9; \$10/GB-month RAM, "
                 "\$1,500/month per 5,000-QPS DB node")
    ax.legend()
    ax.grid(True, which="both", alpha=0.3)
    save(fig, "cost_curve.png")


def fig_hot_keys():
    fig, axes = plt.subplots(1, 3, figsize=(13, 4.2), sharey=True)
    for ax, scheme, title in zip(axes, ("baseline", "l1_local", "replicate_hot"),
                                 ("baseline: consistent hashing", "+ L1 cache (100 keys, 1 s TTL)",
                                  "+ top-10 keys x 8 copies")):
        r = shard_loads(scheme)
        loads = np.array(r["loads"]) / (200_000 / 100_000)
        ax.bar(range(len(loads)), loads, color="#1f77b4")
        ax.axhline(loads.mean(), color="gray", ls="--", label=f"mean {loads.mean():,.0f}/s")
        ax.set_title(f"{title}\nmax/mean {r['max_over_mean']:.2f}", fontsize=10)
        ax.set_xlabel("shard")
        ax.legend(fontsize=9)
        ax.grid(True, axis="y", alpha=0.3)
    axes[0].set_ylabel("requests/s reaching the shard")
    save(fig, "hot_keys.png")


def fig_expiry():
    fig, (a, b) = plt.subplots(1, 2, figsize=(12.5, 4.6))
    ttl = lambda r: r.uniform(30, 90)  # noqa: E731
    for label, kw, color in (("lazy expiry only", dict(active=False), "#d62728"),
                             ("+ active slow cycle (10/s)", dict(fast_cycles=False), "#ff7f0e"),
                             ("+ fast cycles (Redis default)", dict(), "#2ca02c")):
        s = expiry_sim(300, 2000.0, ttl, measure_every=2.0, **kw)
        a.plot(s["t"], [100 * x for x in s["stale_frac"]], label=label, color=color)
    a.axhline(10, color="gray", ls=":", label="10% repeat threshold")
    a.set_xlabel("time (s)")
    a.set_ylabel("expired but resident (% of keys with a TTL)")
    a.set_title("2,000 keys/s expire; reads touch only the newest 1,000 keys")
    a.legend(fontsize=9)
    a.grid(True, alpha=0.3)
    for label, pttl, color in (("one 60 s TTL", 60.0, "#d62728"),
                               ("TTL x U(0.8, 1.2)", lambda r: r.uniform(48, 72), "#2ca02c")):
        s = expiry_sim(90, 200.0, ttl, preload=(500_000, pttl), measure_every=10.0)
        b.plot(s["cycle_t"], [c for c in s["cycle_ms"]], label=label, color=color)
    b.axhline(25, color="gray", ls=":", label="slow-cycle budget: 25 ms per 100 ms")
    b.set_xlim(40, 80)
    b.set_xlabel("time (s)")
    b.set_ylabel("ms spent expiring per 100 ms window")
    b.set_title("Expiry storm: 500,000 keys written at t = 0")
    b.legend(fontsize=9, loc="upper right")
    b.grid(True, alpha=0.3)
    save(fig, "expiry.png")


def main():
    os.makedirs(IMG, exist_ok=True)
    figures = [fig_zipf, fig_hit_curves, fig_scan_shift, fig_che, fig_stampede, fig_avalanche,
               fig_latency, fig_cost, fig_hot_keys, fig_expiry]
    wanted = sys.argv[1:]
    for f in figures:
        if not wanted or any(w in f.__name__ for w in wanted):
            f()


if __name__ == "__main__":
    main()
