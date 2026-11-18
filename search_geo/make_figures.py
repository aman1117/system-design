"""
Draws every figure in search_geo/README.md from the module's own code (real runs, fixed
seeds). Output: search_geo/images/*.png. Takes about a minute.

Run:
    python search_geo/make_figures.py                  # all figures
    python search_geo/make_figures.py geohash_grid     # only the named figure(s)
"""
from __future__ import annotations

import math
import os
import random
import sys

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402
from matplotlib.patches import Rectangle  # noqa: E402

from distributed_search import p_any_slow, percentile, simulate_fanout  # noqa: E402
from driver_index import p_cross_formula, simulate  # noqa: E402
from geohash import (GeohashIndex, cell_size_deg, choose_precision, cover_circle,  # noqa: E402
                     encode, neighbors)
from inverted_index import (K1, B, block_packed_bytes, bm25_term, build_index,  # noqa: E402
                            doc_id_bytes, synthetic_corpus, tfidf_term)
from quadtree import QuadTree, clustered_points  # noqa: E402
from space_curves import hilbert_index, hilbert_xy, mean_ranges, z_index, z_xy  # noqa: E402
from trie import TopKTrie, query_log  # noqa: E402
from vector_search import IVF, build_hnsw, dataset, evaluate, filtered_comparison  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "images")
LAT0, LNG0 = 48.8584, 2.2945


def save(fig, name):
    os.makedirs(OUT, exist_ok=True)
    plt.tight_layout()
    path = os.path.join(OUT, name)
    fig.savefig(path, dpi=120)
    plt.close(fig)
    print(f"  wrote images/{name} ({os.path.getsize(path) / 1024:.0f} KB)")


# ----------------------------------------------------------------------------- 1. compression

def fig_compression():
    corpus = [t for t, _ in synthetic_corpus(20000, 5000, seed=1)]
    idx = build_index(corpus)
    n = idx.n_docs
    dfs, var_bits, pack_bits = [], [], []
    for docs in idx.postings.values():
        if len(docs) < 5:
            continue
        dfs.append(len(docs))
        var_bits.append(8 * doc_id_bytes(docs) / len(docs))
        pack_bits.append(8 * block_packed_bytes(docs) / len(docs))
    q = np.logspace(math.log10(5 / n), math.log10(0.999), 200)
    entropy = (-(1 - q) * np.log2(1 - q) - q * np.log2(q)) / q
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.6), gridspec_kw={"width_ratios": [1.6, 1]})
    a.axhline(32, color="black", lw=1.5, label="raw 32-bit doc id")
    a.scatter(dfs, var_bits, s=6, alpha=0.4, label="delta + varint")
    a.scatter(dfs, pack_bits, s=6, alpha=0.4, label="delta + 128-block bit packing")
    a.plot(q * n, entropy, "k--", lw=1.2, label="entropy of random gaps (ideal)")
    a.set_xscale("log")
    a.set_xlabel("document frequency df of the term (docs containing it), log scale")
    a.set_ylabel("bits per posting (doc id only)")
    a.set_title(f"Postings compression per term ({n:,} docs, Zipf vocabulary)")
    a.set_ylim(0, 36)
    a.legend(loc="upper right", fontsize=8)
    raw, comp, raw_ids, comp_ids = idx.compressed_size()
    packed = sum(block_packed_bytes(d) for d in idx.postings.values())
    labels = ["ids raw", "ids varint", "ids bit-packed", "ids+tf+pos raw", "ids+tf+pos varint"]
    vals = [raw_ids, comp_ids, packed, raw, comp]
    bars = b.bar(labels, [v / 1e6 for v in vals],
                 color=["#999", "C0", "C1", "#666", "C0"])
    for bar, v in zip(bars, vals):
        b.text(bar.get_x() + bar.get_width() / 2, v / 1e6 + 0.2, f"{v / 1e6:.2f}",
               ha="center", fontsize=8)
    b.set_ylabel("index size (MB)")
    b.set_title("Whole index")
    b.tick_params(axis="x", rotation=30, labelsize=8)
    save(fig, "postings_compression.png")


# ----------------------------------------------------------------------------- 2. BM25 shape

def fig_bm25():
    n, df, avgdl = 100_000, 1_000, 100
    tf = np.arange(0, 21)
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.4))
    a.plot(tf, [tfidf_term(t, df, n) for t in tf], "k--", label="TF-IDF: tf * ln(N/df)")
    for k1 in (0.5, 1.2, 2.0):
        a.plot(tf, [bm25_term(int(t), df, avgdl, avgdl, n, k1=k1) for t in tf],
               label=f"BM25, k1 = {k1} (cap = idf * {k1 + 1:.1f})")
    a.set_xlabel("term frequency tf in the document")
    a.set_ylabel("score contribution of one term")
    a.set_title(f"tf saturation (N = {n:,}, df = {df:,}, dl = avgdl)")
    a.set_ylim(0, 40)
    a.legend(fontsize=8)
    ratio = np.linspace(0.1, 5, 100)
    for bb in (0.0, 0.75, 1.0):
        b.plot(ratio, [bm25_term(3, df, int(r * avgdl), avgdl, n, b=bb) for r in ratio],
               label=f"b = {bb}" + (" (Lucene default)" if bb == B else ""))
    b.set_xlabel("document length / average length (dl / avgdl)")
    b.set_ylabel("score contribution (tf = 3)")
    b.set_title(f"Length normalisation (k1 = {K1})")
    b.legend(fontsize=8)
    save(fig, "bm25_shape.png")


# ----------------------------------------------------------------------------- 3. fan-out tail

def fig_fanout():
    shards = [1, 2, 4, 8, 16, 32, 64, 128, 256]
    p50, p99, h99, frac = [], [], [], []
    for s in shards:
        lat, _ = simulate_fanout(s, trials=2000, seed=s)
        hed, _ = simulate_fanout(s, trials=2000, seed=s, hedge_after=20.0)
        p50.append(percentile(lat, 50))
        p99.append(percentile(lat, 99))
        h99.append(percentile(hed, 99))
        frac.append(sum(1 for x in lat if x > 40) / len(lat))
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.4))
    a.plot(shards, p50, "o-", label="p50")
    a.plot(shards, p99, "s-", label="p99")
    a.plot(shards, h99, "^--", label="p99 with hedging after 20 ms")
    a.set_xscale("log", base=2)
    a.set_xlabel("shards per query (fan-out)")
    a.set_ylabel("query latency (ms)")
    a.set_title("Scatter-gather waits for the slowest shard")
    a.legend(fontsize=8)
    xs = np.arange(1, 257)
    b.plot(xs, [p_any_slow(0.01, x) for x in xs], "k-", label="1 - (1 - 0.01)^S")
    b.plot(shards, frac, "o", label="simulated")
    b.set_xscale("log", base=2)
    b.set_xlabel("shards per query (fan-out)")
    b.set_ylabel("P(query hits >= 1 slow shard)")
    b.set_title("1% slow shard calls -> most queries slow at high fan-out")
    b.legend(fontsize=8)
    save(fig, "scatter_gather_tail.png")


# ----------------------------------------------------------------------------- 3b. vectors

def fig_vector_search():
    n, k = 3000, 10
    data, tags, queries, truths = dataset(n, k=k)
    fig, (a, b, c) = plt.subplots(1, 3, figsize=(13, 4.4))
    index8 = None
    for m, marker in ((4, "o"), (8, "s"), (16, "^")):
        index = build_hnsw(data, M=m, ef_construction=64, seed=2)
        index8 = index if m == 8 else index8
        pts = [evaluate(index, queries, truths, k, ef=ef) for ef in (10, 20, 40, 80, 160, 320)]
        a.plot([p[1] for p in pts], [p[0] for p in pts], marker + "-",
               label=f"HNSW M = {m} (ef 10 to 320)")
    ivf = IVF(data, nlist=int(math.sqrt(n)), seed=3)
    pts = [evaluate(ivf, queries, truths, k, nprobe=p) for p in (1, 2, 4, 8, 16, 32)]
    a.plot([p[1] for p in pts], [p[0] for p in pts], "D--", color="C3",
           label=f"IVF nlist = {int(math.sqrt(n))} (nprobe 1 to 32)")
    a.axvline(n, color="black", lw=1, ls=":", label=f"brute force ({n:,} distances)")
    a.set_xscale("log")
    a.set_xlabel("distance computations per query (log)")
    a.set_ylabel("recall@10 vs exact k-NN")
    a.set_title(f"ANN: recall vs cost ({n:,} vectors, 32 dims)")
    a.legend(fontsize=7, loc="lower right")

    sels = (0.5, 0.3, 0.2, 0.1, 0.05, 0.02, 0.01)
    rows = [filtered_comparison(index8, data, tags, queries, k, 40, s) for s in sels]
    pct = [100 * s for s in sels]
    b.plot(pct, [r["in_recall"] for r in rows], "o-", label="filter inside traversal: recall")
    b.plot(pct, [r["post_recall"] for r in rows], "s-", label="post-filter top 40: recall")
    b.plot(pct, [r["post_hits"] / k for r in rows], "s:", color="C1",
           label="post-filter: hits returned / k")
    b.set_xscale("log")
    b.set_xlabel("filter selectivity (% of vectors allowed, log)")
    b.set_ylabel("fraction")
    b.set_title("Post-filtering loses results as filters narrow")
    b.legend(fontsize=7, loc="center left")

    c.plot(pct, [r["in_cost"] for r in rows], "o-", label="HNSW, filter inside traversal")
    c.plot(pct, [r["pre_cost"] for r in rows], "D-", color="C2",
           label="pre-filter, then exact scan")
    c.plot(pct, [r["post_cost"] for r in rows], "s:", color="C1",
           label="post-filter (cost of an unfiltered search)")
    c.set_xscale("log")
    c.set_yscale("log")
    c.set_xlabel("filter selectivity (% of vectors allowed, log)")
    c.set_ylabel("distance computations per query (log)")
    c.set_title("Cost: a planner should switch to the scan")
    c.legend(fontsize=7, loc="lower right")
    save(fig, "vector_search.png")


# ----------------------------------------------------------------------------- 4. typeahead

def fig_typeahead():
    log = query_log(300_000, n_terms=20_000, seed=5)
    counts = {}
    for q in log:
        counts[q] = counts.get(q, 0) + 1
    trie = TopKTrie(k=10)
    for t, c in counts.items():
        trie.set_count(t, c)
    rng = random.Random(1)
    sample = rng.sample(log, 400)
    lengths = list(range(0, 7))
    uncached = []
    for L in lengths:
        visits = [trie.suggest_uncached(q[:L])[1] for q in sample if len(q) >= L]
        uncached.append(sum(visits) / len(visits))
    subtree, depth = {}, {}
    stack = [(trie.root, 0)]
    order = []
    while stack:
        node, d = stack.pop()
        order.append(node)
        depth[id(node)] = d
        stack.extend((c, d + 1) for c in node.children.values())
    for node in reversed(order):
        subtree[id(node)] = (1 if node.count else 0) + sum(subtree[id(c)]
                                                          for c in node.children.values())
    ks = [1, 2, 5, 10, 20, 50]
    trie_entries = [sum(min(k, subtree[id(nd)]) for nd in order) for k in ks]
    table_entries = [sum(min(k, subtree[id(nd)]) for nd in order if 1 <= depth[id(nd)] <= 4)
                     for k in ks]
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.4))
    a.plot(lengths, uncached, "o-", label="uncached: walk the whole subtree")
    a.plot(lengths, [max(1, L) for L in lengths], "s-", label="cached top-k: walk the prefix")
    a.set_yscale("log")
    a.set_xlabel("prefix length typed (characters)")
    a.set_ylabel("trie nodes visited per keystroke (log)")
    a.set_title(f"Cost per keystroke ({len(counts):,} distinct queries)")
    a.legend(fontsize=8)
    b.plot(ks, [e / 1e3 for e in trie_entries], "o-", label="trie: top-k cached at every node")
    b.plot(ks, [e / 1e3 for e in table_entries], "s-", label="prefix hash table, prefixes 1-4")
    nodes = len(order)
    b.axhline(nodes / 1e3, color="grey", ls=":", label=f"trie nodes ({nodes / 1e3:.0f}k)")
    b.set_xscale("log")
    b.set_xlabel("k (suggestions cached per prefix), log scale")
    b.set_ylabel("cached entries (thousands)")
    b.set_title("Memory price of caching")
    b.legend(fontsize=8)
    save(fig, "typeahead_cost.png")


# ----------------------------------------------------------------------------- 5. geohash grid

def paris_points(n, seed, spread_m=1800.0):
    rng = random.Random(seed)
    pts = {}
    hubs = [(0, 0, 500), (700, -900, 300), (-600, 800, 350), (900, 1100, 250)]
    for pid in range(n):
        if rng.random() < 0.6:
            hn, he, s = rng.choice(hubs)
            north, east = rng.gauss(hn, s), rng.gauss(he, s)
        else:
            north, east = rng.uniform(-spread_m, spread_m), rng.uniform(-spread_m, spread_m)
        pts[pid] = (LAT0 + north / 111_320.0,
                    LNG0 + east / (111_320.0 * math.cos(math.radians(LAT0))))
    return pts


def circle_poly(lat, lng, r):
    ang = np.linspace(0, 2 * math.pi, 200)
    return (lng + r * np.sin(ang) / (111_320.0 * math.cos(math.radians(lat))),
            lat + r * np.cos(ang) / 111_320.0)


def fig_geohash_grid():
    pts = paris_points(1500, seed=2)
    r = 500.0
    p = choose_precision(LAT0, r)
    center = encode(LAT0, LNG0, p)
    block = {center} | {g for g in neighbors(center).values() if g}
    fig, ax = plt.subplots(figsize=(10, 8))
    h, w = cell_size_deg(p)
    lat_lo, lat_hi = LAT0 - 0.018, LAT0 + 0.018
    lng_lo, lng_hi = LNG0 - 0.027, LNG0 + 0.027
    lat_start = math.floor((lat_lo + 90) / h) * h - 90
    lng_start = math.floor((lng_lo + 180) / w) * w - 180
    la = lat_start
    while la < lat_hi:
        lo = lng_start
        while lo < lng_hi:
            gh = encode(la + h / 2, lo + w / 2, p)
            inb = gh in block
            ax.add_patch(Rectangle((lo, la), w, h, fill=inb, alpha=0.12 if inb else 1,
                                   facecolor="C1" if inb else "none",
                                   edgecolor="C1" if inb else "#bbb", lw=1.5 if inb else 0.6))
            ax.text(lo + w / 2, la + h * 0.88, gh, ha="center", va="center", fontsize=7,
                    color="C1" if inb else "#777", weight="bold" if inb else "normal",
                    clip_on=True, zorder=6,
                    bbox=dict(boxstyle="round,pad=0.15", facecolor="white", alpha=0.8,
                              edgecolor="none"))
            lo += w
        la += h
    index = GeohashIndex(pts)
    hits, _, _ = index.radius(LAT0, LNG0, r)
    cand = set(pid for c in block for pid in index.prefix_scan(c))
    hit = set(hits)
    other = [pid for pid in pts if pid not in cand]
    near = [pid for pid in cand if pid not in hit]
    for ids, col, lab, size in ((other, "#bbb", "not scanned", 5),
                                (near, "C0", f"candidate in 3x3, > {r:.0f} m ({len(near)})", 8),
                                (sorted(hit), "C3", f"hit, <= {r:.0f} m ({len(hit)})", 10)):
        ax.scatter([pts[i][1] for i in ids], [pts[i][0] for i in ids], s=size, color=col,
                   label=lab, zorder=3)
    cx, cy = circle_poly(LAT0, LNG0, r)
    ax.plot(cx, cy, "k-", lw=1.5, label=f"query circle r = {r:.0f} m")
    ax.plot([LNG0], [LAT0], "k*", ms=14, zorder=4, label="you (Eiffel Tower)")
    own = set(index.prefix_scan(center)) & hit
    ax.set_xlim(lng_lo, lng_hi)
    ax.set_ylim(lat_lo, lat_hi)
    ax.set_aspect(1 / math.cos(math.radians(LAT0)))
    ax.set_xlabel("longitude (degrees)")
    ax.set_ylabel("latitude (degrees)")
    ax.set_title(f"Geohash precision {p} cells around the query: the 3x3 block (orange) "
                 f"holds every hit;\nthe centre cell {center} alone holds only "
                 f"{len(own)} of {len(hit)}")
    ax.legend(loc="lower left", fontsize=8, framealpha=0.95)
    save(fig, "geohash_grid.png")


# ----------------------------------------------------------------------------- 6. query cost

def fig_geo_cost():
    rng = random.Random(4)
    pts = {}
    for pid in range(60_000):
        north, east = rng.gauss(0, 6000), rng.gauss(0, 6000)
        pts[pid] = (LAT0 + north / 111_320.0,
                    LNG0 + east / (111_320.0 * math.cos(math.radians(LAT0))))
    index = GeohashIndex(pts)
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.4))
    for r, precs, color in ((1000.0, range(3, 9), "C0"), (5000.0, range(2, 8), "C1")):
        cells, cands = [], []
        for p in precs:
            cs = cover_circle(LAT0, LNG0, r, p)
            hits, cand = index.query_cells(LAT0, LNG0, r, cs)
            cells.append(len(cs))
            cands.append(cand)
        _, n3, c3 = index.radius(LAT0, LNG0, r)
        p3 = choose_precision(LAT0, r)
        a.plot(list(precs), cells, "o-", color=color, label=f"exact cover, r = {r / 1000:.0f} km")
        a.plot([p3], [n3], "*", color=color, ms=14, label=f"3x3 at precision {p3}")
        b.plot(list(precs), cands, "o-", color=color, label=f"exact cover, r = {r / 1000:.0f} km")
        b.plot([p3], [c3], "*", color=color, ms=14, label=f"3x3 at precision {p3}")
        b.axhline(len(hits), color=color, ls=":", lw=1,
                  label=f"true hits r = {r / 1000:.0f} km ({len(hits):,})")
    a.set_yscale("log")
    a.set_xlabel("geohash precision (characters)")
    a.set_ylabel("cells = key-range seeks (log)")
    a.set_title("Finer cells: more seeks")
    a.legend(fontsize=8)
    b.set_yscale("log")
    b.set_xlabel("geohash precision (characters)")
    b.set_ylabel("candidate points read and distance-tested (log)")
    b.set_title(f"Coarser cells: more wasted reads ({len(pts):,} points around Paris)")
    b.legend(fontsize=7)
    save(fig, "geo_query_cost.png")


# ----------------------------------------------------------------------------- 7. quadtree

def fig_quadtree():
    pts = clustered_points(6000, seed=1)
    tree = QuadTree((0.0, 0.0, 100.0, 100.0), capacity=16)
    for pid, (x, y) in pts.items():
        tree.insert(pid, x, y)
    leaves = tree.leaves()
    fig, (a, b) = plt.subplots(1, 2, figsize=(13, 6), gridspec_kw={"width_ratios": [1.15, 1]})
    a.scatter([x for x, _ in pts.values()], [y for _, y in pts.values()], s=1, color="C0")
    for leaf in leaves:
        x0, y0, x1, y1 = leaf.rect
        a.add_patch(Rectangle((x0, y0), x1 - x0, y1 - y0, fill=False, lw=0.4, color="C3"))
    nodes, nl, depth = tree.stats()
    a.set_xlim(0, 100)
    a.set_ylim(0, 100)
    a.set_aspect("equal")
    a.set_xlabel("x (km)")
    a.set_ylabel("y (km)")
    a.set_title(f"Quadtree, capacity 16: {nl:,} leaves, depth {depth}")
    side = 100 / 32
    grid = {}
    for x, y in pts.values():
        key = (int(x / side), int(y / side))
        grid[key] = grid.get(key, 0) + 1
    grid_counts = [grid.get((i, j), 0) for i in range(32) for j in range(32)]
    leaf_counts = [len(l.points) for l in leaves]
    bins = np.arange(0, max(grid_counts) + 10, 5)
    b.hist(grid_counts, bins=bins, alpha=0.6, label=f"fixed 32 x 32 grid (1,024 cells, max "
                                                   f"{max(grid_counts)})")
    b.hist(leaf_counts, bins=bins, alpha=0.6, label=f"quadtree leaves ({nl:,}, max "
                                                    f"{max(leaf_counts)})")
    b.set_yscale("log")
    b.set_xlabel("points per cell")
    b.set_ylabel("number of cells (log)")
    b.set_title("Fixed grid: empty deserts and overloaded downtowns")
    b.legend(fontsize=8)
    save(fig, "quadtree.png")


# ----------------------------------------------------------------------------- 8. curves

def fig_curves():
    fig, axes = plt.subplots(1, 3, figsize=(13, 4.4))
    for ax, xy, name in ((axes[0], z_xy, "Z-order (geohash)"), (axes[1], hilbert_xy,
                                                               "Hilbert (S2)")):
        pts = [xy(d, 3) for d in range(64)]
        ax.plot([p[0] for p in pts], [p[1] for p in pts], "-", color="C0", lw=1.5)
        ax.scatter([p[0] for p in pts], [p[1] for p in pts], s=12, color="C0")
        ax.plot(*pts[0], "go", ms=8)
        ax.plot(*pts[-1], "ro", ms=8)
        ax.add_patch(Rectangle((1.5, 2.5), 3, 3, fill=False, color="C3", lw=2))
        ax.set_aspect("equal")
        ax.set_xticks(range(8))
        ax.set_yticks(range(8))
        ax.set_xlabel("cell x")
        ax.set_ylabel("cell y")
        idx = z_index if xy is z_xy else hilbert_index
        ds = sorted(idx(x, y, 3) for x in range(2, 5) for y in range(3, 6))
        runs = 1 + sum(1 for u, v in zip(ds, ds[1:]) if v != u + 1)
        ax.set_title(f"{name}: red 3x3 query = {runs} key ranges")
    sides = [1, 2, 4, 8, 16, 32]
    axes[2].plot(sides, [mean_ranges(z_index, 6, s, trials=150) for s in sides], "o-",
                 label="Z-order")
    axes[2].plot(sides, [mean_ranges(hilbert_index, 6, s, trials=150) for s in sides], "s-",
                 label="Hilbert")
    axes[2].set_xscale("log", base=2)
    axes[2].set_yscale("log")
    axes[2].set_xlabel("query square side (cells), 64 x 64 grid")
    axes[2].set_ylabel("mean contiguous key ranges (log)")
    axes[2].set_title("Seeks per query")
    axes[2].legend(fontsize=8)
    save(fig, "space_curves.png")


# ----------------------------------------------------------------------------- 9. drivers

def fig_drivers():
    sizes = [0.05, 0.1, 0.2, 0.35, 0.5, 0.75, 1.0, 1.5, 2.0, 3.0]
    sim, formula = [], []
    for c in sizes:
        g = simulate(3000, c, ticks=6, city_km=30.0, seed=3)
        sim.append(g.cell_changes / g.updates)
        formula.append(p_cross_formula(0.04, c))
    examined_r, examined_k, cells_r, cells_k = [], [], [], []
    rng = random.Random(5)
    queries = [(rng.uniform(5, 45), rng.uniform(5, 45)) for _ in range(60)]
    for c in sizes:
        g = simulate(20000, c, ticks=1, city_km=50.0, seed=4)
        examined_r.append(sum(g.radius(x, y, 1.0)[1] for x, y in queries) / len(queries))
        boxes = [(g.cell_of(x + 1, y + 1)[0] - g.cell_of(x - 1, y - 1)[0] + 1) *
                 (g.cell_of(x + 1, y + 1)[1] - g.cell_of(x - 1, y - 1)[1] + 1)
                 for x, y in queries]
        cells_r.append(sum(boxes) / len(boxes))
        tot = probed = 0
        for x, y in queries:
            _, rings = g.knn(x, y, 5)
            ci, cj = g.cell_of(x, y)
            r = rings - 1
            probed += (2 * r + 1) ** 2
            tot += sum(len(g.cells.get((i, j), ())) for i in range(ci - r, ci + r + 1)
                       for j in range(cj - r, cj + r + 1))
        examined_k.append(tot / len(queries))
        cells_k.append(probed / len(queries))
    fig, (a, b) = plt.subplots(1, 2, figsize=(12, 4.4))
    a.plot([s * 1000 for s in sizes], sim, "o", label="simulated (3,000 drivers)")
    a.plot([s * 1000 for s in sizes], formula, "k-", label="4s/(pi c) - s^2/(pi c^2)")
    a.set_xscale("log")
    a.set_yscale("log")
    a.set_xlabel("grid cell size c (m), log")
    a.set_ylabel("fraction of updates that change cell")
    a.set_title("Index churn: 10 m/s, update every 4 s (s = 40 m)")
    a.legend(fontsize=8)
    b.plot([s * 1000 for s in sizes], examined_r, "o-", label="radius 1 km query")
    b.plot([s * 1000 for s in sizes], examined_k, "s-", label="5 nearest drivers (ring search)")
    b.plot([s * 1000 for s in sizes], cells_r, "o--", color="C0", alpha=0.6,
           label="cells probed, radius 1 km")
    b.plot([s * 1000 for s in sizes], cells_k, "s--", color="C1", alpha=0.6,
           label="cells probed, 5 nearest")
    b.set_xscale("log")
    b.set_yscale("log")
    b.set_xlabel("grid cell size c (m), log")
    b.set_ylabel("drivers examined / cells probed per query (log)")
    b.set_title("Query cost (20,000 drivers in 50 x 50 km)")
    b.legend(fontsize=8)
    save(fig, "driver_grid.png")


def main(names=()):
    figs = (fig_compression, fig_bm25, fig_fanout, fig_vector_search, fig_typeahead,
            fig_geohash_grid, fig_geo_cost, fig_quadtree, fig_curves, fig_drivers)
    by_name = {fn.__name__[len("fig_"):]: fn for fn in figs}
    unknown = [n for n in names if n not in by_name]
    if unknown:
        raise SystemExit(f"unknown figure(s) {unknown}; choose from {sorted(by_name)}")
    for fn in ([by_name[n] for n in names] if names else figs):
        fn()


if __name__ == "__main__":
    main(sys.argv[1:])
