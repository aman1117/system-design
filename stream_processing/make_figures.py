"""
Draw the pictures used in stream_processing/README.md and save them to stream_processing/images/.

Every number in every figure is computed here by the module's own code:
  - stream.py: out-of-order streams, the WindowOperator (watermark trade-off, lateness sweep),
    window assigners, the backpressure simulation;
  - mapreduce.py: the straggler / backup-task cluster model and the skewed join;
  - checkpoint.py: crash-and-recover runs (replay vs checkpoint interval, exactly-once matrix);
  - lakehouse.py: optimistic concurrency under contention, data skipping, small files.

Run (~40 s):
    python stream_processing/make_figures.py
"""
from __future__ import annotations

import os
import random
from collections import Counter

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402

from checkpoint import exactly_once, make_log, run_job as run_pipeline  # noqa: E402
from lakehouse import contention, skipping_table, small_files  # noqa: E402
from mapreduce import (make_join_tables, reduce_side_join, run_job, salted_join,  # noqa: E402
                       salted_join_input, simulate_makespan, tag_join_input)
from stream import (SessionWindows, SlidingWindows, TumblingWindows, batch_windows,  # noqa: E402
                    make_stream, on_time_completeness, run_operator, simulate_backpressure)

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "images")
DPI = 120
C1, C2, C3, C4, GREY = "#1f77b4", "#d62728", "#2ca02c", "#ff7f0e", "#7f7f7f"
plt.rcParams.update({"font.size": 11, "axes.titlesize": 12, "axes.labelsize": 11,
                     "axes.spines.top": False, "axes.spines.right": False})


def save(fig, name):
    fig.tight_layout()
    fig.savefig(os.path.join(OUT, name), dpi=DPI, facecolor="white")
    plt.close(fig)
    print(f"  wrote images/{name}")


def fig_event_vs_processing():
    evs = make_stream(n=3000, seed=1)
    et = np.array([e.event_time for e in evs]) / 1000
    at = np.array([e.arrival for e in evs]) / 1000
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.8))
    a.scatter(et, at, s=4, color=C1, alpha=0.5, label="event (event time, arrival time)")
    lim = max(at.max(), et.max())
    a.plot([0, lim], [0, lim], color=GREY, ls="--", lw=1, label="ideal: no delay")
    wm = np.maximum.accumulate(et) - 2.0
    a.plot(wm, at, color=C2, lw=1.5, label="watermark W(t) = max event time - 2 s")
    a.set(xlabel="event time (s)", ylabel="processing (arrival) time (s)",
          title="Event time vs processing time: 3,000 events")
    a.legend(loc="upper left", fontsize=9)
    delay = np.array([e.arrival - e.event_time for e in evs])
    bins = np.logspace(np.log10(max(1, delay.min())), np.log10(delay.max()), 50)
    b.hist(delay, bins=bins, color=C1, alpha=0.8)
    b.set_xscale("log")
    for q, c in ((50, C3), (99, C2)):
        v = np.percentile(delay, q)
        b.axvline(v, color=c, ls="--", label=f"p{q} = {v:,.0f} ms")
    b.set(xlabel="delay = arrival - event time (ms, log scale)", ylabel="events",
          title="The skew: a fast body and a long straggler tail")
    b.legend()
    save(fig, "event_vs_processing_time.png")


def fig_watermark_tradeoff():
    fig, ax = plt.subplots(figsize=(10, 5.2))
    profiles = (("mobile clients: 2% stragglers delayed 2-15 s", C1,
                 dict(straggler_p=0.02)),
                ("datacenter logs: jitter only, no stragglers", C3,
                 dict(straggler_p=0.0, mean_jitter_ms=100.0)))
    delays = [0, 100, 250, 500, 1000, 2000, 4000, 8000, 12000, 16000]
    win = TumblingWindows(5000)
    for label, color, kw in profiles:
        evs = make_stream(n=15000, seed=11, **kw)
        truth = batch_windows(evs, win)
        pts = [on_time_completeness(run_operator(evs, win, d), truth) for d in delays]
        xs = [p[1] / 1000 for p in pts]
        ys = [100 * p[0] for p in pts]
        ax.plot(xs, ys, "o-", color=color, label=label)
        print(f"    {label}: " + ", ".join(f"D={d}ms -> {y:.2f}% @ {x:.2f}s"
                                         for d, x, y in zip(delays, xs, ys)))
        up = color == C3
        for d, x, y in zip(delays, xs, ys):
            if d in (0, 500, 2000, 8000) or (d == 16000 and not up):
                ax.annotate(f"D={d / 1000:g} s", (x, y), textcoords="offset points",
                            xytext=(4, 6 if up else -12), fontsize=8, color=color)
    ax.set(xlabel="mean on-time result latency after the window closes (s)",
           ylabel="events included in the on-time result (%)",
           title="Watermark delay D: completeness vs latency (5 s tumbling windows)")
    ax.set_ylim(94, 100.4)
    ax.legend(loc="lower right")
    ax.grid(alpha=0.3)
    save(fig, "watermark_tradeoff.png")


def fig_lateness():
    evs = make_stream(n=15000, seed=12)
    win = TumblingWindows(1000)
    lateness = [0, 1000, 2000, 4000, 6000, 8000, 10000, 12000, 15000, 20000]
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.6))
    for d, c in ((500, C1), (2000, C4), (5000, C2)):
        dropped, state = [], []
        for lt in lateness:
            op = run_operator(evs, win, d, lt)
            dropped.append(100 * len(op.side_output) / len(evs))
            state.append(op.max_state)
        lbl = f"watermark delay {d / 1000:g} s"
        a.plot(np.array(lateness) / 1000, dropped, "o-", color=c, label=lbl)
        b.plot(np.array(lateness) / 1000, state, "o-", color=c, label=lbl)
        print(f"    D={d}ms: dropped% " + " ".join(f"{x:.2f}" for x in dropped)
              + " | peak windows " + " ".join(str(x) for x in state))
    a.set(xlabel="allowed lateness (s)", ylabel="events sent to the side output (%)",
          title="Dropped as too late")
    b.set(xlabel="allowed lateness (s)", ylabel="peak windows held in state",
          title="The price: state kept alive longer (3 keys, 1 s windows)")
    for x in (a, b):
        x.legend()
        x.grid(alpha=0.3)
    save(fig, "late_vs_lateness.png")


def fig_windows():
    rng = random.Random(4)
    times, t = [], 0.0
    while t < 30:
        t += rng.expovariate(1 / (0.35 if (t % 12) < 7 else 3.0))
        if t < 30:
            times.append(t)
    from stream import Event
    evs = [Event(i, "k", 1, int(x * 1000), int(x * 1000)) for i, x in enumerate(times)]
    assigners = (("tumbling 5 s", TumblingWindows(5000)),
                 ("sliding 10 s every 5 s", SlidingWindows(10000, 5000)),
                 ("session, gap 2 s", SessionWindows(2000)))
    fig, axes = plt.subplots(3, 1, figsize=(12, 6.4), sharex=True)
    for ax, (name, w) in zip(axes, assigners):
        res = sorted(batch_windows(evs, w).items(), key=lambda kv: kv[0][1])
        for i, ((_, (s, e)), (count, _)) in enumerate(res):
            lane = i % 2 if isinstance(w, SlidingWindows) else 0
            ax.broken_barh([(s / 1000, (e - s) / 1000)], (0.55 + lane * 0.5, 0.4),
                           facecolor=[C1, C4][i % 2], alpha=0.35, edgecolor="black")
            ax.text((s + e) / 2000, 0.75 + lane * 0.5, str(count), ha="center", va="center",
                    fontsize=9)
        ax.plot(times, [0.25] * len(times), "|", color="black", ms=14)
        ax.set_yticks([])
        ax.set_ylim(0, 1.6)
        ax.set_title(f"{name}: {len(res)} windows (numbers = events per window)", loc="left")
    axes[-1].set_xlabel("event time (s); black ticks = events of one key")
    axes[-1].set_xlim(-5.5, 36)
    save(fig, "windows.png")


def fig_stragglers():
    workers = [10, 25, 50, 100, 200, 400]
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.6))
    series = (("no stragglers", C3, 0.0, False), ("5% of machines 5x slow", C2, 0.05, False),
              ("5% slow + backup tasks", C1, 0.05, True))
    for label, c, frac, bk in series:
        sp = [np.mean([1000 / simulate_makespan(1000, w, seed=s, slow_frac=frac, backup=bk)
                       for s in range(3)]) for w in workers]
        a.plot(workers, sp, "o-", color=c, label=label)
        print(f"    speed-up {label}: " + " ".join(f"{w}:{v:.0f}" for w, v in zip(workers, sp)))
    a.plot(workers, workers, color=GREY, ls="--", label="ideal (linear)")
    a.set(xscale="log", yscale="log", xlabel="workers", ylabel="speed-up vs 1 worker",
          title="1,000 equal tasks: speed-up vs cluster size")
    a.legend(fontsize=9)
    fracs = [0.0, 0.01, 0.02, 0.05, 0.1, 0.2]
    for bk, c, label in ((False, C2, "no backup tasks"), (True, C1, "backup tasks")):
        ms = [np.mean([simulate_makespan(1000, 100, seed=s, slow_frac=f, backup=bk)
                       for s in range(3)]) for f in fracs]
        b.plot(np.array(fracs) * 100, ms, "o-", color=c, label=label)
        print(f"    100 workers {label}: "
              + " ".join(f"{f:.0%}:{m:.2f}" for f, m in zip(fracs, ms)))
    b.axhline(10, color=GREY, ls="--", label="ideal: 1,000 / 100 = 10")
    b.set(xlabel="machines that are 5x slow (%)", ylabel="job time (task-times)",
          title="100 workers: job time vs straggler rate")
    b.legend(fontsize=9)
    for x in (a, b):
        x.grid(alpha=0.3)
    save(fig, "mapreduce_stragglers.png")


def fig_join_skew():
    users, clicks = make_join_tables(n_users=1000, n_clicks=50000, zipf_s=1.1, seed=5)
    r = 16
    _, plain = run_job(reduce_side_join(), tag_join_input(users, clicks), n_reduce=r)
    hot = [u for u, _ in Counter(u for _, u in clicks).most_common(8)]
    _, salted = run_job(salted_join(), salted_join_input(users, clicks, hot, r), n_reduce=r)
    fig, ax = plt.subplots(figsize=(11, 4.6))
    x = np.arange(r)
    p = sorted(plain.partition_sizes, reverse=True)
    s = sorted(salted.partition_sizes, reverse=True)
    print(f"    join skew: plain max {max(p)} mean {np.mean(p):.0f} ({max(p) / np.mean(p):.2f}); "
          f"salted max {max(s)} mean {np.mean(s):.0f} ({max(s) / np.mean(s):.2f})")
    ax.bar(x - 0.2, p, 0.4, color=C2, label=f"hash(user_id) mod 16: max/mean "
           f"{max(p) / np.mean(p):.2f}")
    ax.bar(x + 0.2, s, 0.4, color=C1, label=f"8 hottest keys salted x16: max/mean "
           f"{max(s) / np.mean(s):.2f}")
    ax.axhline(np.mean(p), color=GREY, ls="--", label=f"mean {np.mean(p):,.0f} records")
    ax.set(xlabel="reducer (sorted by input size)", ylabel="records shuffled to the reducer",
           title="Reduce-side join of 50,000 Zipf(1.1) clicks with 1,000 users, 16 reducers")
    ax.legend()
    save(fig, "join_skew.png")


def fig_checkpoint_interval():
    log = make_log(n_partitions=3, per_partition=300, seed=3)
    total = sum(len(p) for p in log)
    intervals = [5, 10, 20, 40, 80, 160, 320]
    replay, ckpts = [], []
    for iv in intervals:
        rs = [run_pipeline(log, seed=t, interval=iv,
                           crash_at=[random.Random(t).randint(300, 2400)]) for t in range(12)]
        replay.append(np.mean([r.replayed for r in rs]))
        ckpts.append(np.mean([r.checkpoints for r in rs]) / total * 1000)
    print("    interval: replayed, ckpts per 1000: " + "; ".join(
        f"{i}: {r:.0f}, {c:.1f}" for i, r, c in zip(intervals, replay, ckpts)))
    fig, a = plt.subplots(figsize=(10, 4.8))
    a.plot(intervals, replay, "o-", color=C2, label="records replayed after a crash (left)")
    a.plot(intervals, np.array(intervals) / 2, color=C2, ls=":",
           label="interval / 2 (if checkpoints were instant)")
    a.set(xscale="log", xlabel="checkpoint interval (records emitted between triggers)",
          ylabel="records replayed per crash", title="Checkpoint interval: recovery work vs "
          "checkpoint overhead (900-record log, 12 crashes each)")
    b = a.twinx()
    b.plot(intervals, ckpts, "s-", color=C1, label="checkpoints per 1,000 records (right)")
    b.set_ylabel("checkpoints per 1,000 records")
    b.spines["right"].set_visible(True)
    h1, l1 = a.get_legend_handles_labels()
    h2, l2 = b.get_legend_handles_labels()
    a.legend(h1 + h2, l1 + l2, loc="center left", fontsize=9)
    a.grid(alpha=0.3)
    save(fig, "checkpoint_interval.png")


def fig_exactly_once():
    log = make_log(seed=6)
    variants = (("aligned +\ntransactional sink", True, "transactional"),
                ("aligned +\nidempotent sink", True, "idempotent"),
                ("no alignment +\ntransactional sink", False, "transactional"),
                ("aligned +\ndirect sink", True, "direct"))
    wrong_one, wrong_two = [], []
    for _, align, sink in variants:
        for n_crash, acc in ((1, wrong_one), (2, wrong_two)):
            bad = 0
            for t in range(20):
                rng = random.Random(100 + t)
                crashes = sorted(rng.sample(range(150, 1300), n_crash))
                r = run_pipeline(log, seed=t, align=align, sink=sink, crash_at=crashes)
                bad += not exactly_once(r, log)
            acc.append(100 * bad / 20)
    print("    exactly-once wrong % (1 crash, 2 crashes):", list(zip(wrong_one, wrong_two)))
    fig, ax = plt.subplots(figsize=(10, 4.6))
    x = np.arange(len(variants))
    ax.bar(x - 0.2, wrong_one, 0.4, color=C4, label="1 crash per run")
    ax.bar(x + 0.2, wrong_two, 0.4, color=C2, label="2 crashes per run")
    for xi, (u, v) in enumerate(zip(wrong_one, wrong_two)):
        ax.text(xi - 0.2, u + 1.5, f"{u:.0f}%", ha="center")
        ax.text(xi + 0.2, v + 1.5, f"{v:.0f}%", ha="center")
    ax.set_xticks(x)
    ax.set_xticklabels([v[0] for v in variants])
    ax.set(ylabel="runs whose committed output is wrong (%)", ylim=(0, 112),
           title="Exactly-once needs BOTH consistent snapshots and a cooperating sink "
                 "(20 runs each)")
    ax.legend(loc="upper left")
    save(fig, "exactly_once.png")


def fig_backpressure():
    free = simulate_backpressure(seconds=90, buffer_cap=None)
    cap = simulate_backpressure(seconds=90, buffer_cap=1000)
    print(f"    backpressure: peak queue {max(free['queue'])} vs {max(cap['queue'])}, "
          f"peak lag {max(cap['lag'])}")
    fig, ax = plt.subplots(figsize=(11, 4.6))
    ax.axvspan(10, 30, color=GREY, alpha=0.12, label="burst: 1,500 ev/s into a 1,000 ev/s job")
    ax.plot(free["t"], free["queue"], color=C2, label="no backpressure: in-memory queue")
    ax.plot(cap["t"], cap["queue"], color=C1, label="bounded buffer (1,000): in-memory queue")
    ax.plot(cap["t"], cap["lag"], color=C1, ls="--", label="bounded buffer: consumer lag in the log")
    ax.set(xlabel="time (s)", ylabel="events waiting",
           title="Backpressure moves the backlog from RAM to the durable log")
    ax.legend(loc="upper right", fontsize=9)
    ax.grid(alpha=0.3)
    save(fig, "backpressure.png")


def fig_lakehouse():
    writers = [1, 2, 4, 8, 16]
    app = contention(writers, "append")
    upd = contention(writers, "update")
    share = skipping_table()
    never = small_files()
    comp = small_files(compact_every=10)
    print("    appends (writers, log writes/commit): "
          + " ".join(f"{n}:{a:.2f}" for n, a, _ in app))
    print("    updates (writers, log writes/commit, re-executions/commit): "
          + " ".join(f"{n}:{a:.2f}/{r:.2f}" for n, a, r in upd))
    print("    skipping share x/y: " + "; ".join(f"{k} {v['x']:.3f}/{v['y']:.3f}"
                                                 for k, v in share.items()))
    print(f"    small files after 60 commits: {never[-1][1]} vs {comp[-1][1]}")
    fig, (a, b, c) = plt.subplots(1, 3, figsize=(13, 4.4))
    a.plot(writers, [x[1] for x in app], "o-", color=C1,
           label="blind appends: log writes per commit\n(lost races rebase, data reused)")
    a.plot(writers, [x[2] for x in upd], "s-", color=C2,
           label="same-partition updates: re-executions\nper commit (re-read, rewrite data)")
    a.plot(writers, [x[1] for x in upd], "s--", color=C2, alpha=0.5,
           label="updates: log writes per commit")
    a.set(xscale="log", xlabel="concurrent writers on one table", ylabel="per committed operation",
          title="Optimistic concurrency under contention")
    a.set_xticks(writers)
    a.set_xticklabels([str(w) for w in writers])
    a.legend(fontsize=8)
    layouts = ["random", "x", "zorder"]
    names = ["no clustering", "sorted by x", "Z-order (x, y)"]
    xs = np.arange(len(layouts))
    for off, col, colr in ((-0.2, "x", C1), (0.2, "y", C4)):
        vals = [100 * share[l][col] for l in layouts]
        b.bar(xs + off, vals, 0.4, color=colr, label=f"predicate on {col}")
        for xi, v in zip(xs + off, vals):
            b.text(xi, v + 1.5, f"{v:.0f}%", ha="center", fontsize=9)
    b.set_xticks(xs)
    b.set_xticklabels(names)
    b.set(ylabel="files read (%) of 200", ylim=(0, 132),
          title="Data skipping with min/max stats\n(range covering 3% of a column)")
    b.legend(loc="upper center", ncol=2, fontsize=9)
    c.plot([p[0] for p in never], [p[1] for p in never], color=C2, label="never compacted")
    c.plot([p[0] for p in comp], [p[1] for p in comp], color=C3,
           label="OPTIMIZE every 10 commits")
    c.set(xlabel="streaming commits (8 tiny files each)", ylabel="files a full scan opens",
          title="The small-file problem")
    c.legend(fontsize=9)
    for x in (a, c):
        x.grid(alpha=0.3)
    save(fig, "lakehouse.png")


def main():
    os.makedirs(OUT, exist_ok=True)
    fig_event_vs_processing()
    fig_watermark_tradeoff()
    fig_lateness()
    fig_windows()
    fig_stragglers()
    fig_join_skew()
    fig_checkpoint_interval()
    fig_exactly_once()
    fig_backpressure()
    fig_lakehouse()


if __name__ == "__main__":
    main()
