"""
Eviction policies, built from scratch: FIFO, LRU, CLOCK, LFU, ARC, W-TinyLFU, S3-FIFO and
Belady's offline optimum.

A cache of capacity C holds at most C keys. On every access it answers "hit or miss"; on a
miss it fetches the object and must decide (a) whether to keep it at all (admission) and
(b) which resident key to throw out to make room (eviction). Every policy here is a different
answer to "which key is least likely to be needed soon?":

  FIFO       the oldest inserted key                 (ignores reuse entirely)
  LRU        the least recently used key             (recency; hashmap + doubly linked list)
  CLOCK      LRU approximated with one bit per slot  (what OS page caches use)
  LFU        the least frequently used key           (frequency; O(1) frequency buckets)
  ARC        adapts the split between "seen once" and "seen twice" using ghost lists
  W-TinyLFU  small LRU window + frequency-based admission (count-min sketch) + segmented LRU
  S3-FIFO    three FIFO queues: most new keys are evicted quickly ("quick demotion")
  Belady     evicts the key used farthest in the future (needs the future: an upper bound)

Every online policy has the same interface: access(key) -> bool (True on a hit), len(cache),
`key in cache`, and keys(). All operations are O(1) amortized (Belady is O(log n)).

Run:
    python caching/policies.py            a tiny demo trace through every policy
"""
from __future__ import annotations

import heapq
import zlib
from collections import OrderedDict, deque


class Cache:
    """Common interface. Subclasses implement access(); resident keys live in self.index."""

    name = "base"

    def __init__(self, capacity: int):
        if capacity < 1:
            raise ValueError("capacity must be >= 1")
        self.capacity = capacity
        self.index = {}

    def access(self, key) -> bool:
        raise NotImplementedError

    def __contains__(self, key) -> bool:
        return key in self.index

    def __len__(self) -> int:
        return len(self.index)

    def keys(self) -> set:
        return set(self.index)


# ---------------------------------------------------------------------------------------------
# FIFO
# ---------------------------------------------------------------------------------------------

class FIFO(Cache):
    """Evict in insertion order. A hit changes nothing."""

    name = "FIFO"

    def __init__(self, capacity):
        super().__init__(capacity)
        self.queue = deque()

    def access(self, key):
        if key in self.index:
            return True
        if len(self.index) >= self.capacity:
            del self.index[self.queue.popleft()]
        self.queue.append(key)
        self.index[key] = True
        return False


# ---------------------------------------------------------------------------------------------
# LRU: hashmap + doubly linked list
# ---------------------------------------------------------------------------------------------

class _Node:
    __slots__ = ("key", "prev", "next")

    def __init__(self, key=None):
        self.key = key
        self.prev = self.next = None


class LRU(Cache):
    """The classic O(1) LRU: a dict maps key -> list node; the list is ordered by recency.

    head <-> [most recent] <-> ... <-> [least recent] <-> tail     (head/tail are sentinels)

    A hit unlinks the node and relinks it after head (6 pointer writes). A miss evicts
    tail.prev. No step depends on the cache size: that is the whole trick.
    """

    name = "LRU"

    def __init__(self, capacity):
        super().__init__(capacity)
        self.head, self.tail = _Node(), _Node()
        self.head.next, self.tail.prev = self.tail, self.head

    def _unlink(self, node):
        node.prev.next, node.next.prev = node.next, node.prev

    def _push_front(self, node):
        node.prev, node.next = self.head, self.head.next
        self.head.next.prev = node
        self.head.next = node

    def access(self, key):
        """Access `key`; return True on a hit. Hit: unlink its node and relink after head, O(1).
        Miss: if full, evict tail.prev (the least recent) from list and index; insert at head.
        Keeps self.index exact (key -> node) and the list in recency order (see order()).
        README section 5; graded by cache_check "LRU == naive reference", "LRU linked list
        order == recency order", the LRU invariant line and the Mattson/stack lines of 4."""
        node = self.index.get(key)
        if node is not None:            # hit: unlink and relink at the head, O(1)
            self._unlink(node)
            self._push_front(node)
            return True
        if len(self.index) >= self.capacity:
            victim = self.tail.prev      # the least recently used key
            self._unlink(victim)
            del self.index[victim.key]
        node = _Node(key)
        self._push_front(node)
        self.index[key] = node
        return False

    def order(self) -> list:
        """Keys from most to least recently used (for the visual and the check)."""
        out, node = [], self.head.next
        while node is not self.tail:
            out.append(node.key)
            node = node.next
        return out


# ---------------------------------------------------------------------------------------------
# CLOCK (second chance)
# ---------------------------------------------------------------------------------------------

class CLOCK(Cache):
    """LRU approximated with one reference bit per slot and a rotating hand.

    A hit only sets the slot's bit (no list surgery, no lock on the hot path). To evict, the
    hand sweeps: a slot with bit 1 gets a second chance (bit -> 0), the first slot with bit 0
    is the victim. Operating-system page caches and many database buffer pools use variants.
    """

    name = "CLOCK"

    def __init__(self, capacity):
        super().__init__(capacity)
        self.slots = [None] * capacity
        self.ref = [0] * capacity
        self.hand = 0

    def access(self, key):
        slot = self.index.get(key)
        if slot is not None:
            self.ref[slot] = 1
            return True
        if len(self.index) < self.capacity:
            slot = len(self.index)
        else:
            while self.ref[self.hand]:
                self.ref[self.hand] = 0
                self.hand = (self.hand + 1) % self.capacity
            slot = self.hand
            del self.index[self.slots[slot]]
            self.hand = (self.hand + 1) % self.capacity
        self.slots[slot], self.ref[slot] = key, 0
        self.index[key] = slot
        return False


# ---------------------------------------------------------------------------------------------
# LFU in O(1): frequency buckets (Shah, Mitra & Matani 2010)
# ---------------------------------------------------------------------------------------------

class LFU(Cache):
    """Evict the least frequently used key; ties broken by least recently used.

    buckets[f] is an OrderedDict of the keys used exactly f times, in recency order, and
    min_freq is the smallest non-empty f. A hit moves a key from bucket f to f + 1; a miss
    evicts the oldest key of bucket min_freq and resets min_freq to 1. All O(1).
    (Frequencies count accesses since the key was last inserted: "in-cache LFU".)
    """

    name = "LFU"

    def __init__(self, capacity):
        super().__init__(capacity)
        self.buckets = {}
        self.min_freq = 0

    def _bump(self, key):
        f = self.index[key]
        bucket = self.buckets[f]
        del bucket[key]
        if not bucket:
            del self.buckets[f]
            if self.min_freq == f:
                self.min_freq = f + 1     # the key moved up, so the minimum moved up with it
        self.index[key] = f + 1
        self.buckets.setdefault(f + 1, OrderedDict())[key] = True

    def access(self, key):
        """Access `key`; return True on a hit. Hit: _bump it from bucket f to f + 1. Miss: if
        full, evict the OLDEST key of buckets[min_freq] (LRU tie-break), drop empty buckets;
        insert with count 1 and set min_freq = 1. Every step O(1); self.index maps key -> count.
        README section 5; graded by cache_check "LFU == naive reference" and the LFU
        "hit <=> resident, size <= capacity" invariant line."""
        if key in self.index:
            self._bump(key)
            return True
        if len(self.index) >= self.capacity:
            bucket = self.buckets[self.min_freq]
            victim, _ = bucket.popitem(last=False)
            if not bucket:
                del self.buckets[self.min_freq]
            del self.index[victim]
        self.index[key] = 1
        self.buckets.setdefault(1, OrderedDict())[key] = True
        self.min_freq = 1
        return False


# ---------------------------------------------------------------------------------------------
# ARC: Adaptive Replacement Cache (Megiddo & Modha, FAST 2003)
# ---------------------------------------------------------------------------------------------

class ARC(Cache):
    """Two LRU lists of resident keys and two 'ghost' lists of recently evicted keys:

      T1  seen once recently           B1  ghosts evicted from T1
      T2  seen at least twice          B2  ghosts evicted from T2

    The target size p of T1 adapts: a hit in ghost B1 means "T1 was too small" (p grows); a
    hit in B2 means "T2 was too small" (p shrinks). A one-time scan only ever touches T1, so
    it cannot flush the frequently used keys in T2: scan resistance for free.
    """

    name = "ARC"

    def __init__(self, capacity):
        super().__init__(capacity)
        self.t1, self.t2 = OrderedDict(), OrderedDict()
        self.b1, self.b2 = OrderedDict(), OrderedDict()
        self.p = 0.0

    def _replace(self, in_b2: bool):
        c1 = len(self.t1)
        if (self.t1 and (c1 > self.p or (in_b2 and c1 == self.p))) or not self.t2:
            old, _ = self.t1.popitem(last=False)
            self.b1[old] = True
        else:
            old, _ = self.t2.popitem(last=False)
            self.b2[old] = True
        del self.index[old]

    def _to_t2(self, key):
        self.t2[key] = True
        self.index[key] = 2

    def access(self, key):
        """Access `key`; return True on a hit (key in T1 or T2). Megiddo & Modha FAST'03 Fig. 4:
        T1 hit -> move to T2 MRU; T2 hit -> T2 MRU; ghost hit in B1 grows p by max(|B2|/|B1|, 1),
        in B2 shrinks it by max(|B1|/|B2|, 1), then REPLACE and insert into T2 (a miss); a
        brand-new key trims L1 = T1+B1 to < c and L1+L2 to < 2c before entering T1. Keeps
        |T1|+|T2| <= c and self.index (resident keys only) exact. README section 6; graded by
        cache_check "ARC ... ARC list bounds", the scan-pollution line and Belady >= ARC."""
        c = self.capacity
        if key in self.t1:
            del self.t1[key]
            self._to_t2(key)
            return True
        if key in self.t2:
            self.t2.move_to_end(key)
            return True
        if key in self.b1:
            self.p = min(float(c), self.p + max(len(self.b2) / len(self.b1), 1.0))
            self._replace(False)
            del self.b1[key]
            self._to_t2(key)
            return False
        if key in self.b2:
            self.p = max(0.0, self.p - max(len(self.b1) / len(self.b2), 1.0))
            self._replace(True)
            del self.b2[key]
            self._to_t2(key)
            return False
        l1 = len(self.t1) + len(self.b1)
        total = l1 + len(self.t2) + len(self.b2)
        if l1 >= c:
            if len(self.t1) < c:
                self.b1.popitem(last=False)
                self._replace(False)
            else:
                old, _ = self.t1.popitem(last=False)
                del self.index[old]
        elif total >= c:
            if total >= 2 * c:
                self.b2.popitem(last=False)
            if len(self.t1) + len(self.t2) >= c:
                self._replace(False)
        self.t1[key] = True
        self.index[key] = 1
        return False


# ---------------------------------------------------------------------------------------------
# W-TinyLFU (Einziger, Friedman & Manes, ACM TOS 2017): the policy inside Caffeine
# ---------------------------------------------------------------------------------------------

def key_hash(key) -> int:
    """Deterministic 32-bit hash (Python's str hash is randomized per process)."""
    if isinstance(key, int):
        return (key * 2654435761) & 0xFFFFFFFF
    return zlib.crc32(repr(key).encode())


class CountMinSketch:
    """Approximate frequency counts in a few KB: `depth` rows of `width` small counters.

    add(): increment one counter per row. estimate(): the minimum over the rows. Collisions
    can only add, so estimate >= true count, and with width w the overestimate is at most
    about (e / w) * N with high probability. Counters saturate at `cap` (4-bit in Caffeine)
    and every `sample_size` additions all counters are halved: old popularity decays, so the
    sketch tracks a sliding notion of frequency ("aging").
    """

    SEEDS = (0x9E3779B1, 0x85EBCA77, 0xC2B2AE3D, 0x27D4EB2F, 0x165667B1, 0xD3A2646C)

    def __init__(self, width: int, depth: int = 4, cap: int = 15, sample_size: int = 0):
        self.width, self.depth, self.cap = width, depth, cap
        self.rows = [[0] * width for _ in range(depth)]
        self.sample_size = sample_size
        self.additions = 0
        self.resets = 0

    def _cols(self, key):
        h = key_hash(key)
        cols = []
        for s in self.SEEDS[:self.depth]:
            x = ((h ^ s) * 0x01000193) & 0xFFFFFFFF
            x ^= x >> 15
            cols.append(x % self.width)
        return cols

    def add(self, key):
        for row, col in zip(self.rows, self._cols(key)):
            if row[col] < self.cap:
                row[col] += 1
        self.additions += 1
        if self.sample_size and self.additions >= self.sample_size:
            self.reset()

    def estimate(self, key) -> int:
        return min(row[col] for row, col in zip(self.rows, self._cols(key)))

    def reset(self):
        for row in self.rows:
            for i in range(self.width):
                row[i] >>= 1
        self.additions //= 2
        self.resets += 1


class WTinyLFU(Cache):
    """Window LRU (1%) -> admission filter -> segmented LRU main (probation 20% + protected 80%).

    Every access is counted in a count-min sketch. A new key enters the small window LRU. The
    key the window pushes out is a *candidate*: it only enters the main cache if the sketch
    says it is more popular than the main cache's own victim (the LRU of probation).
    One-hit wonders and scans therefore never displace popular keys. A hit in probation
    promotes the key to protected; protected overflow is demoted back to probation.
    """

    name = "W-TinyLFU"

    def __init__(self, capacity, window_frac: float = 0.01):
        super().__init__(capacity)
        self.window_cap = max(1, int(capacity * window_frac))
        self.main_cap = capacity - self.window_cap
        self.protected_cap = int(self.main_cap * 0.8)
        self.window, self.probation, self.protected = OrderedDict(), OrderedDict(), OrderedDict()
        width = 1
        while width < 4 * max(capacity, 16):
            width *= 2
        self.sketch = CountMinSketch(width, sample_size=10 * max(capacity, 16))
        self.admitted = self.rejected = 0

    def access(self, key):
        self.sketch.add(key)
        where = self.index.get(key)
        if where is not None:
            if where == "w":
                self.window.move_to_end(key)
            elif where == "prob":
                del self.probation[key]
                self.protected[key] = True
                self.index[key] = "prot"
                if len(self.protected) > self.protected_cap:
                    demoted, _ = self.protected.popitem(last=False)
                    self.probation[demoted] = True
                    self.index[demoted] = "prob"
            else:
                self.protected.move_to_end(key)
            return True
        self.window[key] = True
        self.index[key] = "w"
        if len(self.window) > self.window_cap:
            candidate, _ = self.window.popitem(last=False)
            del self.index[candidate]
            self._admit(candidate)
        return False

    def _admit(self, candidate):
        if self.main_cap == 0:
            return
        if len(self.probation) + len(self.protected) < self.main_cap:
            self.probation[candidate] = True
            self.index[candidate] = "prob"
            return
        source = self.probation if self.probation else self.protected
        victim = next(iter(source))
        if self.sketch.estimate(candidate) > self.sketch.estimate(victim):
            del source[victim]            # the newcomer has earned its place
            del self.index[victim]
            self.probation[candidate] = True
            self.index[candidate] = "prob"
            self.admitted += 1
        else:
            self.rejected += 1            # one-hit wonder: dropped, main untouched


# ---------------------------------------------------------------------------------------------
# S3-FIFO (Yang et al., SOSP 2023)
# ---------------------------------------------------------------------------------------------

class S3FIFO(Cache):
    """Three FIFO queues: small S (10%), main M (90%) and ghost G (keys only, as many as M).

    New keys go to S with a 2-bit counter at 0; every hit bumps it (capped at 3), no list is
    reordered. When S needs room its oldest key leaves: to M if it was hit at least
    `promote_hits` times while in S (the paper's rule is 2, "hit twice while in S"), otherwise
    to G as a ghost (key without data). A miss on a ghost goes straight to M. M is a FIFO with
    "lazy promotion": a key with counter > 0 at the head is re-inserted with counter - 1 instead
    of being evicted (CLOCK-like). Most one-hit wonders die in S after a short stay ("quick
    demotion"). `promote_hits=1` is the more permissive variant some descriptions use.
    """

    name = "S3-FIFO"

    def __init__(self, capacity, small_frac: float = 0.1, promote_hits: int = 2):
        super().__init__(capacity)
        assert 1 <= promote_hits <= 3, "the 2-bit counter saturates at 3"
        self.small_cap = max(1, int(capacity * small_frac))
        self.main_cap = capacity - self.small_cap
        self.promote_hits = promote_hits
        self.small, self.main, self.ghost = deque(), deque(), OrderedDict()
        self.freq = {}

    def access(self, key):
        """Access `key`; return True on a hit. Hit: freq = min(freq + 1, 3), nothing moves.
        Miss: _evict() until there is room; a key found in the ghost queue G goes straight to
        main M, any other new key to small S; freq starts at 0. Keeps len(index) <= capacity
        and index[key] in {"S", "M"} for residents. README section 6 (Yang et al., SOSP 2023);
        graded by cache_check "S3-FIFO hit <=> resident, size <= capacity" and the
        scan-pollution line of section 6 (S3-FIFO > LRU + 3 points)."""
        if key in self.index:
            self.freq[key] = min(self.freq[key] + 1, 3)
            return True
        while len(self.index) >= self.capacity:
            self._evict()
        if key in self.ghost:
            del self.ghost[key]
            self.main.append(key)
            self.index[key] = "M"
        else:
            self.small.append(key)
            self.index[key] = "S"
        self.freq[key] = 0
        return False

    def _evict(self):
        if len(self.small) >= self.small_cap or not self.main:
            self._evict_small()
        else:
            self._evict_main()

    def _evict_small(self):
        while self.small:
            key = self.small.popleft()
            if self.freq[key] >= self.promote_hits:
                self.main.append(key)
                self.index[key] = "M"
                self.freq[key] = 0
                if len(self.main) > self.main_cap:
                    self._evict_main()
                    return
            else:
                del self.index[key], self.freq[key]
                self.ghost[key] = True
                if len(self.ghost) > max(self.main_cap, 1):
                    self.ghost.popitem(last=False)
                return

    def _evict_main(self):
        while self.main:
            key = self.main.popleft()
            if self.freq[key] > 0:
                self.freq[key] -= 1
                self.main.append(key)
            else:
                del self.index[key], self.freq[key]
                return


# ---------------------------------------------------------------------------------------------
# Belady's MIN (1966): the offline optimum
# ---------------------------------------------------------------------------------------------

class Belady(Cache):
    """Evict the resident key whose next use is farthest in the future (or never).

    It needs the whole trace in advance, so no real cache can run it; it is the ceiling every
    online policy is measured against. next_use[i] = index of the next access to trace[i]
    (n + i if never: unique, and larger than any real index). A max-heap of (next use, key)
    with lazy deletion finds the victim in O(log n).
    """

    name = "Belady"

    def __init__(self, capacity, trace):
        super().__init__(capacity)
        self.trace = list(trace)
        n = len(self.trace)
        self.next_use = [0] * n
        last = {}
        for i in range(n - 1, -1, -1):
            self.next_use[i] = last.get(self.trace[i], n + i)
            last[self.trace[i]] = i
        self.t = 0
        self.heap = []

    def access(self, key):
        """Access trace[self.t] (must equal `key`, else ValueError); return True on a hit.
        On a miss with a full cache, evict the resident key whose next use is farthest away:
        pop the max-heap of (-next_use, key), skipping stale entries (lazy deletion) whose
        next_use no longer matches self.index[key]. Then record key's new next use. README
        section 6; graded by cache_check section 3 ("Belady misses == exhaustive-search optimum",
        "Belady hits >= every online policy")."""
        if self.trace[self.t] != key:
            raise ValueError("Belady must be fed exactly the trace it was built with")
        nxt = self.next_use[self.t]
        self.t += 1
        hit = key in self.index
        if not hit and len(self.index) >= self.capacity:
            while True:
                neg_next, victim = heapq.heappop(self.heap)
                if self.index.get(victim) == -neg_next:
                    del self.index[victim]
                    break
        self.index[key] = nxt
        heapq.heappush(self.heap, (-nxt, key))
        return hit


ONLINE = [FIFO, LRU, CLOCK, LFU, ARC, WTinyLFU, S3FIFO]


def make(name: str, capacity: int, trace=None) -> Cache:
    """Factory by name, e.g. make("LRU", 100). Belady needs the trace."""
    if name == "Belady":
        return Belady(capacity, trace)
    for cls in ONLINE:
        if cls.name == name:
            return cls(capacity)
    raise KeyError(name)


def main():
    trace = list("ABCABDADBCEAFAGAHA")
    print("Trace:", " ".join(trace), "(capacity 3)\n")
    for cls in ONLINE + [Belady]:
        cache = cls(3, trace) if cls is Belady else cls(3)
        marks = "".join("H" if cache.access(k) else "." for k in trace)
        print(f"  {cls.name:10s} {marks}  hits {marks.count('H'):2d}/{len(trace)}"
              f"  resident {sorted(cache.keys())}")
    print("\nH = hit, . = miss. Belady (the clairvoyant optimum) bounds every other row.")


if __name__ == "__main__":
    main()
