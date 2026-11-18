"""
Draws every figure in consensus/README.md from the module's own simulations (deterministic
seeds, simulated time). Output: consensus/images/*.png (~1-2 minutes).

Run:
    python consensus/make_figures.py
"""
from __future__ import annotations

import os
import time

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402

from experiments import (commit_latencies, drain_throughput, election_times,  # noqa: E402
                         find_stale_read, partition_timeline, percentile, wait_for_k_latencies)
from lock import simulate  # noqa: E402
from quorum_latency import table  # noqa: E402
from two_pc import run_transaction  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "images")
_ELECTIONS = {}


def save(fig, name):
    os.makedirs(OUT, exist_ok=True)
    path = os.path.join(OUT, name)
    fig.tight_layout()
    fig.savefig(path, dpi=120)
    plt.close(fig)
    print(f"  wrote images/{name}  ({os.path.getsize(path) / 1024:.0f} KB)")


def elections(timeout):
    if timeout not in _ELECTIONS:
        _ELECTIONS[timeout] = election_times(timeout)
    return _ELECTIONS[timeout]


def cdf(ax, values, total, label, **kw):
    xs = np.sort(np.array(values))
    ys = np.arange(1, len(xs) + 1) / total
    ax.step(xs, ys, where="post", label=label, **kw)


def fig_election_cdf():
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.6))
    for lo, hi in [(150, 150), (150, 151), (150, 155), (150, 175), (150, 200), (150, 300)]:
        times, _, unresolved = elections((lo, hi))
        label = f"{lo}-{hi} ms" + (f"  ({unresolved} of 200 > 10 s)" if unresolved else "")
        cdf(a, times, 200, label)
    a.set_xscale("log")
    a.set_xlim(50, 12_000)
    a.set_ylim(0, 1.42)
    a.set_yticks([0, 0.2, 0.4, 0.6, 0.8, 1.0])
    a.set_xlabel("time from leader crash to new leader (ms, log scale)")
    a.set_ylabel("fraction of 200 trials")
    a.set_title("Randomization: same 150 ms minimum, different spread")
    a.legend(fontsize=8, loc="upper center", ncol=2)
    a.grid(alpha=0.3)
    for lo, hi in [(12, 24), (25, 50), (50, 100), (100, 200), (150, 300)]:
        times, _, _ = elections((lo, hi))
        cdf(b, times, 200, f"{lo}-{hi} ms")
    b.set_xlabel("time from leader crash to new leader (ms)")
    b.set_ylabel("fraction of 200 trials")
    b.set_title("Scaling the timeout: down time vs timeout (one-way delay 1-5 ms)")
    b.legend(fontsize=8, loc="lower right")
    b.grid(alpha=0.3)
    save(fig, "election_cdf.png")


def fig_split_votes():
    spreads = [0, 1, 2, 5, 10, 25, 50, 100, 150]
    split, terms, med = [], [], []
    for s in spreads:
        times, rounds, unresolved = elections((150, 150 + s))
        split.append(100.0 * sum(r > 1 for r in rounds) / len(rounds))
        terms.append(sum(rounds) / len(rounds))
        med.append(percentile(times + [10_000.0] * unresolved, 50))
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.4))
    x = np.arange(len(spreads))
    a.bar(x, split, color="tab:red", alpha=0.8)
    for xi, v in zip(x, split):
        a.text(xi, v + 1.5, f"{v:.0f}%", ha="center", fontsize=8)
    a.set_xticks(x)
    a.set_xticklabels([f"+{s}" for s in spreads])
    a.set_xlabel("election timeout spread above 150 ms (ms)")
    a.set_ylabel("elections needing > 1 term (%)")
    a.set_title("Split votes vs timeout randomization (5 servers)")
    a.set_ylim(0, 105)
    a.grid(alpha=0.3, axis="y")
    b.semilogy(x, terms, "o-", label="mean terms per election")
    b.semilogy(x, np.array(med) / 150.0, "s--", label="median down time / 150 ms")
    b.set_xticks(x)
    b.set_xticklabels([f"+{s}" for s in spreads])
    b.set_xlabel("election timeout spread above 150 ms (ms)")
    b.set_ylabel("ratio (log scale)")
    b.set_title("Cost of too little randomness")
    b.legend(fontsize=8)
    b.grid(alpha=0.3, which="both")
    save(fig, "split_votes.png")


def fig_commit_latency():
    sizes = [3, 5, 7, 9]
    rtt = 10.0
    raft50, raft99, all50, all99 = [], [], [], []
    for n in sizes:
        lat = commit_latencies(n, rtt)
        allw = wait_for_k_latencies(n, rtt, n - 1)
        raft50.append(percentile(lat, 50))
        raft99.append(percentile(lat, 99))
        all50.append(percentile(allw, 50))
        all99.append(percentile(allw, 99))
    fig, ax = plt.subplots(figsize=(10, 4.6))
    ax.plot(sizes, raft50, "o-", color="tab:blue", label="Raft (majority), p50")
    ax.plot(sizes, raft99, "o--", color="tab:blue", label="Raft (majority), p99")
    ax.plot(sizes, all50, "s-", color="tab:orange", label="wait for ALL replicas, p50")
    ax.plot(sizes, all99, "s--", color="tab:orange", label="wait for ALL replicas, p99")
    for n, v in zip(sizes, raft99):
        ax.annotate(f"{v:.1f}", (n, v), textcoords="offset points", xytext=(0, -13),
                    ha="center", fontsize=8, color="tab:blue")
    for n, v in zip(sizes, all99):
        ax.annotate(f"{v:.1f}", (n, v), textcoords="offset points", xytext=(0, 6),
                    ha="center", fontsize=8, color="tab:orange")
    ax.set_xticks(sizes)
    ax.set_xlabel("cluster size (servers)")
    ax.set_ylabel("commit latency (ms)")
    ax.set_title("Commit latency vs cluster size (lognormal link delays, median RTT about 10 ms)")
    ax.legend(fontsize=8, ncol=2, loc="upper left")
    ax.set_ylim(5, 36)
    ax.grid(alpha=0.3)
    save(fig, "commit_latency.png")


def fig_throughput():
    batches = [1, 4, 16, 64, 256, 1024, 4096]
    fig, ax = plt.subplots(figsize=(10, 4.6))
    for n, m in ((3, "o"), (5, "s"), (7, "^")):
        ys = [drain_throughput(n, b) for b in batches]
        ax.loglog(batches, ys, m + "-", label=f"{n} servers")
    ideal = [b / 1.5 * 1000 for b in batches]
    ax.loglog(batches, ideal, "k:", label="B / (RTT + fsync), no bandwidth limit")
    for n, c in ((3, "tab:blue"), (7, "tab:green")):
        cap = 125_000.0 / (100 * (n - 1)) * 1000
        ax.axhline(cap, color=c, alpha=0.4, lw=1)
        ax.text(1.1, cap * 1.08, f"uplink cap, {n} servers: {cap / 1e3:,.0f}k/s", fontsize=8,
                color=c)
    ax.set_xlabel("max entries per AppendEntries (batch size, log scale)")
    ax.set_ylabel("committed entries per second (log)")
    ax.set_title("Throughput vs batching (RTT 0.5 ms, fsync 1 ms, 100-byte entries, 1 Gb/s)")
    ax.legend(fontsize=8, loc="lower right")
    ax.grid(alpha=0.3, which="both")
    save(fig, "throughput_batch.png")


def fig_partition():
    tl = partition_timeline()
    b = tl["bin_ms"]
    t = np.arange(len(tl["series"]["minority"])) * b / 1000.0
    fig, ax = plt.subplots(figsize=(11, 4.4))
    ax.axvspan(tl["t_cut"] / 1000, tl["t_heal"] / 1000, color="grey", alpha=0.15,
               label="partition")
    ax.step(t, tl["series"]["majority"], where="post", lw=2,
            label=f"clients on the majority side {tl['majority']}")
    ax.step(t, tl["series"]["minority"], where="post", lw=2,
            label=f"clients with the old leader {tl['minority']}")
    for term, at in sorted(tl["elected_at"].items()):
        if at > tl["t_cut"]:
            ax.axvline(at / 1000, color="tab:green", ls="--", lw=1)
            ax.text(at / 1000 + 0.03, 150, f"new leader {tl['leaders'][term]}\n"
                    f"term {term}, {at - tl['t_cut']:.0f} ms after the cut", fontsize=8)
    ax.set_xlabel("time (s)")
    ax.set_ylabel("successful writes per second")
    ax.set_title("A partition: the majority side keeps working; the minority side stops")
    ax.set_ylim(0, 190)
    ax.legend(fontsize=8, loc="lower left")
    ax.grid(alpha=0.3)
    save(fig, "partition_availability.png")


def fig_geo():
    rows = table()
    names = [r[0] for r in rows]
    y = np.arange(len(rows))
    fig, ax = plt.subplots(figsize=(11, 4.4))
    h = 0.27
    ax.barh(y - h, [r[2] for r in rows], h, label="commit, best leader placement")
    ax.barh(y, [r[3] for r in rows], h, label="commit, worst leader placement")
    ax.barh(y + h, [r[4] for r in rows], h, label="write seen by the farthest client")
    for yi, r in zip(y, rows):
        ax.text(r[4] + 3, yi + h, f"{r[4]:.0f} ms", va="center", fontsize=8)
        ax.text(r[2] + 3, yi - h, f"{r[2]:.1f} ms (leader {r[1]})", va="center", fontsize=8)
    ax.set_yticks(y)
    ax.set_yticklabels(names)
    ax.invert_yaxis()
    ax.set_xlabel("latency (ms), from approximate inter-region RTTs + 0.5 ms fsync")
    ax.set_title("Where the replicas live sets the price of every write")
    ax.set_xlim(0, 340)
    ax.legend(fontsize=8, loc="lower right")
    ax.grid(alpha=0.3, axis="x")
    save(fig, "geo_latency.png")


def fig_stale_read():
    seed, history, verdict = find_stale_read()
    bad = verdict.culprits[0]
    key = bad.key
    lo, hi = bad.invoke - 450, bad.response + 120
    ops = [o for o in history if o.key == key and o.invoke < hi
           and (o.response or 1e9) > lo]
    procs = sorted({o.process for o in ops})
    fig, ax = plt.subplots(figsize=(12, 4.2))
    for o in ops:
        yi = procs.index(o.process)
        end = o.response if o.response is not None else hi
        color = "tab:red" if o is bad else ("tab:blue" if o.kind == "put" else "tab:grey")
        ax.plot([o.invoke, end], [yi, yi], color=color, lw=6, solid_capstyle="butt",
                alpha=0.85)
        label = {"put": f"put {o.a}", "get": f"get -> {o.result}",
                 "cas": f"cas {o.a}->{o.b}: {o.result}"}[o.kind]
        ax.text((o.invoke + end) / 2, yi + 0.18, label, ha="center", fontsize=7,
                color="tab:red" if o is bad else "black")
    ax.set_yticks(range(len(procs)))
    ax.set_yticklabels([f"client {p}" for p in procs])
    ax.set_ylim(-0.6, len(procs) - 0.3)
    ax.set_xlim(lo, hi)
    ax.set_xlabel("simulated time (ms): each bar is one operation, invocation to response")
    ax.set_title(f"Reads served from a leader's local state (seed {seed}): the red read "
                 f"cannot be placed anywhere")
    ax.grid(alpha=0.3, axis="x")
    save(fig, "stale_read.png")


def fig_fencing():
    pauses = [0, 250, 500, 750, 1000, 1250, 1500, 2000, 3000]
    fig, ax = plt.subplots(figsize=(10, 4.4))
    for fencing, style in (("none", "o-"), ("writes", "s-"), ("all", "^-")):
        ys = []
        for p in pauses:
            stats = [simulate(fencing, float(p), seed=s, duration=40_000.0, pause_prob=0.1)
                     for s in range(4)]
            lost = sum(s["lost"] for s in stats)
            acked = sum(s["acked"] for s in stats)
            ys.append(1000.0 * lost / max(1, acked))
        name = {"none": "lease only (no fencing)", "writes": "fencing on writes only",
                "all": "fencing on every access"}[fencing]
        ax.plot(pauses, ys, style, label=name)
    ax.axvline(1000, color="grey", ls="--", lw=1)
    ax.text(1010, ax.get_ylim()[1] * 0.9, "lease = 1,000 ms", fontsize=8)
    ax.set_xlabel("maximum pause length (ms); 10% of steps pause for U(0, max)")
    ax.set_ylabel("lost updates per 1,000 acknowledged")
    ax.set_title("A lease alone cannot protect a resource from a paused client")
    ax.legend(fontsize=8)
    ax.grid(alpha=0.3)
    save(fig, "fencing.png")


def fig_two_pc():
    fig, ax = plt.subplots(figsize=(10, 4.4))
    variants = [("single coordinator, down 50-2,000 ms", {}),
                ("+ cooperative termination", {"cooperative": True}),
                ("coordinator replicated by consensus (fail-over 150-300 ms)",
                 {"downtime": (150.0, 300.0)})]
    for name, kw in variants:
        holds = [run_transaction(s, **kw)["lock_hold_ms"] for s in range(2000)]
        holds = [h for h in holds if h > 0]
        cdf(ax, holds, len(holds), f"{name}  (p99 {percentile(holds, 99):,.0f} ms)")
    ax.set_xscale("log")
    ax.set_xlabel("how long a prepared participant holds its locks (ms, log scale)")
    ax.set_ylabel("fraction of transactions")
    ax.set_title("2PC blocks while the coordinator is down (2,000 transactions, crash at a "
                 "random moment)")
    ax.legend(fontsize=8, loc="lower right")
    ax.grid(alpha=0.3, which="both")
    save(fig, "two_pc_lock_hold.png")


def main():
    t0 = time.time()
    for fn in (fig_election_cdf, fig_split_votes, fig_commit_latency, fig_throughput,
               fig_partition, fig_geo, fig_stale_read, fig_fencing, fig_two_pc):
        fn()
    print(f"done in {time.time() - t0:.0f} s")


if __name__ == "__main__":
    main()
