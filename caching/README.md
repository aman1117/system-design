# Caching: where to put it, which policy, how to keep it correct and alive

A cache is the cheapest performance win in system design and the most common source of
"it was fine until it wasn't" outages. In this folder you build the whole stack from
scratch: eight eviction policies (FIFO, LRU, CLOCK, LFU, ARC, W-TinyLFU, S3-FIFO and Belady's
clairvoyant optimum), the workloads that break them, hit-ratio curves computed three ways
(simulation, Mattson's one-pass stack algorithm, Che's closed form), a discrete-event
simulator of stampedes and avalanches with four protections, an exhaustive interleaving
explorer that *finds* the stale-set race in cache-aside and *proves* that leases and
versioned deletes fix it, a hot-key model on a consistent-hash ring, and a dollar cost model.
No Redis, no Memcached client, no library: you see every line.

> **Prerequisite:** [`../estimation/`](../estimation/) (latency numbers, Little's law, tail
> latency), [`../storage_engines/`](../storage_engines/) (the buffer pool is a cache too) and
> [`../databases/`](../databases/) (what the cache is protecting). Consistent hashing is used
> here and derived properly in [`../partitioning/`](../partitioning/); replication of cache
> nodes connects to [`../replication/`](../replication/).
>
> **Used by:** [`../interviews/25-distributed-cache.md`](../interviews/25-distributed-cache.md),
> [`../interviews/01-url-shortener.md`](../interviews/01-url-shortener.md),
> [`../interviews/05-news-feed.md`](../interviews/05-news-feed.md),
> [`../interviews/08-typeahead.md`](../interviews/08-typeahead.md),
> [`../interviews/13-proximity-service.md`](../interviews/13-proximity-service.md),
> [`../interviews/14-ticket-booking.md`](../interviews/14-ticket-booking.md),
> [`../interviews/21-leaderboard.md`](../interviews/21-leaderboard.md),
> [`../interviews/24-llm-serving-platform.md`](../interviews/24-llm-serving-platform.md),
> [`../interviews/27-instagram.md`](../interviews/27-instagram.md) and
> [`../interviews/02-rate-limiter.md`](../interviews/02-rate-limiter.md).

## Files

| File | What it teaches |
|------|-----------------|
| `policies.py` | Eviction behind one interface (`access(key) -> hit`): `FIFO`; `LRU` (dict + hand-written doubly linked list); `CLOCK`; `LFU` in O(1) with frequency buckets; `ARC` with ghost lists; `CountMinSketch` with aging; `WTinyLFU` (window + sketch admission + segmented LRU); `S3FIFO`; `Belady` (offline MIN with a lazy heap). |
| `workloads.py` | `zipf_trace`, `scan_polluted`, `shifting_hot_set`, `loop_trace`; `harmonic(n, alpha)` (exact head + integral tail), `top_k_share`, `zipf_buckets` (a billion keys in 2,000 buckets). |
| `cache_sim.py` | `hit_ratio`, `windowed_hit_ratio`, `stack_distances` + `lru_curve` (Mattson with a Fenwick tree: every LRU size in one pass), `che_lru_hit_ratio`, `sample_latencies`, the `cost_per_month` model. |
| `stampede.py` | Discrete-event TTL cache under Poisson load: `simulate` with `none`, `singleflight`, `xfetch`, `swr`; TTL `jitter`; `preload` vs cold start; the closed forms. |
| `races.py` | `explore(protocol, readers, writers)`: every interleaving of cache-aside, delete-first, set-on-write, leases and versioned tombstones; counts schedules that end stale. |
| `hot_keys.py` | Consistent-hash `Ring`, `TTLLRU` near cache, `shard_loads` for baseline / L1 / hot-key replication. |
| `cache_check.py` | 37 checks in ~11 s: O(1) policies == naive references, invariants, Belady == exhaustive optimum, Mattson, FIFO's anomaly and cache-aside's race (negative controls), Che, stampede formulas, race proofs, hot keys. |
| `cache_visual.py` | Terminal walkthrough: LRU and LFU after every access, S3-FIFO vs LRU under a scan, the stale-set race and its lease fix, a stampede in 50 ms buckets. |
| `make_figures.py` → `images/` | The nine figures below, computed from the code (~95 s; `python caching/make_figures.py stampede` redraws one). |

### Suggested order

1. Read sections 1–4 (why caches work, where they live, read/write patterns, the hit-ratio
   math). Run `python caching/workloads.py` (~1 s) to see how skewed Zipf traffic really is.
2. Run `python caching/cache_visual.py` and press Enter through parts 1–3: LRU, LFU and
   S3-FIFO evolving access by access.
3. Read sections 5–6 with `policies.py` open, top to bottom. Run `python caching/policies.py`
   (instant) for the tiny demo trace.
4. Read section 7 and run `python caching/cache_sim.py` (~30 s): hit-ratio tables for every
   policy, Che vs simulation, the value of a hit-ratio point, the cost table.
5. Run `python caching/cache_check.py` (~11 s): every claim so far, checked.
6. Read section 8, then run `python caching/races.py` (~3 s) and part 4 of the visual: the
   stale-set race found by brute force, and fixed.
7. Read sections 9–10 and run `python caching/stampede.py` (~7 s): stampedes, XFetch,
   stale-while-revalidate, avalanches.
8. Read sections 11–12 and run `python caching/hot_keys.py` (~6 s).
9. Read the case studies (13) and the principal lens (14), then answer the interview
   questions (16) out loud and do at least three exercises (17).

Run every script from the repo root. Everything is deterministic (seeded RNGs, simulated
time), standard library only except `make_figures.py` (matplotlib + NumPy).

---

## 1. Why caches work: locality, Zipf and the hit-ratio budget

**The problem.** Your database serves a point read in ~1–10 ms and tops out at a few
thousand to a few tens of thousands of reads per second per node. Your product needs
300,000 reads/s at a p99 under 20 ms. You could buy 60 database nodes, or you could notice
that most of those reads ask for the *same few* rows.

Caches work because real access patterns have **locality**:

- **Temporal locality**: a key used now is likely to be used again soon (a viral post, the
  logged-in user's profile, the config blob every request reads).
- **Spatial locality**: neighbours of a used key are likely next (the next disk page, the
  next video segment). Block caches and prefetching exploit this; key-value caches mostly
  don't.
- **Popularity skew**: independently of time, a small set of keys gets most requests.

The standard model of skew is **Zipf**: the key of popularity rank $r$ (out of $N$) is requested
with probability

```math
p(r) = \frac{r^{-\alpha}}{H(N,\alpha)}, \qquad H(N,\alpha) = \sum_{i=1}^{N} i^{-\alpha}
```

Published traces of web, CDN, key-value and database traffic usually fit $\alpha$ between
about 0.6 and 1.2. `workloads.py` computes the share of requests that the top keys receive
(this is also the best possible hit ratio of a cache that holds exactly those keys):

| $\alpha$ | top 0.1% of keys | top 1% | top 10% | the single hottest key |
|---|---|---|---|---|
| 0.6 | 5.6% | 15.2% | 39.3% | 0.40% |
| 0.8 | 17.9% | 34.0% | 59.5% | 2.19% |
| 1.0 | 42.9% | 61.9% | 81.0% | 8.27% |
| 1.2 | 70.8% | 85.2% | 94.3% | 19.64% |

*(N = 100,000 keys; `python caching/workloads.py`.)* At a billion keys the same function gives,
for $\alpha = 1.0$, 67.6% of requests to the top 0.1% (a million keys) and 78.4% to the top 1%.
Three consequences to say out loud:

1. **A cache of 1% of the data can absorb half the reads** when $\alpha \geq 1$, but only 15% at
   $\alpha = 0.6$. Measure your skew before you promise a hit ratio.
2. **The tail is long.** For $\alpha < 1$, $H(N,\alpha)$ grows like $N^{1-\alpha}$: a fixed-size cache
   gives *fewer* hits as the catalogue grows, with no code change.
3. **The head is dangerously hot.** At $\alpha = 1.2$ one key is 20% of all traffic, and one key
   lives on one shard (section 11).

![Zipf popularity](images/zipf_popularity.png)

**What to look at:** left, on log-log axes Zipf is a straight line of slope $-\alpha$; the
curves cross because they are normalized (a steeper slope concentrates more mass on the head
and starves the tail). Right, the best-case hit ratio of caching the top $k\%$ of keys, which
is $H(k,\alpha)/H(N,\alpha)$: at the dotted 1% line the four curves span 15% to 85%. For
$\alpha = 1$ the curve is a straight line on a log axis (each 10× more cache buys the same
~19 points, because $H(k,1) \approx \ln k + 0.577$): this is the *diminishing returns* every
cache sizing discussion runs into.

**When locality is absent, caching doesn't help.** Uniformly random reads over a dataset much
bigger than RAM (a full-table analytic scan, random reads of cold archival objects, a key space
under enumeration attack) give a hit ratio ≈ cache size / data size. There, the right answer is
a faster store, a better index or a batch job, not a cache.

## 2. Where caches live: the layers from the browser to the buffer pool

**The problem.** "Add a cache" is not a design. Every request crosses half a dozen places
where a copy of the answer could live, and each place has a different hit latency, capacity,
invalidation story and blast radius.

```mermaid
flowchart LR
    U["Browser / app<br/>HTTP cache, local store"] --> CDN["CDN edge<br/>(shared, per PoP)"]
    CDN --> GW["API gateway<br/>response cache"]
    GW --> APP["App server<br/>in-process L1"]
    APP --> DC["Distributed cache<br/>(Memcached / Redis cluster)"]
    DC --> DB["Database<br/>buffer pool"]
    DB --> DISK["SSD / disk"]
```

| Layer | Hit costs roughly | Invalidation | Watch out for |
|---|---|---|---|
| Client (browser, app) | no network | `Cache-Control`, ETags; you can't purge it | stale data you can't recall: version URLs |
| CDN edge | an RTT to a nearby PoP (~5–50 ms) instead of the origin | TTL, purge API | personalized responses leaking via a shared cache key |
| Gateway / reverse proxy | sub-ms, in the path | TTL | caching errors or per-user data |
| In-process (L1) | a hash lookup, ~0.1–1 µs | TTL (or pub/sub) | N copies diverge; memory × servers; GC |
| Distributed cache | one in-DC round trip, ~0.2–1 ms | delete on write, TTL, CDC | stampedes, hot shards, a new dependency |
| DB buffer pool | µs, in the DB's RAM | automatic | it's the thing you're protecting |

Two rules connect the layers:

- **Average memory access time** generalizes to any hierarchy. With hit ratios $h_1, h_2$ and
  lookup costs $t_1, t_2, t_{db}$: $T = t_1 + (1-h_1)\,(t_2 + (1-h_2)\,t_{db})$. An L1 with
  $h_1 = 0.5$ in front of an L2 with $h_2 = 0.9$ (on the L1's misses) and a 10 ms database sends
  $0.5 \times 0.1 = 5\%$ of reads to the database.
- **Each layer filters the next one's traffic, and changes its shape.** The L2 behind an L1 sees
  only the L1's misses: the head of the Zipf curve is gone, so the L2's own hit ratio *drops*
  even though the system's improves. Don't panic when an L1 rollout makes the L2 dashboard look
  worse; compare end-to-end database QPS. (The same effect makes CDN-origin "shield" caches look
  bad on paper.)

The rest of this folder is mostly about the distributed and in-process layers, but every
mechanism (eviction, TTLs, stampede protection, invalidation) appears at every layer. The CDN
layer and HTTP caching semantics are covered in [`../networking/`](../networking/).

## 3. Read and write patterns: who fills the cache, who invalidates it

**The problem.** The cache and the database are two copies of the truth with no transaction
spanning them. Every pattern below is a different answer to "who writes which copy, in what
order, and what happens if the process dies in between?"

| Pattern | Write path | If the cache dies | Risk | Use when |
|---|---|---|---|---|
| **Cache-aside** | write DB, then **delete** key; reads fill on miss | reads go to the DB (must survive it) | stale-set race (section 8) | the default |
| **Read-through** | a cache library loads on miss | depends | as aside | one place owns loading + coalescing |
| **Write-through** | write cache *and* DB synchronously | writes fail or bypass | two non-atomic writes | read-after-write must hit |
| **Write-behind** | write cache, flush to DB later | **data loss** | the cache is the truth for a while | counters, metrics with a loss window |
| **Write-around** | write DB only | n/a | as aside | written-once, rarely-read data |
| **Refresh-ahead** | a job refreshes hot keys before expiry | n/a | data up to one refresh old | known hot keys (XFetch, section 9) |

Why **delete** and not **update** on write? Because two concurrent writers can update the
database in one order and the cache in the other, leaving the cache permanently wrong. A delete
is idempotent and commutes with other deletes; the next reader refills from the database. The
explorer in `races.py` measures it: with one reader and two writers, *set-on-write* ends stale
in 68 of 210 interleavings, *delete-on-write* in 24 of 210, and *delete-on-write with leases*
in 0 (section 8). Delete has a cost too: the next read is a miss, so for a very hot key
"delete" is a mini stampede, which is why leases and coalescing (section 9) come with it.

```mermaid
sequenceDiagram
    participant A as App
    participant C as Cache
    participant D as Database
    A->>C: get user:42
    C-->>A: miss
    A->>D: SELECT ... WHERE id = 42
    D-->>A: row (version 7)
    A->>C: set user:42 = row, TTL 300 s
    Note over A,D: later, a write
    A->>D: UPDATE ... WHERE id = 42
    A->>C: delete user:42
    Note over C: the next read misses and refills
```

**Failure semantics you must state in an interview:** if the app crashes between the DB write
and the delete, the cache is stale until the TTL (so every entry has a TTL, and CDC-driven deletes
from the commit log are the robust fix, section 8); if the cache cluster is down, cache-aside
sends 100% of reads to a database sized for the misses (size for it, shed load or fail closed,
section 10); if a write-behind node dies, its unflushed writes are gone.

## 4. The hit-ratio math: latency, backend load and the value of one point

**The problem.** A dashboard says the hit ratio went from 95% to 94%. Is that noise or an
incident? To answer you need to translate hit ratio into the two things that matter: user
latency and backend load.

**Latency.** With hit latency $t_h$ and miss latency $t_m$ (the miss also paid the lookup):

```math
\bar{T} = h \cdot t_h + (1-h) \cdot t_m
```

With $t_h = 0.5$ ms and $t_m = 10.5$ ms: $h = 0.90$ gives $0.45 + 1.05 = 1.5$ ms; $h = 0.99$ gives
$0.495 + 0.105 = 0.6$ ms. The check verifies the formula against 40,000 sampled requests
(1.012 ms simulated vs 1.000 ms predicted at $h = 0.95$).

**Backend load** is what actually pages you:

```math
\text{DB QPS} = Q \cdot (1 - h)
```

The database sees the **miss ratio**, so equal steps in hit ratio are *not* equal steps in load:

| hit ratio | DB QPS at 100,000 req/s | mean latency | simulated p50 | simulated p99 |
|---|---|---|---|---|
| 80% | 20,000 | 2.50 ms | 0.52 ms | 20.29 ms |
| 90% | 10,000 | 1.50 ms | 0.47 ms | 17.64 ms |
| 95% | 5,000 | 1.00 ms | 0.46 ms | 13.41 ms |
| 99% | 1,000 | 0.60 ms | 0.44 ms | 2.23 ms |
| 99.5% | 500 | 0.55 ms | 0.44 ms | 1.66 ms |

*(`python caching/cache_sim.py`; hit and miss latencies lognormal around 0.5 ms and +10 ms.)*
So "the value of a hit-ratio point" depends on where you are: 90% → 91% removes 10% of the
database load; 99% → 99.1% also removes 10%; 99% → 99.5% halves it. A drop from 99% to 98%
**doubles** database QPS. That is an incident, even though "it's only one point".

![Latency vs hit ratio](images/latency_vs_hit_ratio.png)

**What to look at:** left, the x-axis is the *miss* ratio on a log scale. The p99 (green) stays
around 10–25 ms until the miss ratio drops below 1%, then falls off a cliff to ~2 ms: as long as
more than 1% of requests miss, the 99th percentile request *is* a miss. The mean and p50 barely
move. If your SLO is on p99, a cache that improves the hit ratio from 90% to 98% buys you almost
nothing on that SLO; going below a 1% miss rate buys everything. Right, database QPS falls by
10× for each "nine" of hit ratio (10,000/s at 90%, 1,000/s at 99%, 100/s at 99.9%).

**Write ratio matters too.** With delete-on-write, every write turns the next read into a miss.
If a key is read $R$ times and written $W$ times per unit time ($W < R$, writes spread between
reads), $W$ of its reads miss, so its hit ratio is capped at $1 - W/R$ *whatever the cache size*
(one write per ten reads caps it at 90%). Twitter's 2020 study of its production cache clusters (case study in section 13)
found write-heavy clusters to be far more common than the classic read-mostly assumption, which
caps their hit ratio regardless of the eviction policy.


## 5. Eviction I: FIFO, LRU, CLOCK and LFU in O(1)

**The problem.** The cache is full and a new key arrives: which resident key goes? The ideal
answer, "the one used farthest in the future" (Belady, section 6), needs the future, so every
policy is a predictor built from recency, frequency or both, deciding in O(1) under concurrency
with a few bytes of metadata per key.

**FIFO** evicts in insertion order and ignores hits entirely. It is the cheapest policy (a hit
touches nothing) and the baseline every other one is measured against.

**LRU** evicts the least recently used key. The textbook O(1) structure is a hash map from key
to a node of a doubly linked list ordered by recency. From `policies.py`:

```python
    def access(self, key):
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
```

The sentinels `head` and `tail` remove every special case. Cost per entry: two pointers plus the
map slot, ~50–100 bytes per key in C (much more in Python). The hidden cost is **concurrency**:
every *hit* rewrites the list, so a multi-threaded LRU needs a lock (or a striped/sharded design)
on the read path. That is why production systems approximate it: memcached bumps an item in its
LRU at most once per 60 seconds and uses a segmented LRU with background maintenance; Redis
samples a handful of keys (`maxmemory-samples`, default 5) and evicts the least recently used of
the sample.

**CLOCK** approximates LRU with one bit per slot: a hit only sets `ref[slot] = 1` (no lock, no
pointer surgery); on a miss the hand sweeps, clearing set bits (a second chance) and evicting the
first slot whose bit is clear. The check proves it equivalent to "second-chance FIFO" on 150
random traces, and below it lands within 1–2 points of LRU (slightly above on Zipf). Page caches
and database buffer pools use CLOCK variants for this reason: LRU quality at FIFO cost.

**LFU** evicts the least *frequently* used key. The O(1) version (Shah, Mitra & Matani, 2010)
keeps one ordered bucket per frequency and the minimum non-empty frequency:

```python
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
```

A new key always enters bucket 1, so after a miss `min_freq = 1`, which is why no search is ever
needed. Under a *stationary* Zipf workload LFU is excellent: frequency is exactly the popularity
signal. It has two classic failure modes, both visible in this folder:

- **Stale popularity**: yesterday's hot key keeps its huge count and is never evicted (part 2 of
  `cache_visual.py`); on the shifting-hot-set trace LFU scores 45.4% vs LRU's 58.5%. Fix: **aging**
  (halve all counts periodically as W-TinyLFU does, or decay them with time as Redis LFU does).
- **New keys can't compete**: a newcomer starts at 1 and is the first victim. Fix: decide
  admission on an *estimated* frequency that includes history from before it was cached (TinyLFU).

The check compares the four O(1) implementations with naive O(n) references (lists, timestamps,
`min()` over the whole cache) on 150 random traces each: identical hit/miss sequences and
identical resident sets at every step.

## 6. Eviction II: ARC, W-TinyLFU, S3-FIFO and Belady's ceiling

**The problem.** LRU is flushed by one large scan (a backup, a crawler) and by loops slightly
larger than the cache; LFU fails when popularity shifts. Modern policies combine both signals and
cheaply reject "one-hit wonders" (keys requested once, a large share of keys in most traces).

**ARC** (Megiddo & Modha, FAST 2003) keeps two LRU lists of resident keys, `T1` (seen once
recently) and `T2` (seen at least twice), plus two **ghost** lists `B1`, `B2` of recently evicted
keys (keys only). The target size `p` of `T1` adapts: a hit in ghost `B1` means T1 was too
small (`p` grows), a hit in `B2` means T2 was too small (`p` shrinks). A scan only ever enters
`T1`; the frequently used keys sit in `T2` and survive. The check
verifies ARC's invariants on 24,000 random accesses ($|T_1|+|T_2| \le c$, $|T_1|+|B_1| \le c$,
total $\le 2c$, $0 \le p \le c$). ARC was patented by IBM, which historically kept it out of some
open-source projects (PostgreSQL 8.0 shipped ARC, swapped it for 2Q in 8.0.2 over the patent,
and moved to a CLOCK sweep in 8.1 to cut lock contention); ZFS's ARC is the best-known deployment.

**W-TinyLFU** (Einziger, Friedman & Manes, ACM TOS 2017; the policy inside Java's Caffeine
library) splits the cache into a 1% **window LRU** and a 99% **main segmented LRU** (20%
probation + 80% protected), and puts an **admission filter** between them. Every access is
counted in a count-min sketch (4-bit counters, halved every $10 \times$ capacity accesses). A key
pushed out of the window is admitted to main only if it is more popular than main's victim:

```python
    def _admit(self, candidate):
        ...
        source = self.probation if self.probation else self.protected
        victim = next(iter(source))
        if self.sketch.estimate(candidate) > self.sketch.estimate(victim):
            del source[victim]            # the newcomer has earned its place
            ...
        else:
            self.rejected += 1            # one-hit wonder: dropped, main untouched
```

The sketch costs a few bytes per cached key instead of a counter per *ever-seen* key, and the
halving gives aging for free. The check confirms the sketch's two properties on 20,000 Zipf
events: it never undercounts (0 of 2,361 keys), and every key is within the $\frac{e}{w}N$
error bound (100.0%; the bound is 212 counts for $w = 256$).

**S3-FIFO** (Yang et al., SOSP 2023) uses only FIFO queues: small S (10%), main M (90%) and a
ghost G (keys only, as many as M holds). Every key has a 2-bit counter (capped at 3) that a hit
bumps. New keys enter S; when S needs room its oldest key moves to M if it was **hit twice** while
in S, otherwise it is evicted and remembered in G; a miss found in G goes straight to M; M is a
FIFO that re-inserts a key whose counter is positive, decrementing it (*lazy promotion*). The
insight is **quick demotion**: most newcomers are one-hit wonders, so evict them early; and a hit
only bumps a counter, so reads need no lock. `S3FIFO(promote_hits=2)` follows the authors'
description; `promote_hits=1` is the more permissive variant some write-ups describe, and on these
traces it differs by under a point except on the loop, where it scores 75.1% instead of 82.1%.
Part 3 of `cache_visual.py` shows an 8-key scan dying in S while keys 1–3, each used three times,
survive in M; an LRU of the same size loses all three.

**Belady's MIN** (1966) evicts the key used farthest in the future. No real cache can run it,
but it is the **ceiling**: the check proves it optimal by exhaustive search on 200 small traces
and never beaten by the seven online policies on 40 larger ones. The gap to Belady is the most a
smarter policy could still win; beyond it you need memory.

Results from `python caching/cache_sim.py` (10,000 keys, 60,000 requests, hit ratio over the
warm second half; the full tables have seven sizes per $\alpha$):

| Workload, cache size | FIFO | LRU | CLOCK | LFU | ARC | W-TinyLFU | S3-FIFO | Belady |
|---|---|---|---|---|---|---|---|---|
| Zipf 0.8, C = 100 (1%) | 13.3% | 15.5% | 16.5% | 26.1% | 26.3% | 27.3% | 27.2% | 36.9% |
| Zipf 1.0, C = 100 (1%) | 34.4% | 39.1% | 40.5% | 49.9% | 49.6% | 50.5% | 50.8% | 58.3% |
| Zipf 1.2, C = 100 (1%) | 60.4% | 65.6% | 66.8% | 73.2% | 72.3% | 72.9% | 72.9% | 78.0% |
| Zipf 1.0, C = 2,000 (20%) | 72.5% | 76.6% | 77.4% | 79.9% | 79.3% | 80.5% | 79.8% | 87.8% |
| Scan-polluted Zipf 1.0, C = 500 | 34.5% | 36.2% | 36.4% | 44.5% | 44.8% | 44.5% | 44.8% | 50.0% |
| Loop over 1,100 keys, C = 1,000 | 0.0% | 0.0% | 0.0% | 0.0% | 0.0% | 86.5% | 82.1% | 90.9% |
| Shifting hot set (4 phases), C = 500 | 54.0% | 58.5% | 59.5% | 45.4% | 63.0% | 60.7% | 62.1% | 73.1% |

![Hit ratio vs cache size](images/hit_ratio_curves.png)

**What to look at:** two clusters. The recency-only policies (FIFO, LRU, CLOCK) sit together at
the bottom; the frequency-aware ones (LFU, ARC, W-TinyLFU, S3-FIFO) sit together up to ~14 points
higher; Belady (dashed) is another 3–14 points above them. The gap is widest for small caches
and low skew: at $\alpha = 0.8$ and 0.1% of keys, LRU gets 2.9% and W-TinyLFU 10.5%, a 3.6×
difference in hits. At 20% of the keys and $\alpha = 1.2$ every online policy is within 4 points: with
enough memory and enough skew, the policy matters much less than the size. In hit-ratio terms
the gap looks small; in miss terms (what the database sees) 76.6% → 80.5% is 23.4% → 19.5% misses,
17% less database load for zero extra RAM.

![Scan, loop and shifting popularity](images/scan_and_shift.png)

**What to look at:** left, the scan-polluted trace (a 1,000-key one-time scan every 2,000
requests) costs LRU ~8 points against the scan-resistant policies. The loop of 1,100 keys in a
1,000-entry cache is LRU's worst case: each key is evicted just before it is needed, so every
recency-based policy (and ARC and in-cache LFU) scores exactly 0%, while W-TinyLFU's admission
filter keeps most of the loop resident (86.5%, Belady 90.9%), and S3-FIFO's ghost queue sends
returning loop keys straight to M (82.1%). Right, hit ratio per 1,500 requests
on the shifting-hot-set trace: at every phase change (dotted) all policies dip, but LFU (brown)
never recovers, because the previous phases' winners hold counts the new hot keys can't beat;
it ends ~25 points below the others. ARC and S3-FIFO adapt fastest here; W-TinyLFU recovers once
its sketch halves.

**How to choose, in practice:** LRU (or CLOCK) for small caches with recency-driven traffic;
W-TinyLFU or S3-FIFO when you control the cache library and want the best general-purpose hit
ratio; LFU only with aging. On many cores the hit path matters as much as the hit ratio: LRU and
ARC rewrite shared lists on every hit, CLOCK and S3-FIFO only set a bit or bump a counter.

**When not to bother:** if the working set fits with room to spare, every policy gives ~100%;
spend the effort on TTLs and invalidation. With mostly short TTLs, expiration rather than eviction
decides what leaves (the observation behind Twitter's Segcache).

## 7. Sizing: working sets, hit-ratio curves, Mattson and Che

**The problem.** "How much memory does the cache need?" The honest answer is a **hit-ratio
curve** for your workload and policy plus a target miss rate. Three ways to get it: **(1)
simulate each size** (`hit_ratio(name, capacity, trace)`, one replay per size), or:

**2. Mattson's stack algorithm (1970): all LRU sizes in one pass.** LRU has the **inclusion
property**: at every moment an LRU of size $C$ holds a subset of what an LRU of size $C+1$
holds (the check verifies it at every step of 40 traces for $C = 1..15$). So each access has a
**stack distance** $d$ (its depth in the recency stack, i.e. the number of distinct keys touched
since its previous access, plus one), and an LRU of size $C$ hits exactly when $d \le C$. One
pass computes all the distances, and the whole curve is their CDF. `stack_distances` uses a
Fenwick tree over "position of each key's latest access" to count distinct keys in between in
O(log n):

```python
        prev = last.get(key)
        if prev is None:
            out.append(None)                                      # cold miss
        else:
            out.append(tree.prefix(i) - tree.prefix(prev + 1) + 1)  # distinct keys since prev
            tree.add(prev, -1)
        tree.add(i, 1)
```

The check confirms the one-pass curve equals six separate simulations exactly (e.g. $C = 100$:
38.9%, $C = 1{,}000$: 80.9% on a Zipf 0.9 trace). Production systems use sampled versions of
this idea (SHARDS-style spatial sampling) to compute live miss-ratio curves per tenant.

**Not every policy is a stack algorithm.** FIFO isn't, and the check's negative control
reproduces **Belady's anomaly** on the classic trace `1 2 3 4 1 2 5 1 2 3 4 5`: FIFO with 3
frames has 9 misses, with 4 frames **10**; LRU goes 10 → 8. More memory, more misses. For
non-stack policies you must simulate each size.

**3. Che's approximation: a formula, no trace.** Under independent requests, LRU behaves as if
every key stayed exactly $T$ seconds (requests) after its last access, where the
**characteristic time** $T$ fills the cache:

```math
\sum_{i=1}^{N} \left(1 - e^{-p_i T}\right) = C, \qquad h_{\text{LRU}} = \sum_{i=1}^{N} p_i \left(1 - e^{-p_i T}\right)
```

`che_lru_hit_ratio` solves for $T$ by bisection. Against the simulated LRU (10,000 keys,
$\alpha = 0.8$, 200,000 requests) it is accurate to a fraction of a point at every size:

| Cache size | simulated LRU | Che | ideal (top-C pinned) |
|---|---|---|---|
| 10 (0.1%) | 2.83% | 2.82% | 13.15% |
| 100 (1%) | 15.63% | 15.66% | 30.00% |
| 500 (5%) | 33.25% | 33.12% | 47.56% |
| 1,000 (10%) | 43.66% | 43.67% | 57.06% |
| 2,000 (20%) | 56.87% | 56.77% | 67.98% |

With `zipf_buckets` (keys of similar popularity grouped into 2,000 log-spaced buckets) the same
formula handles a billion keys in milliseconds; the check confirms bucketing changes the answer
by 0.001%. That is how the cost model of section 12 gets LRU hit ratios for a $10^9$-object
catalogue without a $10^9$-entry trace.

![LRU, Che and the ideal](images/lru_che.png)

**What to look at:** the dots (simulated LRU, all from one Mattson pass) sit exactly on Che's
curve. The dashed green line is the frequency ideal, pinning the top $C$ keys. The vertical gap
between them is what a frequency-aware policy can win, and it is largest for small caches: at
0.1% of keys, LRU gets 2.8% and the ideal 13.2% (4.6×). At 20% the gap is 11 points. This is the
quantitative reason W-TinyLFU and friends matter most for small, in-process caches.

**The working-set view.** Denning's working set is the set of distinct keys touched in the
last $\tau$; Che's $T$ is the window whose working set fills the cache. Sizing recipe: pick the
window that matters, count its distinct keys (logs, or a HyperLogLog from
[`../probabilistic/`](../probabilistic/)), multiply by item size **plus overhead** (key, metadata,
allocator slack: tens of bytes or more per item), check the knee of the hit-ratio curve or the
cost minimum (section 12), and add headroom for growth, the lost node (N+1) and fragmentation.

## 8. TTLs, invalidation and the consistency races

**The problem.** Cache and database are updated by different processes with no shared
transaction; the interleavings that break them are rare enough to pass every test and frequent
enough to happen daily at scale.

**TTL first.** Every cached value gets a TTL, even with explicit invalidation: it is the
staleness bound when everything else fails (a crashed writer, a lost delete, a bug). Pick it from
the product ("a profile photo may be 5 minutes stale; a checkout price may not be stale at all"),
then add jitter (section 10). Sliding TTLs (reset on read) don't bound staleness.

**Invalidation strategies**, weakest to strongest: *TTL only* (stale for up to a TTL after every
write); *the app deletes after the DB write* (a crash in between loses the delete); *CDC-driven
deletes* (a daemon tails the database's commit log and issues deletes, so a crashing app can't
skip them; Facebook's mcsqueal); *versioned keys* (`user:42:v7`, `app.3f9c2.js`: never invalidate,
just stop referencing the old version); *leases or versioned sets* (the cache rejects fills that
started before the last invalidation).

**The stale-set race.** `races.py` enumerates every interleaving of readers (`get`, `db.read`,
`set`) and writers (`db.write`, `delete`) and counts the schedules that leave the cache holding a
value different from the database after everyone finished (stale until the TTL):

| Protocol | 1 reader + 1 writer | 2R + 1W | 1R + 2W | 2R + 2W |
|---|---|---|---|---|
| cache-aside, delete after write | 1 / 10 | 70 / 560 | 24 / 210 | 3,964 / 25,200 |
| delete **before** writing the DB | 6 / 10 | 340 / 560 | 144 / 210 | 18,456 / 25,200 |
| set the new value on write | 1 / 10 | 74 / 560 | 68 / 210 | 8,176 / 25,200 |
| cache-aside + **leases** | 0 / 10 | 0 / 560 | 0 / 210 | 0 / 25,200 |
| cache-aside + **versioned tombstones** | 0 / 10 | 0 / 560 | 0 / 210 | 0 / 25,200 |

Because the search is exhaustive, the zeros are proofs for those configurations, not samples.
The one bad schedule out of ten for plain cache-aside:

```mermaid
sequenceDiagram
    participant R as Reader
    participant C as Cache
    participant D as Database
    participant W as Writer
    R->>C: get k
    C-->>R: miss
    R->>D: read k
    D-->>R: v0 (old)
    Note over R: paused - GC, network, scheduling
    W->>D: write k = w1
    W->>C: delete k
    R->>C: set k = v0
    Note over C,D: cache v0, database w1 - stale until the TTL
```

"Delete first, then write" is *worse* (6 of 10): any reader that misses between the delete and the
write refills the old value. The folk fix "delayed double delete" (delete, write, sleep a bit,
delete again) narrows the window but cannot close it: the reader can always be paused longer than
the sleep.

**Leases** (Facebook, NSDI 2013) close it at the cache. A miss hands the reader a lease token; a
delete invalidates outstanding leases; a `set` is accepted only with a still-valid token. From
`races.py`:

```python
        if protocol == "lease":
            if me["token"] is not None and w.lease == me["token"]:
                w.cache["k"], w.lease = (v, ver), None          # fill accepted
            else:
                ...                                              # REJECTED: a delete intervened
```

In the bad schedule the delete kills lease 1, so the late `set(v0)` is rejected (part 4 of
`cache_visual.py`). The token doubles as herd protection: Facebook issues a lease per key at most
once every 10 seconds; other missing readers wait briefly and retry (section 9).

**Versioned tombstones** close it without tokens: values carry the row version (or commit LSN),
a delete leaves a tombstone with the version it invalidated, and a `set` is accepted only if newer
than what the cache holds (a small Lua script in Redis; CAS in memcached).

**Other staleness sources you must name:** *replica lag* (a miss filled from a replica 2 s
behind can re-cache an overwritten value after the delete arrived: fill from the primary for
recently written keys or reject older versions; Facebook uses "remote markers" for keys written
in a non-master region; see [`../replication/`](../replication/)); *many copies* (an L1 on 500
servers is 500 copies: keep its TTL at the staleness you accept, 1–10 s, even if you also
broadcast invalidations, e.g. Redis 6+ client-side caching with `CLIENT TRACKING`, which pushes
an invalidation message to every client that read a key; a dropped connection must flush the
L1); *derived values* (a cached feed page or count depends on many rows:
tag entries with their inputs, use versioned keys, or accept TTL staleness explicitly).

**When not to cache at all:** values that must be linearizable (an account balance you check
before debiting, a seat you're about to sell, a lock). Read those from the source of truth with
the right isolation ([`../databases/`](../databases/), [`../consensus/`](../consensus/)). Cache the
*display* copy, never the *decision* copy.

## 9. Stampedes: coalescing, leases, XFetch and stale-while-revalidate

**The problem.** A key that serves $\lambda$ requests per second expires. Recomputing it takes
$\delta$ seconds (a slow query, a fan-out, a model call). Every request that arrives during those
$\delta$ seconds also misses and also recomputes. The number of identical backend queries per
expiry is

```math
E[\text{calls per expiry}] = 1 + \lambda \delta
```

At $\lambda = 2{,}000$ req/s and $\delta = 200$ ms that is **401 copies of the same query at the same
instant**, and if those queries slow the database down, $\delta$ grows and the herd grows with it.
`stampede.py` simulates it with seeded Poisson arrivals on simulated time. Over three seeds the
check measures 399 calls per expiry against the formula's 401.

**Four protections** (`python caching/stampede.py`: one key, 2,000 req/s, TTL 5 s, recompute
200 ms, 30 s simulated):

| Strategy | Backend calls | Refresh episodes | Calls per episode | Clients that waited | p99 wait | Stale responses |
|---|---|---|---|---|---|---|
| none | 2,038 | 5 | 407.6 | 2,038 | 200 ms | 0 |
| singleflight | 5 | 5 | 1.0 | 2,166 | 142 ms | 0 |
| XFetch ($\beta = 1$) | 27 | 7 | 3.9 | 27 | 0 ms | 0 |
| stale-while-revalidate | 5 | 5 | 1.0 | **0** | 0 ms | 2,166 |

**Singleflight / request coalescing.** The first miss starts the query; concurrent misses wait
on the same in-flight result (Go's `singleflight`, a "promise cache"). The check proves exactly
one backend call per key per expiry and a maximum wait of $\delta$. The price: everyone arriving
during the recompute waits (2,166 clients, 3.6% of requests, hence the 142 ms p99). And it is
**per process**: 500 app servers still send up to 500 queries. Fleet-wide coalescing needs the
cache to arbitrate (memcache leases) or a short distributed lock (`SET k:lock NX PX 5000`) with
its own failure modes (see fencing in [`../consensus/`](../consensus/)).

**XFetch: probabilistic early expiration** (Vattani, Chierichetti & Lowenstein, VLDB 2015). Each
request on a still-valid key recomputes early with a probability that rises as expiry approaches:

```python
                gap = e.expiry - now
                if -e.delta * beta * math.log(1.0 - rng.random()) >= gap:
                    res.waits.append(start_call(key, now, "early") - now)   # refresh before expiry
```

A request at time-to-expiry $g$ triggers with probability $e^{-g/(\delta\beta)}$. Triggers therefore
form a Poisson process of intensity $\lambda e^{-g/(\delta\beta)}$, and the gap $G$ at the first one
is Gumbel-distributed:

```math
E[G] = \delta\beta\,\big(\ln(\lambda\delta\beta) + \gamma\big), \qquad \gamma \approx 0.5772
```

For $\lambda = 500$, $\delta = 0.2$ s, $\beta = 1$: $E[G] = 0.2\,(\ln 100 + 0.577) = 1.04$ s before expiry; the
check measures 1.02 s over 235 refreshes. Requests that arrive *while* the first early
recomputation runs can trigger too; integrating the intensity over that window gives
$e^{1/\beta} - 1$ extra calls on average, so

```math
E[\text{calls per refresh}] = e^{1/\beta}
```

which is 2.72 at $\beta = 1$ (measured 2.62) and 1.65 at $\beta = 2$. The key never actually
expires under load (0 blocking misses in the check) and no coordination is needed. Larger $\beta$
refreshes earlier with fewer duplicates. The failure mode is low traffic: at $\lambda\delta\beta \ll 1$
nobody triggers early and you get a plain miss.

**Stale-while-revalidate** (RFC 5861 for HTTP). After a soft TTL, serve the stale value at once
and trigger one coalesced background refresh; a hard TTL bounds the staleness. No client ever
waits (the check proves it), at the price of up to one refresh-time of extra staleness (2,166
stale responses here). CDNs use it, with `stale-if-error` (serve stale when the origin is down).

![Stampede strategies](images/stampede.png)

**What to look at:** the y-axes differ by two orders of magnitude. Top left, no protection: each
expiry produces a 200 ms burst of ~100–120 backend queries per 50 ms window (1,229 calls in 21 s
for 3 expiries). Top right and bottom right, singleflight and stale-while-revalidate: exactly one
query per expiry. The difference between them is in the titles: singleflight made 1,698 clients
wait, SWR made zero wait and served 1,698 stale responses instead. Bottom left, XFetch: refreshes
happen *before* the TTL (at ~3.9 s, ~7.7 s, ... rather than at 5 s), occasionally two or three at
once (the $e^{1/\beta}$ duplicates), and only the 10 clients that did the recomputation waited.

In practice you combine them: in-process singleflight + leases (or SWR) at the cache + TTL jitter.

## 10. Avalanches, cold starts and penetration

**Avalanche: many keys expire together.** A deploy, a cache flush or a migration writes thousands
of keys within seconds, all with the same TTL; exactly one TTL later they all expire together and
the database sees the cold-start load again, every TTL, forever (unless traffic randomizes it).
`stampede.py` with 2,000 keys (Zipf 0.8), 20,000 req/s, a 20 s TTL and singleflight on every key:

| Scenario | Backend calls in 60 s | Peak backend QPS (100 ms windows) |
|---|---|---|
| cold start (empty cache at t = 0) | 6,000 | 8,420 (at t = 0) |
| all keys written at t = 0, same TTL | 4,000 | 8,840 (at t = 20 s) |
| all keys written at t = 0, TTL × U(0.8, 1.2) | 4,827 | **370** (at t = 21.5 s) |

![Avalanche and TTL jitter](images/avalanche.png)

**What to look at:** the red line is silent for 20 s and then spikes to 8,840 queries/s, the same
height as the cold start (grey) at t = 0, and again at t = 40 s: synchronized expiry *is* a cold
start, on a timer. The grey cold-start line also echoes at 20 s and 40 s, because the hot keys it
loaded at t = 0 are themselves synchronized. The green line (±20% jitter) spreads the same
refreshes over 16–24 s at ~250–370/s: a **24× lower peak** for zero cost. Jitter makes the total
slightly higher here (4,827 vs 4,000 calls in 60 s, because shorter TTLs refresh more often), which
is irrelevant next to the peak. The check reproduces the effect at a smaller scale (4,370 → 250 QPS).

**Cold start and warm-up.** A new cluster, a full restart or a region failover starts at 0% hits
(the grey spike). Never restart all cache nodes at once; warm before serving (replay recent keys,
or, like Facebook's cold cluster warmup, fill misses from a warm cluster); persist across restarts
where allowed (Redis RDB/AOF); load-test the cold path (the Amazon Builders' Library argues a
service must survive an empty cache); and put admission control on the database
([`../reliability/`](../reliability/)) so a cold cache degrades latency instead of collapsing it.

**Penetration: requests for keys that don't exist.** They are never cached, so a buggy client or
an attacker with random IDs goes straight to the database. Fixes: **negative caching** ("not
found" with a short TTL, deleted when the key is created); a **Bloom filter** of existing keys
(no false negatives; ~1% false positives at 10 bits per key and 7 hashes, derived in
[`../probabilistic/`](../probabilistic/)); ID validation and per-client rate limits.

**When the cache itself fails.** A dead node's keys go to the database (or to the next ring node,
which misses on all of them). Facebook's **gutter pool**, a small set of spare servers, takes
over failed servers' keys with short TTLs, turning a failure into gutter misses instead of a
database storm. Decide in advance whether you **fail open** (serve without the cache, shed load)
or **fail closed** (errors or degraded results): the database will not absorb 20× its load.

## 11. Hot keys and the distributed cache

**The problem.** Beyond one node you shard with consistent hashing
([`../partitioning/`](../partitioning/)). That balances **keys**, not **load**: one key always
lives on one shard.

`python caching/hot_keys.py` (16 shards with 100 virtual nodes each, 100,000 keys, Zipf 1.1,
100,000 req/s):

| Scheme | Keys per shard, max/mean | Load max/mean | Hottest shard | Its top key's share of its load |
|---|---|---|---|---|
| baseline (ring only) | 1.15 | **3.03** | 18,921 req/s (mean 6,250) | 70.7% |
| + in-process L1 (100 keys, 1 s TTL, 50 app servers) | 1.15 | 1.25 | 4,346 req/s (mean 3,475) | 5.5% |
| + top-10 keys replicated as 8 copies | 1.15 | 1.46 | 9,140 req/s (mean 6,250) | 36.3% |

The single hottest key is ~14% of all requests at $\alpha = 1.1$; whichever shard owns it runs at
3× the average, and adding shards doesn't help.

![Hot keys](images/hot_keys.png)

**What to look at:** left, shard 9 owns key 0 and runs at 18,921 req/s while the typical shard serves 3,000–7,000: this is the shard that pages you, and capacity planning on the *mean* hides it.
Middle, a tiny in-process L1 (100 entries, 1 s TTL) absorbs 44% of all reads (a hot key costs each
app server about one fetch per second, i.e. at most 50/s fleet-wide instead of 14,000/s) and
flattens the shards to max/mean 1.25. Right, replicating the 10 hottest keys as 8 copies
(`key#0..key#7`, read a random copy) cuts the hottest shard in half but keeps some imbalance
(copies of different hot keys can collide on one shard), and every write must now update 8 copies.

Other fixes: read replicas per shard, splitting a huge hot value across shards, coalescing
identical in-flight gets in the proxy. Detect hot keys with a count-min sketch or top-k structure
in the client or proxy (Redis offers `redis-cli --hotkeys` with an LFU eviction policy).

```mermaid
flowchart TD
    APP["App server<br/>in-process L1 + singleflight"] --> PROXY["Routing layer<br/>(client library or proxy, e.g. mcrouter)"]
    PROXY --> S1["Shard 1<br/>primary + replica"]
    PROXY --> S2["Shard 2<br/>primary + replica"]
    PROXY --> S3["Shard 3<br/>primary + replica"]
    PROXY -. "failed shard" .-> G["Gutter pool<br/>short TTL"]
    S1 -. "miss" .-> DB["Database"]
    S2 -. "miss" .-> DB
    S3 -. "miss" .-> DB
    CDC["Commit-log tailer<br/>(CDC)"] -- "delete k" --> PROXY
    DB -- "binlog / WAL" --> CDC
```

**Memcached vs Redis**, the two default answers:

| | Memcached | Redis |
|---|---|---|
| Data model | opaque values: get/set/delete/CAS, multi-get | strings, hashes, lists, sets, sorted sets, streams, Lua |
| Threads | multi-threaded | one main command thread per process; scale with shards |
| Memory | slab allocator (size classes) | `maxmemory` + eviction policy (sampled LRU/LFU, TTL-based) |
| Durability / clustering | none; client-side sharding or a proxy | optional RDB/AOF, async replicas, Redis Cluster (16,384 slots) |
| Pick it for | a huge, pure look-aside cache | data structures (leaderboards, rate limiters) or persistence |

**Replication** of cache data buys availability (a lost node is not a database storm; Netflix's
EVCache keeps a copy per availability zone and reads locally) or read scaling for hot shards.
Copies are eventually consistent: a replica that missed a delete is stale until its TTL.
**Multi-tier and regional caches** stack L1 → cluster L2 → a regional pool for large, rarely-read
items (Facebook) → the database; CDNs do it across geography (Cloudflare's tiered cache sends edge
misses to an upper-tier data center before the origin). Each tier adds a hop on misses and raises
the combined hit ratio.

## 12. The cost model: RAM dollars vs database dollars

**The problem.** A bigger cache costs RAM; a smaller one costs database capacity for the misses.
The right size minimizes the sum, and you can compute it. `cost_per_month` uses deliberately
round, labelled assumptions (change them for your cloud):

- 300,000 reads/s at peak, $10^9$ objects of 4 KB (+0.1 KB overhead each), Zipf $\alpha = 0.9$;
- cache RAM all-in at \$10 per GB-month;
- a database node serves 5,000 point reads/s at the latency SLO and costs \$1,500/month.

Hit ratios come from Che's approximation over 2,000 Zipf buckets (section 7):

| Cache size | GB | LRU hit ratio | RAM \$/month | DB nodes | DB \$/month | Total \$/month |
|---|---|---|---|---|---|---|
| none | 0 | 0% | 0 | 60 | 90,000 | 90,000 |
| 0.1% | 4.1 | 32.8% | 41 | 41 | 61,500 | 61,541 |
| 1% | 41 | 47.6% | 410 | 32 | 48,000 | 48,410 |
| 10% | 410 | 68.6% | 4,100 | 19 | 28,500 | 32,600 |
| 20% | 820 | 76.7% | 8,200 | 14 | 21,000 | 29,200 |
| 30% | 1,230 | 82.0% | 12,300 | 11 | 16,500 | **28,800** |
| 50% | 2,050 | 89.3% | 20,500 | 7 | 10,500 | 31,000 |
| 100% | 4,100 | 100% | 41,000 | 1 | 1,500 | 42,500 |

![Cost curve](images/cost_curve.png)

**What to look at:** the total (black) falls steeply at first (a 4 GB cache already removes a
third of the database bill) and has a broad, flat minimum around 20–40% of the catalogue at
~\$29,000/month, a third of the uncached \$90,000. Past that point every extra GB caches objects
so rarely requested that the RAM costs more than the database reads it saves, and caching
everything costs about 48% more than the optimum. The red staircase is real: database capacity comes
in whole nodes.

**The break-even rule (Gray's "five-minute rule", restated for caches).** Caching one object
costs $4.1 \times 10^{-6}$ GB × \$10 = \$0.000041 per month. Serving one request per second from the
database costs \$1,500 / 5,000 = \$0.30 per month. So caching an object pays off when its request
rate exceeds

```math
r^{*} = \frac{\$0.000041}{\$0.30 \text{ per (req/s)}} = 1.4 \times 10^{-4}\ \text{req/s} \approx \text{once every 2 hours}
```

Che's characteristic time at the 30% optimum is about 1.0 hour at 300,000 req/s: LRU keeps
objects requested more often than roughly once an hour. Same order of magnitude as the
break-even (LRU is not the ideal policy, so they don't coincide). Gray and Putzolu derived the
original rule for RAM vs disk in 1987; the method (cost of holding ÷ cost of fetching) is what
you should reproduce on a whiteboard.

**Levers, in the order a principal engineer would pull them:**

1. *Policy before RAM*: a frequency-aware policy cut misses by 17% at equal size (section 6).
2. *Smaller objects*: compress, drop unused fields, cache IDs instead of rendered pages.
3. *Cheaper capacity for the tail*: flash-backed tiers (Netflix's SSD-backed EVCache, Meta's
   CacheLib hybrid DRAM + flash) at a fraction of the cost per GB, ~100 µs reads instead of ~1 µs.
4. *TTL hygiene*: a TTL shorter than the characteristic time throws away hits you paid RAM for.

## 13. Case studies

### Facebook: Scaling Memcache (leases, gutter pools, regional pools)

- **Context:** a look-aside memcached tier in front of sharded MySQL, described as the largest
  memcached deployment in the world: over a billion requests per second, trillions of items.
- **Problem:** stale sets (section 8), herds on hot keys (section 9), failed cache servers
  dumping load on MySQL, consistency across clusters and regions.
- **What they did:** *leases* that reject fills overtaken by a delete and are issued at most once
  per 10 s per key (`races.py` `lease`); *delete, don't update*, driven by *mcsqueal* daemons
  tailing the MySQL commit log (CDC); a *gutter pool* for failed servers' keys (section 10);
  *regional pools* for large, rarely-used items; *mcrouter* for routing; cold cluster warmup;
  remote markers against cross-region lag.
- **Trade-off:** eventual consistency everywhere, bounded by leases, TTLs and markers, and a large
  operational surface (proxies, invalidation pipelines, spare capacity).
- **Lesson for your interviews:** "Cache-aside has a stale-set race; I'd use leases or versioned
  sets, drive deletes from the commit log, and plan for a cache node failure."
- **Source:** Nishtala et al., *Scaling Memcache at Facebook*, USENIX NSDI 2013.

### Meta TAO: a graph-aware, write-through cache

- **Context:** the social graph (objects and associations), read-dominated, at on the order of a
  billion reads per second as reported in the paper.
- **Problem:** look-aside memcache left invalidation and graph semantics to product engineers, and
  the read rate was far beyond MySQL.
- **What they did:** a cache that understands the data model, with *followers* serving reads and
  a *leader* per shard that writes through to MySQL and sends asynchronous invalidations to
  followers; a client sees its own writes through its follower tier.
- **Trade-off:** a specialized system instead of a generic cache; eventual consistency across
  followers and regions.
- **Lesson for your interviews:** "At high enough read ratios the cache becomes the serving system;
  a single owner per shard writing through removes the stale-set race by construction."
- **Source:** Bronson et al., *TAO: Facebook's Distributed Data Store for the Social Graph*,
  USENIX ATC 2013.

### Twitter: what production cache clusters actually look like (and S3-FIFO)

- **Context:** Twitter's in-memory caches (Twemcache, later Pelikan); week-long traces from more
  than 150 clusters, analysed and released publicly.
- **Problem:** cache research assumed read-heavy workloads with long-lived objects.
- **What they found / did:** write-heavy clusters are common (writes cap the hit ratio, section 4);
  short TTLs are widespread, so expiration matters as much as eviction (leading to the TTL-indexed
  *Segcache*, NSDI 2021); FIFO is close to LRU for many workloads. The S3-FIFO paper
  (`policies.py` `S3FIFO`) then showed that quick demotion of one-hit wonders matches or beats
  state-of-the-art policies across thousands of traces with lock-free hits.
- **Trade-off:** newer designs, less battle-tested than LRU variants.
- **Lesson for your interviews:** "I'd look at the trace first: write ratio, TTLs, one-hit wonders.
  Policy wins are workload-specific."
- **Source:** Yang, Yue & Rashmi, *A large scale analysis of hundreds of in-memory cache clusters
  at Twitter*, OSDI 2020; Yang et al., *FIFO queues are all you need for cache eviction*, SOSP 2023.

### Netflix EVCache: replicated across zones, extended to SSD

- **Context:** Netflix's memcached-based distributed cache and client library on AWS.
- **Problem:** losing a zone or nodes must not become a database storm, and RAM for the whole
  working set is expensive.
- **What they did:** every write goes to a copy in each availability zone, reads go to the local
  zone (replication for availability, section 11); later an SSD-backed tier holds more data per
  node at lower cost (section 12, lever 3), plus tooling to warm new clusters.
- **Trade-off:** N copies of RAM, cross-zone writes, eventual consistency between copies.
- **Lesson for your interviews:** "Replicate the cache across failure domains if a cold cache would
  overload the database; put the long tail on flash."
- **Source:** Netflix Technology Blog, *Announcing EVCache: Distributed in-memory datastore for
  Cloud* (2013) and *Evolution of Application Data Caching: From RAM to SSD* (2018).

### Instagram: thundering herds and promise caching

- **Context:** a large Python/Django service with memcache in front of its databases.
- **Problem:** popular keys expiring caused many concurrent recomputations (section 9).
- **What they did:** cache the *promise* (the in-flight computation), so concurrent requests for a
  key wait on one computation: request coalescing (`stampede.py` `singleflight`).
- **Trade-off:** waiters see the recompute latency; per-process unless the shared cache arbitrates.
- **Lesson for your interviews:** "A hot key's expiry is a stampede; I coalesce in-flight requests
  and add leases or stale-while-revalidate across the fleet."
- **Source:** Instagram Engineering blog, *Thundering Herds & Promises*.

### Amazon: the cache as a hidden, modal dependency

- **Context:** guidance distilled from operating Amazon services with local and external caches.
- **Problem:** a cache that is "only an optimization" becomes load-bearing; when it empties
  (deploy, failure, flush) the downstream sees its full traffic: *modal* behaviour.
- **What they did:** recommend load-testing downstreams with a cold cache, request coalescing,
  negative caching, serving stale data on downstream errors (soft vs hard TTLs), bounded caches,
  and alarms on hit ratio and downstream load.
- **Trade-off:** reserve capacity and more complex cache code.
- **Lesson for your interviews:** "The database must survive an empty cache, or the service must
  degrade gracefully; otherwise the cache is a single point of failure."
- **Source:** Brinkley & Chhabra, *Caching challenges and strategies*, Amazon Builders' Library.

### Facebook, September 2010: a cache-repair feedback loop (outage)

- **Context:** an automated system that checked configuration values cached across the fleet and
  replaced invalid ones from a persistent store.
- **Problem:** an invalid value was written *to the persistent store*. Every client saw it and
  queried the database cluster to "fix" it: hundreds of thousands of queries per second. When the
  overloaded databases failed queries, clients treated the errors as invalid values and deleted
  cache keys, causing even more queries: a positive feedback loop.
- **What they did:** stopped all traffic to that database cluster (the site was down for about
  2.5 hours), let it recover, readmitted users gradually, and turned the repair system off.
- **Trade-off:** the outage itself, which Facebook called its worst in over four years.
- **Lesson for your interviews:** "Never let an error path delete cached data and fan out to the
  source of truth unthrottled; treat errors as 'unknown', not 'invalid', and rate-limit repairs."
- **Source:** Robert Johnson, *More Details on Today's Outage*, Facebook Engineering,
  September 23, 2010.
- **Full analysis:** [`case_studies/postmortems.md`, incident 1](../case_studies/postmortems.md#1-facebook-a-cache-repair-loop-overloaded-its-own-database-2010-09-23): timeline, contributing factors and every fix.

## 14. Principal-level lens

| Topic | Senior | Staff | Principal |
|---|---|---|---|
| Choosing a cache | "Put Redis in front of the DB, LRU, 5 min TTL." | Picks layer, pattern and policy from the access pattern; sizes from a hit-ratio curve. | Starts from the SLO and the miss-rate budget; asks whether a cache is the right tool vs a read model, index or CDN. |
| Correctness | Deletes on write. | Names the stale-set race and fixes it (leases, versions, CDC). | Classifies data by staleness tolerance; keeps decision paths off the cache; makes staleness observable. |
| Failure handling | Sets TTLs. | Adds coalescing, jitter, negative caching. | Designs for the cache being empty: cold-start capacity or load shedding, gutter/fallback, rehearsed in game days. |
| Cost | "RAM is cheap." | Computes hit ratio vs DB nodes. | Owns the cost curve and break-even interval; picks DRAM vs flash tiers; revisits as the catalogue grows. |
| Operability | Watches hit ratio. | Dashboards for hit ratio, evictions, hot keys, DB QPS per miss. | Alerts on *database* load and p99, not hit ratio alone; runbooks for flush/restart; owns key-naming and TTL standards. |
| Org / migration | One team's private cache. | A shared cache cluster. | A platform with client library, quotas per tenant, invalidation pipeline, and a migration plan (dual-read, warm, cut over). |

- **The question behind the question** is "what happens when the cache is wrong or gone?"
  Answer it before the interviewer asks.
- **Caches hide capacity debt.** At 99% hits the database is sized for 1% of reads; a 2-point
  drop doubles its load. Track "database headroom if the hit ratio drops to X".
- **Hit ratios decay with growth** for $\alpha < 1$ (section 1): re-run the cost curve yearly.
- **A shared cache is a shared fate**: one tenant's hot key or scan hurts all; give platforms
  per-tenant quotas, namespaces and eviction isolation.
- **Prefer mechanisms that fail safe** (stale-while-revalidate, TTLs, rejecting late fills), and
  **make staleness a product decision**: "max staleness per data class", signed off.
- **Caches create metastable failures.** A system that is stable *with* a warm cache can be
  unable to recover once it empties: misses overload the database, slow fills time out and are
  retried, so the cache never refills even after the trigger is gone (Facebook 2010, section 13).
  Recovery needs an external action (shed load, block traffic, warm the cache); design those
  levers in advance ([`../reliability/`](../reliability/)).

## 15. Practical tips, debugging and common interview mistakes

- **Hit ratio dropped after a deploy?** Check key format changes (a new prefix is a cold cache),
  serialization version changes, TTL changes, a new L1 in front (the L2 now sees fewer easy
  hits), or a scan job that started at the same time.
- **p99 doubled but the hit ratio is the same?** Look at hot shards (one shard saturated), large
  values, synchronized expiries (spikes every TTL), or misses that got slower (the database).
- **Spiky database load every N minutes** is an avalanche: add TTL jitter.
- **Memory full but hit ratio poor**: large values crowding out small ones, slab calcification
  (memcached) or many one-hit wonders: check size distributions and admission.
- **Measure the right thing**: hit ratio by request *and* by bytes; misses split into cold,
  capacity, expiry, invalidation; database QPS caused by misses.
- **Mistakes that cost points**: no TTL; update-on-write; ignoring the cold start; caching
  linearizable decisions; "just add more cache" without a hit-ratio curve; forgetting hot keys
  under consistent hashing; saying "LRU" without asking about the access pattern.

## 16. Interview check

Answer each one out loud in under two minutes, then open the answer.

1. Why do caches work, and when don't they?
   <details><summary>Answer</summary>

   Temporal locality and popularity skew: at Zipf $\alpha = 1$ the top 1% of 100,000 keys get ~62% of requests. They fail for uniform access over data much larger than the cache (hit ratio ≈ cache/data), for write-heavy keys (hit ratio ≤ $1 - W/R$) and for mostly-unique requests.

   </details>

2. Derive database load and mean latency as a function of the hit ratio $h$.
   <details><summary>Answer</summary>

   DB QPS = $Q(1-h)$; mean latency = $h\,t_h + (1-h)\,t_m$. At 100k req/s, 0.5 ms hits, 10.5 ms misses: 90% → 10,000 QPS and 1.5 ms; 99% → 1,000 QPS and 0.6 ms. Load follows the miss ratio, so 99% → 98% doubles it.

   </details>

3. Why does p99 barely improve from 90% to 98% hits?
   <details><summary>Answer</summary>

   While more than 1% of requests miss, the 99th-percentile request is a miss: simulated p99 is 17.6 ms at 90% and drops to 2.2 ms only at 99%. Move p99 by getting misses under 1% or by making misses faster.

   </details>

4. Implement LRU with O(1) operations.
   <details><summary>Answer</summary>

   A hash map from key to a node of a doubly linked list in recency order, with head/tail sentinels. Hit: unlink, push after head. Miss: evict `tail.prev` (and its map entry), insert at head. `LRU.access` in `policies.py`, checked against a timestamp-scan reference.

   </details>

5. Implement LFU in O(1). What are its failure modes?
   <details><summary>Answer</summary>

   Key → frequency; frequency → ordered set of keys; track `min_freq`. Hit: move to bucket $f+1$ (bump `min_freq` if the bucket emptied). Miss: evict the oldest key of `min_freq`, insert at 1. Failures: stale popularity (45.4% vs LRU 58.5% on a shifting hot set) and new keys can't compete; fix with aging and sketch-based admission.

   </details>

6. What is CLOCK and why do buffer pools like it?
   <details><summary>Answer</summary>

   One reference bit per slot and a rotating hand: a hit sets the bit; eviction clears set bits (second chance) and takes the first clear slot. A hit is one store, no list update, no lock, and the hit ratio is within ~1 point of LRU.

   </details>

7. What is Belady's MIN good for if no one can run it?
   <details><summary>Answer</summary>

   It evicts the key used farthest in the future and is optimal (checked by exhaustive search). The gap between your policy and Belady is the most a smarter policy can win at that size; beyond it you need memory.

   </details>

8. How do ARC, W-TinyLFU and S3-FIFO resist scans?
   <details><summary>Answer</summary>

   ARC: scans only enter T1; repeated keys live in T2. W-TinyLFU: newcomers pass a 1% window and enter main only if the count-min sketch rates them above the victim. S3-FIFO: newcomers sit in a 10% FIFO and leave (as ghosts) unless hit twice there. All three ~45% vs LRU 36% on the scan-polluted trace.

   </details>

9. Why does LRU score 0% on a loop slightly larger than the cache?
   <details><summary>Answer</summary>

   With $C$ slots and $C+1$ keys in a loop, the LRU victim is always the next key needed. A policy that refuses some keys wins: W-TinyLFU gets 86.5% (Belady 90.9%) on 1,100 keys in 1,000 slots.

   </details>

10. What is the LRU inclusion property and why does it matter?
    <details><summary>Answer</summary>

    LRU of size $C$ always holds a subset of LRU of size $C+1$, so each access has a stack distance and hits iff distance ≤ $C$: one pass (Mattson) gives the whole hit-ratio curve. FIFO lacks it (Belady's anomaly: 9 → 10 misses from 3 to 4 frames).

    </details>

11. Estimate an LRU hit ratio without a trace.
    <details><summary>Answer</summary>

    Che: solve $\sum_i (1 - e^{-p_i T}) = C$ for $T$, then $h = \sum_i p_i (1 - e^{-p_i T})$. With Zipf probabilities (bucketed for huge $N$) it matches simulation within ~0.3 points; compare with $H(C,\alpha)/H(N,\alpha)$ to see what a frequency-aware policy could add.

    </details>

12. Compare cache-aside, write-through and write-behind.
    <details><summary>Answer</summary>

    Cache-aside: fill on miss, delete on write; the cache is optional; stale-set race. Write-through: synchronous writes to both; fresher, two non-atomic writes. Write-behind: write the cache, flush later; fast, but loses data if the cache dies, so only with an accepted loss window.

    </details>

13. Why delete on write instead of updating the cache?
    <details><summary>Answer</summary>

    Two writers can update the DB in one order and the cache in the other; the cache stays wrong until the TTL. Deletes commute. With 1 reader + 2 writers, set-on-write ends stale in 68/210 interleavings vs 24/210 for delete; leases take it to 0.

    </details>

14. Walk through the stale-set race and two fixes.
    <details><summary>Answer</summary>

    Reader misses, reads v0, pauses; writer writes w1 and deletes; reader sets v0: stale until the TTL. Leases: the miss returns a token, the delete invalidates it, the late set is rejected. Versioned tombstones: the delete leaves a version, older sets are rejected. Both: 0 stale outcomes in all 25,200 interleavings of 2 readers + 2 writers.

    </details>

15. What is a stampede? Quantify it.
    <details><summary>Answer</summary>

    A hot key expires and every request during the recompute also recomputes: $1 + \lambda\delta$ calls per expiry, 401 at 2,000 req/s and 200 ms (measured 399). If those queries slow the backend, $\delta$ and the herd grow together.

    </details>

16. Compare singleflight, leases, XFetch and stale-while-revalidate.
    <details><summary>Answer</summary>

    Singleflight: one call per key per process, others wait ≤ δ. Leases: the same fleet-wide, arbitrated by the cache. XFetch: clients refresh early with probability $e^{-g/(\delta\beta)}$; ~$e^{1/\beta}$ calls per refresh, no blocking. SWR: serve stale after the soft TTL, refresh once in the background; nobody waits.

    </details>

17. Derive XFetch's lead time and duplicate count.
    <details><summary>Answer</summary>

    Triggers form a Poisson process of rate $\lambda e^{-g/(\delta\beta)}$; the first gap is Gumbel with mean $\delta\beta(\ln(\lambda\delta\beta) + 0.577)$ = 1.04 s at λ = 500, δ = 0.2 s (measured 1.02). Integrating over its recompute window gives $e^{1/\beta} - 1$ extra calls: 2.72 per refresh at β = 1 (measured 2.62).

    </details>

18. What is an avalanche and how do you prevent it?
    <details><summary>Answer</summary>

    Keys written together with one TTL expire together, recreating the cold-start load every TTL. TTL jitter (±10–20%), staggered warm-up and rolling restarts. ±20% jitter cut the simulated peak from 8,840 to 370 QPS.

    </details>

19. What is cache penetration and how do you stop it?
    <details><summary>Answer</summary>

    Requests for nonexistent keys are never cached and always hit the DB (bugs, random-ID attacks). Negative caching with a short TTL, a Bloom filter of existing keys (~1% false positives at 10 bits/key), ID validation and per-client rate limits.

    </details>

20. Consistent hashing balances keys. Why can one shard still melt?
    <details><summary>Answer</summary>

    Load follows popularity: at Zipf 1.1 one key is ~14% of traffic and lives on one shard (load max/mean 3.03 with keys at 1.15). Fix with an in-process L1 with a short TTL (1.25), replicated hot keys `key#i` (1.46), read replicas or split values; detect with a sketch or top-k.

    </details>

21. Memcached or Redis for a 2 TB look-aside cache? For a leaderboard?
    <details><summary>Answer</summary>

    Look-aside blobs: either; Memcached is multi-threaded and minimal, Redis adds replication and persistence but needs more shards. Leaderboard: Redis sorted sets (`ZADD`, `ZREVRANGE`); Memcached has only opaque values.

    </details>

22. Hit ratio fell from 97% to 94% after a deploy. What happened and what do you check?
    <details><summary>Answer</summary>

    Misses went 3% → 6%: database reads doubled. Check key or serialization changes (a cold namespace), TTL changes, a new L1 changing the L2's mix, a scan job, evictions and memory, hot shards. Roll back first if the database is near capacity.

    </details>

23. How big should the cache be?
    <details><summary>Answer</summary>

    Hit-ratio curve (replay, Mattson, or Che with measured α) → DB nodes via $Q(1-h)$ → plus RAM cost → minimize. The model (300k req/s, $10^9$ × 4 KB, α = 0.9) is flat at 20–40% of the catalogue, ~\$29k/month vs \$90k uncached; break-even is about one request per object per 2 hours.

    </details>

24. (Principal) The database is sized for the 2% of reads that miss. What do you own?
    <details><summary>Answer</summary>

    A flush, failover or bad deploy sends 50× load to the database: a hidden single point of failure. Capacity for a partly cold cache, warm-up, cross-zone replicas, coalescing + SWR, load shedding at the database, game days that empty the cache, and an SLO on the tolerable hit-ratio drop.

    </details>

25. (Principal) Product wants "always fresh" profiles and a 99.5% hit ratio.
    <details><summary>Answer</summary>

    Make freshness a number per data class: the writer's own reads need read-your-writes (primary or versioned keys); others tolerate seconds. CDC deletes + leases give staleness ≈ invalidation lag; and the write ratio caps $h$ at $1 - W/R$, so check that 99.5% is reachable at all.

    </details>

26. (Principal) Design caching for a global read-heavy API in 3 regions.
    <details><summary>Answer</summary>

    CDN edge for public responses (versioned URLs, SWR, tiered cache); per-region distributed cache replicated across zones; in-process L1 for hot keys. CDC invalidation per region, TTL as the bound, markers for cross-region lag. Coalescing + leases, jitter, negative caching. Watch DB QPS and p99 per region; rehearse a regional cold start.

    </details>

## 17. Exercises

1. **Break LRU.** In `LRU.access` (`policies.py`) delete the two lines that relink a node on a
   hit. Predict which checks fail. (LRU becomes FIFO: the naive-reference, list-order, inclusion
   and Mattson checks fail, and even the Belady's-anomaly control fails because "LRU" now shows
   the anomaly too: 9 → 10 misses.)
2. **Break the lease.** In `races.py` `writer_steps`, remove `w.lease = None` from `delete`.
   Predict the stale count for `lease` with 1 reader + 1 writer, then run the check (1 of 10 again).
3. **Break XFetch.** In `stampede.py` replace `-e.delta * beta * math.log(1.0 - rng.random())` with
   the constant `e.delta * beta`. What happens to calls per refresh and lead time? Which checks fail?
   (Every request in the last $\delta\beta$ = 0.2 s triggers: the lead collapses to 0.2 s and calls
   per refresh jump to ~100, a stampede moved 0.2 s earlier; both XFetch checks fail. The
   randomness *is* the mechanism.)
4. **Add 2Q** (Johnson & Shasha, VLDB 1994): A1in FIFO, A1out ghosts, Am LRU. Add it to the
   invariant and scan-resistance checks; it should beat LRU by > 3 points on `scan_polluted`.
5. **Add a doorkeeper to W-TinyLFU**: a Bloom filter that absorbs each key's first occurrence.
   Measure hit ratio on Zipf 0.8 with half the sketch width.
6. **Size-aware caching**: give keys lognormal sizes and a byte budget; compare LRU with a
   GDSF-style frequency/size priority on byte hit ratio vs object hit ratio.
7. **TTL-aware eviction**: add TTLs to traces; compare eager expiration (a min-heap) with lazy
   expiration and measure memory wasted on expired-but-resident items (Segcache's motivation).
8. **Self-amplifying stampede**: make backend service time grow with the number of in-flight calls
   in `stampede.simulate`; show `none` collapses and `singleflight` doesn't. Add a check.
9. **Hot-key detection**: replace `hot = set(range(hot_k))` in `hot_keys.py` with a count-min
   sketch + top-k heap refreshed every second; measure detection delay and max/mean load.
10. **Design: a flash-sale product page** at 500k req/s for 10 minutes that must never oversell.
    One-page doc with the `../principal/` templates: what to cache (the page, not the stock), TTLs,
    stampede and hot-key protection, what reads the source of truth. Compare with
    [`../interviews/14-ticket-booking.md`](../interviews/14-ticket-booking.md).
11. **Design: move 30 teams from private Redis instances to a shared cache platform**: namespaces,
    per-tenant quotas, eviction isolation, client defaults (coalescing, jitter, timeouts), CDC
    invalidation, cost showback, cut-over (dual-read, warm, switch).

## 18. Resources

- Nishtala et al., *Scaling Memcache at Facebook*, USENIX NSDI 2013 —
  [usenix.org](https://www.usenix.org/conference/nsdi13/technical-sessions/presentation/nishtala).
- Bronson et al., *TAO: Facebook's Distributed Data Store for the Social Graph*, USENIX ATC 2013 —
  [usenix.org](https://www.usenix.org/conference/atc13/technical-sessions/presentation/bronson).
- Yang, Yue & Rashmi, *A large scale analysis of hundreds of in-memory cache clusters at Twitter*,
  USENIX OSDI 2020; Yang et al., *Segcache*, NSDI 2021; Yang et al., *FIFO queues are all you need
  for cache eviction* (S3-FIFO), SOSP 2023.
- Megiddo & Modha, *ARC: A Self-Tuning, Low Overhead Replacement Cache*, USENIX FAST 2003.
- Einziger, Friedman & Manes, *TinyLFU: A Highly Efficient Cache Admission Policy*, ACM
  Transactions on Storage, 2017 (W-TinyLFU; the Caffeine library).
- Vattani, Chierichetti & Lowenstein, *Optimal Probabilistic Cache Stampede Prevention*, VLDB 2015.
- Belady, *A study of replacement algorithms for a virtual-storage computer*, IBM Systems Journal,
  1966; Mattson, Gecsei, Slutz & Traiger, *Evaluation techniques for storage hierarchies*, IBM
  Systems Journal, 1970.
- Che, Tung & Wang, *Hierarchical Web caching systems: modeling, design and experimental results*,
  IEEE JSAC 2002; Fricker, Robert & Roberts, *A versatile and accurate approximation for LRU cache
  performance*, 2012.
- Gray & Putzolu, *The 5 minute rule for trading memory for disc accesses*, SIGMOD 1987.
- Waldspurger et al., *Efficient MRC Construction with SHARDS*, USENIX FAST 2015.
- Berg et al., *The CacheLib Caching Engine: Design and Experiences at Scale*, USENIX OSDI 2020.
- Brinkley & Chhabra, *Caching challenges and strategies*, Amazon Builders' Library —
  [aws.amazon.com](https://aws.amazon.com/builders-library/caching-challenges-and-strategies/).
- RFC 5861, *HTTP Cache-Control Extensions for Stale Content* (stale-while-revalidate,
  stale-if-error), 2010 — [rfc-editor.org](https://www.rfc-editor.org/rfc/rfc5861).
