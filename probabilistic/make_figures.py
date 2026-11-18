"""
Draw every figure in probabilistic/README.md from the module's own code.

Each figure is a measurement (or the module's formula next to a measurement), with fixed
seeds, so re-running produces the same pictures:

  bloom_fpr.png        Bloom FPR vs bits per item and vs k, measured vs (1 - e^(-kn/m))^k
  space_per_item.png   bits per item vs target FPR: floor, Bloom, cuckoo (formula + measured)
  cms_error.png        Count-Min / conservative update / Count sketch error vs width;
                       relative error by item frequency
  hll_error.png        HLL standard error vs number of registers, measured vs 1.04/sqrt(m)
  hll_bias.png         raw vs classic (linear counting switch) vs Ertl estimator across n
  lsh_scurve.png       LSH S-curves 1 - (1 - s^r)^b, with measured MinHash points
  heavy_hitters.png    top-20 recall vs counters; Space-Saving bounds vs true counts
  similarity.png       MinHash estimate vs exact Jaccard; SimHash distances near-dup vs not
  memory.png           memory for 10^9 items: exact structures vs sketches (log scale)

Run:
    python probabilistic/make_figures.py      (~1 minute)
"""
from __future__ import annotations

import math
import os
import random
import statistics
import sys
import time

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from bloom import BloomFilter, BrokenBloomFilter, expected_fpr, measure_fpr  # noqa: E402
from cms import CountMinSketch, CountSketch  # noqa: E402
from cuckoo import CuckooFilter  # noqa: E402
from heavy_hitters import CountMinTopK, MisraGries, SpaceSaving  # noqa: E402
from hll import HyperLogLog, standard_error  # noqa: E402
from minhash import (MinHash, candidate_probability, features, hamming, jaccard,  # noqa: E402
                     mutate, random_document, set_pair_with_jaccard, simhash)
from sizing import (bloom_bits_per_item, cuckoo_bits_per_item, human,  # noqa: E402
                    lower_bound_bits_per_item, memory_table)
from streams import exact_counts, zipf_stream  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "images")
DPI = 120


def save(fig, name):
    fig.tight_layout()
    path = os.path.join(OUT, name)
    fig.savefig(path, dpi=DPI)
    plt.close(fig)
    print(f"  wrote images/{name} ({os.path.getsize(path) / 1024:.0f} KB)")


def fig_bloom():
    n, queries = 5000, 40_000
    ratios = [2, 4, 6, 8, 10, 12, 14, 16, 20]
    measured, theory, broken = [], [], []
    for r in ratios:
        m = r * n
        k = max(1, round(r * math.log(2)))
        bf, bad = BloomFilter(m, k, seed=r), BrokenBloomFilter(m, k, seed=r)
        for i in range(n):
            bf.add(i)
            bad.add(i)
        measured.append(measure_fpr(bf, queries))
        broken.append(measure_fpr(bad, queries))
        theory.append(expected_fpr(n, m, k))
    ks = list(range(1, 16))
    m = 10 * n
    meas_k, theo_k = [], []
    for k in ks:
        bf = BloomFilter(m, k, seed=100 + k)
        for i in range(n):
            bf.add(i)
        meas_k.append(measure_fpr(bf, queries))
        theo_k.append(expected_fpr(n, m, k))
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.6))
    a.semilogy(ratios, theory, "-", color="C0", label="formula $(1-e^{-kn/m})^k$, k = (m/n) ln 2")
    a.semilogy(ratios, [max(x, 1 / queries) for x in measured], "o", color="C0",
               label=f"measured (n = {n:,}, {queries:,} queries)")
    a.semilogy(ratios, broken, "s--", color="C3", label="broken: same hash for all k")
    a.set_xlabel("bits per item (m / n)")
    a.set_ylabel("false-positive rate")
    a.set_title("Bloom FPR falls exponentially with bits per item")
    a.grid(True, which="both", alpha=0.3)
    a.legend(fontsize=8)
    b.semilogy(ks, theo_k, "-", color="C1", label="formula")
    b.semilogy(ks, meas_k, "o", color="C1", label="measured")
    b.axvline(10 * math.log(2), color="gray", ls=":", label="optimum k = (m/n) ln 2 = 6.9")
    b.set_xlabel("number of hash functions k")
    b.set_ylabel("false-positive rate")
    b.set_title("m/n = 10 bits per item: too few or too many hashes both hurt")
    b.grid(True, which="both", alpha=0.3)
    b.legend(fontsize=8)
    print("    bloom m/n -> measured/formula/broken:",
          [(r, f"{x:.4%}", f"{t:.4%}", f"{bb:.2%}")
           for r, x, t, bb in zip(ratios, measured, theory, broken)])
    print("    bloom k -> measured/formula at m/n=10:",
          [(k, f"{x:.3%}", f"{t:.3%}") for k, x, t in zip(ks, meas_k, theo_k)])
    save(fig, "bloom_fpr.png")
    return dict(zip(ratios, measured))


def fig_space(bloom_measured):
    ps = np.logspace(-6, -0.7, 60)
    fig, ax = plt.subplots(figsize=(10, 4.8))
    ax.plot(ps, [lower_bound_bits_per_item(p) for p in ps], "k-", label="lower bound log2(1/p)")
    ax.plot(ps, [bloom_bits_per_item(p) for p in ps], "C0-", label="Bloom 1.44 log2(1/p)")
    ax.plot(ps, [cuckoo_bits_per_item(p) for p in ps], "C2-",
            label="cuckoo (b = 4, 95.5% load) ceil(log2(8/p)) / 0.955")
    ax.plot([v for v in bloom_measured.values() if v > 0],
            [r for r, v in bloom_measured.items() if v > 0], "C0o", label="Bloom measured")
    pts = []
    for f in (6, 8, 10, 12, 14):
        cf = CuckooFilter(capacity=1 << 13, bucket_size=4, fingerprint_bits=f, seed=f)
        key = 0
        while cf.load_factor() < 0.95 and cf.insert(key):
            key += 1
        q = 60_000
        fpr = sum(cf.might_contain(10**9 + i) for i in range(q)) / q
        if fpr > 0:
            pts.append((fpr, cf.bits_per_item()))
    print("    cuckoo (fpr, bits/item):", [(f"{p:.4%}", round(b, 2)) for p, b in pts])
    ax.plot([p for p, _ in pts], [b for _, b in pts], "C2s", label="cuckoo measured (f = 6..14)")
    ax.set_xscale("log")
    ax.invert_xaxis()
    ax.set_xlabel("target false-positive rate p (log scale, stricter to the right)")
    ax.set_ylabel("bits per item")
    ax.set_title("Space per item: Bloom wastes 44% over the floor; cuckoo wins below ~0.3%")
    ax.grid(True, which="both", alpha=0.3)
    ax.legend(fontsize=8)
    save(fig, "space_per_item.png")


def fig_cms():
    stream = zipf_stream(50_000, universe=30_000, s=1.0, rng=random.Random(3))
    counts = exact_counts(stream)
    n = len(stream)
    widths = [50, 100, 200, 400, 800, 1600, 3200]
    res = {"CMS": [], "CU": [], "Count sketch": []}
    for w in widths:
        for name, sk in (("CMS", CountMinSketch(w, 4, seed=1)),
                         ("CU", CountMinSketch(w, 4, seed=1, conservative=True)),
                         ("Count sketch", CountSketch(w, 4, seed=1))):
            for x in stream:
                sk.update(x)
            errs = [abs(sk.estimate(x) - c) for x, c in counts.items()]
            res[name].append((statistics.mean(errs), max(errs)))
    for name, vals in res.items():
        print(f"    {name} (mean, max) by width {widths}:", [(round(a, 1), b) for a, b in vals])
    fig, (a, b) = plt.subplots(1, 2, figsize=(12.5, 4.8))
    for i, (name, vals) in enumerate(res.items()):
        a.loglog(widths, [v[0] for v in vals], "o-", color=f"C{i}", label=f"{name}: mean |error|")
        a.loglog(widths, [v[1] for v in vals], "^:", color=f"C{i}", label=f"{name}: max |error|")
    a.loglog(widths, [math.e / w * n for w in widths], "k--", label="CMS bound eps N = (e / w) N")
    a.set_xlabel("width w (counters per row, depth d = 4)")
    a.set_ylabel("absolute error (events)")
    a.set_title(f"Error vs width, Zipf stream N = {n:,}")
    a.grid(True, which="both", alpha=0.3)
    a.legend(fontsize=7, ncol=2)
    w = 272
    cms, cu = CountMinSketch(w, 4, seed=2), CountMinSketch(w, 4, seed=2, conservative=True)
    for x in stream:
        cms.update(x)
        cu.update(x)
    xs = sorted(counts.items(), key=lambda kv: -kv[1])
    true = [c for _, c in xs]
    b.loglog(true, [cms.estimate(x) / c for x, c in xs], ".", ms=3, alpha=0.4, label="CMS")
    b.loglog(true, [cu.estimate(x) / c for x, c in xs], ".", ms=3, alpha=0.4, label="CU")
    b.axhline(1, color="k", lw=0.8)
    b.set_xlabel("true frequency of the item (events)")
    b.set_ylabel("estimate / truth")
    b.set_title(f"w = {w}, d = 4: heavy items are precise, rare ones are noise")
    b.grid(True, which="both", alpha=0.3)
    b.legend(fontsize=8, markerscale=4)
    save(fig, "cms_error.png")


def fig_hll_error():
    ps = list(range(4, 15))
    measured = []
    for p in ps:
        m = 1 << p
        trials = 40 if p <= 10 else 24
        errs = []
        for t in range(trials):
            h = HyperLogLog(p, seed=t * 31 + p)
            h.add_ints(range(t * 10**8, t * 10**8 + 20 * m))
            errs.append(h.estimate() / (20 * m) - 1)
        measured.append(statistics.pstdev(errs))
    print("    hll p -> measured / theory:",
          [(p, f"{v:.2%}", f"{standard_error(p):.2%}") for p, v in zip(ps, measured)])
    ms = [1 << p for p in ps]
    fig, ax = plt.subplots(figsize=(10, 4.6))
    ax.loglog(ms, [standard_error(p) for p in ps], "k-", label="1.04 / sqrt(m)")
    ax.loglog(ms, measured, "o", color="C3", label="measured std of relative error (n = 20 m)")
    for p, m, v in zip(ps, ms, measured):
        if p in (4, 10, 14):
            ax.annotate(f"p={p}: {human(m * 6 / 8)}, {v:.1%}", (m, v), textcoords="offset points",
                        xytext=(6, 6), fontsize=8)
    ax.set_xlabel("registers m = 2^p (log scale)")
    ax.set_ylabel("relative standard error")
    ax.set_title("HyperLogLog: 4x the memory halves the error")
    ax.grid(True, which="both", alpha=0.3)
    ax.legend()
    save(fig, "hll_error.png")


def fig_hll_bias():
    p, trials = 10, 20
    m = 1 << p
    checkpoints = sorted(set(int(x) for x in np.logspace(1, math.log10(60 * m), 45)))
    series = {"raw": [], "classic": [], "Ertl": []}
    for t in range(trials):
        h = HyperLogLog(p, seed=700 + t)
        done, rows = 0, {k: [] for k in series}
        base = t * 10**8
        for n in checkpoints:
            h.add_ints(range(base + done, base + n))
            done = n
            rows["raw"].append(h.raw_estimate() / n - 1)
            rows["classic"].append(h.classic_estimate() / n - 1)
            rows["Ertl"].append(h.estimate() / n - 1)
        for k in series:
            series[k].append(rows[k])
    for name, rows in series.items():
        arr = np.array(rows)
        mean = arr.mean(axis=0)
        worst = max(range(len(checkpoints)),
                    key=lambda j: abs(mean[j]) if checkpoints[j] > 50 else 0)
        print(f"    {name}: worst mean error {mean[worst]:+.2%} at n = {checkpoints[worst]:,};"
              f" mean sd {arr.std(axis=0).mean():.2%}")
    fig, ax = plt.subplots(figsize=(11, 4.8))
    for i, (name, rows) in enumerate(series.items()):
        arr = np.array(rows)
        mean, sd = arr.mean(axis=0), arr.std(axis=0)
        ax.plot(checkpoints, mean, "-", color=f"C{i}", label=f"{name}: mean of {trials} sketches")
        ax.fill_between(checkpoints, mean - sd, mean + sd, color=f"C{i}", alpha=0.15)
    ax.axvline(2.5 * m, color="gray", ls=":", label="2.5 m: classic switches from linear counting")
    ax.axhline(0, color="k", lw=0.8)
    ax.set_xscale("log")
    ax.set_ylim(-0.15, 0.3)
    ax.set_xlabel(f"true distinct count n (log scale), m = {m:,} registers")
    ax.set_ylabel("relative error (mean +- 1 sd)")
    ax.set_title("Estimators across the range: raw HLL is useless for small n; Ertl is flat")
    ax.grid(True, which="both", alpha=0.3)
    ax.legend(fontsize=8, loc="upper right")
    save(fig, "hll_bias.png")


def fig_lsh():
    s = np.linspace(0, 1, 101)
    fig, ax = plt.subplots(figsize=(10, 4.8))
    configs = [(50, 2), (20, 5), (10, 10), (5, 20)]
    for i, (b, r) in enumerate(configs):
        ax.plot(s, [candidate_probability(x, b, r) for x in s], "-", color=f"C{i}",
                label=f"b = {b}, r = {r}: threshold ~ {(1 / b) ** (1 / r):.2f}")
    rng = random.Random(9)
    mh = MinHash(100, seed=5)
    xs, ys = [], []
    for target in np.linspace(0.1, 0.95, 12):
        hits, tries = 0, 120
        for _ in range(tries):
            a, bset = set_pair_with_jaccard(float(target), 20, rng)
            sa, sb = mh.signature(a), mh.signature(bset)
            hits += any(sa[i * 5:(i + 1) * 5] == sb[i * 5:(i + 1) * 5] for i in range(20))
        xs.append(round(target * 20) / 20)
        ys.append(hits / tries)
    print("    lsh measured (s, rate, theory):",
          [(x, round(y, 3), round(candidate_probability(x, 20, 5), 3)) for x, y in zip(xs, ys)])
    ax.plot(xs, ys, "ko", label="measured, b = 20, r = 5 (120 MinHash pairs per point)")
    ax.set_xlabel("Jaccard similarity s of a pair")
    ax.set_ylabel("P(pair becomes a candidate)")
    ax.set_title("LSH banding turns similarity into a step function: 1 - (1 - s^r)^b, k = 100")
    ax.grid(True, alpha=0.3)
    ax.legend(fontsize=8)
    save(fig, "lsh_scurve.png")


def fig_heavy():
    stream = zipf_stream(50_000, universe=30_000, s=1.0, rng=random.Random(4))
    counts = exact_counts(stream)
    truth = {x for x, _ in counts.most_common(20)}
    ks = [20, 40, 80, 160, 320, 640, 1280]
    rec = {"Space-Saving": [], "Misra-Gries": [], "CMS (k/4 x 4) + top-20 heap": []}
    for k in ks:
        ss, mg, cm = SpaceSaving(k), MisraGries(k), CountMinTopK(20, width=max(1, k // 4), depth=4)
        for x in stream:
            ss.update(x)
            mg.update(x)
            cm.update(x)
        rec["Space-Saving"].append(len({x for x, _ in ss.top(20)} & truth) / 20)
        top_mg = sorted(mg.counters.items(), key=lambda kv: -kv[1])[:20]
        rec["Misra-Gries"].append(len({x for x, _ in top_mg} & truth) / 20)
        rec["CMS (k/4 x 4) + top-20 heap"].append(len({x for x, _ in cm.items()} & truth) / 20)
    print("    recall by k", ks, rec)
    fig, (a, b) = plt.subplots(1, 2, figsize=(12.5, 4.8))
    for i, (name, vals) in enumerate(rec.items()):
        style = "s--" if name == "Space-Saving" else "o-"
        a.semilogx(ks, vals, style, color=f"C{i}", label=name, ms=8 if i == 0 else 5)
    a.set_xlabel("counters k (log scale)")
    a.set_ylabel("recall of the true top 20")
    a.set_title(f"Top-20 on a Zipf stream (N = {len(stream):,})")
    a.set_ylim(0, 1.05)
    a.grid(True, which="both", alpha=0.3)
    a.legend(fontsize=8)
    ss = SpaceSaving(200)
    for x in stream:
        ss.update(x)
    top = ss.top(60)
    true_c = [counts[x] for x, _ in top]
    est = [c for _, c in top]
    low = [ss.guaranteed(x) for x, _ in top]
    order = np.argsort(true_c)[::-1]
    xs = np.arange(len(top))
    b.vlines(xs, [low[i] for i in order], [est[i] for i in order], color="C0", alpha=0.6,
             label="Space-Saving interval [count - err, count]")
    b.plot(xs, [true_c[i] for i in order], "k.", label="true count")
    b.axhline(len(stream) / 200, color="C3", ls=":", label=f"N/k = {len(stream) // 200} (k = 200)")
    b.set_yscale("log")
    b.set_xlabel("monitored items, sorted by true count")
    b.set_ylabel("count (log scale)")
    b.set_title("The truth always lies inside the reported interval")
    b.grid(True, which="both", alpha=0.3)
    b.legend(fontsize=8)
    save(fig, "heavy_hitters.png")


def fig_similarity():
    rng = random.Random(12)
    mh = MinHash(128, seed=6)
    xs, ys = [], []
    for _ in range(250):
        s = rng.random()
        a, b = set_pair_with_jaccard(s, 80, rng)
        xs.append(jaccard(a, b))
        ys.append(MinHash.estimate(mh.signature(a), mh.signature(b)))
    fig, (a, b) = plt.subplots(1, 2, figsize=(12.5, 4.8))
    grid = np.linspace(0, 1, 101)
    band = 2 * np.sqrt(grid * (1 - grid) / 128)
    a.fill_between(grid, grid - band, grid + band, color="C0", alpha=0.15,
                   label="+- 2 sqrt(J (1 - J) / k)")
    a.plot(grid, grid, "k-", lw=0.8)
    a.plot(xs, ys, ".", color="C0", ms=4, label="250 random pairs")
    a.set_xlabel("exact Jaccard similarity")
    a.set_ylabel("MinHash estimate (k = 128)")
    a.set_title("MinHash: unbiased, error largest at J = 0.5")
    a.grid(True, alpha=0.3)
    a.legend(fontsize=8)
    near, far = [], []
    for _ in range(150):
        doc = random_document(rng, 300)
        fd = simhash(features(doc))
        near.append(hamming(fd, simhash(features(mutate(doc, rng.randrange(1, 6), rng)))))
        far.append(hamming(fd, simhash(features(random_document(rng, 300)))))
    print(f"    simhash near: max {max(near)}, share <= 3: "
          f"{sum(x <= 3 for x in near) / len(near):.0%}; far: min {min(far)}, "
          f"mean {statistics.mean(far):.1f}")
    bins = np.arange(0, 40) - 0.5
    b.hist(near, bins=bins, alpha=0.7, label="near-duplicates (1-5 of 300 words changed)")
    b.hist(far, bins=bins, alpha=0.7, label="unrelated documents (same vocabulary)")
    b.axvline(3.5, color="k", ls=":", label="threshold: Hamming <= 3")
    b.set_xlabel("Hamming distance between 64-bit SimHashes")
    b.set_ylabel("pairs")
    b.set_title("SimHash: near-duplicates differ in a few bits")
    b.legend(fontsize=8)
    save(fig, "similarity.png")


def fig_memory():
    rows = memory_table(10**9)
    labels = [f"{q}: {s}" for q, s, _, _ in rows]
    values = [v for _, _, v, _ in rows]
    colors = {"membership": "C0", "count distinct": "C1", "frequency": "C2", "top-k": "C4",
              "similarity": "C3"}
    fig, ax = plt.subplots(figsize=(13, 6.2))
    y = np.arange(len(rows))[::-1]
    ax.barh(y, values, color=[colors[q] for q, _, _, _ in rows])
    for yi, v in zip(y, values):
        ax.text(v * 1.3, yi, human(v), va="center", fontsize=8)
    ax.set_yticks(y)
    ax.set_yticklabels(labels, fontsize=8)
    ax.set_xscale("log")
    ax.set_xlim(1e3, 1e14)
    ax.set_xlabel("bytes (log scale)")
    ax.set_title("Memory to answer each question about 10^9 items: exact vs sketch")
    ax.grid(True, axis="x", which="both", alpha=0.3)
    save(fig, "memory.png")


def main():
    os.makedirs(OUT, exist_ok=True)
    t0 = time.time()
    measured = fig_bloom()
    fig_space(measured)
    fig_cms()
    fig_hll_error()
    fig_hll_bias()
    fig_lsh()
    fig_heavy()
    fig_similarity()
    fig_memory()
    print(f"done in {time.time() - t0:.0f} s")


if __name__ == "__main__":
    main()
