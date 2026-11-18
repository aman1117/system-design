"""
Draw every figure in estimation/README.md from this folder's own code (simulations and the
closed forms they verify). Deterministic; ~30-60 s.

Run:
    python estimation/make_figures.py
"""
from __future__ import annotations

import os

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402

import availability as av  # noqa: E402
import estimate as est  # noqa: E402
import queue_sim as qs  # noqa: E402
import tail  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "images")


def save(fig, name):
    os.makedirs(OUT, exist_ok=True)
    fig.tight_layout()
    path = os.path.join(OUT, name)
    fig.savefig(path, dpi=120)
    plt.close(fig)
    print(f"  wrote images/{name} ({os.path.getsize(path) / 1024:.0f} KB)")


def latency_numbers():
    fig, axes = plt.subplots(1, 2, figsize=(13, 6.2))
    for ax, table, title, color in ((axes[0], est.LATENCY_CLASSIC, "Classic numbers (~2010)",
                                     "tab:blue"),
                                    (axes[1], est.LATENCY_MODERN,
                                     "2020s, order of magnitude", "tab:orange")):
        names = [n for n, _ in table][::-1]
        vals = [v for _, v in table][::-1]
        ax.barh(names, vals, color=color)
        ax.set_xscale("log")
        ax.set_xlim(0.2, 2e9)
        for y, v in enumerate(vals):
            ax.text(v * 1.3, y, est.human_time(v * 1e-9), va="center", fontsize=8)
        for x, lab in ((1, "1 ns"), (1e3, "1 us"), (1e6, "1 ms"), (1e9, "1 s")):
            ax.axvline(x, color="grey", lw=0.6, ls=":")
            ax.text(x, len(names) - 0.4, lab, fontsize=8, color="grey", ha="center")
        ax.set_xlabel("latency (ns, log scale)")
        ax.set_title(title)
        ax.tick_params(axis="y", labelsize=8)
    save(fig, "latency_numbers.png")


def hockey_stick():
    rhos = np.linspace(0.05, 0.97, 200)
    fig, ax = plt.subplots(figsize=(10, 5.5))
    ax.plot(rhos, 1 / (1 - rhos), color="tab:blue", label="mean time in system, formula 1/(1-rho)")
    ax.plot(rhos, np.log(2) / (1 - rhos), color="tab:green", label="p50, formula ln2/(1-rho)")
    ax.plot(rhos, np.log(100) / (1 - rhos), color="tab:red", label="p99, formula ln100/(1-rho)")
    pts = [0.1, 0.3, 0.5, 0.6, 0.7, 0.8, 0.85, 0.9, 0.95]
    sims = [qs.fcfs_sim(qs.exponential(1 / r), qs.exponential(1.0), 1, 150_000, 3) for r in pts]
    ax.scatter(pts, [s["sojourn"]["mean"] for s in sims], color="tab:blue", zorder=3,
               label="simulated mean (150k customers)")
    ax.scatter(pts, [s["sojourn"]["p50"] for s in sims], color="tab:green", zorder=3,
               marker="s", label="simulated p50")
    ax.scatter(pts, [s["sojourn"]["p99"] for s in sims], color="tab:red", zorder=3, marker="^",
               label="simulated p99")
    ax.set_yscale("log")
    ax.set_ylim(0.3, 200)
    ax.set_xlim(0, 1)
    ax.axvspan(0.8, 1.0, color="red", alpha=0.06)
    ax.text(0.81, 0.45, "the knee:\nsmall load changes,\nhuge latency changes", fontsize=9)
    ax.set_xlabel("utilization rho = lambda / mu")
    ax.set_ylabel("time in system / mean service time (log scale)")
    ax.set_title("M/M/1: latency vs utilization (the hockey stick)")
    ax.legend(fontsize=8, loc="upper left")
    ax.grid(alpha=0.3)
    save(fig, "hockey_stick.png")


def pooling():
    fig, axes = plt.subplots(1, 2, figsize=(13, 5.2))
    ax = axes[0]
    rhos = np.linspace(0.05, 0.97, 120)
    for c, col in ((1, "tab:red"), (2, "tab:orange"), (4, "tab:green"), (16, "tab:blue"),
                   (64, "tab:purple")):
        ax.plot(rhos, [qs.mmc_wq(r * c, 1.0, c) for r in rhos], color=col,
                label=f"one queue, {c} server{'s' if c > 1 else ''} (Erlang C)")
    pts = [0.5, 0.7, 0.8, 0.9]
    ax.scatter(pts, [qs.fcfs_sim(qs.exponential(1 / (4 * r)), qs.exponential(1.0), 4, 100_000,
                                 5)["wait"]["mean"] for r in pts], color="tab:green", zorder=3,
               label="simulated M/M/4")
    ax.set_yscale("log")
    ax.set_ylim(1e-3, 50)
    ax.set_xlabel("utilization per server")
    ax.set_ylabel("mean wait / mean service time (log)")
    ax.set_title("Pooling: same utilization, one shared queue")
    ax.legend(fontsize=8)
    ax.grid(alpha=0.3)

    ax = axes[1]
    cs = [1, 2, 4, 8, 16, 32, 64, 128, 256]
    for slo, col in ((1.0, "tab:red"), (2.0, "tab:orange"), (5.0, "tab:green"),
                     (10.0, "tab:blue")):
        ax.plot(cs, [qs.max_load_for_slo(c, 1.0, slo, 0.99) / c for c in cs], "o-", color=col,
                label=f"p99 wait <= {slo:g} x service time")
    ax.set_xscale("log", base=2)
    ax.set_xticks(cs)
    ax.set_xticklabels([str(c) for c in cs])
    ax.set_xlabel("servers sharing one queue (log scale)")
    ax.set_ylabel("max safe utilization")
    ax.set_ylim(0, 1)
    ax.set_title("How hot can you run? (M/M/c, p99 queueing SLO)")
    ax.legend(fontsize=8)
    ax.grid(alpha=0.3)
    save(fig, "pooling.png")


def kingman():
    fig, ax = plt.subplots(figsize=(10, 5.5))
    rhos = np.linspace(0.05, 0.95, 100)
    pts = [0.3, 0.5, 0.7, 0.8, 0.9]
    for cs, col in ((0.0, "tab:green"), (0.5, "tab:blue"), (1.0, "tab:orange"),
                    (2.0, "tab:red")):
        ax.plot(rhos, [qs.kingman_wq(r, 1.0, 1.0, cs) for r in rhos], color=col,
                label=f"service cv = {cs:g}: formula")
        sims = [qs.fcfs_sim(qs.exponential(1 / r), qs.with_cv(1.0, cs), 1, 120_000, 7)
                for r in pts]
        ax.scatter(pts, [s["wait"]["mean"] for s in sims], color=col, zorder=3)
    ax.set_yscale("log")
    ax.set_xlabel("utilization rho")
    ax.set_ylabel("mean wait / mean service time (log)")
    ax.set_title("Variance matters: M/G/1 mean wait (Pollaczek-Khinchine = Kingman with ca = 1); "
                 "dots = simulation", fontsize=10)
    ax.legend(fontsize=9)
    ax.grid(alpha=0.3)
    save(fig, "kingman.png")


def fanout():
    fig, axes = plt.subplots(1, 2, figsize=(13, 5.2))
    ax = axes[0]
    ns = np.unique(np.logspace(0, 3, 60).astype(int))
    for p, col in ((0.001, "tab:green"), (0.01, "tab:orange"), (0.05, "tab:red")):
        ax.plot(ns, [tail.p_any_slow(p, n) for n in ns], color=col,
                label=f"leaf slow with p = {p:.1%}: 1-(1-p)^n")
    sim_n = [1, 5, 20, 50, 100, 300]
    leaf = tail.Leaf(p_slow=0.01)
    sims = [tail.fanout_sim(leaf, n, 1_500, seed=n) for n in sim_n]
    ax.scatter(sim_n, [sum(1 for x in s if x > 300) / len(s) for s in sims], color="tab:orange",
               zorder=3, label="simulated, p = 1%")
    ax.set_xscale("log")
    ax.set_xlabel("fan-out n (leaves per request)")
    ax.set_ylabel("P(request waits for a slow leaf)")
    ax.set_title("Fan-out turns a rare slow leaf into a common slow request")
    ax.legend(fontsize=8)
    ax.grid(alpha=0.3)

    ax = axes[1]
    ax.plot(sim_n, [qs.percentile(sorted(s), 50) for s in sims], "o-", label="request p50")
    ax.plot(sim_n, [qs.percentile(sorted(s), 99) for s in sims], "^-", label="request p99")
    ax.axhline(leaf.mean, color="grey", ls="--", label=f"leaf mean ({leaf.mean:.0f} ms)")
    ax.set_xscale("log")
    ax.set_yscale("log")
    ax.set_xlabel("fan-out n")
    ax.set_ylabel("request latency (ms, log)")
    ax.set_title("Leaf: ~10 ms body, 1% slow mode at ~1 s")
    ax.legend(fontsize=8)
    ax.grid(alpha=0.3)
    save(fig, "fanout.png")


def hedging():
    fig, axes = plt.subplots(1, 2, figsize=(13, 5.2))
    ax = axes[0]
    leaf = tail.Leaf(p_slow=0.02)
    base = sorted(tail.hedged_sim(leaf, float("inf"), 60_000, 7)[0])
    pcts = [50, 70, 80, 90, 95, 97, 98, 99]
    p99s, p999s, extras = [], [], []
    for pct in pcts:
        lat, extra = tail.hedged_sim(leaf, qs.percentile(base, pct), 60_000, 7)
        lat.sort()
        p99s.append(qs.percentile(lat, 99))
        p999s.append(qs.percentile(lat, 99.9))
        extras.append(100 * extra)
    ax.plot(pcts, p99s, "o-", color="tab:blue", label="p99 with hedging")
    ax.plot(pcts, p999s, "s-", color="tab:purple", label="p99.9 with hedging")
    ax.axhline(qs.percentile(base, 99), color="tab:blue", ls="--", label="p99 without")
    ax.set_yscale("log")
    ax.set_xlabel("hedge after the p-th percentile of normal latency")
    ax.set_ylabel("latency (ms, log)")
    ax.set_title("Hedged requests, independent replicas (2% slow mode)")
    ax2 = ax.twinx()
    ax2.plot(pcts, extras, "d:", color="tab:orange", label="extra requests sent (%), right axis")
    ax2.set_ylabel("extra requests sent (%)")
    h1, l1 = ax.get_legend_handles_labels()
    h2, l2 = ax2.get_legend_handles_labels()
    ax.legend(h1 + h2, l1 + l2, fontsize=8, loc="center left")
    ax.grid(alpha=0.3)

    ax = axes[1]
    svc = qs.lognormal(1.0, 2.0)
    utils = [0.2, 0.4, 0.6, 0.7, 0.75, 0.8, 0.85, 0.9]
    rows = []
    for u in utils:
        b = tail.cluster_sim(20, u, svc, 40_000, 3)
        h = tail.cluster_sim(20, u, svc, 40_000, 3, hedge_delay=b["p95"], windows=10)
        g = tail.cluster_sim(20, u, svc, 40_000, 3, hedge_delay=b["p95"], budget=0.05)
        rows.append((b["p99"], h["p99"], g["p99"], h["window_rho_eff"][-1] > 1))
    stable = [(u, r[1]) for u, r in zip(utils, rows) if not r[3]]
    unstable = [(u, r[1]) for u, r in zip(utils, rows) if r[3]]
    ax.plot(utils, [r[0] for r in rows], "o-", color="grey", label="no hedging")
    ax.plot([u for u, _ in stable], [p for _, p in stable], "^-", color="tab:red",
            label="hedge at p95, no budget")
    ax.scatter([u for u, _ in unstable], [p for _, p in unstable], marker="x", s=70,
               color="tab:red", zorder=3,
               label="no budget, UNSTABLE (rho_eff > 1): value grows with run length")
    ax.plot(utils, [r[2] for r in rows], "s-", color="tab:green",
            label="hedge at p95, 5% hedge budget")
    ax.set_yscale("log")
    ax.set_xlabel("cluster utilization (before hedges)")
    ax.set_ylabel("p99 latency (ms, log)")
    ax.set_title("20 FCFS servers, service cv = 2: hedges are load too")
    ax.legend(fontsize=8)
    ax.grid(alpha=0.3)
    save(fig, "hedging.png")


def hedge_storm():
    fig, axes = plt.subplots(1, 2, figsize=(13, 5.2))
    svc = qs.lognormal(1.0, 2.0)
    ax = axes[0]
    n, delay = 120_000, 43.6
    for kw, col, lab in (({}, "grey", "no hedging"),
                         ({"hedge_delay": delay}, "tab:red", "hedge at 43.6 ms, no budget"),
                         ({"hedge_delay": delay, "budget": 0.05}, "tab:green",
                          "hedge at 43.6 ms, 5% budget")):
        r = tail.cluster_sim(20, 0.85, svc, n, 3, windows=24, **kw)
        ax.plot(r["window_end_s"], r["window_mean"], "o-", ms=3, color=col,
                label=f"{lab} (run rho_eff {r['rho_eff']:.2f})")
    ax.set_yscale("log")
    ax.set_xlabel("simulated time (s)")
    ax.set_ylabel("mean latency of requests arriving in that slice (ms, log)")
    ax.set_title("85% load, one 120k-request run: the storm is a growing backlog")
    ax.legend(fontsize=8, loc="upper left")
    ax.grid(alpha=0.3, which="both")

    ax = axes[1]
    utils = [0.55, 0.6, 0.65, 0.7, 0.75, 0.8, 0.85]
    seeds = (1, 2, 3, 4, 5)
    for budget, col, mark, lab in ((None, "tab:red", "^", "no budget"),
                                   (0.05, "tab:green", "s", "5% hedge budget")):
        for k, u in enumerate(utils):
            d = tail.cluster_sim(20, u, svc, 40_000, 1)["p95"]
            vals = [tail.cluster_sim(20, u, svc, 100_000, s, hedge_delay=d, budget=budget,
                                     windows=10)["window_rho_eff"][-1] for s in seeds]
            ax.scatter([u + (0.004 if budget else -0.004)] * len(vals), vals, color=col,
                       marker=mark, alpha=0.6, label=f"{lab} (5 seeds)" if k == 0 else None)
    ax.axhline(1.0, color="black", ls="--", lw=1)
    ax.text(0.555, 1.03, "rho_eff = 1: above this line the queue has no steady state",
            fontsize=8)
    ax.plot(utils, [2 * u for u in utils], ":", color="tab:red", lw=1,
            label="2 x utilization (every request hedged)")
    ax.set_xlabel("utilization before hedges")
    ax.set_ylabel("rho_eff = util x (1 + hedges/request), last tenth of a run")
    ax.set_title("Where unbudgeted hedging tips over (100k requests per run)")
    ax.legend(fontsize=8, loc="upper left")
    ax.grid(alpha=0.3)
    save(fig, "hedge_storm.png")


def availability_fig():
    fig, axes = plt.subplots(1, 2, figsize=(13, 5.2))
    ax = axes[0]
    ns = np.arange(1, 101)
    for a, col in ((0.999, "tab:red"), (0.9999, "tab:orange"), (0.99999, "tab:green")):
        ax.plot(ns, [av.downtime(av.series(*[a] * n))["year"] / 3600 for n in ns], color=col,
                label=f"each dependency {100 * a:g}%")
    for target in (0.999, 0.9999):
        h = av.downtime(target)["year"] / 3600
        ax.axhline(h, color="grey", ls=":", lw=0.9)
        ax.text(2, h * 1.12, f"{100 * target:g}% target = {h:.2f} h/yr", fontsize=8,
                color="grey")
    ax.set_yscale("log")
    ax.set_xlabel("number of hard dependencies in series")
    ax.set_ylabel("expected downtime of the whole (hours/year, log)")
    ax.set_title("Dependencies multiply: A = a^n")
    ax.legend(fontsize=8, loc="lower right")
    ax.grid(alpha=0.3)

    ax = axes[1]
    levels = [0.99, 0.999, 0.9995, 0.9999, 0.99999]
    labels = [f"{100 * a:g}%" for a in levels]
    mins = [av.downtime(a)["year"] / 60 for a in levels]
    bars = ax.bar(labels, mins, color="tab:blue")
    ax.set_yscale("log")
    for b, a in zip(bars, levels):
        d = av.downtime(a)
        ax.text(b.get_x() + b.get_width() / 2, b.get_height() * 1.15,
                f"{est.human_time(d['year'])}/yr\n{est.human_time(d['month'])}/mo",
                ha="center", fontsize=8)
    ax.set_ylim(1, 2e4)
    ax.set_ylabel("allowed downtime per year (minutes, log)")
    ax.set_title("The nines (30-day month)")
    save(fig, "availability.png")


def durability():
    fig, axes = plt.subplots(1, 2, figsize=(13, 5.2))
    ax = axes[0]
    mttf = av.HOURS_PER_YEAR / 0.02
    mttrs = np.logspace(0, np.log10(24 * 30), 40)
    for r, col in ((2, "tab:red"), (3, "tab:orange"), (4, "tab:green")):
        ax.plot(mttrs, [av.annual_loss_probability(av.mttdl_exact(r, mttf, m)) for m in mttrs],
                color=col, label=f"{r} replicas")
    ax.set_xscale("log")
    ax.set_yscale("log")
    ax.set_xlabel("MTTR: time to re-replicate a lost copy (hours, log)")
    ax.set_ylabel("P(lose a replica group) per year (log)")
    ax.set_title("Independent failures, AFR 2%: repair speed buys nines")
    ax.legend(fontsize=8)
    ax.grid(alpha=0.3, which="both")

    ax = axes[1]
    chunks = np.logspace(2, 9, 50)
    for failed, col in ((10, "tab:orange"), (20, "tab:red")):
        ax.plot(chunks, [av.p_loss_random(1_000, int(c), 3, failed) for c in chunks], color=col,
                label=f"random placement, {failed} of 1,000 nodes fail")
        ax.axhline(av.p_loss_copysets(999, 3, failed), color=col, ls="--",
                   label=f"copysets (333 groups), {failed} fail")
    ax.set_xscale("log")
    ax.set_yscale("log")
    ax.set_ylim(1e-6, 2)
    ax.set_xlabel("chunks stored (each on 3 nodes)")
    ax.set_ylabel("P(some chunk loses all 3 replicas)")
    ax.set_title("Correlated failures: placement decides")
    ax.legend(fontsize=8, loc="lower right")
    ax.grid(alpha=0.3, which="both")
    save(fig, "durability.png")


def main():
    for fn in (latency_numbers, hockey_stick, pooling, kingman, fanout, hedging, hedge_storm,
               availability_fig, durability):
        fn()


if __name__ == "__main__":
    main()
