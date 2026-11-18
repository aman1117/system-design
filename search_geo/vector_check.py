"""
Correctness checks for vector_search.py: every approximate index is measured against exact
brute-force k-NN, and the HNSW graph against the invariants of Malkov & Yashunin's design.

  1. HNSW structure: levels follow P(level >= l) = M^-l; every link respects the layer and
     degree caps (M_max = M, M_max0 = 2M); searching for each inserted vector finds it;
     with extend_candidates + keep_pruned there are no self-loops (negative control: a
     selection that does not exclude the node being shrunk links it to itself)
  2. HNSW search: recall@10 >= 0.95 at ef = 80; recall rises and cost rises with ef; the
     neighbour heuristic beats "M closest" on clustered data; one-directional links make the
     graph unsearchable (negative control)
  3. IVF: nprobe = nlist is exactly brute force; recall rises with nprobe
  4. Filtered search: pre-filter == brute force on the allowed subset; filtering during the
     traversal keeps recall at low selectivity; post-filtering returns fewer than k hits
     (negative control); below a few % selectivity the traversal costs more than the scan

Run:
    python search_geo/vector_check.py
"""
from __future__ import annotations

import math
import time

from vector_search import (HNSW, IVF, brute_force_knn, build_hnsw, dataset, evaluate,
                           filtered_comparison, pre_filter)

RESULTS = []


def report(name, ok, detail=""):
    RESULTS.append(ok)
    print(f"  {'OK  ' if ok else 'FAIL'} {name}" + (f"  ({detail})" if detail else ""))


N, K = 1500, 10
DATA = TAGS = QUERIES = TRUTHS = INDEX = None


def setup():
    """1,500 vectors (32 dims, overlapping clusters), 100 queries, exact top-10, one HNSW."""
    global DATA, TAGS, QUERIES, TRUTHS, INDEX
    DATA, TAGS, QUERIES, TRUTHS = dataset(N, n_queries=100, k=K)
    INDEX = build_hnsw(DATA, M=8, ef_construction=64, seed=2)


def check_structure():
    print("\n1. HNSW structure")
    m = INDEX.M
    worst = 0.0
    details = []
    for level in (1, 2):
        observed = sum(1 for lv in INDEX.levels if lv >= level)
        p = m ** -level
        sigma = math.sqrt(N * p * (1 - p))
        worst = max(worst, abs(observed - N * p) / sigma)
        details.append(f">= {level}: {observed} vs {N * p:.1f}")
    report("layer assignment floor(-ln U / ln M): P(level >= l) = M^-l", worst < 4,
           "; ".join(details) + f", worst {worst:.1f} sigma")

    ok, max_deg = True, [0, 0]
    for node, layers in enumerate(INDEX.links):
        ok &= len(layers) == INDEX.levels[node] + 1
        for layer, nbrs in enumerate(layers):
            cap = INDEX.M_max0 if layer == 0 else INDEX.M_max
            ok &= len(nbrs) <= cap and len(set(nbrs)) == len(nbrs) and node not in nbrs
            ok &= all(INDEX.levels[e] >= layer for e in nbrs)
            max_deg[min(layer, 1)] = max(max_deg[min(layer, 1)], len(nbrs))
    ok &= INDEX.levels[INDEX.entry] == INDEX.top == max(INDEX.levels)
    report("links stay on their layer, no duplicates, degree <= M_max0 = 2M on layer 0 and "
           "<= M_max = M above; entry point on the top layer", ok,
           f"max degree {max_deg[0]} on layer 0, {max_deg[1]} above")

    found10 = sum(INDEX.search(v, 1, 10)[0][1] == i for i, v in enumerate(DATA))
    found100 = sum(INDEX.search(v, 1, 100)[0][1] == i for i, v in enumerate(DATA))
    report("searching for each inserted vector finds it: >= 99% at ef = 10, all at ef = 100",
           found10 >= 0.99 * N and found100 == N,
           f"{found10:,} and {found100:,} of {N:,}: a few nodes are hard to reach with a "
           f"narrow beam")
    check_extended()


class NoSelfExclusion(HNSW):
    """The bug this guards against: shrinking node i's links with extend_candidates pulls in
    the neighbours of i's neighbours, which include i itself."""

    def select_neighbors(self, base, candidates, m, layer, exclude=None):
        return HNSW.select_neighbors(self, base, candidates, m, layer)


def graph_stats(index):
    """(self-loops, every degree within its cap and duplicate-free)."""
    loops, ok = 0, True
    for node, layers in enumerate(index.links):
        for layer, nbrs in enumerate(layers):
            loops += node in nbrs
            cap = index.M_max0 if layer == 0 else index.M_max
            ok &= len(nbrs) <= cap and len(set(nbrs)) == len(nbrs)
    return loops, ok


def check_extended():
    data, _, queries, truths = dataset(500, n_queries=50, k=K)
    stats = []
    for cls in (HNSW, NoSelfExclusion):
        index = cls(M=8, ef_construction=32, seed=2, extend_candidates=True, keep_pruned=True)
        for v in data:
            index.insert(v)
        stats.append(graph_stats(index) + (evaluate(index, queries, truths, K, ef=40)[0],))
    (loops, caps, rec), (bad_loops, bad_caps, _) = stats
    report("extend_candidates + keep_pruned: no self-loops, degree caps hold", loops == 0
           and caps and rec >= 0.95, f"500 vectors: {loops} self-loops, recall@10 {rec:.3f}")
    report("negative control: shrinking without excluding the node itself creates self-loops",
           bad_loops > 0 and bad_caps, f"{bad_loops} self-loops, each wasting a link slot")


def check_search():
    print("\n2. HNSW search vs brute force")
    curve = [(ef,) + evaluate(INDEX, QUERIES, TRUTHS, K, ef=ef) for ef in (10, 20, 40, 80, 160)]
    rec80, cost80 = next((r, c) for ef, r, c in curve if ef == 80)
    report("recall@10 >= 0.95 at ef = 80, with a fraction of brute-force distance computations",
           rec80 >= 0.95 and cost80 < 0.5 * N,
           f"recall {rec80:.3f}, {cost80:.0f} distances vs {N:,}")
    recalls, costs = [r for _, r, _ in curve], [c for _, _, c in curve]
    report("recall and cost both rise with ef (the latency/recall knob)",
           all(a <= b for a, b in zip(recalls, recalls[1:]))
           and all(a < b for a, b in zip(costs, costs[1:])),
           ", ".join(f"ef {ef}: {r:.3f}/{c:.0f}" for ef, r, c in curve))

    data, _, queries, truths = dataset(1000, n_queries=100, clusters=50, spread=0.35, seed=4,
                                       k=K)
    heur = evaluate(build_hnsw(data, M=8, ef_construction=64, seed=2), queries, truths, K,
                    ef=40)[0]
    simple = evaluate(build_hnsw(data, M=8, ef_construction=64, seed=2, heuristic=False),
                      queries, truths, K, ef=40)[0]
    report("neighbour-selection heuristic (Algorithm 4) beats 'M closest' on tight clusters",
           heur >= 0.99 and heur >= simple + 0.05,
           f"recall {heur:.3f} vs {simple:.3f} at ef = 40")

    one_way = build_hnsw(DATA, M=8, ef_construction=64, seed=2, bidirectional=False)
    rec, cost = evaluate(one_way, QUERIES, TRUTHS, K, ef=40)
    report("negative control: without reverse links the graph is not navigable", rec < 0.1,
           f"recall {rec:.3f} after {cost:.1f} distances per query")


def check_ivf():
    print("\n3. IVF")
    nlist = int(math.sqrt(N))
    ivf = IVF(DATA, nlist=nlist, seed=3)
    exact = all(ivf.search(q, K, nlist) == t for q, t in zip(QUERIES, TRUTHS))
    report("nprobe = nlist scans every list: identical to brute force", exact,
           f"{len(QUERIES)} queries, nlist = {nlist}")
    curve = [(p,) + evaluate(ivf, QUERIES, TRUTHS, K, nprobe=p) for p in (1, 2, 4, 8, 16)]
    recalls = [r for _, r, _ in curve]
    report("recall rises with nprobe", all(a <= b for a, b in zip(recalls, recalls[1:])),
           ", ".join(f"nprobe {p}: {r:.3f}/{c:.0f}" for p, r, c in curve))


def check_filtered():
    print("\n4. Filtered vector search")
    allowed_ids = [i for i in range(N) if TAGS[i] < 0.1]
    exact = all(pre_filter(DATA, q, K, allowed_ids)[0]
                == brute_force_knn(DATA, q, K, lambda i: TAGS[i] < 0.1) for q in QUERIES)
    report("pre-filter (scan only allowed vectors) == brute force with the filter", exact,
           f"{len(allowed_ids)} of {N:,} allowed")
    rows = {s: filtered_comparison(INDEX, DATA, TAGS, QUERIES, K, 40, s) for s in (0.1, 0.02)}
    report("filter inside the HNSW traversal keeps recall >= 0.95 at 10% and 2% selectivity",
           all(r["in_recall"] >= 0.95 for r in rows.values()),
           ", ".join(f"{s:.0%}: {r['in_recall']:.3f}" for s, r in rows.items()))
    r = rows[0.02]
    report("negative control: post-filtering the top ef = 40 returns fewer than k hits",
           r["post_hits"] < K / 2,
           f"2% selectivity: {r['post_hits']:.1f} of {K} hits, recall {r['post_recall']:.3f}")
    report("at 2% selectivity the filtered traversal costs more than scanning the subset",
           r["in_cost"] > r["pre_cost"],
           f"{r['in_cost']:.0f} vs {r['pre_cost']:.0f} distances: a planner should pre-filter")


def main():
    t0 = time.time()
    setup()
    check_structure()
    check_search()
    check_ivf()
    check_filtered()
    ok = all(RESULTS)
    print(f"\n{len(RESULTS)} checks in {time.time() - t0:.1f} s")
    print("Vector search check", "PASSED" if ok else "FAILED")
    return ok


if __name__ == "__main__":
    raise SystemExit(0 if main() else 1)
