"""
Draws every figure in partitioning/README.md from this folder's own code (no hand-entered
numbers). Deterministic; ~30-60 s.

  keys_moved.png        fraction of keys moved when N -> N+1 (mod-N, ring, rendezvous, jump, Maglev)
  vnode_balance.png     ring imbalance vs virtual nodes, measured vs sqrt((N-1)/(Nv+1))
  lookup_cost.png       work per lookup and memory per scheme vs N
  range_vs_hash.png     where monotonic-key writes land: range vs hash vs compound key
  hotkey_salting.png    Zipf shard load before/after salting; max/mean vs skew
  scatter_gather.png    fan-out tail latency vs number of shards
  id_layouts.png        bit layouts of Snowflake, Instagram, UUIDv7
  btree_ids.png         what random vs time-ordered IDs do to a B+-tree
  resharding.png        rows lost or corrupted by each live-migration strategy

Run:
    python partitioning/make_figures.py
"""
from __future__ import annotations

import math
import os
import random

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402

from hashing import HashRing, fraction_moved, jump_iterations, h64, ring_share_cv_theory  # noqa
from hotkeys import Zipf, read_cost, salted_requests, shard_loads, zipf_requests  # noqa: E402
from ids import UUIDv7, SimClock, Snowflake, insert_profile, uuid4  # noqa: E402
from resharding import STRATEGIES, migrate  # noqa: E402
from secondary_index import percentile, scatter_gather  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
IMG = os.path.join(HERE, "images")
DPI = 120


def save(fig, name):
    fig.tight_layout()
    path = os.path.join(IMG, name)
    fig.savefig(path, dpi=DPI)
    plt.close(fig)
    print(f"  wrote images/{name} ({os.path.getsize(path) // 1024} KB)")


def fig_keys_moved():
    keys = [f"user:{i}" for i in range(4000)]
    ns = list(range(2, 33, 2))
    fig, ax = plt.subplots(figsize=(10, 5))
    styles = {"modn": ("mod-N", "o-"), "ring": ("ring, 100 vnodes", "s-"),
              "rendezvous": ("rendezvous (HRW)", "^-"), "jump": ("jump hash", "d-"),
              "maglev": ("Maglev (M = 5,003)", "x-")}
    for kind, (label, st) in styles.items():
        ax.plot(ns, [fraction_moved(kind, n, keys) for n in ns], st, label=label, ms=5)
    ax.plot(ns, [1 / (n + 1) for n in ns], "k--", label="ideal 1/(N+1)")
    ax.plot(ns, [n / (n + 1) for n in ns], ":", color="gray", label="mod-N theory N/(N+1)")
    ax.set_yscale("log")
    ax.set_xlabel("nodes before the resize, N (cluster grows to N+1)")
    ax.set_ylabel("fraction of keys that change owner (log)")
    ax.set_title("Keys moved when one node is added (4,000 keys)")
    ax.legend(ncol=2, fontsize=9)
    ax.grid(True, which="both", alpha=0.3)
    save(fig, "keys_moved.png")


def fig_vnode_balance():
    n, seeds = 10, 30
    vs = [1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024]
    cv, worst = [], []
    for v in vs:
        sq, mx = [], []
        for s in range(seeds):
            share = list(HashRing([f"s{s}n{i}" for i in range(n)], v).ownership().values())
            sq.extend((x - 1 / n) ** 2 for x in share)
            mx.append(max(share) * n)
        cv.append(math.sqrt(sum(sq) / len(sq)) * n)
        worst.append(sum(mx) / len(mx))
    fig, ax = plt.subplots(1, 2, figsize=(12, 4.6))
    ax[0].loglog(vs, cv, "o-", label="measured (30 rings)")
    ax[0].loglog(vs, [ring_share_cv_theory(n, v) for v in vs], "k--",
                 label="theory sqrt((N-1)/(Nv+1))")
    ax[0].set_xlabel("virtual nodes per node, v")
    ax[0].set_ylabel("std / mean of a node's share")
    ax[0].set_title("Spread of node shares, N = 10")
    ax[0].legend()
    ax[0].grid(True, which="both", alpha=0.3)
    ax[1].semilogx(vs, worst, "s-", color="C3", label="average max/mean (30 rings)")
    ax[1].axhline(1.0, color="gray", ls=":")
    for v, w in zip(vs, worst):
        if v in (1, 16, 256, 1024):
            ax[1].annotate(f"{w:.2f}", (v, w), textcoords="offset points", xytext=(4, 6))
    ax[1].set_xlabel("virtual nodes per node, v")
    ax[1].set_ylabel("hottest node load / mean load")
    ax[1].set_title("The number that sizes your cluster")
    ax[1].legend()
    ax[1].grid(True, which="both", alpha=0.3)
    save(fig, "vnode_balance.png")


def fig_lookup_cost():
    ns = [2, 4, 8, 16, 32, 64, 128, 256, 512, 1024]
    v, m = 100, 65537
    rng = random.Random(3)
    probes = [rng.getrandbits(64) for _ in range(3000)]
    jump_it = [sum(jump_iterations(k, n) for k in probes) / len(probes) for n in ns]
    fig, ax = plt.subplots(1, 2, figsize=(12, 4.6))
    ax[0].loglog(ns, [math.log2(n * v) for n in ns], "s-", label="ring: binary search steps "
                 "log2(N*100)")
    ax[0].loglog(ns, ns, "^-", label="rendezvous: N hash computations")
    ax[0].loglog(ns, jump_it, "d-", label="jump: loop iterations (measured)")
    ax[0].loglog(ns, [1] * len(ns), "x-", label="Maglev: 1 table read")
    ax[0].loglog(ns, [sum(1 / i for i in range(1, n + 1)) for n in ns], "k:",
                 label="H(N) = 1 + 1/2 + ... + 1/N ~ ln N + 0.58")
    ax[0].set_xlabel("nodes, N")
    ax[0].set_ylabel("work per lookup (operations)")
    ax[0].set_title("Lookup cost")
    ax[0].legend(fontsize=8)
    ax[0].grid(True, which="both", alpha=0.3)
    ax[1].loglog(ns, [n * v * 16 for n in ns], "s-", label="ring: N*100 tokens x 16 B")
    ax[1].loglog(ns, [n * 8 for n in ns], "^-", label="rendezvous: N node seeds x 8 B")
    ax[1].loglog(ns, [m * 2 for _ in ns], "x-", label="Maglev: 65,537 slots x 2 B")
    ax[1].loglog(ns, [n * 8 for n in ns], "d--", alpha=0.6, label="jump: just the node list")
    ax[1].set_xlabel("nodes, N")
    ax[1].set_ylabel("routing state per client (bytes)")
    ax[1].set_title("Memory")
    ax[1].legend(fontsize=8)
    ax[1].grid(True, which="both", alpha=0.3)
    save(fig, "lookup_cost.png")


def fig_range_vs_hash():
    parts, windows, per_window = 16, 40, 1000
    total = windows * per_window
    rng = random.Random(4)
    sensors = 500
    mats = {k: np.zeros((parts, windows)) for k in ("range", "hash", "compound")}
    for t in range(total):
        w = t // per_window
        mats["range"][t * parts // total, w] += 1
        mats["hash"][h64(f"ts:{t}") % parts, w] += 1
        sensor = rng.randrange(sensors)
        # compound key (sensor, ts) range-partitioned by sensor id: 16 equal sensor ranges
        mats["compound"][sensor * parts // sensors, w] += 1
    fig, ax = plt.subplots(1, 3, figsize=(13, 4.4), sharey=True)
    titles = {"range": "range on timestamp:\nall writes hit the newest range",
              "hash": "hash(timestamp):\neven, but range scans hit all 16",
              "compound": "range on (sensor_id, timestamp):\neven, and per-sensor scans stay local"}
    for a, k in zip(ax, ("range", "hash", "compound")):
        im = a.imshow(mats[k] / per_window, aspect="auto", origin="lower", cmap="magma",
                      vmin=0, vmax=1, interpolation="nearest")
        a.set_title(titles[k], fontsize=10)
        a.set_xlabel(f"time window ({per_window:,} writes each)")
    ax[0].set_ylabel("partition")
    fig.colorbar(im, ax=list(ax), shrink=0.9, label="share of the window's writes")
    fig.savefig(os.path.join(IMG, "range_vs_hash.png"), dpi=DPI, bbox_inches="tight")
    plt.close(fig)
    print(f"  wrote images/range_vs_hash.png "
          f"({os.path.getsize(os.path.join(IMG, 'range_vs_hash.png')) // 1024} KB)")


def fig_hotkeys():
    shards, n_keys, n_req = 16, 100000, 150000
    reqs = zipf_requests(n_keys, 1.1, n_req, seed=1)
    hot = [f"key{i}" for i in range(8)]
    before = shard_loads(reqs, shards)
    after = shard_loads(salted_requests(reqs, hot, shards, seed=2), shards)
    mean = n_req / shards
    alphas = [0.5, 0.7, 0.8, 0.9, 1.0, 1.1, 1.2, 1.3]
    b_line, a_line, cost, top_bound = [], [], [], []
    for al in alphas:
        r = zipf_requests(n_keys, al, 60000, seed=5)
        b_line.append(max(shard_loads(r, shards)) / (60000 / shards))
        a_line.append(max(shard_loads(salted_requests(r, hot, shards, 6), shards)) /
                      (60000 / shards))
        cost.append(read_cost(r, hot, shards))
        top_bound.append(Zipf(n_keys, al).probs[0] * shards)
    fig, ax = plt.subplots(1, 2, figsize=(12.5, 4.6))
    x = np.arange(shards)
    ax[0].bar(x - 0.2, [b / mean for b in before], 0.4, label=f"before: max/mean "
              f"{max(before) / mean:.2f}")
    ax[0].bar(x + 0.2, [a / mean for a in after], 0.4, label=f"top-8 keys salted x16: "
              f"{max(after) / mean:.2f}")
    ax[0].axhline(1.0, color="k", ls="--", lw=1)
    ax[0].set_xlabel("shard")
    ax[0].set_ylabel("load / mean load")
    ax[0].set_title("Zipf alpha = 1.1, 100k keys, 16 shards")
    ax[0].legend(fontsize=9)
    ax[1].plot(alphas, b_line, "o-", label="max/mean, plain hashing")
    ax[1].plot(alphas, top_bound, "k--", label="lower bound: S x p(top key)")
    ax[1].plot(alphas, a_line, "s-", label="max/mean, top-8 salted")
    ax[1].plot(alphas, cost, "^:", color="C3", label="avg shard reads per read (salted)")
    ax[1].set_xlabel("Zipf skew alpha")
    ax[1].set_ylabel("ratio")
    ax[1].set_title("Skew vs balance, and what salting costs readers")
    ax[1].legend(fontsize=8)
    ax[1].grid(True, alpha=0.3)
    save(fig, "hotkey_salting.png")


def fig_scatter_gather():
    fans = [1, 2, 4, 8, 16, 32, 64, 100, 128, 256]
    p50, p99, slow = [], [], []
    for n in fans:
        lat = scatter_gather(n, 3000, seed=n)
        p50.append(percentile(lat, 50))
        p99.append(percentile(lat, 99))
        slow.append(sum(1 for x in lat if x >= 50) / len(lat))
    fig, ax = plt.subplots(1, 2, figsize=(12, 4.6))
    ax[0].semilogx(fans, p50, "o-", label="p50 of the query")
    ax[0].semilogx(fans, p99, "s-", label="p99 of the query")
    ax[0].axhline(2.0, color="gray", ls=":", label="one shard's median (2 ms)")
    ax[0].set_xlabel("shards contacted per query (fan-out)")
    ax[0].set_ylabel("query latency (ms)")
    ax[0].set_title("Scatter-gather waits for the slowest shard")
    ax[0].legend()
    ax[0].grid(True, which="both", alpha=0.3)
    ax[1].semilogx(fans, slow, "o", label="simulated")
    xs = np.logspace(0, math.log10(256), 100)
    ax[1].semilogx(xs, 1 - 0.99 ** xs, "k--", label="1 - 0.99^n")
    ax[1].annotate("n = 100: 63%", (100, 1 - 0.99 ** 100), xytext=(-110, 25),
                   textcoords="offset points", arrowprops={"arrowstyle": "->"})
    ax[1].set_xlabel("shards contacted per query (fan-out)")
    ax[1].set_ylabel("P(query hits a 50-150 ms hiccup)")
    ax[1].set_title("Each shard: 1% chance of a hiccup")
    ax[1].legend()
    ax[1].grid(True, which="both", alpha=0.3)
    save(fig, "scatter_gather.png")


def fig_id_layouts():
    layouts = [
        ("Snowflake (64 bits)", [("0", 1, "#bbbbbb"), ("timestamp: ms since custom epoch",
                                                       41, "#4c72b0"),
                                 ("worker id", 10, "#55a868"), ("sequence", 12, "#c44e52")]),
        ("Instagram (64 bits)", [("timestamp: ms since custom epoch", 41, "#4c72b0"),
                                 ("logical shard", 13, "#8172b2"), ("seq", 10, "#c44e52")]),
        ("UUIDv7 (128 bits)", [("unix_ts_ms", 48, "#4c72b0"), ("ver", 4, "#bbbbbb"),
                               ("rand_a\ncounter", 12, "#c44e52"), ("var", 2, "#bbbbbb"),
                               ("rand_b (random)", 62, "#dd8452")]),
    ]
    fig, ax = plt.subplots(figsize=(12, 3.8))
    for row, (name, fields) in enumerate(layouts):
        y = 2 - row
        total = sum(b for _, b, _ in fields)
        x = 0.0
        for label, bits, color in fields:
            w = bits / total
            ax.add_patch(plt.Rectangle((x, y + 0.1), w, 0.6, facecolor=color, edgecolor="k"))
            text = f"{label}\n{bits} bits" if w > 0.08 else f"{bits}"
            ax.text(x + w / 2, y + 0.4, text, ha="center", va="center", fontsize=8.5,
                    color="white" if color != "#bbbbbb" else "black")
            x += w
        ax.text(-0.01, y + 0.4, name, ha="right", va="center", fontsize=10, weight="bold")
    ax.set_xlim(-0.22, 1.01)
    ax.set_ylim(0, 3)
    ax.axis("off")
    ax.set_title("ID bit layouts (most significant bit on the left; widths scaled per row)")
    save(fig, "id_layouts.png")


def fig_btree_ids():
    n = 40000
    rng = random.Random(7)
    v4 = [uuid4(rng).int for _ in range(n)]
    v7gen = UUIDv7(SimClock(1_700_000_000_000, calls_per_ms=20), random.Random(8))
    v7 = [v7gen.next().int for _ in range(n)]
    sf_clock = SimClock(1_700_000_000_000, calls_per_ms=20)
    sfs = [Snowflake(w, sf_clock) for w in range(16)]
    srng = random.Random(9)
    sf = [sfs[srng.randrange(16)].next_id() for _ in range(n)]
    pools = [8, 16, 32, 64, 128, 256, 512, 1024]
    series = {"UUIDv4 (random)": v4, "UUIDv7 (time-ordered)": v7,
              "Snowflake, 16 workers": sf}
    fig, ax = plt.subplots(1, 2, figsize=(12, 4.6))
    fills = {}
    for (name, keys), st in zip(series.items(), ("o-", "s-", "^-")):
        miss = [insert_profile(keys, pool_pages=p)["miss_rate"] for p in pools]
        fills[name] = insert_profile(keys)["fill"]
        ax[0].semilogx(pools, miss, st, label=name)
    ax[0].set_xlabel("buffer pool size (pages of 64 keys); tree has ~600-900 leaf pages")
    ax[0].set_ylabel("page misses per insert")
    ax[0].set_title("Inserting 40,000 keys: buffer-pool misses")
    ax[0].legend()
    ax[0].grid(True, which="both", alpha=0.3)
    names = list(fills)
    bars = ax[1].bar(range(len(names)), [fills[k] for k in names], color=["C0", "C1", "C2"])
    ax[1].axhline(math.log(2), color="k", ls="--", label="ln 2 = 0.693")
    for b, k in zip(bars, names):
        ax[1].text(b.get_x() + b.get_width() / 2, fills[k] + 0.02, f"{fills[k]:.2f}",
                   ha="center")
    ax[1].set_xticks(range(len(names)))
    ax[1].set_xticklabels(names, fontsize=9)
    ax[1].set_ylim(0, 1.15)
    ax[1].set_ylabel("leaf page fill factor")
    ax[1].set_title("Space efficiency of the primary-key index")
    ax[1].legend(loc="lower right")
    save(fig, "btree_ids.png")


def fig_resharding():
    labels = {"copy_then_switch": "copy, then\nswitch",
              "double_write_blind": "double write +\nblind backfill",
              "double_write_versioned": "double write +\nput-if-newer backfill",
              "snapshot_plus_log": "snapshot +\nchange-log replay"}
    rates = [5, 10, 20, 40, 80]
    fig, ax = plt.subplots(1, 2, figsize=(12.5, 4.6))
    means = []
    for s in STRATEGIES:
        means.append(np.mean([migrate(s, seed=sd)["wrong"] for sd in range(1, 6)]))
    colors = ["C3", "C1", "C2", "C0"]
    bars = ax[0].bar(range(4), means, color=colors)
    for b, mval in zip(bars, means):
        ax[0].text(b.get_x() + b.get_width() / 2, mval + 5, f"{mval:.0f}", ha="center")
    ax[0].set_xticks(range(4))
    ax[0].set_xticklabels([labels[s] for s in STRATEGIES], fontsize=9)
    ax[0].set_ylabel("rows wrong after cutover (of 5,000)")
    ax[0].set_title("20 app writes per tick, 100-row copy batches (mean of 5 runs)")
    for s, c in zip(STRATEGIES, colors):
        ax[1].plot(rates, [migrate(s, writes_per_tick=r)["wrong"] for r in rates], "o-",
                   color=c, label=labels[s].replace("\n", " "))
    ax[1].set_xlabel("application writes per tick during the migration")
    ax[1].set_ylabel("rows wrong after cutover")
    ax[1].set_title("Damage grows with write rate (unless the method is correct)")
    ax[1].legend(fontsize=8)
    ax[1].grid(True, alpha=0.3)
    save(fig, "resharding.png")


def main():
    os.makedirs(IMG, exist_ok=True)
    for f in (fig_keys_moved, fig_vnode_balance, fig_lookup_cost, fig_range_vs_hash,
              fig_hotkeys, fig_scatter_gather, fig_id_layouts, fig_btree_ids, fig_resharding):
        f()


if __name__ == "__main__":
    main()
