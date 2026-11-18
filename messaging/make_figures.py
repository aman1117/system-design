"""
Draws every figure in messaging/README.md from this folder's own simulations (deterministic
seeds). Takes about a minute.

Run:
    python messaging/make_figures.py
"""
from __future__ import annotations

import os

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402

from consumer_group import (ASSIGNORS, min_moves_bruteforce, moved,  # noqa: E402
                            simulate_consumption, simulate_lag)
from log_broker import loss_table  # noqa: E402
from outbox import simulate as simulate_outbox  # noqa: E402
from sizing import (batching_throughput, e2e_latency_samples, partitions_needed,  # noqa: E402
                    percentile, simulate_linger, size_cluster)
from work_queue import simulate_backlog  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "images")


def save(fig, name):
    os.makedirs(OUT, exist_ok=True)
    fig.tight_layout()
    path = os.path.join(OUT, name)
    fig.savefig(path, dpi=120)
    plt.close(fig)
    print(f"  wrote images/{name} ({os.path.getsize(path) / 1024:.0f} KB)")


def fig_consumer_lag():
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.5))
    for c in (3, 4, 5, 6, 12, 16):
        t, lag = simulate_lag(c)
        a.plot(t, np.array(lag) / 1000, label=f"{c} consumers", lw=2 if c <= 6 else 1,
               ls="-" if c <= 6 else "--")
    a.set_title("12 partitions x 1,000 msg/s, 2,500 msg/s per consumer")
    a.set_xlabel("time (s)")
    a.set_ylabel("total consumer lag (thousand messages)")
    a.legend()
    a.grid(alpha=0.3)
    for c, timeout, style in ((8, 10.0, "-"), (8, 45.0, "--"), (6, 10.0, ":")):
        t, lag = simulate_lag(c, duration=120.0, crash_at=20.0, session_timeout=timeout)
        b.plot(t, np.array(lag) / 1000, ls=style, lw=2,
               label=f"{c} consumers, session.timeout {timeout:.0f} s")
        print(f"    lag {c} consumers, timeout {timeout:.0f}s: peak {max(lag):,.0f}, "
              f"end {lag[-1]:,.0f}")
    b.axvline(20, color="grey", lw=0.8)
    b.text(19, 45, "one consumer dies", color="grey", rotation=90, ha="right", va="center")
    b.set_title("One consumer crashes at t = 20 s")
    b.set_xlabel("time (s)")
    b.set_ylabel("total consumer lag (thousand messages)")
    b.legend(loc="upper left")
    b.grid(alpha=0.3)
    save(fig, "consumer_lag.png")


def fig_batching():
    fig, (a, b, c) = plt.subplots(1, 3, figsize=(13, 4.2))
    sizes = np.logspace(2, 6.3, 60)
    for cost in (0.2, 1.0, 5.0):
        a.plot(sizes / 1024, [batching_throughput(s, cost) for s in sizes],
               label=f"{cost:g} ms per request")
    a.axhline(100, color="grey", ls=":", lw=1)
    a.set_xscale("log")
    a.set_title("Model: throughput of one connection")
    a.set_xlabel("batch size (KB)")
    a.set_ylabel("throughput (MB/s), link = 100 MB/s")
    a.legend()
    a.grid(alpha=0.3, which="both")
    rates = [200, 500, 1000, 2000, 4000, 6000, 8000, 10000, 12000, 13000]
    for linger in (0.0, 5.0, 20.0):
        res = [simulate_linger(r, linger, n=8000) for r in rates]
        b.plot(rates, [x["mean_ms"] for x in res], "o-", ms=3, label=f"linger.ms = {linger:g}")
        c.plot(rates, [x["mean_batch"] for x in res], "o-", ms=3, label=f"linger.ms = {linger:g}")
        print(f"    linger {linger:g}: mean latency "
              f"{['%.2f' % x['mean_ms'] for x in res]} ms at {rates}")
    b.set_yscale("log")
    b.set_title("Simulated: send-to-ack latency")
    b.set_xlabel("offered load (1 KB records/s)")
    b.set_ylabel("mean latency (ms)")
    b.legend()
    b.grid(alpha=0.3, which="both")
    c.set_title("Simulated: records per request")
    c.set_xlabel("offered load (1 KB records/s)")
    c.set_ylabel("mean batch (records, max 16)")
    c.legend()
    c.grid(alpha=0.3)
    save(fig, "batching_linger.png")


def fig_acks_loss():
    rows = loss_table(200)
    labels = [f"acks={r['acks']}\nmin.isr={r['min_isr']}" + ("\nunclean" if r["unclean"] else "")
              for r in rows]
    lost = [1e5 * r["lost"] / r["acked"] for r in rows]
    errors = [100 * r["errors"] / (200 * 600) for r in rows]
    for r in rows:
        print(f"    acks={r['acks']} min_isr={r['min_isr']} unclean={r['unclean']}: "
              f"lost {r['lost']} / {r['acked']}, errors {r['errors']}, "
              f"offline {r['offline_ms']} ms")
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.5))
    colors = ["tab:red" if x > 0 else "tab:green" for x in lost]
    a.bar(range(len(rows)), lost, color=colors)
    for i, x in enumerate(lost):
        a.text(i, x, f"{x:.0f}", ha="center", va="bottom")
    a.set_xticks(range(len(rows)))
    a.set_xticklabels(labels, fontsize=8)
    a.set_title("Acknowledged writes lost (200 random failure histories)")
    a.set_ylabel("lost per 100,000 acknowledged writes")
    a.grid(alpha=0.3, axis="y")
    b.bar(range(len(rows)), errors, color="tab:blue")
    for i, x in enumerate(errors):
        b.text(i, x, f"{x:.1f}%", ha="center", va="bottom")
    b.set_xticks(range(len(rows)))
    b.set_xticklabels(labels, fontsize=8)
    b.set_title("The price: produce requests refused or unavailable")
    b.set_ylabel("% of produce attempts that got an error")
    b.grid(alpha=0.3, axis="y")
    save(fig, "acks_loss.png")


def fig_commit_interval():
    ks = [1, 2, 5, 10, 20, 50, 100]
    per_crash_alo, per_crash_amo = [], []
    for k in ks:
        dups = crashes = lost = crashes2 = 0
        for seed in range(10):
            r = simulate_consumption(n_messages=4000, n_partitions=1, n_consumers=1,
                                     p_crash=0.002, commit_every=k, seed=seed)
            dups += r["duplicates"]
            crashes += r["crashes"]
            r2 = simulate_consumption(n_messages=4000, n_partitions=1, n_consumers=1,
                                      p_crash=0.002, mode="at_most_once", batch=k, seed=seed)
            lost += r2["lost"]
            crashes2 += r2["crashes"]
        per_crash_alo.append(dups / crashes)
        per_crash_amo.append(lost / crashes2)
        print(f"    commit every {k}: {dups / crashes:.1f} duplicates per crash ({crashes} "
              f"crashes); at-most-once batch {k}: {lost / crashes2:.1f} lost per crash")
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.5))
    a.plot(ks, per_crash_alo, "o-", lw=2, label="measured (10 runs x 4,000 messages)")
    a.plot(ks, [(k + 1) / 2 for k in ks], "k--", label="model: (k + 1) / 2")
    a.set_xscale("log")
    a.set_yscale("log")
    a.set_title("At-least-once: duplicates per consumer crash")
    a.set_xlabel("commit every k records")
    a.set_ylabel("duplicate deliveries per crash")
    a.legend()
    a.grid(alpha=0.3, which="both")
    b.plot(ks, per_crash_alo, "o-", color="tab:blue", lw=2,
           label="at-least-once (commit after k): duplicates per crash")
    b.plot(ks[1:], per_crash_amo[1:], "o-", color="tab:red", lw=2,
           label="at-most-once (commit batch of k first): lost per crash")
    b.plot(ks, [(k - 1) / 2 for k in ks], "k:", label="model: (k - 1) / 2 lost")
    b.set_xscale("log")
    b.set_yscale("log")
    b.set_title("Same knob, opposite failure")
    b.set_xlabel("k (records per commit / per batch)")
    b.set_ylabel("messages per crash")
    b.legend(loc="upper left", fontsize=9)
    b.grid(alpha=0.3, which="both")
    save(fig, "commit_interval.png")


def fig_sizing():
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.5))
    targets = np.linspace(10, 1000, 100)
    for c in (1.0, 5.0, 20.0):
        a.plot(targets, [partitions_needed(t, 10, c) for t in targets],
               label=f"consumer: {c:g} MB/s per partition")
    a.set_title("Partitions = max(T/p, T/c), producer p = 10 MB/s")
    a.set_xlabel("target topic throughput T (MB/s)")
    a.set_ylabel("partitions needed")
    a.legend()
    a.grid(alpha=0.3)
    ingress = np.linspace(5, 300, 60)
    for days, style in ((1, ":"), (7, "-"), (30, "--")):
        b.plot(ingress, [size_cluster(peak_in_mb_s=3 * w, avg_in_mb_s=w,
                                      retention_days=days)["brokers"] for w in ingress],
               ls=style, lw=2, label=f"retention {days} d")
    b.set_title("Brokers needed (RF 3, 3 consumer groups, peak = 3 x avg)")
    b.set_xlabel("average ingress (MB/s)")
    b.set_ylabel("brokers (max of storage/network/disk, +1)")
    b.legend()
    b.grid(alpha=0.3)
    save(fig, "sizing.png")


def fig_latency_cdf():
    fig, (a, b) = plt.subplots(1, 2, figsize=(12.5, 4.6))
    a1, _ = e2e_latency_samples("1")
    aa, ea = e2e_latency_samples("all")
    _, e0 = e2e_latency_samples("all", p_stall=0.0)
    curves = ((a1, "producer ack, acks=1", "-"), (aa, "producer ack, acks=all", "-"),
              (ea, "end-to-end to consumer (either acks)", "--"),
              (e0, "end-to-end, no follower stalls", ":"))
    for xs, label, style in curves:
        s = np.sort(xs)
        frac = np.arange(1, len(s) + 1) / len(s)
        a.plot(s, frac, ls=style, lw=2, label=label)
        b.plot(s, 1 - frac + 1 / len(s), ls=style, lw=2, label=label)
        print(f"    {label}: p50 {percentile(xs, 50):.2f} ms, p99 {percentile(xs, 99):.2f} ms, "
              f"p99.9 {percentile(xs, 99.9):.2f} ms")
    a.set_xscale("log")
    a.set_title("Model: latency CDF (linger 5 ms, 2 followers)")
    a.set_xlabel("latency (ms, log scale)")
    a.set_ylabel("fraction of records faster")
    a.legend(loc="upper left", fontsize=8)
    a.grid(alpha=0.3, which="both")
    b.set_xscale("log")
    b.set_yscale("log")
    for q in (1e-2, 1e-3):
        b.axhline(q, color="grey", lw=0.8, ls=":")
    b.text(0.3, 1.2e-2, "p99", color="grey")
    b.text(0.3, 1.2e-3, "p99.9", color="grey")
    b.set_title("The tail: 1% of follower fetches stall up to 40 ms")
    b.set_xlabel("latency (ms, log scale)")
    b.set_ylabel("fraction of records slower (log)")
    b.legend(loc="lower left", fontsize=8)
    b.grid(alpha=0.3, which="both")
    save(fig, "latency_cdf.png")


def fig_outbox():
    ps = [0.0, 0.02, 0.05, 0.1, 0.2, 0.3]
    modes = [("dual_write", "dual write: save, then publish"),
             ("dual_write_publish_first", "dual write: publish, then save"),
             ("outbox_poll", "outbox + polling relay"), ("outbox_cdc", "outbox + CDC (WAL tail)")]
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.5))
    for mode, label in modes:
        incons, dupl = [], []
        for p in ps:
            runs = [simulate_outbox(mode, p_crash=p, seed=s) for s in range(5)]
            orders = sum(r["orders"] for r in runs) or 1
            incons.append(1000 * sum(r["missing_events"] + r["phantom_events"] for r in runs)
                          / orders)
            dupl.append(1000 * sum(r["duplicate_events"] for r in runs) / orders)
        a.plot(ps, incons, "o-", lw=2, label=label)
        b.plot(ps, dupl, "o-", lw=2, label=label)
        print(f"    {mode}: inconsistent per 1000 orders {incons[3]:.0f} at p=0.1, "
              f"duplicates {dupl[3]:.0f}")
    a.set_title("Database and event stream disagree")
    a.set_xlabel("crash probability at each crash point")
    a.set_ylabel("missing + phantom events per 1,000 orders")
    a.legend()
    a.grid(alpha=0.3)
    b.set_title("The price of the outbox: duplicate events (inbox absorbs them)")
    b.set_xlabel("crash probability at each crash point")
    b.set_ylabel("duplicate events per 1,000 orders")
    b.legend()
    b.grid(alpha=0.3)
    save(fig, "outbox_consistency.png")


def fig_rebalance():
    tps = [("t", p) for p in range(24)]
    sizes = list(range(1, 13)) + list(range(11, 0, -1))
    fig, ax = plt.subplots(figsize=(11, 4.5))
    totals = {}
    mins = []
    for name, fn in ASSIGNORS.items():
        members = ["c00"]
        counter = 1
        prev = fn(members, tps)
        moves, mins = [], []
        for prev_n, n in zip(sizes, sizes[1:]):
            members = list(members)
            if n > prev_n:
                members.append(f"c{counter:02d}")
                counter += 1
            else:
                members.pop(len(members) // 2)          # a consumer in the middle leaves
            new = fn(members, tps, prev)
            moves.append(moved(prev, new))
            mins.append(min_moves_bruteforce(members, tps, prev))
            prev = new
        totals[name] = sum(moves)
        ax.plot(range(1, len(moves) + 1), moves, "o-", lw=2, ms=4,
                label=f"{name} (total {sum(moves)})")
    ax.plot(range(1, len(mins) + 1), mins, "k:", lw=1.5,
            label=f"minimum possible for sticky's history (total {sum(mins)})")
    ax.set_xticks(range(1, len(sizes)))
    ax.set_xticklabels([f"{a}->{b}" for a, b in zip(sizes, sizes[1:])], rotation=60, fontsize=8)
    ax.set_title("24 partitions: partitions that change owner per membership change")
    ax.set_xlabel("group size change (consumers)")
    ax.set_ylabel("partitions moved")
    ax.set_ylim(0, 29)
    ax.legend(loc="upper center", ncol=2, fontsize=9)
    ax.grid(alpha=0.3)
    print(f"    total moves over 23 changes: {totals}")
    save(fig, "rebalance_moves.png")


def fig_backlog():
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.5))
    for h in (0.1, 0.25, 0.5, 1.0):
        res = simulate_backlog(headroom=h)
        a.plot(np.array(res["backlog"]) / 1000, lw=2,
               label=f"headroom {h:.0%}: drained in {res['drain_time']:.0f} s")
    a.axvspan(60, 120, color="red", alpha=0.1, label="consumer outage (60 s)")
    a.set_title("Backlog after a 60 s outage, 100 msg/s arriving")
    a.set_xlabel("time (s)")
    a.set_ylabel("messages waiting (thousands)")
    a.legend()
    a.grid(alpha=0.3)
    hs = [0.05, 0.1, 0.25, 0.5, 1.0, 2.0]
    for order, style in (("fifo", "o-"), ("lifo", "s--")):
        vals = [100 * simulate_backlog(headroom=h, order=order)["within_sla"] for h in hs]
        b.plot([100 * h for h in hs], vals, style, lw=2, label=order.upper())
        print(f"    {order}: within 30 s SLA {['%.0f%%' % v for v in vals]} for headroom {hs}")
    b.set_xscale("log")
    b.set_title("Messages served within a 30 s SLA")
    b.set_xlabel("capacity headroom over arrival rate (%)")
    b.set_ylabel("% served within 30 s")
    b.legend()
    b.grid(alpha=0.3, which="both")
    save(fig, "backlog.png")


def main():
    print("Drawing messaging figures:")
    fig_consumer_lag()
    fig_batching()
    fig_acks_loss()
    fig_commit_interval()
    fig_sizing()
    fig_latency_cdf()
    fig_outbox()
    fig_rebalance()
    fig_backlog()


if __name__ == "__main__":
    main()
