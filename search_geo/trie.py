"""
Typeahead from scratch: a trie whose every node caches the top-k completions below it, a
prefix hash table (the trie flattened into a key-value store), and the cost of each.

Builds:
  - TopKTrie: insert / set_count / increment; suggest(prefix) walks len(prefix) nodes and
    returns the cached list: O(len(prefix)) per keystroke, independent of how many terms
    share the prefix. An update re-computes the cached lists on the path from the changed
    term back to the root, from the children's caches (k * fanout work per level).
  - suggest_uncached(prefix): the naive alternative (walk the whole subtree and sort), with
    the number of nodes visited, so you can see why caching is the whole game.
  - PrefixHashTable: prefix -> top-k for every prefix up to a maximum length; what you would
    put in Redis/a KV store or ship to a CDN edge.
  - query_log(): a synthetic Zipf-distributed query log to drive all of it.

Key idea: precompute the answer per prefix at write time (or in a batch/stream job), because
a keystroke must be answered in tens of milliseconds and the read:write ratio is enormous.

Run:
    python search_geo/trie.py
"""
from __future__ import annotations

import random
from typing import Dict, List, Optional, Tuple

from inverted_index import make_vocab, zipf_cum_weights

Suggestion = Tuple[str, int]


def rank_key(item: Suggestion) -> Tuple[int, str]:
    """Higher count first, then alphabetical: a total order, so results are deterministic."""
    return (-item[1], item[0])


class Node:
    __slots__ = ("children", "count", "top")

    def __init__(self):
        self.children: Dict[str, Node] = {}
        self.count = 0                      # > 0 iff a term ends here
        self.top: List[Suggestion] = []      # cached best k completions in this subtree


class TopKTrie:
    def __init__(self, k: int = 5):
        self.k = k
        self.root = Node()
        self.counts: Dict[str, int] = {}

    def set_count(self, term: str, count: int) -> None:
        """Set a term's popularity (any direction), then repair the caches bottom-up."""
        path = [self.root]
        node = self.root
        for ch in term:
            node = node.children.setdefault(ch, Node())
            path.append(node)
        node.count = count
        self.counts[term] = count
        for depth in range(len(term), -1, -1):
            self._recompute(path[depth], term[:depth])

    def increment(self, term: str, by: int = 1) -> None:
        self.set_count(term, self.counts.get(term, 0) + by)

    def _recompute(self, node: Node, prefix: str) -> None:
        """A node's top-k = best k of (its own term) + (each child's cached top-k). Correct
        because any term in the subtree's top k is in its child subtree's top k."""
        cands = [s for child in node.children.values() for s in child.top]
        if node.count > 0:
            cands.append((prefix, node.count))
        cands.sort(key=rank_key)
        node.top = cands[: self.k]

    def _find(self, prefix: str) -> Optional[Node]:
        node = self.root
        for ch in prefix:
            node = node.children.get(ch)
            if node is None:
                return None
        return node

    def suggest(self, prefix: str) -> List[Suggestion]:
        node = self._find(prefix)
        return list(node.top) if node else []

    def suggest_uncached(self, prefix: str, k: Optional[int] = None) -> Tuple[List[Suggestion], int]:
        """Walk the whole subtree under the prefix, collect every term, sort. Returns
        (top k, nodes visited): the cost grows with the number of terms sharing the prefix."""
        k = k or self.k
        node = self._find(prefix)
        if node is None:
            return [], len(prefix)
        found, visited = [], len(prefix)
        stack = [(node, prefix)]
        while stack:
            n, p = stack.pop()
            visited += 1
            if n.count > 0:
                found.append((p, n.count))
            for ch, child in n.children.items():
                stack.append((child, p + ch))
        found.sort(key=rank_key)
        return found[:k], visited

    def stats(self) -> Tuple[int, int]:
        """(nodes, cached suggestion entries): the memory price of caching."""
        nodes = entries = 0
        stack = [self.root]
        while stack:
            n = stack.pop()
            nodes += 1
            entries += len(n.top)
            stack.extend(n.children.values())
        return nodes, entries


class PrefixHashTable:
    """prefix -> top-k for every prefix of length 1..max_len: one GET per keystroke. Rebuilt
    from the trie (or by a batch job) rather than updated in place."""

    def __init__(self, trie: TopKTrie, max_len: int = 8):
        self.max_len = max_len
        self.table: Dict[str, List[Suggestion]] = {}
        for term in trie.counts:
            for i in range(1, min(len(term), max_len) + 1):
                p = term[:i]
                if p not in self.table:
                    self.table[p] = trie.suggest(p)

    def suggest(self, prefix: str) -> Optional[List[Suggestion]]:
        """None means 'prefix longer than the table covers: fall back to the trie'."""
        if len(prefix) > self.max_len:
            return None
        return self.table.get(prefix, [])

    def entries(self) -> int:
        return sum(len(v) for v in self.table.values())


def query_log(n_queries: int, n_terms: int = 5000, seed: int = 0) -> List[str]:
    """A Zipf query stream: a few head queries are very popular, a long tail is rare."""
    rng = random.Random(seed)
    terms = make_vocab(n_terms, seed + 100)
    return rng.choices(terms, cum_weights=zipf_cum_weights(n_terms), k=n_queries)


def brute_force(counts: Dict[str, int], prefix: str, k: int) -> List[Suggestion]:
    return sorted(((t, c) for t, c in counts.items() if t.startswith(prefix) and c > 0),
                  key=rank_key)[:k]


def main() -> None:
    print("1. A tiny trie, k = 3")
    trie = TopKTrie(k=3)
    for term, c in (("system", 50), ("systems", 20), ("syntax", 35), ("sync", 40),
                    ("symbol", 10), ("search", 90), ("sea", 30)):
        trie.set_count(term, c)
    for p in ("s", "sy", "sys", "se"):
        print(f"   suggest({p!r}) -> {trie.suggest(p)}")
    trie.increment("symbol", 45)
    print("   after symbol += 45: suggest('sy') ->", trie.suggest("sy"))

    print("\n2. 200,000 queries over 5,000 distinct terms (Zipf)")
    log = query_log(200_000)
    counts: Dict[str, int] = {}
    for q in log:
        counts[q] = counts.get(q, 0) + 1
    big = TopKTrie(k=10)
    for t, c in counts.items():
        big.set_count(t, c)
    nodes, entries = big.stats()
    print(f"   {len(counts):,} distinct terms -> {nodes:,} trie nodes, {entries:,} cached entries "
          f"({entries / nodes:.1f} per node)")
    for p in ("b", "ba", "bar", "baro"):
        cached = len(p)
        top, visited = big.suggest_uncached(p)
        print(f"   prefix {p!r:<7}: cached walk {cached} nodes, uncached walk {visited:>6,} nodes, "
              f"top-3 {top[:3]}")
    table = PrefixHashTable(big, max_len=6)
    print(f"   prefix hash table (max_len 6): {len(table.table):,} keys, {table.entries():,} "
          f"entries")


if __name__ == "__main__":
    main()
