"""
Hot keys in a distributed cache: why consistent hashing balances KEYS but not LOAD, and three
fixes, measured.

A distributed cache spreads keys over shards with a hash ring (see ../partitioning/). With
Zipf traffic one key can carry several percent of ALL requests, and a single key lives on a
single shard: that shard saturates (CPU, NIC, or a single-threaded Redis core) while the rest
idle. Adding shards does not help - the hot key still lands on one of them.

  baseline         ring with virtual nodes; every request goes to the key's shard
  l1_local         each app server keeps a tiny in-process LRU with a short TTL in front of the
                   distributed cache: a hot key costs each app server ~1 fetch per TTL
  replicate_hot    the top-k keys are stored as r copies (key#0..key#r-1) on different shards;
                   a read picks a random copy (writes must update all r: the price)

Run:
    python caching/hot_keys.py            shard load imbalance for each scheme
"""
from __future__ import annotations

import bisect
import hashlib
import random
from collections import Counter

from policies import LRU
from workloads import ZipfSampler


def h64(s: str) -> int:
    return int.from_bytes(hashlib.md5(s.encode()).digest()[:8], "big")


class Ring:
    """Consistent hashing with `vnodes` points per shard (the minimal version; the full
    treatment with movement math lives in ../partitioning/)."""

    def __init__(self, shards: int, vnodes: int = 100):
        pts = sorted((h64(f"shard-{s}-vn-{v}"), s) for s in range(shards) for v in range(vnodes))
        self.points = [p for p, _ in pts]
        self.owner = [s for _, s in pts]
        self.shards = shards

    def shard(self, key) -> int:
        i = bisect.bisect(self.points, h64(str(key)))
        return self.owner[i % len(self.points)]


class TTLLRU:
    """An in-process L1: LRU of `capacity` entries that also expire after `ttl` seconds."""

    def __init__(self, capacity: int, ttl: float):
        self.lru, self.ttl, self.expiry = LRU(capacity), ttl, {}

    def get_or_fetch(self, key, now) -> bool:
        """True if served locally; False if it had to go to the distributed cache."""
        if key in self.lru and self.expiry.get(key, -1.0) > now:
            self.lru.access(key)
            return True
        self.lru.access(key)
        self.expiry[key] = now + self.ttl
        if len(self.expiry) > 4 * self.lru.capacity:
            self.expiry = {k: v for k, v in self.expiry.items() if k in self.lru}
        return False


def shard_loads(scheme: str, n_keys=100_000, alpha=1.1, requests=200_000, qps=100_000.0,
                shards=16, app_servers=50, l1_size=100, l1_ttl=1.0, hot_k=10, copies=8,
                seed=0) -> dict:
    rng = random.Random(seed)
    sampler = ZipfSampler(n_keys, alpha, random.Random(seed + 1))
    ring = Ring(shards)
    loads = [0] * shards
    per_key = Counter()
    l1s = [TTLLRU(l1_size, l1_ttl) for _ in range(app_servers)] if scheme == "l1_local" else []
    hot = set(range(hot_k)) if scheme == "replicate_hot" else set()
    absorbed = 0
    for i in range(requests):
        key = sampler.draw()
        now = i / qps
        if scheme == "l1_local" and l1s[rng.randrange(app_servers)].get_or_fetch(key, now):
            absorbed += 1
            continue
        target = f"{key}#{rng.randrange(copies)}" if key in hot else key
        s = ring.shard(target)
        loads[s] += 1
        per_key[(s, key)] += 1
    mean = sum(loads) / shards
    duration = requests / qps
    top_shard = max(range(shards), key=lambda s: loads[s])
    top_key_share = max(c for (s, _), c in per_key.items() if s == top_shard) / loads[top_shard]
    return {"scheme": scheme, "loads": loads, "max_over_mean": max(loads) / mean,
            "max_shard_qps": max(loads) / duration, "mean_shard_qps": mean / duration,
            "absorbed": absorbed / requests, "top_key_share_of_hot_shard": top_key_share,
            "p_top_key": per_key_total(per_key, 0) / requests}


def per_key_total(per_key, key) -> int:
    return sum(c for (_, k), c in per_key.items() if k == key)


def key_balance(n_keys=100_000, shards=16) -> float:
    """Max/mean number of KEYS per shard: consistent hashing does balance this well."""
    ring = Ring(shards)
    counts = Counter(ring.shard(k) for k in range(n_keys))
    return max(counts.values()) / (n_keys / shards)


def main():
    print("16 shards, 100 vnodes each, 100,000 keys, Zipf 1.1, 200,000 requests at 100k QPS\n")
    print(f"  keys per shard, max/mean: {key_balance():.2f}  (the ring balances keys...)")
    for scheme in ("baseline", "l1_local", "replicate_hot"):
        r = shard_loads(scheme)
        print(f"  {scheme:14s} load max/mean {r['max_over_mean']:5.2f}   "
              f"hottest shard {r['max_shard_qps']:7,.0f} QPS (mean {r['mean_shard_qps']:6,.0f})   "
              f"absorbed by L1 {r['absorbed']:6.1%}   hottest shard's top key = "
              f"{r['top_key_share_of_hot_shard']:5.1%} of its load")
    print("\n(...but not load: key 0 alone is ~{:.0%} of all requests.)".format(
        shard_loads("baseline", requests=20_000)["p_top_key"]))


if __name__ == "__main__":
    main()
