"""
A step-by-step terminal walkthrough of caching mechanisms as they happen:

  1. LRU: the linked list after every access (hits move to the front, misses evict the tail)
  2. LFU: the frequency buckets after every access (and why a once-hot key overstays)
  3. S3-FIFO: a scan flows through the small queue and dies there, the hot keys stay in main
  4. the stale-set race: a reader and a writer interleave, the cache ends up wrong; the same
     schedule with a lease is rejected
  5. a stampede: backend calls per 50 ms around one expiry, no protection vs singleflight

Run:
    python caching/cache_visual.py              (press Enter between steps)
    python caching/cache_visual.py --no-pause
"""
from __future__ import annotations

import sys

from policies import LFU, LRU, S3FIFO
from races import run
from stampede import simulate

PAUSE = sys.stdin.isatty() and "--no-pause" not in sys.argv


def pause():
    if PAUSE:
        input("  [Enter] ")


def boxes(keys, width=3) -> str:
    if not keys:
        return "(empty)"
    return " <-> ".join(f"[{str(k):^{width}}]" for k in keys)


def lru_demo():
    print("\n1. LRU, capacity 3: dict for lookup + doubly linked list for order")
    print("   head = most recently used, tail = next victim\n")
    cache = LRU(3)
    for key in "ABCADBEA":
        before = cache.keys()
        hit = cache.access(key)
        evicted = before - cache.keys()
        note = "HIT  -> move to front" if hit else (
            f"MISS -> evict tail {evicted.pop()}" if evicted else "MISS -> insert at front")
        print(f"   access {key}: {note:24s} head {boxes(cache.order())} tail")
    pause()


def lfu_demo():
    print("\n2. LFU, capacity 3: buckets by frequency, LRU order inside a bucket")
    print("   A is hot early, then never used again: watch it survive while new keys churn\n")
    cache = LFU(3)
    for key in "AAAABCDBEF":
        before = cache.keys()
        hit = cache.access(key)
        evicted = before - cache.keys()
        buckets = "  ".join(f"f={f}: {list(b)}" for f, b in sorted(cache.buckets.items()))
        note = "HIT " if hit else ("MISS, evict " + evicted.pop() if evicted else "MISS")
        print(f"   access {key}: {note:14s} {buckets}")
    print("\n   A (frequency 4) is never touched again but can't be evicted: LFU needs aging")
    print("   (W-TinyLFU halves its counters periodically; see section 6 of the README).")
    pause()


def s3fifo_demo():
    print("\n3. S3-FIFO vs LRU, capacity 6: hot keys 1-3 (each used 3 times), then a one-time "
          "scan s1..s8, then 1-3 again\n")
    cache, lru = S3FIFO(6), LRU(6)
    trace = [1, 2, 3] * 3 + [f"s{i}" for i in range(1, 9)] + [1, 2, 3]
    for key in trace:
        hit = cache.access(key)
        lru_hit = lru.access(key)
        print(f"   access {str(key):3s} S3-FIFO {'HIT ' if hit else 'miss'}  "
              f"small {boxes(list(cache.small), 2):48s} main {boxes(list(cache.main), 2):22s}"
              f" | LRU {'HIT' if lru_hit else 'miss'}")
    print("\n   Scan keys enter 'small', are never hit again and leave as ghosts (keys only);")
    print("   1-3 were hit twice while in 'small' (the paper's promotion rule), so they moved")
    print("   to 'main' when the scan needed room, and survived it.")
    print("   LRU of the same size let the 8-key scan flush them: 3 misses at the end.")
    pause()


def race_demo():
    print("\n4. The stale-set race (cache-aside: read = get / db.read / set;"
          " write = db.write / delete)\n")
    sched = (0, 0, 1, 1, 0)          # R1 get, R1 read, W1 write, W1 delete, R1 set
    for proto, title in (("aside", "plain cache-aside"), ("lease", "with a lease token")):
        w = run(proto, 1, 1, sched)
        print(f"   {title}:")
        for i, line in enumerate(w.log, 1):
            print(f"     t{i}  {line}")
        e = w.cache_get()
        state = "empty" if e is None else e[0]
        verdict = "STALE until the TTL expires" if w.stale() else "consistent"
        print(f"     end: cache = {state}, db = {w.db_value}  -> {verdict}\n")
        pause()


def stampede_demo():
    print("5. A stampede: one key, 2,000 req/s, recompute 200 ms; backend calls per 50 ms "
          "around the expiry at t = 5 s\n")
    for strategy in ("none", "singleflight"):
        res = simulate(strategy, rate=2000, ttl=5.0, compute=0.2, duration=5.6, seed=3)
        buckets = res.calls_per_bucket(0.05, 5.6)
        print(f"   {strategy}:")
        for i in range(98, 106):
            n = buckets[i]
            print(f"     t={i * 0.05:4.2f}s {n:4d} {'#' * min(60, (n + 1) // 2)}")
        print(f"     total backend calls: {len(res.calls)}\n")
    print("   Without protection every request that arrives during the 200 ms recompute")
    print("   queries the database too (~1 + 2000 * 0.2 = 401 identical queries).")


def main():
    lru_demo()
    lfu_demo()
    s3fifo_demo()
    race_demo()
    stampede_demo()


if __name__ == "__main__":
    main()
