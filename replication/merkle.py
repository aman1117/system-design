"""
Merkle trees for anti-entropy: find the keys two replicas disagree on without shipping them all.

Leaderless stores (Dynamo, Cassandra, Riak) let replicas drift apart: a hinted handoff is lost,
a node is down longer than the hint window, a read repair never happens for a cold key. A
background anti-entropy job must find the differences. Shipping every key (or every key's hash)
costs O(n) per replica pair, every time. A Merkle tree hashes the key space hierarchically:

    leaf i      = hash of the sorted (key, value) pairs whose key hashes into bucket i
    inner node  = hash(left child + right child)
    root        = one hash summarising the whole replica

Two replicas compare roots; equal roots mean identical data (up to hash collisions). If not,
they descend only into the subtrees whose hashes differ, level by level. With d differing keys
and a tree of depth D, they exchange about 2 * d * D hashes in D + 1 round trips instead of n,
and then ship only the keys in the differing leaves.

Built here: MerkleTree (build, incremental update, root) and diff() which counts exactly how
many hashes and keys cross the network. Cassandra's nodetool repair uses Merkle trees over
token ranges in the same way.

Run:
    python replication/merkle.py
"""
from __future__ import annotations

import hashlib
import random

EMPTY = b"\x00" * 8


def h(data: bytes) -> bytes:
    return hashlib.sha256(data).digest()[:8]


def bucket_of(key: str, depth: int) -> int:
    return int.from_bytes(h(key.encode()), "big") >> (64 - depth)


class MerkleTree:
    """A complete binary tree with 2**depth leaves over the hash space of the keys."""

    def __init__(self, items: dict, depth: int = 10):
        self.depth = depth
        self.items = dict(items)
        self.buckets = [dict() for _ in range(1 << depth)]
        for k, v in self.items.items():
            self.buckets[bucket_of(k, depth)][k] = v
        self.levels = [[self._leaf_hash(i) for i in range(1 << depth)]]
        for _ in range(depth):
            below = self.levels[-1]
            self.levels.append([h(below[2 * i] + below[2 * i + 1])
                                for i in range(len(below) // 2)])

    def _leaf_hash(self, i: int) -> bytes:
        b = self.buckets[i]
        if not b:
            return EMPTY
        return h(repr(sorted(b.items())).encode())

    def root(self) -> bytes:
        return self.levels[-1][0]

    def update(self, key: str, value):
        """Change one key and rehash only its path to the root: depth + 1 hashes."""
        i = bucket_of(key, self.depth)
        if value is None:
            self.items.pop(key, None)
            self.buckets[i].pop(key, None)
        else:
            self.items[key] = value
            self.buckets[i][key] = value
        self.levels[0][i] = self._leaf_hash(i)
        for lvl in range(1, self.depth + 1):
            i //= 2
            below = self.levels[lvl - 1]
            self.levels[lvl][i] = h(below[2 * i] + below[2 * i + 1])

    def node(self, level_from_top: int, index: int) -> bytes:
        return self.levels[self.depth - level_from_top][index]


def diff(a: MerkleTree, b: MerkleTree):
    """Top-down comparison. Each round, A sends the hashes of the current frontier, B replies
    with which ones differ. Returns (differing keys, stats)."""
    assert a.depth == b.depth
    frontier, hashes, rounds = [0], 0, 0
    for level in range(a.depth + 1):
        if not frontier:
            break
        rounds += 1
        hashes += len(frontier)
        differing = [i for i in frontier if a.node(level, i) != b.node(level, i)]
        if level == a.depth:
            frontier = differing
            break
        frontier = [c for i in differing for c in (2 * i, 2 * i + 1)]
    keys_sent, keys = 0, set()
    for leaf in frontier:
        ba, bb = a.buckets[leaf], b.buckets[leaf]
        keys_sent += len(ba) + len(bb)
        for k in set(ba) | set(bb):
            if ba.get(k) != bb.get(k):
                keys.add(k)
    return keys, {"hashes": hashes, "rounds": rounds, "leaves": len(frontier),
                  "keys_sent": keys_sent}


def make_replicas(n_keys: int, n_diff: int, seed: int):
    """Two replicas of n_keys keys that differ on exactly n_diff keys (changed, missing on
    one side, or extra on one side)."""
    rng = random.Random(seed)
    a = {f"key{i:07d}": rng.randrange(10 ** 9) for i in range(n_keys)}
    b = dict(a)
    for k in rng.sample(sorted(a), n_diff):
        kind = rng.randrange(3)
        if kind == 0:
            b[k] = b[k] + 1
        elif kind == 1:
            del b[k]
        else:
            del a[k]
    return a, b


def _demo():
    n = 100_000
    print(f"Two replicas of {n:,} keys; Merkle tree depth 14 (16,384 leaves)\n")
    print(f"  {'differing':>9} {'rounds':>6} {'hashes sent':>11} {'keys sent':>9}   vs naive "
          f"{n:,} key hashes")
    for d in (0, 1, 10, 100, 1000):
        ra, rb = make_replicas(n, d, seed=d)
        ta, tb = MerkleTree(ra, 14), MerkleTree(rb, 14)
        keys, st = diff(ta, tb)
        print(f"  {d:>9} {st['rounds']:>6} {st['hashes']:>11,} {st['keys_sent']:>9,}   "
              f"found {len(keys)} differing keys")


if __name__ == "__main__":
    _demo()
