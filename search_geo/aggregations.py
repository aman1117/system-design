"""
Facets and aggregations from scratch: doc values, and the distributed terms aggregation with
its shard_size error.

Builds:
  - DocValues: the column a search engine keeps next to the inverted index. The inverted
    index maps value -> documents (good for "which docs have brand=acme?"); doc values map
    document -> value (good for "count matching docs per brand", sorting, and the values of
    every hit). Values are stored as ordinals into a sorted dictionary, so a column costs
    ceil(log2(cardinality)) bits per document, as in Lucene's SORTED doc values.
  - facet_counts(): one pass over the matching doc ids, counting their ordinals.
  - shard_top_terms() + terms_aggregation(): what Elasticsearch's `terms` aggregation does on
    a sharded index. Each shard returns only its top `shard_size` (term, count) pairs; the
    coordinator sums them and returns the top `size`. A term that is big overall but just
    below the cut on some shards is undercounted or missing. The coordinator still knows a
    bound: a shard that did not return term t has count(t) <= the smallest count it did
    return, so true count <= reported + sum of those (`doc_count_error_upper_bound`).
  - catalog(): products on topic-routed shards, where every shard has its own favourite brands
    (correlated routing is what makes per-shard top lists disagree).

Key idea: an exact distributed top-k over counts needs every shard's full histogram; sending
only a prefix (shard_size) is cheap and usually right, and the error is bounded, not zero.

Run:
    python search_geo/aggregations.py
"""
from __future__ import annotations

import math
import random
from collections import Counter
from typing import Dict, List, Sequence, Tuple

TermCount = Tuple[str, int]


class DocValues:
    """A per-field column: ord[doc] indexes into the sorted list of distinct values."""

    def __init__(self, values: Sequence[str]):
        self.terms = sorted(set(values))
        lookup = {t: i for i, t in enumerate(self.terms)}
        self.ords = [lookup[v] for v in values]

    def bits_per_doc(self) -> int:
        return max(1, math.ceil(math.log2(len(self.terms))))

    def size_bytes(self) -> int:
        """Bit-packed ordinals plus the dictionary (each term once, not once per document)."""
        return (len(self.ords) * self.bits_per_doc() + 7) // 8 + sum(len(t) for t in self.terms)

    def facet_counts(self, doc_ids: Sequence[int]) -> Counter:
        counts = Counter(self.ords[d] for d in doc_ids)
        return Counter({self.terms[o]: c for o, c in counts.items()})


def rank(counts: Dict[str, int]) -> List[TermCount]:
    """Descending count, ties by term: Elasticsearch's default bucket order."""
    return sorted(counts.items(), key=lambda tc: (-tc[1], tc[0]))


def shard_top_terms(values: Sequence[str], shard_size: int) -> Tuple[List[TermCount], bool]:
    """A shard's answer: its top shard_size buckets, and whether it had to truncate."""
    ranked = rank(Counter(values))
    return ranked[:shard_size], len(ranked) > shard_size


def terms_aggregation(shards: Sequence[Sequence[str]], size: int, shard_size: int):
    """Coordinator reduce. Returns (buckets, sum_other_doc_count): buckets are
    (term, reported count, doc_count_error_upper_bound), the top `size` by reported count."""
    shard_size = max(shard_size, size)               # Elasticsearch never uses less than size
    replies = [shard_top_terms(values, shard_size) for values in shards]
    total = sum(len(values) for values in shards)
    summed: Counter = Counter()
    for top, _ in replies:
        summed.update(dict(top))
    buckets = []
    for term, count in rank(summed)[:size]:
        error = 0
        for top, truncated in replies:
            if truncated and term not in dict(top):
                error += top[-1][1]                  # it can be at most the smallest returned
        buckets.append((term, count, error))
    return buckets, total - sum(c for _, c, _ in buckets)


def exact_terms(shards: Sequence[Sequence[str]], size: int) -> List[TermCount]:
    """Brute force: the full histogram of every shard, summed."""
    counts: Counter = Counter()
    for values in shards:
        counts.update(values)
    return rank(counts)[:size]


def catalog(n_docs: int, n_shards: int, n_brands: int, seed: int,
            local_share: float = 0.3) -> List[List[str]]:
    """Brand of every product, grouped by shard. Each shard is a market (topic routing):
    a share of its products come from its own Zipf ranking of brands, the rest from the
    global Zipf ranking, so global and per-shard top lists disagree."""
    rng = random.Random(seed)
    brands = [f"brand{i:04d}" for i in range(n_brands)]
    weights = [1.0 / (r + 1) for r in range(n_brands)]
    cum = []
    acc = 0.0
    for w in weights:
        acc += w
        cum.append(acc)

    def zipf_index() -> int:
        x = rng.random() * acc
        lo, hi = 0, n_brands - 1
        while lo < hi:
            mid = (lo + hi) // 2
            if cum[mid] < x:
                lo = mid + 1
            else:
                hi = mid
        return lo

    shards = []
    for _ in range(n_shards):
        local_order = brands[:]
        rng.shuffle(local_order)
        values = []
        for _ in range(n_docs // n_shards):
            source = local_order if rng.random() < local_share else brands
            values.append(source[zipf_index()])
        shards.append(values)
    return shards


def accuracy(shards: Sequence[Sequence[str]], size: int, shard_size: int):
    """(top-size list identical to brute force?, worst undercount, bound violated?)."""
    full: Counter = Counter()
    for values in shards:
        full.update(values)
    buckets, _ = terms_aggregation(shards, size, shard_size)
    same = [(t, c) for t, c, _ in buckets] == exact_terms(shards, size)
    worst = max(full[t] - c for t, c, _ in buckets)
    violated = any(not (c <= full[t] <= c + e) for t, c, e in buckets)
    return same, worst, violated


def main() -> None:
    print("1. Doc values: the column next to the inverted index")
    shards = catalog(200_000, 8, 5000, seed=1)
    values = [v for s in shards for v in s]
    dv = DocValues(values)
    raw = sum(len(v) for v in values)
    print(f"   {len(values):,} docs, {len(dv.terms):,} distinct brands: "
          f"{dv.bits_per_doc()} bits per doc, {dv.size_bytes() / 1e3:,.0f} KB "
          f"vs {raw / 1e3:,.0f} KB of raw strings")
    matching = range(0, len(values), 3)
    top = rank(dv.facet_counts(matching))[:3]
    print(f"   facet over {len(matching):,} matching docs: {top}")

    print("\n2. Terms aggregation (size = 10) over 8 topic-routed shards, 30 catalogs of "
          "40,000 products and 500 brands")
    print("   shard_size   top-10 identical to brute force   worst undercount   bound held")
    catalogs = [catalog(40_000, 8, 500, seed=seed) for seed in range(30)]
    for shard_size in (10, 25, 50, 100, 500):
        results = [accuracy(c, 10, shard_size) for c in catalogs]
        exact = sum(same for same, _, _ in results)
        worst = max(w for _, w, _ in results)
        held = sum(not violated for _, _, violated in results)
        print(f"   {shard_size:>10}   {exact:>29}/30   {worst:>16}   {held:>7}/30")
    shards = catalogs[0]
    full: Counter = Counter()
    for values in shards:
        full.update(values)
    buckets, other = terms_aggregation(shards, 10, 10)
    print("\n   catalog 0, shard_size = 10: reported count, error bound, true count")
    for term, count, error in buckets:
        print(f"   {term}: reported {count:>5}, bound +{error:<4} true {full[term]:>5}")
    print(f"   sum_other_doc_count {other:,}; brute-force top 10: "
          f"{[t for t, _ in exact_terms(shards, 10)]}")


if __name__ == "__main__":
    main()
