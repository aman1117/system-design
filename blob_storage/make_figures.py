"""
Draw every figure in blob_storage/README.md from this folder's own code (no hand-entered
results): durability from the Markov chain in durability.py, repair costs and loss-pattern
counts from the real codes in reed_solomon.py, dedup and chunk sizes from chunking.py, and the
tier costs from the price table in object_store.py.

Writes blob_storage/images/*.png (~40 s).

Run:
    python blob_storage/make_figures.py
"""
from __future__ import annotations

import os
import random
import time

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402

from chunking import (chunk_digests, dedup_stats, edit, fastcdc_chunks, fixed_chunks,  # noqa: E402
                      gear_chunks, make_corpus, rabin_chunks)
from durability import (annual_loss, lrc_scheme, mds, mttdl, mttr_hours, nines,  # noqa: E402
                        replication, simultaneous_loss_prob)
from object_store import TIERS, monthly_cost_per_tb  # noqa: E402
from reed_solomon import LRC, ReedSolomon, recoverable_fraction  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "images")
AFR = 0.02


def save(fig, name: str) -> None:
    fig.tight_layout()
    path = os.path.join(OUT, name)
    fig.savefig(path, dpi=120)
    plt.close(fig)
    print(f"  wrote images/{name} ({os.path.getsize(path) / 1024:.0f} KB)")


def schemes():
    return [replication(2), replication(3), replication(4), mds("RS(4,2)", 6, 4),
            mds("RS(6,3)", 9, 6), mds("RS(10,4)", 14, 10), mds("RS(12,4)", 16, 12),
            mds("RS(17,3)", 20, 17), lrc_scheme(12, 2, 2)]


def fig_overhead_vs_durability(all_schemes) -> None:
    mttr = 6.0
    fig, ax = plt.subplots(figsize=(10, 5.5))
    for s in all_schemes:
        y = nines(annual_loss(mttdl(s, AFR, mttr)))
        kind = "replication" if "replication" in s.name else ("LRC" if "LRC" in s.name else "RS")
        color = {"replication": "tab:red", "RS": "tab:blue", "LRC": "tab:green"}[kind]
        ax.scatter(s.overhead, y, s=80, color=color, zorder=3,
                   label=kind if kind not in ax.get_legend_handles_labels()[1] else None)
        left = s.name in ("RS(12,4)", "LRC(12,2,2)")
        ax.annotate(f"{s.name}\n{y:.1f} nines", (s.overhead, y), textcoords="offset points",
                    xytext=(-10 if left else 10, 0), fontsize=8, va="center",
                    ha="right" if left else "left")
    ax.axhline(11, color="gray", ls="--", lw=1)
    ax.text(3.6, 11.2, "11 nines", color="gray", fontsize=9)
    ax.set_xlabel("storage overhead (bytes stored per byte of data)")
    ax.set_ylabel("durability (nines per stripe-year)")
    ax.set_title(f"Overhead vs durability: Markov model, disk AFR {AFR:.0%}, MTTR {mttr:.0f} h "
                 "for every scheme, independent failures")
    ax.set_xlim(1.0, 4.4)
    ax.grid(alpha=0.3)
    ax.legend(loc="lower right")
    save(fig, "overhead_vs_durability.png")


def fig_repair_traffic(all_schemes) -> None:
    names = [s.name for s in all_schemes]
    reads = [s.repair_reads for s in all_schemes]
    hours = [mttr_hours(20.0, s, detect_h=0.0) for s in all_schemes]
    fig, (a1, a2) = plt.subplots(1, 2, figsize=(12, 4.8))
    colors = ["tab:red" if "repl" in n else "tab:green" if "LRC" in n else "tab:blue"
              for n in names]
    y = np.arange(len(names))
    a1.barh(y, reads, color=colors)
    for i, r in enumerate(reads):
        a1.text(r + 0.2, i, f"{r:.2f} TB" if r % 1 else f"{r:.0f} TB", va="center", fontsize=8)
    a1.set_yticks(y)
    a1.set_yticklabels(names)
    a1.invert_yaxis()
    a1.set_xlabel("TB read over the network to rebuild 1 TB of lost shards")
    a1.set_title("Repair traffic per failure (mean over shard positions)")
    a1.grid(axis="x", alpha=0.3)
    a2.barh(y, hours, color=colors)
    for i, h in enumerate(hours):
        a2.text(h + 0.2, i, f"{h:.1f} h", va="center", fontsize=8)
    a2.set_yticks(y)
    a2.set_yticklabels(names)
    a2.invert_yaxis()
    a2.set_xlabel("hours to rebuild a dead 20 TB disk (100 helpers x 50 MB/s)")
    a2.set_title("Rebuild time when the read side is the bottleneck")
    a2.grid(axis="x", alpha=0.3)
    save(fig, "repair_traffic.png")


def fig_lrc_vs_rs() -> None:
    rs, lrc = ReedSolomon(12, 4), LRC(12, 2, 2)
    losses = [1, 2, 3, 4, 5]
    fr = {}
    for code in (rs, lrc):
        fr[code.name] = [recoverable_fraction(code, k)[0] / recoverable_fraction(code, k)[1]
                         if k <= code.m else 0.0 for k in losses]
    fig, (a1, a2) = plt.subplots(1, 2, figsize=(12, 4.6))
    w = 0.38
    x = np.arange(len(losses))
    for i, (name, vals) in enumerate(fr.items()):
        bars = a1.bar(x + (i - 0.5) * w, [100 * v for v in vals], w, label=name)
        for b, v in zip(bars, vals):
            a1.text(b.get_x() + w / 2, 100 * v + 1.5, f"{100 * v:.1f}", ha="center", fontsize=8)
    a1.set_xticks(x)
    a1.set_xticklabels([str(k) for k in losses])
    a1.set_xlabel("shards lost at the same time (of 16)")
    a1.set_ylabel("loss patterns that are recoverable (%)")
    a1.set_ylim(0, 112)
    a1.set_title("Both store 1.33x: RS(12,4) is MDS, LRC(12,2,2) is not")
    a1.legend(loc="center right")
    a1.grid(axis="y", alpha=0.3)
    kinds = ["data shard", "local parity", "global parity"]
    lrc_reads = [lrc.repair_reads(0), lrc.repair_reads(12), lrc.repair_reads(14)]
    rs_reads = [rs.repair_reads(0), rs.repair_reads(12), rs.repair_reads(14)]
    x = np.arange(3)
    a2.bar(x - w / 2, rs_reads, w, label="RS(12,4)")
    a2.bar(x + w / 2, lrc_reads, w, label="LRC(12,2,2)")
    for i in range(3):
        a2.text(i - w / 2, rs_reads[i] + 0.2, str(rs_reads[i]), ha="center", fontsize=9)
        a2.text(i + w / 2, lrc_reads[i] + 0.2, str(lrc_reads[i]), ha="center", fontsize=9)
    a2.set_xticks(x)
    a2.set_xticklabels(["lost " + k for k in kinds])
    a2.set_ylabel("shards read to rebuild one lost shard")
    a2.set_title("Single-failure repair cost (the common case)")
    a2.set_ylim(0, 15.5)
    a2.legend(loc="upper center", ncol=2)
    a2.grid(axis="y", alpha=0.3)
    save(fig, "lrc_vs_rs.png")


def fig_cdc_dedup() -> None:
    data = make_corpus(512 * 1024, seed=21)
    chunkers = {"fixed 4 KiB": lambda d: fixed_chunks(d, 4096),
                "Rabin CDC": lambda d: rabin_chunks(d, 4096, 1024, 16384),
                "Gear CDC": lambda d: gear_chunks(d, 4096, 1024, 16384),
                "FastCDC": lambda d: fastcdc_chunks(d, 4096, 1024, 16384)}
    stored = {n: chunk_digests(data, fn) for n, fn in chunkers.items()}
    edits = [1, 2, 4, 8, 16, 32, 64]
    trials = {"fixed 4 KiB": 40, "Rabin CDC": 3, "Gear CDC": 3, "FastCDC": 3}
    reuse = {n: [] for n in chunkers}
    for e in edits:
        for n, fn in chunkers.items():
            acc = 0.0
            for t in range(trials[n]):
                rng = random.Random(100 * e + t)
                new = data
                for _ in range(e):
                    new = edit(new, rng, "insert", length=16)
                acc += dedup_stats(stored[n], new, fn)[0]
            reuse[n].append(100 * acc / trials[n])
    mean_chunk = len(data) / len(fastcdc_chunks(data, 4096, 1024, 16384))
    fig, ax = plt.subplots(figsize=(10, 5.2))
    styles = {"fixed 4 KiB": "tab:red", "Rabin CDC": "tab:orange", "Gear CDC": "tab:blue",
              "FastCDC": "tab:green"}
    for n, vals in reuse.items():
        ax.plot(edits, vals, "o-", color=styles[n], label=f"{n} (mean of {trials[n]} runs)")
    e = np.array(edits, dtype=float)
    ax.plot(e, 100 / (e + 1), "--", color="tab:red", alpha=0.6,
            label="fixed, theory: 1 / (edits + 1)")
    ax.plot(e, 100 * (1 - e * mean_chunk / len(data)), "--", color="tab:green", alpha=0.6,
            label=f"CDC, theory: 1 - edits x mean chunk ({mean_chunk:,.0f} B) / size")
    ax.set_xscale("log", base=2)
    ax.set_xticks(edits)
    ax.set_xticklabels([str(x) for x in edits])
    ax.set_ylim(-3, 103)
    ax.set_xlabel("random 16-byte insertions into a 512 KiB file")
    ax.set_ylabel("bytes of the new version already stored (%)")
    ax.set_title("Dedup after edits: fixed-size blocks vs content-defined chunking (avg 4 KiB)")
    ax.grid(alpha=0.3)
    ax.legend()
    save(fig, "cdc_dedup_vs_edits.png")


def fig_chunk_sizes() -> None:
    data = make_corpus(2 * 1024 * 1024, seed=22)
    avg, lo, hi = 2048, 512, 16384
    sets = {"Rabin CDC": rabin_chunks(data, avg, lo, hi)[:-1],
            "Gear CDC": gear_chunks(data, avg, lo, hi)[:-1],
            "FastCDC (normalized, level 2)": fastcdc_chunks(data, avg, lo, hi)[:-1]}
    fig, ax = plt.subplots(figsize=(10, 5))
    bins = np.arange(0, 12500, 250)
    colors = ["tab:orange", "tab:blue", "tab:green"]
    for (name, chunks), c in zip(sets.items(), colors):
        sizes = np.array([len(x) for x in chunks])
        ax.hist(sizes, bins=bins, histtype="step", lw=2, color=c,
                label=f"{name}: n={len(sizes)}, mean {sizes.mean():.0f}, sd {sizes.std():.0f}")
    ax.axvline(lo, color="gray", ls=":", lw=1)
    ax.text(lo + 60, ax.get_ylim()[1] * 0.92, "min 512", color="gray", fontsize=8)
    ax.axvline(avg, color="black", ls="--", lw=1)
    ax.text(avg + 60, ax.get_ylim()[1] * 0.85, "target 2,048 (= fixed size)", fontsize=8)
    ax.set_xlabel("chunk size (bytes)")
    ax.set_ylabel("number of chunks")
    ax.set_title("Chunk-size distribution on 2 MiB of text (target 2 KiB, min 512 B, max 16 KiB)")
    ax.legend()
    ax.grid(alpha=0.3)
    save(fig, "chunk_sizes.png")


def fig_tier_costs() -> None:
    fig, (a1, a2) = plt.subplots(1, 2, figsize=(12.5, 4.8))
    names = [t[0] for t in TIERS]
    storage = [1000 * t[1] for t in TIERS]
    colors = ["tab:red", "tab:orange", "tab:olive", "tab:blue", "tab:purple"]
    y = np.arange(len(names))
    a1.barh(y, storage, color=colors)
    for i, (v, t) in enumerate(zip(storage, TIERS)):
        a1.text(v + 0.3, i, f"${v:.2f}  ({t[4]}, min {t[3]} d)", va="center", fontsize=8)
    a1.set_yticks(y)
    a1.set_yticklabels(names)
    a1.invert_yaxis()
    a1.set_xlim(0, 42)
    a1.set_xlabel("$ per TB-month, storage only (S3 list price, us-east-1)")
    a1.set_title("Storage price by tier: 23x from hot to deep archive")
    a1.grid(axis="x", alpha=0.3)
    frac = np.linspace(0, 1.0, 101)
    for t, c in zip(TIERS, colors):
        a2.plot(100 * frac, [monthly_cost_per_tb(t, f) for f in frac], color=c, label=t[0])
    a2.set_xlabel("fraction of the data read back each month (%)")
    a2.set_ylabel("$ per TB-month (storage + retrieval)")
    a2.set_title("Which tier is cheapest depends on how often you read")
    a2.grid(alpha=0.3)
    a2.legend(fontsize=8)
    save(fig, "tier_costs.png")


def fig_durability_vs_mttr() -> None:
    hours = np.logspace(0, np.log10(24 * 14), 30)
    fig, ax = plt.subplots(figsize=(10, 5.2))
    for s, c in ((replication(2), "tab:pink"), (replication(3), "tab:red"),
                 (mds("RS(6,3)", 9, 6), "tab:cyan"), (mds("RS(10,4)", 14, 10), "tab:blue"),
                 (lrc_scheme(12, 2, 2), "tab:green")):
        ax.plot(hours, [nines(annual_loss(mttdl(s, AFR, h))) for h in hours], color=c,
                label=f"{s.name} (tolerates {s.tolerated})")
    ax.axhline(11, color="gray", ls="--", lw=1)
    ax.set_xscale("log")
    ax.set_xticks([1, 6, 24, 72, 168, 336])
    ax.set_xticklabels(["1 h", "6 h", "1 day", "3 days", "1 week", "2 weeks"])
    ax.set_xlabel("mean time to repair one lost shard")
    ax.set_ylabel("durability (nines per stripe-year)")
    ax.set_title(f"Durability vs repair time (AFR {AFR:.0%}): slope = number of tolerated "
                 "failures")
    ax.grid(alpha=0.3, which="both")
    ax.legend()
    save(fig, "durability_vs_mttr.png")


def fig_correlated() -> None:
    failed = np.arange(3, 31)
    fig, ax = plt.subplots(figsize=(10, 5.2))
    for stripes, ls in ((10_000_000, "-"), (100_000, ":")):
        p = [simultaneous_loss_prob(1000, 3, int(f), stripes, "random") for f in failed]
        ax.plot(failed, p, ls, color="tab:red", label=f"random placement, {stripes:,} stripes")
    p = [simultaneous_loss_prob(1000, 3, int(f), 10_000_000, "copyset") for f in failed]
    ax.plot(failed, p, "-", color="tab:green",
            label="copysets: 333 fixed groups (same for any stripe count >= 333)")
    ax.set_yscale("log")
    ax.set_ylim(1e-7, 2)
    ax.axvline(10, color="gray", ls="--", lw=1)
    ax.text(10.3, 2e-7, "1% of nodes", color="gray", fontsize=9)
    ax.set_xlabel("nodes failing at the same instant (of 1,000), 3 replicas")
    ax.set_ylabel("P(at least one stripe loses all replicas)")
    ax.set_title("Correlated failures: random replica placement almost guarantees some loss")
    ax.grid(alpha=0.3, which="both")
    ax.legend(fontsize=8)
    save(fig, "correlated_failures.png")


def main() -> None:
    os.makedirs(OUT, exist_ok=True)
    t0 = time.time()
    all_schemes = schemes()
    fig_overhead_vs_durability(all_schemes)
    fig_repair_traffic(all_schemes)
    fig_lrc_vs_rs()
    fig_durability_vs_mttr()
    fig_correlated()
    fig_tier_costs()
    fig_chunk_sizes()
    fig_cdc_dedup()
    print(f"done in {time.time() - t0:.0f} s")


if __name__ == "__main__":
    main()
