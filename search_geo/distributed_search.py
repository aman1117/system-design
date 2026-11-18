"""
Distributed search from scratch: document-partitioned shards, scatter-gather, top-k merge,
global vs local IDF, the fan-out tail and hedged requests, and what term partitioning costs.

Builds:
  - Cluster: N shards, each a full InvertedIndex over a subset of documents (routing by
    hash(doc_id) or by a custom key such as topic). search() = scatter the query to every
    shard, each returns its local top-k, the coordinator merges them into the global top-k.
  - Two scoring modes: local stats (each shard uses its own N, avgdl, df: Elasticsearch's
    default "query_then_fetch") and global stats (a first round collects df from every shard:
    "dfs_query_then_fetch"). Only global stats give exactly the single-index ranking.
  - simulate_fanout(): a query waits for the slowest of S shards, so a rare per-shard hiccup
    becomes common per query: P(slow) = 1 - (1 - p)^S. Hedged requests cut that tail.
  - term_partition_cost(): the alternative (each machine owns some terms) and the posting
    bytes an AND query must ship between machines.

Key idea: shard by document so each shard answers independently and only k results per shard
cross the network; pay for it with fan-out to every shard on every query.

Run:
    python search_geo/distributed_search.py
"""
from __future__ import annotations

import heapq
import random
import zlib
from typing import List, Optional, Sequence, Tuple

from inverted_index import InvertedIndex, Stats, doc_id_bytes, synthetic_corpus


def stable_hash(key: str) -> int:
    return zlib.crc32(key.encode("utf-8"))


class Cluster:
    """Document-partitioned index. Doc ids are global and increasing inside every shard, so
    ties (equal scores) break by doc id identically on shards and on a single index."""

    def __init__(self, n_shards: int):
        self.shards = [InvertedIndex() for _ in range(n_shards)]

    def add(self, doc_id: int, tokens: Sequence[str], routing: Optional[int] = None) -> None:
        key = routing if routing is not None else stable_hash(str(doc_id))
        self.shards[key % len(self.shards)].add_tokens(doc_id, tokens)

    def global_stats(self, terms: Sequence[str]) -> Stats:
        """The DFS phase: one extra round trip that sums N, total length and df per term."""
        n = sum(s.n_docs for s in self.shards)
        total = sum(s.total_len for s in self.shards)
        df = {t: sum(s.df(t) for s in self.shards) for t in terms}
        return Stats(n, total, df)

    def search(self, terms: Sequence[str], k: int,
               global_idf: bool = True) -> List[Tuple[int, float]]:
        stats = self.global_stats(terms) if global_idf else None
        per_shard = [shard.top_k(terms, k, stats) for shard in self.shards if shard.n_docs]
        return merge_top_k(per_shard, k)


def merge_top_k(lists: Sequence[List[Tuple[int, float]]], k: int) -> List[Tuple[int, float]]:
    """Coordinator: k-way merge of sorted shard results. Each shard sent only k hits, which is
    enough: a doc in the global top k is necessarily in its own shard's top k."""
    merged = heapq.merge(*lists, key=lambda h: (-h[1], h[0]))
    return [h for _, h in zip(range(k), merged)]


# ----------------------------------------------------------------------------- tail latency

def shard_latency(rng: random.Random, hiccup_p: float = 0.01) -> float:
    """One shard's response time in ms: log-normal around 10 ms, plus a rare 50-150 ms hiccup
    (GC pause, compaction, a cold cache) with probability hiccup_p."""
    t = rng.lognormvariate(2.3, 0.25)
    if rng.random() < hiccup_p:
        t += rng.uniform(50.0, 150.0)
    return t


def percentile(values: Sequence[float], q: float) -> float:
    s = sorted(values)
    idx = min(len(s) - 1, max(0, int(round(q / 100.0 * (len(s) - 1)))))
    return s[idx]


def simulate_fanout(n_shards: int, trials: int = 4000, seed: int = 0,
                    hedge_after: Optional[float] = None, hiccup_p: float = 0.01,
                    ) -> Tuple[List[float], int]:
    """Latency of a scatter-gather query = max over shards (+1 ms merge). With hedging, a shard
    request still pending after hedge_after ms is re-sent to a replica; the shard's answer is
    whichever returns first. Returns (latencies, extra requests sent)."""
    rng = random.Random(seed)
    out, extra = [], 0
    for _ in range(trials):
        worst = 0.0
        for _ in range(n_shards):
            t = shard_latency(rng, hiccup_p)
            if hedge_after is not None and t > hedge_after:
                extra += 1
                t = min(t, hedge_after + shard_latency(rng, hiccup_p))
            worst = max(worst, t)
        out.append(worst + 1.0)
    return out, extra


def p_any_slow(p: float, n: int) -> float:
    """Probability that at least one of n independent shards is slow."""
    return 1.0 - (1.0 - p) ** n


# ----------------------------------------------------------------------------- term partitioning

def term_partition_cost(index: InvertedIndex, terms: Sequence[str],
                        n_machines: int) -> Tuple[int, int]:
    """Term-partitioned: machine = hash(term) % M owns the whole postings list. An AND query
    touches one machine per distinct term and must ship all but one of the posting lists to
    a single place to intersect them. Returns (machines touched, compressed bytes shipped)."""
    machines = {stable_hash(t) % n_machines for t in terms}
    sizes = sorted(doc_id_bytes(index.docs(t)) for t in terms)
    return len(machines), sum(sizes[:-1])


def main() -> None:
    print("1. Scatter-gather top-10 on 8 shards: global vs local IDF")
    docs = synthetic_corpus(8000, 3000, seed=3, topics=8, topic_share=0.3)
    single = InvertedIndex()
    by_hash, by_topic = Cluster(8), Cluster(8)
    for doc_id, (tokens, topic) in enumerate(docs):
        single.add_tokens(doc_id, tokens)
        by_hash.add(doc_id, tokens)
        by_topic.add(doc_id, tokens, routing=topic)
    vocab = sorted(single.postings, key=lambda t: (-single.df(t), t))
    rng = random.Random(1)
    queries = [[vocab[rng.randrange(0, 2000)] for _ in range(rng.randint(1, 3))]
               for _ in range(200)]
    for name, cluster in (("hash routing ", by_hash), ("topic routing", by_topic)):
        same_global = same_local = 0
        overlap = 0.0
        for q in queries:
            truth = single.top_k(q, 10)
            g = cluster.search(q, 10, global_idf=True)
            loc = cluster.search(q, 10, global_idf=False)
            same_global += g == truth
            same_local += [d for d, _ in loc] == [d for d, _ in truth]
            overlap += len({d for d, _ in loc} & {d for d, _ in truth}) / max(1, len(truth))
        sizes = [s.n_docs for s in cluster.shards]
        print(f"   {name}: shard sizes {min(sizes)}-{max(sizes)} docs | global IDF: "
              f"{same_global}/200 identical | local IDF: {same_local}/200 identical, "
              f"mean overlap@10 {overlap / len(queries):.2f}")

    print("\n2. Fan-out tail: p50 / p99 query latency vs shards (1% of shard calls hiccup)")
    print("   shards   p50 ms   p99 ms   P(>=1 slow) sim / formula   hedged p99   extra reqs")
    for s in (1, 4, 16, 64, 256):
        lat, _ = simulate_fanout(s, trials=3000, seed=s)
        hedged, extra = simulate_fanout(s, trials=3000, seed=s, hedge_after=20.0)
        slow = sum(1 for x in lat if x > 40.0) / len(lat)
        print(f"   {s:>5} {percentile(lat, 50):>8.1f} {percentile(lat, 99):>8.1f} "
              f"{slow:>12.3f} / {p_any_slow(0.01, s):.3f} {percentile(hedged, 99):>14.1f} "
              f"{100 * extra / (3000 * s):>10.1f}%")

    print("\n3. Term partitioning: what a 3-term AND query costs on 16 machines")
    for q in queries[:3]:
        terms = (q + [vocab[5], vocab[50]])[:3]
        machines, shipped = term_partition_cost(single, terms, 16)
        print(f"   {terms}: dfs {[single.df(t) for t in terms]}, touches {machines} machines, "
              f"ships {shipped:,} bytes of postings (doc-partitioned ships ~10 hits/shard)")


if __name__ == "__main__":
    main()
