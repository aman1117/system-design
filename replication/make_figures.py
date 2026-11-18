"""
Draws every figure in replication/README.md from the module's own simulations (deterministic).

  pbs_staleness.png      P(read sees a write) vs time since commit, per R/W (PBS)
  replication_lag.png    follower lag CDF and p99 lag vs write load (queueing)
  lag_anomalies.png      read-your-writes, monotonic reads, consistent prefix: rate and fix
  failover_tradeoff.png  acked writes lost at failover vs stall length, per replication mode
  merkle_exchanges.png   hashes exchanged by Merkle anti-entropy vs differing keys
  crdt_gossip.png        gossip rounds to converge vs fanout, with message loss
  lww_skew.png           writes silently lost by last-writer-wins vs clock skew
  hlc_drift.png          HLC stays within the clock skew of physical time
  quorum_availability.png  write availability vs node failure probability: strict vs sloppy

Run:
    python replication/make_figures.py      (~40 s)
"""
from __future__ import annotations

import os
import time

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402

from clocks import lww_lost_writes, random_history  # noqa: E402
from crdt import gossip_rounds  # noqa: E402
from leader_follower import (consistent_prefix, failover, lag_samples,  # noqa: E402
                             monotonic_reads, read_your_writes, simulate)
from leaderless import (exp_latency, pareto_latency, pbs_consistency,  # noqa: E402
                        strict_availability_closed_form, write_availability)
from merkle import MerkleTree, diff, make_replicas  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "images")


def save(fig, name):
    os.makedirs(OUT, exist_ok=True)
    fig.tight_layout()
    path = os.path.join(OUT, name)
    fig.savefig(path, dpi=120)
    plt.close(fig)
    print(f"  wrote images/{name} ({os.path.getsize(path) / 1024:.0f} KB)")


def fig_pbs():
    ts = [0.0, 0.25, 0.5, 1, 1.5, 2, 3, 4, 6, 8, 10]
    configs = [(1, 1), (1, 2), (2, 1), (2, 2), (1, 3)]
    fig, axes = plt.subplots(1, 2, figsize=(12, 4.6), sharey=True)
    for ax, (lat, name) in zip(axes, ((exp_latency(1.0), "exponential, mean 1 ms per hop"),
                                      (pareto_latency(0.5, 1.5),
                                       "heavy tail: Pareto(0.5 ms, alpha 1.5)"))):
        for R, W in configs:
            ys = [pbs_consistency(3, R, W, t, 2500, seed=int(t * 100) + R * 10 + W, latency=lat)
                  for t in ts]
            style = "-" if R + W <= 3 else "--"
            ax.plot(ts, ys, style, marker="o", ms=3, label=f"R={R}, W={W}"
                    + ("  (R+W>N)" if R + W > 3 else ""))
        ax.set_title(f"N = 3, {name}")
        ax.set_xlabel("time between write commit and read start (ms)")
        ax.set_ylim(0.6, 1.01)
        ax.grid(alpha=0.3)
    axes[0].set_ylabel("P(read returns the committed write)")
    axes[0].legend(loc="lower right")
    save(fig, "pbs_staleness.png")


def fig_lag():
    fig, axes = plt.subplots(1, 2, figsize=(12, 4.6))
    run = simulate(n_writes=20000, mode="async", slow_follower=2.5, seed=1)
    for f, label in ((0, "follower 0 (applies 2.5x slower)"), (1, "follower 1"),
                     (2, "follower 2")):
        lags = np.sort(lag_samples(run, f))
        axes[0].plot(lags, np.arange(1, len(lags) + 1) / len(lags), label=label)
    axes[0].set_xlabel("replication lag = apply time - commit time (ms)")
    axes[0].set_ylabel("fraction of writes (CDF)")
    axes[0].set_title("Lag at 1,000 writes/s (apply cost 0.3 ms, net 0.5 ms + Exp(1 ms))")
    axes[0].grid(alpha=0.3)
    axes[0].legend(loc="lower right")
    rates = [0.5, 1.0, 1.5, 2.0, 2.5, 2.8, 3.0, 3.1]
    for f, label in ((1, "normal follower (apply capacity 3.3 writes/ms)"),
                     (0, "slow follower (capacity 1.3 writes/ms)")):
        p50, p99 = [], []
        for r in rates:
            run = simulate(n_writes=12000, rate_per_ms=r, mode="async",
                           slow_follower=2.5, seed=2)
            lags = np.sort(lag_samples(run, f)[2000:])
            p50.append(np.percentile(lags, 50))
            p99.append(np.percentile(lags, 99))
        axes[1].plot(rates, p99, marker="o", label=f"p99, {label}")
        axes[1].plot(rates, p50, marker=".", ls=":", label=f"p50, {label}")
    for cap, name in ((1 / 0.75, "slow"), (1 / 0.3, "normal")):
        axes[1].axvline(cap, color="grey", ls=":", lw=1)
        axes[1].text(cap + 0.03, 15, f"{name} follower capacity", fontsize=8, color="grey",
                     rotation=90, va="bottom")
    axes[1].set_yscale("log")
    axes[1].set_ylim(1, 3e5)
    axes[1].set_xlabel("write rate (writes per ms)")
    axes[1].set_ylabel("replication lag (ms, log scale)")
    axes[1].set_title("Lag explodes as the write rate nears a follower's apply rate")
    axes[1].grid(alpha=0.3, which="both")
    axes[1].legend(fontsize=8, loc="upper left")
    save(fig, "replication_lag.png")


def fig_anomalies():
    run = simulate(n_writes=12000, mode="async", slow_follower=2.5, seed=3)
    fig, axes = plt.subplots(1, 3, figsize=(13, 4.2))
    delays = [0, 0.5, 1, 2, 3, 4, 6, 8, 10, 14]
    plain, token, leader = [], [], []
    for d in delays:
        plain.append(read_your_writes(run, d)[0])
        s, l = read_your_writes(run, d, lsn_token=True)
        token.append(s)
        leader.append(l)
    ax = axes[0]
    ax.plot(delays, plain, marker="o", label="random follower: stale")
    ax.plot(delays, token, marker="s", label="LSN token: stale")
    ax.plot(delays, leader, marker="^", ls="--", label="LSN token: sent to leader")
    ax.set_title("Read-your-writes")
    ax.set_xlabel("read issued this long after the write's ack (ms)")
    ax.set_ylabel("fraction of reads")
    ax.legend(fontsize=8)
    gaps = [0, 0.25, 0.5, 1, 2, 4, 8]
    ax = axes[1]
    ax.plot(gaps, [monotonic_reads(run, g) for g in gaps], marker="o",
            label="random follower per read")
    ax.plot(gaps, [monotonic_reads(run, g, sticky=True) for g in gaps], marker="s",
            label="sticky follower per user")
    ax.set_title("Monotonic reads")
    ax.set_xlabel("time between a user's two reads (ms)")
    ax.set_ylabel("fraction of second reads older than the first")
    ax.legend(fontsize=8)
    ans = [0, 0.5, 1, 2, 4, 8, 16]
    ax = axes[2]
    ax.plot(ans, [consistent_prefix(a) for a in ans], marker="o",
            label="question, answer in different partitions")
    ax.plot(ans, [consistent_prefix(a, same_partition=True) for a in ans], marker="s",
            label="same partition (one ordered log)")
    ax.set_title("Consistent prefix (5 ms mean lag)")
    ax.set_xlabel("answer written this long after the question (ms)")
    ax.set_ylabel("fraction of observers who see answer, not question")
    ax.legend(fontsize=8)
    for ax in axes:
        ax.grid(alpha=0.3)
    save(fig, "lag_anomalies.png")


def fig_failover():
    stalls = [0, 100, 250, 500, 1000, 1500, 2000]
    modes = [("async", float("inf"), "async"),
             ("semisync", 200.0, "semi-sync, 200 ms timeout -> async"),
             ("semisync", float("inf"), "semi-sync, no timeout"),
             ("sync", float("inf"), "sync (all followers)")]
    fig, axes = plt.subplots(1, 2, figsize=(12, 4.6))
    for mode, tmo, label in modes:
        lost = []
        for s in stalls:
            run = simulate(n_writes=8000, mode=mode, seed=4, slow_follower=2.0,
                           stall=(4000.0 - s, 4000.0) if s else None, semisync_timeout_ms=tmo)
            lost.append(failover(run, 4000.0)[0])
        axes[0].plot(stalls, lost, marker="o", label=label)
    axes[0].set_xlabel("replication stall before the leader dies (ms)")
    axes[0].set_ylabel("acknowledged writes lost at failover")
    axes[0].set_title("Lost writes = write rate x unreplicated window (1,000 writes/s)")
    axes[0].grid(alpha=0.3)
    axes[0].legend(fontsize=8)
    names, p50, p99 = [], [], []
    for mode, tmo, label in modes[:1] + modes[2:]:
        run = simulate(n_writes=8000, mode=mode, seed=4, slow_follower=2.0)
        lat = np.array(run.ack) - np.array(run.commit)
        names.append(label.split(",")[0].split(" (")[0])
        p50.append(np.percentile(lat, 50))
        p99.append(np.percentile(lat, 99))
    x = np.arange(len(names))
    axes[1].bar(x - 0.2, p50, 0.4, label="p50")
    axes[1].bar(x + 0.2, p99, 0.4, label="p99")
    for i in range(len(names)):
        axes[1].text(x[i] + 0.2, p99[i] + 0.15, f"{p99[i]:.1f}", ha="center", fontsize=9)
    axes[1].set_xticks(x)
    axes[1].set_xticklabels(names)
    axes[1].set_ylabel("extra commit latency seen by the client (ms)")
    axes[1].set_title("What durability costs on the write path (no stall)")
    axes[1].grid(alpha=0.3, axis="y")
    axes[1].legend()
    save(fig, "failover_tradeoff.png")


def fig_merkle():
    n = 50_000
    ds = [1, 3, 10, 30, 100, 300, 1000, 3000]
    fig, ax = plt.subplots(figsize=(10, 4.8))
    for depth in (10, 14):
        hashes, keys = [], []
        for d in ds:
            a, b = make_replicas(n, d, seed=d)
            _, st = diff(MerkleTree(a, depth), MerkleTree(b, depth))
            hashes.append(st["hashes"])
            keys.append(st["keys_sent"])
        ax.plot(ds, hashes, marker="o", label=f"hashes exchanged, depth {depth} "
                f"({2 ** depth:,} leaves)")
        ax.plot(ds, keys, marker="s", ls="--", label=f"keys shipped, depth {depth}")
    ax.plot(ds, [n] * len(ds), color="k", ls=":", label=f"naive: one hash per key ({n:,})")
    ax.plot(ds, [2 * d * 14 for d in ds], color="grey", ls="-.", lw=1,
            label="2 x d x depth (depth 14)")
    ax.set_xscale("log")
    ax.set_yscale("log")
    ax.set_xlabel("number of keys that differ between the two replicas (d)")
    ax.set_ylabel("items sent over the network")
    ax.set_title(f"Merkle anti-entropy between two replicas of {n:,} keys")
    ax.grid(alpha=0.3, which="both")
    ax.legend(fontsize=8)
    save(fig, "merkle_exchanges.png")


def fig_gossip():
    fanouts = [1, 2, 3, 4, 6, 8]
    fig, ax = plt.subplots(figsize=(10, 4.6))
    for n, loss in ((100, 0.0), (1000, 0.0), (1000, 0.3)):
        ys = [np.mean([gossip_rounds(n, f, seed=s, loss=loss) for s in range(5)])
              for f in fanouts]
        ax.plot(fanouts, ys, marker="o", label=f"{n:,} replicas, {loss:.0%} message loss")
    ax.set_xlabel("fanout (peers each replica pushes its state to, per round)")
    ax.set_ylabel("rounds until every replica has every update")
    ax.set_title("Gossip convergence of a state-based CRDT (grow-only set, merge = union)")
    ax.grid(alpha=0.3)
    ax.legend()
    save(fig, "crdt_gossip.png")


def fig_lww():
    """Each point averages 40 independent draws of the five clock offsets: the loss depends
    strongly on which offsets you happen to draw, so one draw would misstate the typical case."""
    skews = [0, 0.5, 1, 2, 5, 10, 20, 50, 100, 200, 500]
    seeds = range(40)
    n_nodes = 5
    fig, ax = plt.subplots(figsize=(10, 4.6))
    for gap in (1.0, 10.0, 100.0, 1000.0):
        ys = [sum(lww_lost_writes(s, gap, 4000, seed=sd) for sd in seeds) / len(seeds)
              for s in skews]
        line, = ax.plot([max(s, 0.2) for s in skews], ys, marker="o",
                        label=f"one write every {gap:g} ms on average")
        small = [s for s in skews if 0 < s <= 0.5 * gap]
        ax.plot(small, [(1 - 1 / n_nodes) * s / (6 * gap) for s in small], "--",
                color=line.get_color(), alpha=0.7)
    ax.plot([], [], "k--", alpha=0.7, label="(1 - 1/n) s / (6 G), valid for s << G")
    ax.set_xscale("log")
    ax.set_xlabel("clock skew between nodes (ms, spread of offsets; 0 plotted at 0.2)")
    ax.set_ylabel("fraction of writes silently discarded")
    ax.set_title("Last-writer-wins with wall-clock timestamps: 5 nodes, causally ordered writes "
                 "(mean of 40 offset draws)", fontsize=10)
    ax.grid(alpha=0.3, which="both")
    ax.legend(fontsize=9)
    save(fig, "lww_skew.png")


def fig_hlc():
    fig, axes = plt.subplots(1, 2, figsize=(12, 4.6))
    events, clocks = random_history(4, 600, seed=3, max_skew_ms=40.0, step_ms=0.3)
    for p in range(4):
        xs = [e.true_ms - 1000 for e in events if e.proc == p]
        ys = [e.hlc[0] - e.pt for e in events if e.proc == p]
        axes[0].plot(xs, ys, ".", ms=4,
                     label=f"P{p}, clock offset {clocks[p].offset_ms:+.1f} ms")
    axes[0].set_xlabel("true time (ms)")
    axes[0].set_ylabel("HLC l - own physical clock (ms)")
    axes[0].set_title("Slow clocks get pulled up to the fastest clock they have heard from")
    axes[0].grid(alpha=0.3)
    axes[0].legend(fontsize=8)
    skews = [0, 5, 10, 20, 40, 80]
    gaps, cs = [], []
    for s in skews:
        g = c = 0
        for seed in range(20):
            ev, _ = random_history(4, 200, seed=seed, max_skew_ms=s, step_ms=0.3)
            g = max(g, max(e.hlc[0] - e.pt for e in ev))
            c = max(c, max(e.hlc[1] for e in ev))
        gaps.append(g)
        cs.append(c)
    axes[1].plot(skews, gaps, marker="o", label="max (l - pt) observed")
    axes[1].plot(skews, [s + 1 for s in skews], ls="--", color="grey",
                 label="bound: skew + 1 ms (truncation)")
    twin = axes[1].twinx()
    twin.plot(skews, cs, marker="s", color="C1")
    twin.set_ylabel("max logical counter c")
    axes[1].plot([], [], marker="s", color="C1", label="max logical counter c (right axis)")
    axes[1].set_xlabel("max clock skew between processes (ms)")
    axes[1].set_ylabel("ms")
    axes[1].set_title("HLC drift from physical time is bounded by the skew")
    axes[1].grid(alpha=0.3)
    axes[1].legend(fontsize=8)
    save(fig, "hlc_drift.png")


def fig_availability():
    ps = [0.0, 0.02, 0.05, 0.1, 0.2, 0.3, 0.4, 0.5]
    fig, ax = plt.subplots(figsize=(10, 4.6))
    for W, sloppy, label in ((2, False, "strict quorum, N=3, W=2"),
                             (3, False, "strict quorum, N=3, W=3"),
                             (2, True, "sloppy quorum, N=3, W=2 (10-node ring)")):
        ys = [write_availability(10, 3, W, p, 3000, seed=9, sloppy=sloppy) for p in ps]
        ax.plot(ps, ys, marker="o", label=label)
        if not sloppy:
            ax.plot(ps, [strict_availability_closed_form(3, W, p) for p in ps], ls=":",
                    color="grey")
    ax.plot([], [], ls=":", color="grey", label="binomial closed form")
    ax.set_xlabel("probability that each node is down (independent)")
    ax.set_ylabel("fraction of writes that reach W replicas")
    ax.set_title("Write availability: why Dynamo chose sloppy quorums")
    ax.grid(alpha=0.3)
    ax.legend()
    save(fig, "quorum_availability.png")


def main():
    t0 = time.time()
    for fn in (fig_pbs, fig_lag, fig_anomalies, fig_failover, fig_merkle, fig_gossip,
               fig_lww, fig_hlc, fig_availability):
        fn()
    print(f"done in {time.time() - t0:.0f} s")


if __name__ == "__main__":
    main()
