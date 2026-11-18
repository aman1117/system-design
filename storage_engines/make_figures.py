"""
Draws every figure in storage_engines/README.md from real runs of the code in this folder
(nothing is hand-typed): write/space amplification of leveled vs tiered compaction, read cost
vs bloom bits and data size, B+tree height and buffer-pool hit rates, bloom FPR vs the formula,
row vs column scans, Bitcask merge thresholds, durability vs fsync policy, and the measured
RUM trade-off across all engines. Deterministic; ~1 minute.

Run:
    python storage_engines/make_figures.py            all figures
    python storage_engines/make_figures.py recovery   only fig_recovery (any fig_<name>)
"""
from __future__ import annotations

import math
import os
import random
import sys
import time

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402

from bloom import BloomFilter, expected_fpr, measure_fpr  # noqa: E402
from btree import BPlusTree, height_formula  # noqa: E402
from columnar import ColumnStore, RowStore, make_events  # noqa: E402
from compare import run_all  # noqa: E402
from disk import SimDisk  # noqa: E402
from log_kv import LogKV  # noqa: E402
from lsm import LSMTree  # noqa: E402
from aries import crash_test  # noqa: E402
from storage_check import crash_trial  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
IMG = os.path.join(HERE, "images")
DPI = 120
T0 = time.time()


def save(fig, name: str) -> None:
    fig.tight_layout()
    path = os.path.join(IMG, name)
    fig.savefig(path, dpi=DPI)
    plt.close(fig)
    print(f"  wrote images/{name} ({os.path.getsize(path) / 1024:.0f} KB, t = {time.time() - T0:.0f} s)")


def growth_workload(n: int, key_space: int, seed: int = 0):
    rng = random.Random(seed)
    for i in range(n):
        yield "user%07d" % rng.randrange(key_space), ("v%d-" % i).ljust(40, "x")


# ------------------------------------------------------------------ 1. write amplification
def fig_write_amp():
    n, keys, every = 40000, 20000, 2000
    configs = [("leveled, fan-out 10", dict(compaction="leveled", fanout=10)),
               ("leveled, fan-out 4", dict(compaction="leveled", fanout=4)),
               ("tiered (STCS), T = 4", dict(compaction="tiered", tier_size=4))]
    fig, ax = plt.subplots(1, 2, figsize=(12, 4.6))
    finals = {}
    for label, cfg in configs:
        db = LSMTree(SimDisk(), memtable_bytes=4096, **cfg)
        model, xs, wa, sa = {}, [], [], []
        for i, (k, v) in enumerate(growth_workload(n, keys), 1):
            db.put(k, v)
            model[k] = v
            if i % every == 0:
                live = sum(len(a) + len(b) for a, b in model.items())
                xs.append(db.stats.user_bytes / 1e6)
                wa.append(db.stats.write_amp())
                sa.append(db.disk_bytes() / live)
        finals[label] = (wa[-1], sa[-1])
        ax[0].plot(xs, wa, marker="o", ms=3, label=f"{label} (end: {wa[-1]:.1f}x)")
        ax[1].plot(xs, sa, marker="o", ms=3, label=f"{label} (end: {sa[-1]:.2f}x)")
    ax[0].set(title="Write amplification (device bytes / user bytes, incl. WAL)",
              xlabel="data written by the application (MB)", ylabel="write amplification (x)")
    ax[1].set(title="Space amplification (SSTable bytes / live key+value bytes)",
              xlabel="data written by the application (MB)", ylabel="space amplification (x)")
    for a in ax:
        a.grid(alpha=0.3)
        a.legend(fontsize=8)
    save(fig, "write_amplification.png")
    return finals


# ------------------------------------------------------------------ 2. read cost
def _set_blooms(db, bits: float) -> None:
    for lvl in db.levels:
        for t in lvl:
            keys = [k for k, _ in t.items(db.disk)]
            if bits <= 0:
                t.bloom = _Always()
            else:
                bf = BloomFilter.for_capacity(len(keys), bits)
                for k in keys:
                    bf.add(k.encode())
                t.bloom = bf


class _Always:
    def might_contain(self, key) -> bool:
        return True


def _absent_io(db, n: int = 2000) -> tuple:
    s = db.stats
    s.gets = s.blocks_read = s.files_probed = 0
    for i in range(n):
        db.get("user%07d" % (100_000 + i * 37) + "a")  # absent, but inside the key range
    return s.blocks_read / n, s.files_probed / n


def fig_read_cost():
    fig, ax = plt.subplots(1, 2, figsize=(12, 4.6))
    bits_list = [0, 1, 2, 4, 6, 8, 10, 12, 16]
    out = {}
    for policy in ("leveled", "tiered"):
        db = LSMTree(SimDisk(), compaction=policy, memtable_bytes=4096)
        for k, v in growth_workload(30000, 200_000, seed=1):
            db.put(k, v)
        ios = []
        for b in bits_list:
            _set_blooms(db, b)
            ios.append(_absent_io(db)[0])
        out[policy] = dict(zip(bits_list, ios))
        ax[0].plot(bits_list, ios, marker="o", label=f"{policy}: "
                   f"{ios[0]:.2f} I/O with no filter, {ios[bits_list.index(10)]:.3f} at 10 bits")
    ax[0].set_yscale("log")
    ax[0].set(title="Get of an absent key: data-block reads vs bloom bits/key",
              xlabel="bloom filter bits per key", ylabel="disk reads per get (log)")
    ax[0].grid(alpha=0.3, which="both")
    ax[0].legend(fontsize=8)
    for policy, bits, style in (("leveled", 0, "o--"), ("tiered", 0, "s--"),
                                ("leveled", 10, "o-"), ("tiered", 10, "s-")):
        db = LSMTree(SimDisk(), compaction=policy, memtable_bytes=4096, bloom_bits=bits)
        xs, ys = [], []
        for i, (k, v) in enumerate(growth_workload(20000, 200_000, seed=1), 1):
            db.put(k, v)
            if i % 2000 == 0:
                xs.append(db.stats.user_bytes / 1e6)
                ys.append(_absent_io(db, 500)[0])
        ax[1].plot(xs, ys, style, ms=4, label=f"{policy}, {'no bloom' if bits == 0 else '10 bits/key'}")
    ax[1].set(title="Absent-key get cost as the tree grows (sawtooth = L0 files / runs)",
              xlabel="data written (MB)", ylabel="disk reads per get")
    ax[1].grid(alpha=0.3)
    ax[1].legend(fontsize=8)
    save(fig, "read_cost.png")
    return out


# ------------------------------------------------------------------ 3. B+tree
def fig_btree():
    fig, ax = plt.subplots(1, 2, figsize=(12, 4.6))
    ns = np.logspace(2, 12, 200)
    for f in (16, 64, 256, 1024):
        ax[0].plot(ns, [height_formula(int(n), f, int(0.69 * (f - 1))) for n in ns],
                   label=f"formula, fan-out {f} (leaves 69% full)")
    measured = {}
    for order, mk in ((16, "o"), (64, "s")):
        xs, hs = [], []
        rng = random.Random(order)
        t = BPlusTree(order=order)
        keys = rng.sample(range(10 ** 9), 300_000)
        marks = {300, 3000, 30_000, 300_000}
        for i, k in enumerate(keys, 1):
            t.put(k, k)
            if i in marks:
                xs.append(i)
                hs.append(t.height())
        measured[order] = list(zip(xs, hs))
        ax[0].plot(xs, hs, mk, ms=8, mfc="none", mew=2, label=f"measured, btree.py order {order}")
    ax[0].axvline(1e9, color="gray", ls=":")
    ax[0].text(1.2e9, 1.3, "1 billion keys", fontsize=8, color="gray")
    ax[0].set_xscale("log")
    ax[0].set(title="B+tree height vs number of keys", xlabel="keys (log)",
              ylabel="height (page reads per uncached lookup)")
    ax[0].grid(alpha=0.3)
    ax[0].legend(fontsize=7, loc="upper left")
    rng = random.Random(1)
    keys = rng.sample(range(10 ** 9), 100_000)
    base = BPlusTree(order=64)
    for k in keys:
        base.put(k, k)
    pages = base.stats()["pages"]
    internal = base.stats()["internal"]
    fracs = [0.0, 0.005, 0.01, 0.02, 0.03, 0.05, 0.1, 0.2, 0.4, 0.7, 1.0]
    reads, pinned = [], []
    for fr in fracs:
        reads.append(_pool_reads(base, keys, int(fr * pages), pin=False))
        if fr * pages >= internal:
            pinned.append((100 * fr, _pool_reads(base, keys, int(fr * pages) - internal, pin=True)))
    ax[1].plot([100 * f for f in fracs], reads, marker="o", label="plain LRU buffer pool, uniform gets")
    ax[1].plot([p[0] for p in pinned], [p[1] for p in pinned], marker="s",
               label="internal pages pinned + LRU for leaves")
    ax[1].axvline(100 * internal / pages, color="gray", ls=":",
                  label=f"internal pages = {100 * internal / pages:.1f}% of the tree")
    ax[1].set(title=f"Page reads per get vs buffer pool (100k keys, height {base.height()})",
              xlabel="buffer pool size (% of all pages)", ylabel="disk page reads per get")
    ax[1].grid(alpha=0.3)
    ax[1].legend(fontsize=8)
    save(fig, "btree_height.png")
    return measured, dict(zip(fracs, reads)), dict(pinned), internal / pages


def _pool_reads(base, keys, cache_pages: int, pin: bool) -> float:
    """Share `base`'s pages, give it a buffer pool, warm up, then count misses per get."""
    t = BPlusTree(order=64, cache_pages=max(0, cache_pages), pin_internal=pin)
    t.root = base.root
    t.size = base.size
    probe = random.Random(2)
    for k in probe.sample(keys, 3000):
        t.get(k)
    t.page_reads = 0
    for k in probe.sample(keys, 5000):
        t.get(k)
    return t.page_reads / 5000


# ------------------------------------------------------------------ 4. bloom FPR
def fig_bloom():
    fig, ax = plt.subplots(1, 2, figsize=(12, 4.6))
    bits = [1, 2, 3, 4, 5, 6, 8, 10, 12, 14, 16]
    meas, form = [], []
    for b in bits:
        got, want, _ = measure_fpr(b, n=5000, probes=100_000, seed=b)
        meas.append(max(got, 1e-6))
        form.append(want)
    ax[0].semilogy(bits, form, "-", label="formula (1 - e^(-kn/m))^k, k = round(ln2 * m/n)")
    ax[0].semilogy(bits, meas, "o", label="measured, bloom.py (5,000 keys, 100k probes)")
    ax[0].semilogy(bits, [0.6185 ** b for b in bits], ":", label="0.6185^(bits/key) (optimal k)")
    ax[0].set(title="Bloom filter false-positive rate vs memory", xlabel="bits per key",
              ylabel="false-positive rate (log)")
    ax[0].grid(alpha=0.3, which="both")
    ax[0].legend(fontsize=8)
    ks = list(range(1, 16))
    mk = [measure_fpr(10, n=5000, probes=40_000, seed=50 + k, k=k)[0] for k in ks]
    ax[1].plot(ks, [expected_fpr(5000, 50000, k) for k in ks], "-", label="formula")
    ax[1].plot(ks, mk, "o", label="measured")
    ax[1].axvline(10 * math.log(2), color="gray", ls=":", label="k* = 10 ln 2 = 6.9")
    ax[1].set(title="At 10 bits/key: FPR vs number of hash functions k", xlabel="k",
              ylabel="false-positive rate")
    ax[1].grid(alpha=0.3)
    ax[1].legend(fontsize=8)
    save(fig, "bloom_fpr.png")
    return dict(zip(bits, meas))


# ------------------------------------------------------------------ 5. row vs column
def fig_columnar():
    rows = make_events(200_000)
    rs, raw, enc = RowStore(rows), ColumnStore(rows, encoded=False), ColumnStore(rows)
    b_row = rs.sum_where_country("IN")[1]
    b_raw = raw.sum_where_country("IN")[1]
    b_enc = enc.sum_where_country("IN")[1]
    fig, ax = plt.subplots(1, 2, figsize=(12, 4.6))
    labels = ["row store", "column store\n(raw)", "column store\n(encoded)"]
    vals = [b_row / 1e6, b_raw / 1e6, b_enc / 1e6]
    bars = ax[0].bar(labels, vals, color=["#c44", "#e9a", "#4a4"])
    for bar, v in zip(bars, vals):
        ax[0].text(bar.get_x() + bar.get_width() / 2, v, f"{v:.2f} MB", ha="center", va="bottom")
    ax[0].set(title="SELECT SUM(amount) WHERE country='IN'\n200k rows: bytes that must be read",
              ylabel="MB scanned")
    cols = list(enc.sizes)
    x = np.arange(len(cols))
    ax[1].bar(x - 0.2, [enc.raw_sizes[c] / 1e3 for c in cols], 0.4, label="raw (fixed width)")
    ax[1].bar(x + 0.2, [enc.sizes[c] / 1e3 for c in cols], 0.4, label="encoded")
    ax[1].set_xticks(x)
    ax[1].set_xticklabels(cols)
    ax[1].set_yscale("log")
    ax[1].set(title=f"Column sizes: {sum(enc.raw_sizes.values()) / 1e6:.1f} MB raw -> "
                    f"{enc.total_bytes() / 1e6:.2f} MB encoded",
              ylabel="KB (log)")
    ax[1].legend(fontsize=8)
    for a in ax:
        a.grid(alpha=0.3, axis="y")
    save(fig, "row_vs_column.png")
    return b_row, b_raw, b_enc


# ------------------------------------------------------------------ 6. RUM
def fig_rum():
    res = run_all(20000)
    fig, ax = plt.subplots(1, 2, figsize=(12.5, 4.8))
    colors = ["#888", "#2a7", "#7c2", "#27a", "#a27", "#c6a"]
    offsets = {"B+tree in-place": (8, 10), "B+tree CoW txn1k": (8, -16), "LSM tiered": (8, -14),
               "Bitcask log": (-12, 14)}
    for (name, r), c in zip(res.items(), colors):
        ax[0].scatter(r["write_amp"], r["space_amp"], s=40 + 12 * r["scan_io"], color=c,
                      alpha=0.8)
        ax[0].annotate(f"{name}\n{r['scan_io']:.1f} I/O per 20-key scan",
                       (r["write_amp"], r["space_amp"]), textcoords="offset points",
                       xytext=offsets.get(name, (8, 4)), fontsize=7)
    ax[0].set_xscale("log")
    ax[0].set(title="Update cost vs space cost (marker area ~ range-scan cost)",
              xlabel="write amplification (log)", ylabel="space amplification")
    ax[0].set_xlim(1.5, 900)
    ax[0].set_ylim(1.2, 2.8)
    ax[0].grid(alpha=0.3, which="both")
    names = list(res)
    x = np.arange(len(names))
    ax[1].bar(x - 0.27, [res[n]["get_io"] for n in names], 0.27, label="point get (present)")
    ax[1].bar(x, [res[n]["miss_io"] for n in names], 0.27, label="point get (absent)")
    ax[1].bar(x + 0.27, [res[n]["scan_io"] for n in names], 0.27, label="20-key range scan")
    ax[1].set_xticks(x)
    ax[1].set_xticklabels([n.replace(" ", "\n", 1) for n in names], fontsize=8)
    ax[1].set_yscale("log")
    ax[1].set(title="Read cost: disk reads per operation", ylabel="reads (log)")
    ax[1].grid(alpha=0.3, axis="y")
    ax[1].legend(fontsize=8)
    save(fig, "rum.png")
    return res


# ------------------------------------------------------------------ 7. Bitcask merge
def fig_bitcask():
    fig, ax = plt.subplots(1, 2, figsize=(12, 4.6))
    rng = random.Random(4)
    ops = [("k%05d" % rng.randrange(5000), "v%d-" % i + "x" * 40) for i in range(40000)]
    disk = SimDisk()
    db = LogKV(disk, max_file_bytes=32 * 1024, sync=False, merge_ratio=0.5)
    xs, total, live = [], [], []
    for i, (k, v) in enumerate(ops, 1):
        db.put(k, v)
        if i % 250 == 0:
            xs.append(i / 1000)
            total.append(db.disk_bytes() / 1e6)
            live.append(db.live_bytes() / 1e6)
    merges_at_50 = db.merges
    ax[0].plot(xs, total, label=f"bytes on disk ({db.merges} merges)")
    ax[0].plot(xs, live, label="live bytes (what a perfect store would hold)")
    ax[0].set(title="Bitcask: garbage accumulates until a merge (threshold 50% dead)",
              xlabel="writes (thousands)", ylabel="MB")
    ax[0].grid(alpha=0.3)
    ax[0].legend(fontsize=8)
    thresholds = [0.2, 0.3, 0.4, 0.5, 0.6, 0.7, 0.8, 0.9]
    was, sas = [], []
    for th in thresholds:
        disk = SimDisk()
        db = LogKV(disk, max_file_bytes=32 * 1024, sync=False, merge_ratio=th)
        samples = []
        for i, (k, v) in enumerate(ops, 1):
            db.put(k, v)
            if i % 500 == 0:
                samples.append(db.disk_bytes() / db.live_bytes())
        was.append(disk.c.bytes_written / db.user_bytes)
        sas.append(sum(samples[10:]) / len(samples[10:]))
    ax[1].plot(sas, was, marker="o")
    for th, s, w in zip(thresholds, sas, was):
        ax[1].annotate(f"{int(th * 100)}%", (s, w), textcoords="offset points", xytext=(5, 4),
                       fontsize=8)
    ax[1].set(title="Merge threshold trades space for write amplification",
              xlabel="average space amplification (disk / live)",
              ylabel="write amplification (incl. record headers)")
    ax[1].grid(alpha=0.3)
    save(fig, "bitcask_merge.png")
    return merges_at_50, dict(zip(thresholds, zip(sas, was)))


# ------------------------------------------------------------------ 8. durability
def fig_durability():
    policies = [("fsync every\nwrite", dict(sync="always")),
                ("periodic fsync\nevery 4 writes", dict(sync="every:4")),
                ("periodic fsync\nevery 16 writes", dict(sync="every:16")),
                ("periodic fsync\nevery 64 writes", dict(sync="every:64")),
                ("WAL, never\nfsync", dict(sync="never")),
                ("no WAL", dict(use_wal=False))]
    lost, fsyncs = [], []
    for i, (_, kw) in enumerate(policies):
        rng = random.Random(77)
        tot_lost = 0
        for t in range(40):
            tot_lost += _lost_since_ack(rng, 3000 + t, kw)
        lost.append(tot_lost / 40)
        disk = SimDisk()
        db = LSMTree(disk, memtable_bytes=4096, **kw)
        for k, v in growth_workload(2000, 500, seed=i):
            db.put(k, v)
        fsyncs.append(disk.c.fsyncs / 2000 * 1000)
    fig, ax = plt.subplots(1, 2, figsize=(12, 4.6))
    labels = [p[0] for p in policies]
    ax[0].bar(labels, lost, color=["#4a4", "#8b4", "#bb4", "#db4", "#d64", "#c33"])
    ax[0].set(title="Writes acknowledged then lost, per power cut (avg of 40)",
              ylabel="acked writes lost per crash")
    for j, v in enumerate(lost):
        ax[0].text(j, v, f"{v:.1f}", ha="center", va="bottom")
    ax[1].bar(labels, fsyncs, color="#57a")
    ax[1].set_yscale("log")
    ax[1].set(title="The price: fsyncs per 1,000 writes", ylabel="fsyncs (log)")
    for j, v in enumerate(fsyncs):
        ax[1].text(j, v, f"{v:.0f}", ha="center", va="bottom")
    for a in ax:
        a.grid(alpha=0.3, axis="y")
        a.tick_params(axis="x", labelsize=8)
    save(fig, "durability.png")
    return dict(zip([l.replace("\n", " ") for l in labels], zip(lost, fsyncs)))


def _lost_since_ack(rng, seed, kw) -> int:
    """Run writes on an LSM, cut power at a random disk op, count acked writes that vanished."""
    from disk import Crash
    disk = SimDisk()
    db = LSMTree(disk, memtable_bytes=2048, block_size=256, **kw)
    disk.arm_crash(rng.randrange(50, 600), rng)
    model = {}
    w = random.Random(seed)
    for i in range(400):
        k, v = "k%04d" % w.randrange(300), "v%d" % i
        try:
            db.put(k, v)
        except Crash:
            break
        model[k] = v
    disk.crash(rng)
    db = LSMTree(disk, memtable_bytes=2048, block_size=256)
    return sum(1 for k, v in model.items() if db.get(k) != v)


# ------------------------------------------------------------------ 9. ARIES recovery
RECOVERY_VARIANTS = [
    ("ARIES (all ingredients)", {}),
    ("no undo (redo-only)", dict(undo=False)),
    ("no redo (undo-only)", dict(redo=False)),
    ("redo ignores pageLSN", dict(page_lsn_check=False)),
    ("undo without CLRs", dict(clrs=False)),
    ("no WAL rule", dict(wal_rule=False)),
    ("redo from checkpoint", dict(redo_from="checkpoint")),
]


def fig_recovery():
    trials = 200
    names, rates = [], []
    for name, kw in RECOVERY_VARIANTS:
        wrong = sum(crash_test(s, **kw)["wrong"] > 0 for s in range(trials))
        names.append(name)
        rates.append(100.0 * wrong / trials)
    rows = []
    for p in (0.0, 0.002, 0.005, 0.01, 0.02, 0.05, 0.1):
        tot = {"analysis_span": 0, "redo_span": 0, "log_span": 0, "crashes": 0}
        ckpts, max_log = 0, 0.0
        for s in range(60):
            o = crash_test(s, rounds=1, steps=1500, ckpt_p=p, recovery_crash_p=0.0,
                           crash_within=10 ** 9)
            for k in tot:
                tot[k] += o[k]
            ckpts += o["checkpoints"]
            max_log += o["max_log"] / 60
        written = tot["log_span"] / tot["crashes"]
        interval = written / max(1.0, ckpts / 60)
        rows.append((interval, tot["analysis_span"] / tot["crashes"],
                     tot["redo_span"] / tot["crashes"], max_log, written))
    fig, ax = plt.subplots(1, 2, figsize=(12.5, 4.8))
    colors = ["#2ca02c"] + ["#d62728"] * (len(names) - 1)
    y = np.arange(len(names))[::-1]
    ax[0].barh(y, rates, color=colors)
    for yi, r in zip(y, rates):
        ax[0].text(r + 1, yi, f"{r:g}%", va="center")
    ax[0].set_yticks(y)
    ax[0].set_yticklabels(names)
    ax[0].set_xlim(0, 110)
    ax[0].set_xlabel(f"% of {trials} crash trials that end with a wrong database")
    ax[0].set_title("Remove one ingredient: recovery breaks\n(3 power cuts per trial, recovery "
                    "itself cut at random)")
    rows.sort()
    xs = [r[0] for r in rows]
    ax[1].plot(xs, [r[1] for r in rows], "o-", label="records scanned by analysis")
    ax[1].plot(xs, [r[2] for r in rows], "s--", label="records scanned by redo (from min recLSN; ~= analysis here)")
    ax[1].plot(xs, [r[3] for r in rows], "^-", color="#7f7f7f",
               label="durable log length, peak per run (truncated at checkpoints)")
    ax[1].axhline(rows[-1][4], color="black", lw=0.8, ls=":",
                  label=f"records written before the crash (~{rows[-1][4]:.0f})")
    ax[1].set_xscale("log")
    ax[1].set_xlabel("log records between fuzzy checkpoints (log scale)")
    ax[1].set_ylabel("log records")
    ax[1].set_title("Checkpoints bound recovery work and log size\n(1,500 actions, then a power cut)")
    ax[1].legend(fontsize=8)
    ax[1].grid(True, which="both", alpha=0.3)
    save(fig, "recovery.png")
    return {n: r for n, r in zip(names, rates)}, [tuple(round(v, 1) for v in r) for r in rows]


def main() -> None:
    os.makedirs(IMG, exist_ok=True)
    t0 = time.time()
    only = sys.argv[1:]
    if only:
        for name in only:
            print(name, globals()["fig_" + name]())
        return
    for name in os.listdir(IMG):
        if name.endswith(".png"):
            os.remove(os.path.join(IMG, name))
    print("write amplification:", fig_write_amp())
    print("read cost (absent-key I/O by bloom bits):", fig_read_cost())
    print("btree (measured heights, reads by pool fraction, internal fraction):", fig_btree())
    print("bloom measured FPR:", fig_bloom())
    print("row/column bytes:", fig_columnar())
    res = fig_rum()
    print("RUM:", {k: {m: round(v, 2) for m, v in r.items()} for k, r in res.items()})
    print("bitcask merges at 50%, threshold -> (space amp, write amp):", fig_bitcask())
    print("durability (lost per crash, fsyncs per 1k writes):", fig_durability())
    print("recovery (wrong % per variant; checkpoint interval rows):", fig_recovery())
    print(f"done in {time.time() - t0:.0f} s")


if __name__ == "__main__":
    main()
