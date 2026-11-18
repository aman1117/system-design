"""
Cuckoo filter: a Bloom-filter alternative that supports deletion (Fan et al., CoNEXT 2014).

Builds a cuckoo filter from scratch:

  - a table of 2^q buckets, each holding up to b = 4 small fingerprints (f bits each)
  - partial-key cuckoo hashing: an item with fingerprint fp lives in bucket i1 = h(x) or
    i2 = i1 XOR h(fp). Because i1 = i2 XOR h(fp), you can find the OTHER bucket of a stored
    fingerprint without knowing the original item, which is what lets you kick it out
  - insert: put fp in i1 or i2 if either has room; otherwise evict a random resident, move
    it to its alternate bucket, repeat (up to 500 kicks); one homeless fingerprint is kept
    in a "victim" slot so a failed insert never creates a false negative
  - lookup: fp in bucket i1 or i2 (2 cache lines, whatever the FPR; Bloom needs k)
  - delete: remove one copy of fp from i1 or i2

Key idea: a false positive needs one of the 2b fingerprints in the two candidate buckets to
equal yours, so FPR <= 2b / 2^f. With b = 4 and f = 12 that is 0.2%, at
f / load = 12 / 0.955 = 12.6 bits per item (a Bloom filter needs 12.9 bits for 0.2%).

The catch: deleting an item that was never inserted can remove someone else's fingerprint
(a false negative). Only delete what you know you added.

Run:
    python probabilistic/cuckoo.py      load factor, FPR and deletes
"""
from __future__ import annotations

import random

from hashing import hash64, splitmix64


class CuckooFilter:
    def __init__(self, capacity: int, bucket_size: int = 4, fingerprint_bits: int = 12,
                 max_kicks: int = 500, seed: int = 0):
        nb = 1
        while nb * bucket_size < capacity:  # power of two so XOR stays in range
            nb *= 2
        self.num_buckets, self.b, self.f = nb, bucket_size, fingerprint_bits
        self.max_kicks, self.seed = max_kicks, seed
        self.buckets = [[] for _ in range(nb)]
        self.count = 0
        self.victim = None  # (index, fingerprint) that could not be placed
        self.rng = random.Random(seed)

    def _fingerprint_and_index(self, item):
        h = hash64(item, self.seed)
        fp = (h >> 32) & ((1 << self.f) - 1)
        if fp == 0:
            fp = 1  # 0 would be indistinguishable from an empty slot in a packed table
        return fp, h & (self.num_buckets - 1)

    def _alt_index(self, index: int, fp: int) -> int:
        return (index ^ splitmix64(fp)) & (self.num_buckets - 1)

    def insert(self, item) -> bool:
        if self.victim is not None:
            return False  # full: a real system would now resize (rebuild into 2x buckets)
        fp, i1 = self._fingerprint_and_index(item)
        i2 = self._alt_index(i1, fp)
        for i in (i1, i2):
            if len(self.buckets[i]) < self.b:
                self.buckets[i].append(fp)
                self.count += 1
                return True
        i = self.rng.choice((i1, i2))
        for _ in range(self.max_kicks):
            slot = self.rng.randrange(self.b)
            fp, self.buckets[i][slot] = self.buckets[i][slot], fp
            i = self._alt_index(i, fp)
            if len(self.buckets[i]) < self.b:
                self.buckets[i].append(fp)
                self.count += 1
                return True
        self.victim = (i, fp)  # still findable by lookups, so no false negative
        self.count += 1
        return False

    def might_contain(self, item) -> bool:
        fp, i1 = self._fingerprint_and_index(item)
        i2 = self._alt_index(i1, fp)
        if fp in self.buckets[i1] or fp in self.buckets[i2]:
            return True
        return self.victim is not None and self.victim[1] == fp and self.victim[0] in (i1, i2)

    __contains__ = might_contain

    def delete(self, item) -> bool:
        fp, i1 = self._fingerprint_and_index(item)
        i2 = self._alt_index(i1, fp)
        for i in (i1, i2):
            if fp in self.buckets[i]:
                self.buckets[i].remove(fp)
                self.count -= 1
                self._reinsert_victim()
                return True
        if self.victim is not None and self.victim[1] == fp and self.victim[0] in (i1, i2):
            self.victim = None
            self.count -= 1
            return True
        return False

    def _reinsert_victim(self) -> None:
        if self.victim is None:
            return
        i, fp = self.victim
        for j in (i, self._alt_index(i, fp)):
            if len(self.buckets[j]) < self.b:
                self.buckets[j].append(fp)
                self.victim = None
                return

    def load_factor(self) -> float:
        return self.count / (self.num_buckets * self.b)

    def fpr_bound(self) -> float:
        """Upper bound on FPR: 2b fingerprints are compared, each matches with prob 2^-f."""
        return 1.0 - (1.0 - 2.0 ** -self.f) ** (2 * self.b)

    def size_bytes(self) -> int:
        return self.num_buckets * self.b * self.f // 8

    def bits_per_item(self) -> float:
        return self.num_buckets * self.b * self.f / max(1, self.count)


def fill_until_failure(cf: CuckooFilter, start: int = 0) -> int:
    """Insert distinct integer keys until the first failed insert; return how many fit."""
    key = start
    while cf.insert(key):
        key += 1
    return key - start


def main():
    cf = CuckooFilter(capacity=1 << 16, bucket_size=4, fingerprint_bits=12, seed=1)
    n = fill_until_failure(cf)
    slots = cf.num_buckets * cf.b
    print(f"Cuckoo filter: {cf.num_buckets:,} buckets x {cf.b} slots x {cf.f}-bit fingerprints"
          f" = {cf.size_bytes() / 1024:.0f} KiB")
    print(f"  first failed insert after {n:,} items: load factor {n / slots:.1%}")
    queries = 200_000
    fp = sum(cf.might_contain(10**9 + q) for q in range(queries)) / queries
    print(f"  FPR measured {fp:.4%} (bound 2b/2^f = {cf.fpr_bound():.4%});"
          f" {cf.bits_per_item():.2f} bits/item")
    missing = sum(not cf.might_contain(i) for i in range(n))
    print(f"  false negatives over the {n:,} inserted keys: {missing}")
    for i in range(0, n, 2):
        cf.delete(i)
    still = sum(cf.might_contain(i) for i in range(0, n, 2)) / len(range(0, n, 2))
    lost = sum(not cf.might_contain(i) for i in range(1, n, 2))
    print(f"  after deleting every even key: {still:.3%} of deleted keys still 'present' "
          f"(false positives), {lost} odd keys lost")
    for b in (1, 2, 4, 8):
        c = CuckooFilter(capacity=1 << 14, bucket_size=b, fingerprint_bits=12, seed=2)
        got = fill_until_failure(c)
        print(f"  bucket size {b}: max load factor {got / (c.num_buckets * b):.1%}")


if __name__ == "__main__":
    main()
