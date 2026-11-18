"""
Draw every figure in databases/README.md from the module's own code (real runs, no hand-typed
numbers): the anomaly x isolation matrix, random-history correctness and abort cost, 2PL vs
SI vs SSI vs READ COMMITTED under contention, MVCC version bloat behind a long transaction,
index vs scan cost vs selectivity, composite index column order, join cost and pool sizing.

Run:
    python databases/make_figures.py        (~30 s, writes databases/images/*.png)
"""
from __future__ import annotations

import os
import random

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402

from anomalies import ANOMALIES, COLUMNS, ENGINES as ANOMALY_ENGINES, matrix  # noqa: E402
from contention import simulate  # noqa: E402
from mvcc import MVCCStore  # noqa: E402
from pooling import erlang_c, simulate_pool  # noqa: E402
from query_plan import (Index, cardenas, estimate, hash_join, index_nested_loop_join,  # noqa: E402
                        index_scan, make_orders, seq_scan, sort_merge_join)
from scheduler import INITIAL, find_serial_order, random_history, run  # noqa: E402
from twopl import TwoPLStore  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "images")
QUERIES = 60
COLORS = {"2PL": "#d62728", "SI": "#1f77b4", "SSI": "#2ca02c", "RC": "#ff7f0e",
          "RC + FOR UPDATE": "#9467bd"}


def save(fig, name):
    fig.tight_layout()
    path = os.path.join(OUT, name)
    fig.savefig(path, dpi=120)
    plt.close(fig)
    print(f"  wrote {os.path.relpath(path, os.path.dirname(HERE))} "
          f"({os.path.getsize(path) / 1024:.0f} KB)")


def fig_anomaly_matrix():
    m = matrix()
    codes = {"ANOMALY": 0, "abort": 1, "wait": 2, "ok": 3}
    cmap = matplotlib.colors.ListedColormap(["#e45756", "#72b7f2", "#f2cf5b", "#8fd18f"])
    grid = np.array([[codes[m[a["key"]][c]] for c in COLUMNS] for a in ANOMALIES])
    fig, ax = plt.subplots(figsize=(13, 7.4))
    ax.imshow(grid, cmap=cmap, vmin=-0.5, vmax=3.5, aspect="auto")
    for i, a in enumerate(ANOMALIES):
        for j, c in enumerate(COLUMNS):
            ax.text(j, i, m[a["key"]][c], ha="center", va="center", fontsize=9,
                    fontweight="bold" if m[a["key"]][c] == "ANOMALY" else "normal")
    ax.set_xticks(range(len(COLUMNS)))
    labels = {"RU": "READ\nUNCOMMITTED", "RC": "READ\nCOMMITTED", "MySQL RR": "InnoDB\nREPEATABLE READ",
              "SI": "SNAPSHOT\n(PG REPEATABLE READ)", "SSI": "SSI\n(PG SERIALIZABLE)",
              "2PL": "strict 2PL\n(lock-based SERIALIZABLE)"}
    ax.set_xticklabels([labels[c] for c in COLUMNS], fontsize=8.5)
    ax.set_yticks(range(len(ANOMALIES)))
    ax.set_yticklabels([a["title"] for a in ANOMALIES], fontsize=9)
    ax.set_xlabel("engine / isolation level (each cell = one scripted interleaving, judged by "
                  "the brute-force serializability oracle)")
    ax.set_title("Which anomalies each isolation level lets through (red) and how the others "
                 "prevent them")
    handles = [matplotlib.patches.Patch(color=cmap(i), label=lab) for i, lab in enumerate(
        ["ANOMALY: no serial order explains it", "abort: engine aborts one (retry)",
         "wait: a lock serializes them", "ok: snapshot hides the conflict"])]
    ax.legend(handles=handles, loc="upper center", bbox_to_anchor=(0.5, -0.17), ncol=2,
              fontsize=9, frameon=False)
    save(fig, "anomaly_matrix.png")


def fig_random_histories():
    rng = random.Random(2024)
    histories = [random_history(rng, rng.choice((3, 4))) for _ in range(250)]
    engines = [("READ\nCOMMITTED", lambda i: MVCCStore(i, "READ COMMITTED")),
               ("2PL short\nread locks", lambda i: TwoPLStore(i, short_read_locks=True)),
               ("InnoDB\nREPEATABLE READ", lambda i: MVCCStore(i, "MYSQL REPEATABLE READ")),
               ("SNAPSHOT", lambda i: MVCCStore(i, "SNAPSHOT")),
               ("SSI", lambda i: MVCCStore(i, "SERIALIZABLE")),
               ("strict 2PL", lambda i: TwoPLStore(i))]
    bad, aborted = [], []
    for _, factory in engines:
        b = a = t = 0
        for programs, tokens in histories:
            out = run(factory(dict(INITIAL)), programs, tokens)
            b += find_serial_order(programs, INITIAL, out) is None
            a += len(out.aborted)
            t += len(programs)
        bad.append(100 * b / len(histories))
        aborted.append(100 * a / t)
    x = np.arange(len(engines))
    fig, ax = plt.subplots(figsize=(11, 4.8))
    ax.bar(x - 0.2, bad, 0.4, color="#e45756", label="histories NOT serializable (%)")
    ax.bar(x + 0.2, aborted, 0.4, color="#72b7f2", label="transactions aborted (%)")
    for xi, b, a in zip(x, bad, aborted):
        ax.text(xi - 0.2, b + 0.8, f"{b:.0f}", ha="center", fontsize=9)
        ax.text(xi + 0.2, a + 0.8, f"{a:.0f}", ha="center", fontsize=9)
    ax.set_xticks(x)
    ax.set_xticklabels([e[0] for e in engines], fontsize=9)
    ax.set_ylabel("percent")
    ax.set_title("250 random interleavings of 3-4 small transactions: correctness vs abort cost")
    ax.legend()
    save(fig, "random_histories.png")


def fig_contention():
    hot = [1000, 500, 200, 100, 50, 20, 10, 5]
    runs = {e: [simulate(e, n, ticks=2000, seed=1) for n in hot] for e in ("2PL", "SI", "SSI", "RC")}
    runs["RC + FOR UPDATE"] = [simulate("RC", n, ticks=2000, seed=1, rmw="for_update")
                               for n in hot]
    fig, axes = plt.subplots(1, 3, figsize=(13, 4.4))
    for e, ms in runs.items():
        style = "--" if e == "RC + FOR UPDATE" else "-"
        axes[0].plot(hot, [m["throughput"] for m in ms], style, marker="o", color=COLORS[e], label=e)
        axes[1].plot(hot, [100 * m["abort_rate"] for m in ms], style, marker="o", color=COLORS[e],
                     label=e)
        axes[2].plot(hot, [100 * m["lost_increments"] / max(1, m["increments"]) for m in ms],
                     style, marker="o", color=COLORS[e], label=e)
    titles = ["committed transactions per 1,000 ticks", "aborted attempts (%)",
              "increments silently lost (%)"]
    for ax, t in zip(axes, titles):
        ax.set_xscale("log")
        ax.set_xticks(hot)
        ax.set_xticklabels([str(h) for h in hot], fontsize=8)
        ax.minorticks_off()
        ax.invert_xaxis()
        ax.set_xlabel("hot rows (fewer = more contention)")
        ax.set_title(t, fontsize=10)
        ax.grid(alpha=0.3)
    axes[0].set_ylabel("commits / 1k ticks")
    axes[1].set_ylabel("% of attempts aborted")
    axes[2].set_ylabel("% of committed increments lost")
    axes[0].legend(fontsize=8)
    fig.suptitle("8 clients, 50% reports (6 reads) + 50% updates (2 read-modify-writes): "
                 "who waits, who aborts, who lies", fontsize=11)
    save(fig, "contention.png")


def fig_version_bloat():
    with_long = simulate("SI", 50, ticks=1600, seed=4, long_txn=(200, 1200), vacuum_every=25)
    without = simulate("SI", 50, ticks=1600, seed=4, vacuum_every=25)
    fig, ax = plt.subplots(figsize=(11, 4.2))
    ax.plot(without["versions"], color="#2ca02c", label="no long transaction")
    ax.plot(with_long["versions"], color="#d62728",
            label="one read-only transaction open from tick 200 to 1,200")
    ax.axvspan(200, 1200, color="#d62728", alpha=0.07)
    ax.axhline(50, color="gray", ls=":", label="50 rows = minimum possible versions")
    ax.set_xlabel("time (ticks); vacuum runs every 25 ticks")
    ax.set_ylabel("row versions stored")
    ax.set_title("MVCC bloat: vacuum cannot remove versions an open snapshot might still read "
                 f"(peak {max(with_long['versions']):,} vs {max(without['versions']):,})")
    ax.legend()
    ax.grid(alpha=0.3)
    save(fig, "version_bloat.png")


def fig_index_vs_scan():
    t = make_orders()
    by_amount, by_day = Index(t, ["amount"]), Index(t, ["created_day"])
    cover = Index(t, ["amount"], include=["customer_id"])
    fracs = np.logspace(-4.5, 0, 22)
    meas = {k: [] for k in ("seq", "index", "bitmap", "corr", "only")}
    est = {k: [] for k in ("index", "bitmap", "corr")}
    sel = []
    for f in fracs:
        limit = max(1, int(100_000 * f))
        rows, io = seq_scan(t, lambda r: r[4] < limit)
        sel.append(len(rows) / len(t.rows))
        meas["seq"].append(io.cost)
        _, io = index_scan(t, by_amount, {"amount": (0, limit)})
        meas["index"].append(io.cost)
        est["index"].append(estimate(t, by_amount, len(rows), "index", entries=io.entries))
        _, io = index_scan(t, by_amount, {"amount": (0, limit)}, mode="bitmap")
        meas["bitmap"].append(io.cost)
        est["bitmap"].append(estimate(t, by_amount, len(rows), "bitmap", entries=io.entries))
        days = max(1, int(1000 * f))
        got, io = index_scan(t, by_day, {"created_day": (0, days)})
        meas["corr"].append(io.cost)
        _, io = index_scan(t, cover, {"amount": (0, limit)}, mode="index_only",
                           needed=["customer_id"])
        meas["only"].append(io.cost)
    sel = np.array(sel)
    fig, ax = plt.subplots(figsize=(11, 5.2))
    ax.plot(sel, meas["seq"], "k-", lw=2, label="sequential scan (1,000 pages, cost 1 each)")
    ax.plot(sel, meas["index"], "o-", color="#d62728", label="index scan, random column (measured)")
    ax.plot(sel, est["index"], ":", color="#d62728", label="  planner formula")
    ax.plot(sel, meas["bitmap"], "s-", color="#ff7f0e", label="bitmap heap scan (measured)")
    ax.plot(sel, est["bitmap"], ":", color="#ff7f0e", label="  formula (Cardenas)")
    corr_sel = np.array([max(1, int(1000 * f)) / 1000 for f in fracs])
    ax.plot(corr_sel, meas["corr"], "^-", color="#2ca02c",
            label="index scan, column correlated with disk order")
    ax.plot(sel, meas["only"], "d-", color="#9467bd", label="index-only scan (covering index)")
    cross = 1000 / 4 / 100_000
    ax.axvline(cross, color="gray", ls="--")
    ax.text(cross * 1.1, 3e4, f"crossover ≈ {cross:.2%}\n(seq pages / random_page_cost rows)",
            fontsize=9)
    ax.set_xscale("log")
    ax.set_yscale("log")
    ax.set_xlabel("selectivity (fraction of the 100,000 rows returned)")
    ax.set_ylabel("cost (sequential page = 1, random page = 4)")
    ax.set_title("When an index stops paying: measured page I/O vs selectivity")
    ax.legend(fontsize=8, loc="upper left")
    ax.grid(alpha=0.3, which="both")
    save(fig, "index_vs_scan.png")


def fig_composite_order():
    t = make_orders()
    cust_day, day_cust = Index(t, ["customer_id", "created_day"]), Index(t, ["created_day",
                                                                            "customer_id"])
    widths = [1, 3, 10, 30, 100, 300, 1000]
    rng = random.Random(8)
    good, bad, rows_out, cost_good, cost_bad = [], [], [], [], []
    for w in widths:
        e1 = e2 = r = c1 = c2 = 0
        for _ in range(QUERIES):
            c = rng.randrange(10_000)
            d = rng.randrange(0, 1001 - w)
            where = {"customer_id": c, "created_day": (d, d + w)}
            got, io1 = index_scan(t, cust_day, where)
            _, io2 = index_scan(t, day_cust, where)
            e1, e2, r = e1 + io1.entries, e2 + io2.entries, r + len(got)
            c1, c2 = c1 + io1.cost, c2 + io2.cost
        good.append(e1 / QUERIES)
        bad.append(e2 / QUERIES)
        rows_out.append(r / QUERIES)
        cost_good.append(c1 / QUERIES)
        cost_bad.append(c2 / QUERIES)
    fig, axes = plt.subplots(1, 2, figsize=(12, 4.4))
    axes[0].plot(widths, bad, "o-", color="#d62728", label="index (created_day, customer_id)")
    axes[0].plot(widths, good, "o-", color="#2ca02c", label="index (customer_id, created_day)")
    axes[0].plot(widths, rows_out, "k:", label="rows actually returned")
    axes[0].set_ylabel(f"index entries examined (mean of {QUERIES} queries)")
    axes[0].set_title("WHERE customer_id = ? AND created_day in a window", fontsize=10)
    axes[1].plot(widths, cost_bad, "o-", color="#d62728", label="(created_day, customer_id)")
    axes[1].plot(widths, cost_good, "o-", color="#2ca02c", label="(customer_id, created_day)")
    axes[1].axhline(t.pages, color="k", ls="--", label="sequential scan")
    axes[1].set_ylabel("page cost (seq 1, random 4)")
    axes[1].set_title("Same query, page cost", fontsize=10)
    axes[0].set_yscale("symlog", linthresh=1)
    axes[1].set_yscale("log")
    for ax in axes:
        ax.set_xscale("log")
        ax.set_xlabel("date window width (days, of 1,000)")
        ax.grid(alpha=0.3, which="both")
        ax.legend(fontsize=8)
    fig.suptitle("Composite index column order: equality column first, range column last",
                 fontsize=11)
    save(fig, "composite_order.png")


def fig_join_cost():
    rng = random.Random(9)
    sizes = [100, 300, 1000, 3000, 10000]
    work = {"nested loop (|L|·|R|)": [], "sort-merge": [], "hash": [], "index nested loop": []}
    for n in sizes:
        left = [(i, rng.randrange(n)) for i in range(n)]
        right = [(k, f"c{k}") for k in range(n)]
        work["nested loop (|L|·|R|)"].append(n * n)
        work["sort-merge"].append(sort_merge_join(left, right, 1, 0)[1])
        work["hash"].append(hash_join(left, right, 1, 0)[1])
        work["index nested loop"].append(index_nested_loop_join(left, right, 1, 0)[1])
    fig, ax = plt.subplots(figsize=(10, 4.6))
    for (name, ys), color, style in zip(work.items(), ["#d62728", "#ff7f0e", "#2ca02c", "#1f77b4"],
                                        ["o-", "o-", "o-", "s--"]):
        ax.plot(sizes, ys, style, color=color, label=name)
    ax.set_xscale("log")
    ax.set_yscale("log")
    ax.set_xlabel("rows in each input (|L| = |R| = n)")
    ax.set_ylabel("work (comparisons / hash ops / page reads)")
    ax.set_title("Join algorithms: O(n²) nested loop vs O(n log n) sort-merge vs O(n) hash")
    ax.legend()
    ax.grid(alpha=0.3, which="both")
    save(fig, "join_cost.png")


def fig_pool_sizing():
    rate, tx_ms = 2000, 5.0
    load = rate * tx_ms / 1000
    pools = list(range(11, 31))
    sims = [simulate_pool(rate, tx_ms, c, n_tx=40_000, seed=c) for c in pools]
    fig, axes = plt.subplots(1, 2, figsize=(12, 4.4))
    def positive(vals):
        return [v if v > 0 else float("nan") for v in vals]
    p99 = [s["p99_wait_ms"] for s in sims]
    axes[0].plot(pools, positive(p99), "o-", color="#d62728",
                 label="p99 wait for a connection (0 from pool "
                       f"{pools[next(i for i, v in enumerate(p99) if v == 0)]} on)")
    axes[0].plot(pools, positive([s["mean_wait_ms"] for s in sims]), "o-", color="#1f77b4",
                 label="mean wait")
    axes[0].axvline(load, color="gray", ls="--", label=f"Little's law: {load:.0f} busy on average")
    axes[0].set_yscale("log")
    axes[0].set_ylabel("ms")
    axes[0].set_title(f"{rate:,} tx/s x {tx_ms:.0f} ms per transaction", fontsize=10)
    axes[1].plot(pools, [s["p_wait"] for s in sims], "o", color="#d62728", label="simulated")
    axes[1].plot(pools, [erlang_c(c, load) for c in pools], "-", color="k", label="Erlang C formula")
    axes[1].set_ylabel("P(a transaction waits for a connection)")
    axes[1].set_title("Probability of waiting: simulation vs M/M/c theory", fontsize=10)
    for ax in axes:
        ax.set_xlabel("pool size (server connections)")
        ax.grid(alpha=0.3)
        ax.legend(fontsize=8)
    fig.suptitle("Pool sizing: a pool ~2x the average busy count removes almost all waiting",
                 fontsize=11)
    save(fig, "pool_sizing.png")


def main():
    os.makedirs(OUT, exist_ok=True)
    plt.rcParams.update({"font.size": 10})
    print(f"engines in the matrix: {', '.join(e[0] for e in ANOMALY_ENGINES)}")
    for fn in (fig_anomaly_matrix, fig_random_histories, fig_contention, fig_version_bloat,
               fig_index_vs_scan, fig_composite_order, fig_join_cost, fig_pool_sizing):
        fn()
    print(f"cardenas(1,000 rows, 1,000 pages) = {cardenas(1000, 1000):.0f} distinct pages")


if __name__ == "__main__":
    main()
