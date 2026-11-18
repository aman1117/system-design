"""
Correctness checks for everything in search_geo/: every clever index is compared with a
brute-force scan, a closed-form formula or an invariant, over many seeded random trials.

  1. Inverted index: varint + delta round trips; intersections (linear, skips, galloping) ==
     set intersection; boolean and phrase queries == scanning every document; BM25 heap top-k
     and WAND top-k == scoring every document and sorting; segments (refresh, updates,
     deletes, merges) == a fresh index of the live documents
  2. Distributed search: scatter-gather top-k with global stats == one big index; local
     stats on topic-routed shards do NOT (negative control); the fan-out tail matches
     1 - (1 - p)^S; hedging cuts p99; doc-values facets == counting the raw field; the
     sharded terms aggregation is exact with full histograms, always within its reported
     error bound, and wrong with shard_size = size (negative control)
  3. Typeahead: the cached top-k trie == brute force over all terms after random increments
     AND decrements; a naive cache that never recomputes goes stale (negative control);
     the prefix hash table == the trie
  4. Geospatial: geohash test vectors and precision table; decode error bound and prefix
     property; neighbours tile a 3x3 block (also across the antimeridian); radius search via
     3x3 and via an exact cover == brute-force haversine filter; a single-cell search misses
     points (negative control); quadtree range and kNN == brute force; Hilbert vs Z-order
  5. Moving objects: the driver grid after thousands of moves == brute force for radius and
     kNN; the measured cell-change rate == 4s/(pi c) - s^2/(pi c^2)

Run:
    python search_geo/search_check.py
"""
from __future__ import annotations

import math
import random
import time
from collections import Counter

from aggregations import DocValues, accuracy, catalog, exact_terms, terms_aggregation
from distributed_search import Cluster, p_any_slow, percentile, simulate_fanout
from driver_index import p_cross_formula, simulate
from geohash import (EARTH_RADIUS_M, GeohashIndex, bbox, cell_size_deg, cell_size_m,
                     choose_precision, decode, encode, haversine_m, neighbors, wrap_lng)
from inverted_index import (InvertedIndex, SegmentedIndex, bm25_term, build_index,
                            decode_postings, encode_postings, intersect_gallop,
                            intersect_linear, intersect_skips, synthetic_corpus,
                            varint_decode, varint_encode)
from quadtree import QuadTree, clustered_points
from space_curves import (hilbert_index, hilbert_xy, max_jump, mean_ranges, z_index, z_xy)
from trie import PrefixHashTable, TopKTrie, brute_force, query_log

RESULTS = []


def report(name, ok, detail=""):
    RESULTS.append(ok)
    print(f"  {'OK  ' if ok else 'FAIL'} {name}" + (f"  ({detail})" if detail else ""))


# ----------------------------------------------------------------------------- brute force

def bf_bm25(counters, terms, k):
    """Score EVERY document from its own term counts, sort, take k. No postings involved."""
    terms = list(dict.fromkeys(terms))
    n = len(counters)
    lengths = [sum(c.values()) for c in counters]
    total = sum(lengths)
    df = {t: sum(1 for c in counters if t in c) for t in terms}
    scored = []
    for doc, c in enumerate(counters):
        s, hit = 0.0, False
        for t in terms:
            tf = c.get(t, 0)
            if tf:
                hit = True
                s += bm25_term(tf, df[t], lengths[doc], total / n, n)
        if hit:
            scored.append((doc, s))
    scored.sort(key=lambda h: (-h[1], h[0]))
    return scored[:k]


def bf_phrase(joined_docs, phrase):
    """Substring search on ' tok tok tok ' strings: a phrase match is a contiguous run."""
    needle = " " + " ".join(phrase) + " "
    return [d for d, text in enumerate(joined_docs) if needle in text]


# ----------------------------------------------------------------------------- 1. index

def check_inverted_index():
    print("\n1. Inverted index")
    rng = random.Random(0)
    values = [0, 1, 127, 128, 255, 300, 16383, 16384, 2 ** 31, 2 ** 40]
    ok = True
    for v in values + [rng.randrange(0, 2 ** 35) for _ in range(2000)]:
        buf = bytearray()
        varint_encode(v, buf)
        ok &= varint_decode(bytes(buf), 0) == (v, len(buf))
    report("varint encode/decode round-trips", ok, "0, 127, 128, 2^31, 2^40 + 2,000 random")

    docs = [toks for toks, _ in synthetic_corpus(2000, 1500, seed=11, mean_len=40)]
    idx = build_index(docs)
    ok, raw, comp = True, 0, 0
    for t, d in idx.postings.items():
        buf = encode_postings(d, idx.positions[t])
        ok &= decode_postings(buf) == (d, idx.positions[t])
        comp += len(buf)
        raw += 4 + sum(8 + 4 * len(p) for p in idx.positions[t])
    report("delta+varint postings (ids, tf, positions) round-trip", ok,
           f"{len(idx.postings):,} lists, {raw / 1e3:.0f} KB -> {comp / 1e3:.0f} KB, "
           f"{raw / comp:.2f}x")

    ok, steps = True, [0, 0, 0]
    for _ in range(300):
        a = sorted(rng.sample(range(5000), rng.randint(0, 60)))
        b = sorted(rng.sample(range(5000), rng.randint(0, 2500)))
        truth = sorted(set(a) & set(b))
        for i, fn in enumerate((intersect_linear, intersect_skips, intersect_gallop)):
            res, s = fn(a, b)
            ok &= res == truth
            ok &= fn(b, a)[0] == truth
            steps[i] += s
    report("intersections (linear, skip pointers, galloping) == set intersection", ok,
           f"300 pairs, steps {steps[0]:,} / {steps[1]:,} / {steps[2]:,}")

    token_sets = [set(t) for t in docs]
    vocab = sorted(idx.postings, key=lambda t: (-idx.df(t), t))
    ok = True
    for _ in range(300):
        must = rng.sample(vocab[:300], rng.randint(0, 3))
        should = rng.sample(vocab, rng.randint(0 if must else 1, 3))
        must_not = rng.sample(vocab[:100], rng.randint(0, 2))
        got = idx.boolean(must, should, must_not)
        want = [d for d, s in enumerate(token_sets)
                if (all(t in s for t in must) if must else any(t in s for t in should))
                and not any(t in s for t in must_not)]
        ok &= got == want
    report("boolean must/should/must_not == scanning all docs", ok, "300 random queries")

    ok, nonempty = True, 0
    joined = [" " + " ".join(toks) + " " for toks in docs]
    for i in range(300):
        if i % 2 == 0:
            toks = docs[rng.randrange(len(docs))]
            m = rng.randint(2, 3)
            start = rng.randrange(0, max(1, len(toks) - m))
            phrase = toks[start:start + m]
        else:
            phrase = rng.sample(vocab[:40], 2)
        got = idx.phrase(phrase)
        ok &= got == bf_phrase(joined, phrase)
        nonempty += bool(got)
    report("phrase queries via positions == scanning token sequences", ok,
           f"300 phrases, {nonempty} with matches")

    counters = [Counter(t) for t in docs]
    ok, wand_ok, scored_total, match_total = True, True, 0, 0
    for _ in range(120):
        terms = rng.sample(vocab[:600], rng.randint(1, 4))
        truth = bf_bm25(counters, terms, 10)
        got = idx.top_k(terms, 10)
        ok &= [d for d, _ in got] == [d for d, _ in truth] and all(
            abs(a[1] - b[1]) < 1e-9 for a, b in zip(got, truth))
        wand, scored = idx.top_k_wand(terms, 10)
        wand_ok &= [d for d, _ in wand] == [d for d, _ in truth]
        scored_total += scored
        match_total += len(idx.boolean(should=terms))
    report("BM25 top-10 with a size-k heap == score every doc + sort", ok, "120 queries")
    report("WAND top-10 == exhaustive top-10", wand_ok,
           f"WAND fully scored {scored_total:,} of {match_total:,} matching docs, "
           f"{100 * scored_total / match_total:.0f}%")

    seg = SegmentedIndex(max_segments=4, merge_factor=3)
    seg.add(0, docs[0])
    invisible = seg.search(docs[0][:2], 5) == []
    seg.refresh()
    visible = 0 in [d for d, _ in seg.search(docs[0][:2], 5)]
    report("near-real-time: a doc is searchable only after refresh()", invisible and visible)

    live = {0: docs[0]}
    for step in range(1, 1500):
        ext = rng.randrange(600)
        if rng.random() < 0.1 and live:
            victim = rng.choice(sorted(live))
            seg.delete(victim)
            del live[victim]
        else:
            toks = docs[rng.randrange(len(docs))]
            seg.add(ext, toks)
            live[ext] = toks
        if step % 50 == 0:
            seg.refresh()
    seg.refresh()
    fresh = InvertedIndex()
    for ext in sorted(live):
        fresh.add_tokens(ext, live[ext])
    queries = [rng.sample(vocab[:400], rng.randint(1, 3)) for _ in range(60)]
    tomb = sum(len(s.deleted) for s in seg.segments)
    skewed = sum(1 for q in queries
                 if [round(s, 9) for _, s in seg.search(q, 10)]
                 != [round(s, 9) for _, s in fresh.top_k(q, 10)])
    n_segments = len(seg.segments)
    seg.force_merge()
    ok = seg.stats([]).n_docs == len(live)
    for q in queries:
        got, want = seg.search(q, 10), fresh.top_k(q, 10)
        stats = fresh.stats(q)
        ok &= len(got) == len(want) and all(abs(a[1] - b[1]) < 1e-9 for a, b in zip(got, want))
        ok &= all(abs(fresh.score_doc(d, q, stats) - s) < 1e-9 for d, s in got)
    report("segments: adds, updates, deletes, merges, force_merge == fresh index", ok,
           f"{seg.merges} merges, {len(live)} live docs, 60 queries")
    report("deleted docs still count in df/N until merged (scores differ before)", skewed > 0,
           f"{tomb} tombstones in {n_segments} segments changed {skewed}/60 top-10 score lists")


# ----------------------------------------------------------------------------- 2. distributed

def check_distributed():
    print("\n2. Distributed search")
    docs = synthetic_corpus(2000, 1500, seed=5, topics=6, topic_share=0.35, mean_len=40)
    single = InvertedIndex()
    by_hash, by_topic = Cluster(6), Cluster(6)
    for doc_id, (toks, topic) in enumerate(docs):
        single.add_tokens(doc_id, toks)
        by_hash.add(doc_id, toks)
        by_topic.add(doc_id, toks, routing=topic)
    rng = random.Random(3)
    vocab = sorted(single.postings, key=lambda t: (-single.df(t), t))
    queries = [rng.sample(vocab[:1500], rng.randint(1, 3)) for _ in range(100)]
    ok = all(c.search(q, 10, global_idf=True) == single.top_k(q, 10)
             for q in queries for c in (by_hash, by_topic))
    report("scatter-gather top-10 with global stats (DFS) == single index", ok,
           "100 queries x 2 routings, 6 shards")
    differ = sum(1 for q in queries
                 if [d for d, _ in by_topic.search(q, 10, global_idf=False)]
                 != [d for d, _ in single.top_k(q, 10)])
    report("negative control: local IDF on topic-routed shards changes the ranking",
           differ > 20, f"{differ}/100 top-10 lists differ")

    lat, _ = simulate_fanout(16, trials=3000, seed=16)
    slow = sum(1 for x in lat if x > 40.0) / len(lat)
    expect = p_any_slow(0.01, 16)
    sigma = math.sqrt(expect * (1 - expect) / len(lat))
    report("fan-out tail: P(query slow) == 1 - (1 - p)^S", abs(slow - expect) < 3 * sigma,
           f"S=16, p=1%: simulated {slow:.3f} vs formula {expect:.3f}")
    hedged, extra = simulate_fanout(16, trials=3000, seed=16, hedge_after=20.0)
    p99, hp99 = percentile(lat, 99), percentile(hedged, 99)
    report("hedged requests (re-send after 20 ms) cut p99", hp99 < 0.5 * p99 and
           extra / (16 * 3000) < 0.05,
           f"p99 {p99:.0f} -> {hp99:.0f} ms for {100 * extra / (16 * 3000):.1f}% extra requests")

    shards = catalog(40_000, 8, 500, seed=0)
    values = [v for s in shards for v in s]
    dv = DocValues(values)
    matching = [d for d in range(len(values)) if d % 7 in (0, 3)]
    ok = dv.facet_counts(matching) == Counter(values[d] for d in matching)
    report("doc values facet counts == counting the raw field of every matching doc", ok,
           f"{len(matching):,} docs, {len(dv.terms)} values, {dv.bits_per_doc()} bits per doc")
    catalogs = [catalog(40_000, 8, 500, seed=seed) for seed in range(10)]
    exact_full = all([(t, c) for t, c, _ in terms_aggregation(c, 10, 500)[0]]
                     == exact_terms(c, 10) for c in catalogs)
    report("terms aggregation with shard_size >= distinct values == brute force", exact_full,
           "10 catalogs, 8 topic-routed shards, size 10")
    rows = {ss: [accuracy(c, 10, ss) for c in catalogs] for ss in (10, 25, 100)}
    held = all(not violated for res in rows.values() for _, _, violated in res)
    report("every bucket: reported <= true count <= reported + doc_count_error_upper_bound",
           held, "shard_size 10, 25, 100 x 10 catalogs")
    exact = {ss: sum(same for same, _, _ in res) for ss, res in rows.items()}
    worst = max(w for _, w, _ in rows[10])
    report("negative control: shard_size = size gets the top 10 wrong; the default "
           "size * 1.5 + 10 = 25 fixes most", exact[10] == 0 and exact[25] >= 6,
           f"top 10 identical in {exact[10]}/10, {exact[25]}/10, {exact[100]}/10 catalogs at "
           f"shard_size 10, 25, 100; worst undercount {worst} at 10")


# ----------------------------------------------------------------------------- 3. typeahead

class StaleTrie(TopKTrie):
    """Negative control: the 'obvious' incremental cache. On an update it fixes the term's
    own entry in each ancestor's list but never pulls in terms that were not cached, so a
    decrement leaves a hole that the rightful replacement never fills."""

    def set_count(self, term, count):
        node, path = self.root, [self.root]
        for ch in term:
            node = node.children.setdefault(ch, type(self.root)())
            path.append(node)
        node.count = count
        self.counts[term] = count
        for n in path:
            entries = [e for e in n.top if e[0] != term] + ([(term, count)] if count else [])
            entries.sort(key=lambda e: (-e[1], e[0]))
            n.top = entries[: self.k]


def check_typeahead():
    print("\n3. Typeahead")
    rng = random.Random(4)
    log = query_log(20000, n_terms=2000, seed=2)
    counts = {}
    for q in log:
        counts[q] = counts.get(q, 0) + 1
    trie, stale = TopKTrie(k=5), StaleTrie(k=5)
    for t, c in counts.items():
        trie.set_count(t, c)
        stale.set_count(t, c)
    terms = sorted(counts)
    prefixes = sorted({t[:i] for t in terms for i in (1, 2, 3)})
    ok, stale_wrong = True, 0
    for step in range(3000):
        t = rng.choice(terms)
        if rng.random() < 0.3:
            new = max(0, counts[t] - rng.randint(1, 50))
        else:
            new = counts[t] + rng.randint(1, 30)
        counts[t] = new
        trie.set_count(t, new)
        stale.set_count(t, new)
        if step % 1000 == 999:
            for p in prefixes:
                truth = brute_force(counts, p, 5)
                ok &= trie.suggest(p) == truth
                stale_wrong += stale.suggest(p) != truth
    report("cached top-5 trie == brute force after 3,000 increments/decrements", ok,
           f"{len(prefixes):,} prefixes checked 3 times")
    uncached_ok = all(trie.suggest_uncached(p)[0] == trie.suggest(p) for p in prefixes)
    report("uncached subtree walk == cached answer", uncached_ok)
    report("negative control: incremental cache without recompute goes stale", stale_wrong > 0,
           f"{stale_wrong:,} of {3 * len(prefixes):,} prefix answers wrong")
    table = PrefixHashTable(trie, max_len=4)
    ok = all(table.suggest(p) == trie.suggest(p) for p in prefixes)
    ok &= table.suggest("abcdefgh") is None
    report("prefix hash table == trie (and defers long prefixes to it)", ok,
           f"{len(table.table):,} keys")


# ----------------------------------------------------------------------------- 4. geo

CITIES = {
    "Paris": (48.8566, 2.3522), "Singapore": (1.3521, 103.8198),
    "Sao Paulo": (-23.5505, -46.6333), "Tromso": (69.6492, 18.9553),
    "Fiji (antimeridian)": (-16.8, 179.999), "Quito (equator)": (-0.18, -78.47),
    "Greenwich": (51.4779, 0.0),
}


def geo_points(n, seed):
    """Clusters around cities on both sides of the equator, the prime meridian and the
    antimeridian, so edge cases are exercised."""
    rng = random.Random(seed)
    pts = {}
    centers = list(CITIES.values())
    for pid in range(n):
        clat, clng = centers[pid % len(centers)]
        lat = clat + rng.gauss(0, 0.08)
        lng = wrap_lng(clng + rng.gauss(0, 0.08) / max(0.2, math.cos(math.radians(clat))))
        pts[pid] = (max(-89.9, min(89.9, lat)), lng)
    return pts


def check_geo():
    print("\n4. Geospatial")
    ok = encode(57.64911, 10.40744, 11) == "u4pruydqqvj"
    lat, lng, _, _ = decode("ezs42")
    ok &= abs(lat - 42.605) < 0.01 and abs(lng - (-5.603)) < 0.01
    report("geohash test vectors (u4pruydqqvj, ezs42)", ok)
    w5, h5 = cell_size_m(5)
    w6, h6 = cell_size_m(6)
    ok = abs(w5 - 4890) < 50 and abs(h5 - 4890) < 50 and abs(w6 - 1220) < 15 and abs(h6 - 611) < 5
    report("precision table at the equator", ok,
           f"len 5: {w5 / 1e3:.2f} x {h5 / 1e3:.2f} km, len 6: {w6 / 1e3:.2f} x {h6 / 1e3:.2f} km")

    rng = random.Random(9)
    ok = True
    for _ in range(1000):
        la, lo = rng.uniform(-90, 90), rng.uniform(-180, 180)
        full = encode(la, lo, 12)
        for p in range(1, 13):
            gh = encode(la, lo, p)
            clat, clng, elat, elng = decode(gh)
            ok &= full.startswith(gh) and abs(la - clat) <= elat and abs(lo - clng) <= elng
    report("decode within the cell error bound; shorter hash is a prefix", ok,
           "1,000 points x 12 precisions")

    ok = True
    samples = [(rng.uniform(-80, 80), rng.uniform(-180, 180), rng.randint(1, 9))
               for _ in range(500)] + [(-16.8, 179.999, p) for p in range(2, 9)]
    for la, lo, p in samples:
        gh = encode(la, lo, p)
        h, w = cell_size_deg(p)
        b0 = bbox(gh)
        for name, (dlat, dlng) in {"n": (1, 0), "ne": (1, 1), "e": (0, 1), "se": (-1, 1),
                                   "s": (-1, 0), "sw": (-1, -1), "w": (0, -1),
                                   "nw": (1, -1)}.items():
            nb = neighbors(gh)[name]
            if nb is None:                     # only legitimate beyond a pole
                ok &= b0[1] + dlat * h > 90.0 or b0[0] + dlat * h < -90.0
                continue
            b = bbox(nb)
            ok &= abs(b[0] - (b0[0] + dlat * h)) < 1e-9
            ok &= abs(wrap_lng(b[2] - (b0[2] + dlng * w))) < 1e-9
    report("8 neighbours tile a 3x3 block, wrapping at +-180 deg", ok,
           "500 random cells + Fiji at precisions 2-8")

    pts = geo_points(5000, seed=1)
    index = GeohashIndex(pts)
    ok3 = okc = True
    single_found = single_truth = cand3 = candc = 0
    for q in range(140):
        city = list(CITIES.values())[q % len(CITIES)]
        qlat = city[0] + rng.gauss(0, 0.05)
        qlng = wrap_lng(city[1] + rng.gauss(0, 0.05))
        r = rng.choice([200, 500, 1000, 3000, 8000])
        dlat = math.degrees(r / EARTH_RADIUS_M) + 1e-9    # distance >= R * |delta lat|
        truth = sorted(pid for pid, (a, b) in pts.items()
                       if abs(a - qlat) <= dlat and haversine_m(qlat, qlng, a, b) <= r)
        hits, _, c3 = index.radius(qlat, qlng, r)
        ok3 &= hits == truth
        cand3 += c3
        p = choose_precision(qlat, r) + 1
        hits, _, cc = index.radius(qlat, qlng, r, precision=p)
        okc &= hits == truth
        candc += cc
        own, _ = index.query_cells(qlat, qlng, r, [encode(qlat, qlng, p - 1)])
        single_found += len(own)
        single_truth += len(truth)
    report("radius search via 3x3 geohash cells == brute-force haversine", ok3,
           f"140 queries, 5,000 points, {cand3:,} candidates examined")
    report("radius search via exact cover one level finer == brute force", okc,
           f"{candc:,} candidates examined ({cand3 / candc:.1f}x fewer than 3x3)")
    report("negative control: searching only the query's own cell misses points",
           single_found < single_truth,
           f"recall {single_found / single_truth:.2f} ({single_truth - single_found:,} "
           f"points missed)")

    qpts = clustered_points(5000, seed=3)
    tree = QuadTree((0.0, 0.0, 100.0, 100.0), capacity=8)
    for pid, (x, y) in qpts.items():
        tree.insert(pid, x, y)
    for pid in range(0, 5000, 7):                      # move some points, delete others
        if pid % 2:
            tree.remove(pid)
            del qpts[pid]
        else:
            x, y = rng.uniform(0, 99.9), rng.uniform(0, 99.9)
            tree.insert(pid, x, y)
            qpts[pid] = (x, y)
    ok_r = ok_k = True
    for _ in range(200):
        x0, y0 = rng.uniform(0, 90), rng.uniform(0, 90)
        rect = (x0, y0, x0 + rng.uniform(0.5, 10), y0 + rng.uniform(0.5, 10))
        ok_r &= tree.range_rect(rect)[0] == sorted(
            p for p, (x, y) in qpts.items() if rect[0] <= x <= rect[2] and rect[1] <= y <= rect[3])
        cx, cy, r = rng.uniform(0, 100), rng.uniform(0, 100), rng.uniform(0.2, 5)
        ok_r &= tree.range_circle(cx, cy, r)[0] == sorted(
            p for p, (x, y) in qpts.items() if math.hypot(x - cx, y - cy) <= r)
        k = rng.choice([1, 5, 20])
        truth = sorted(((math.hypot(x - cx, y - cy), p) for p, (x, y) in qpts.items()))[:k]
        ok_k &= tree.knn(cx, cy, k)[0] == [(p, d) for d, p in truth]
    nodes, leaves, depth = tree.stats()
    report("quadtree rect + circle range == brute force (after moves and deletes)", ok_r,
           f"{len(qpts):,} points, {leaves:,} leaves, depth {depth}")
    report("quadtree best-first kNN == brute-force sort", ok_k, "200 queries, k in {1, 5, 20}")

    n = 1 << 5
    ok = all(hilbert_xy(hilbert_index(x, y, 5), 5) == (x, y) and
             z_xy(z_index(x, y, 5), 5) == (x, y) for x in range(n) for y in range(n))
    ok &= sorted(hilbert_index(x, y, 5) for x in range(n) for y in range(n)) == list(range(n * n))
    h_bad, _ = max_jump(5, hilbert_xy)
    z_bad, z_worst = max_jump(5, z_xy)
    zr, hr = mean_ranges(z_index, 6, 8, trials=100), mean_ranges(hilbert_index, 6, 8, trials=100)
    report("Hilbert: bijection, every step to an adjacent cell, fewer key ranges", ok and
           h_bad == 0 and hr < zr, f"8x8 query on 64x64: Hilbert {hr:.1f} vs Z-order {zr:.1f} "
           f"ranges")
    report("negative control: Z-order (geohash order) jumps between non-adjacent cells",
           z_bad > 0, f"{z_bad} of {n * n - 1} steps jump, up to {z_worst} cells")


# ----------------------------------------------------------------------------- 5. moving objects

def check_drivers():
    print("\n5. Moving objects (driver grid)")
    grid = simulate(4000, 0.5, ticks=5, city_km=30.0, seed=6)
    rng = random.Random(8)
    for _ in range(2000):                               # some go offline, some come back
        d = rng.randrange(4500)
        if d in grid.pos and rng.random() < 0.3:
            grid.remove(d)
        else:
            grid.update(d, rng.uniform(0, 30), rng.uniform(0, 30))
    pos = {d: (x, y) for d, (x, y, _) in grid.pos.items()}
    ok_r = ok_k = True
    examined = 0
    for _ in range(200):
        x, y, r = rng.uniform(0, 30), rng.uniform(0, 30), rng.uniform(0.1, 3)
        hits, ex = grid.radius(x, y, r)
        examined += ex
        ok_r &= hits == sorted(d for d, (px, py) in pos.items()
                               if math.hypot(px - x, py - y) <= r)
        k = rng.choice([1, 5, 10])
        truth = sorted((math.hypot(px - x, py - y), d) for d, (px, py) in pos.items())[:k]
        ok_k &= grid.knn(x, y, k)[0] == [(d, dist) for dist, d in truth]
    report("grid radius search == brute force after moves, removals, re-adds", ok_r,
           f"{len(pos):,} drivers, 200 queries, {examined / 200:.0f} examined per query")
    report("grid ring-search kNN == brute-force sort", ok_k, "200 queries, k in {1, 5, 10}")

    g = simulate(5000, 0.5, ticks=12, city_km=50.0, seed=7)
    rate = g.cell_changes / g.updates
    expect = p_cross_formula(0.04, 0.5)
    sigma = math.sqrt(expect * (1 - expect) / g.updates)
    report("cell changes per update == 4s/(pi c) - s^2/(pi c^2)",
           abs(rate - expect) < 4 * sigma,
           f"s=40 m, c=500 m: simulated {rate:.4f} vs formula {expect:.4f}, "
           f"{g.updates:,} updates")


def main():
    t0 = time.time()
    check_inverted_index()
    check_distributed()
    check_typeahead()
    check_geo()
    check_drivers()
    ok = all(RESULTS)
    print(f"\n{len(RESULTS)} checks in {time.time() - t0:.1f} s")
    print("Search & geo check", "PASSED" if ok else "FAILED")
    return ok


if __name__ == "__main__":
    raise SystemExit(0 if main() else 1)
