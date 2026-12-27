# Caching: where to put it, which policy, how to keep it correct and alive

A cache is the cheapest performance win in system design and the most common source of
"it was fine until it wasn't" outages. In this folder you build the whole stack from
scratch: eight eviction policies (FIFO, LRU, CLOCK, LFU, ARC, W-TinyLFU, S3-FIFO and Belady's
clairvoyant optimum), the workloads that break them, hit-ratio curves computed three ways
(simulation, Mattson's one-pass stack algorithm, Che's closed form), a discrete-event
simulator of stampedes and avalanches with four protections, an exhaustive interleaving
explorer that *finds* the stale-set race in cache-aside and *proves*, for up to two readers and
two writers, that leases and versioned deletes fix it, Redis-style lazy and active expiry (and
the expiry storms it allows), a hot-key model on a consistent-hash ring, and a dollar cost model.
It is all plain C++: no Redis, no Memcached client, no cache library. You see every line.

> **Prerequisite:** [`../estimation/`](../estimation/) (latency numbers, Little's law, tail
> latency), [`../storage_engines/`](../storage_engines/) (the buffer pool is a cache too) and
> [`../databases/`](../databases/) (what the cache is protecting). Consistent hashing is used
> here and derived properly in [`../partitioning/`](../partitioning/); replication of cache
> nodes connects to [`../replication/`](../replication/).
>
> **Maths:** high-school level. The few ideas beyond it (the number $e$ and its logarithm $\ln$,
> averages of random things, percentiles) are explained in a sentence or two where they first
> appear; the [math repository](https://github.com/aman1117/math) teaches them from the start.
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

<!-- maths -->
> **Maths for this module:** [Weighted averages and interpolation](https://github.com/aman1117/math/blob/main/functions/README.md#weighted-averages-and-interpolation) (average latency) · [Zipf, Pareto and the 80/20 rule](https://github.com/aman1117/math/blob/main/distributions/README.md#zipf-pareto-and-the-8020-rule) (which keys are hot) · [Cycles: renewal-reward](https://github.com/aman1117/math/blob/main/stochastic/README.md#cycles-renewal-reward) (hit ratio with a TTL) · [The Poisson process](https://github.com/aman1117/math/blob/main/stochastic/README.md#the-poisson-process) (random arrivals) · [Feedback, growth and epidemics](https://github.com/aman1117/math/blob/main/stochastic/README.md#feedback-growth-and-epidemics) (stampedes) · [Harmonic sums](https://github.com/aman1117/math/blob/main/sequences_sums/README.md#harmonic-sums) (Zipf sums) · [Undoing the derivative](https://github.com/aman1117/math/blob/main/integrals/README.md#undoing-the-derivative) (early refresh). [Every section, with the lessons that explain it](https://github.com/aman1117/math/blob/main/where_used/system-design.md#caching).
<!-- /maths -->

## Files

| File | What it teaches |
|------|-----------------|
| `policies.hpp` | Eviction behind one interface (`access(key)` returns true on a hit): `FIFO`; `LRU` (hash map + hand-written doubly linked list); `CLOCK`; `LFU` in O(1) with frequency buckets; `ARC` with ghost lists; `CountMinSketch` with aging; `WTinyLFU` (window + sketch admission + segmented LRU); `S3FIFO`; `Belady` (offline MIN with a lazy heap). |
| `workloads.hpp` | `zipf_trace`, `scan_polluted`, `shifting_hot_set`, `loop_trace`; `harmonic(n, alpha)` (exact head + integral tail), `top_k_share`, `zipf_buckets` (a billion keys in 2,000 buckets). |
| `cache_sim.hpp` | `hit_ratio`, `windowed_hit_ratio`, `stack_distances` + `lru_curve` (Mattson with a Fenwick tree: every LRU size in one pass), `che_time` + `che_lru_hit_ratio`, `sample_latencies`, the `cost_per_month` model and its exact `cost_optimum`. |
| `stampede.hpp` | Discrete-event TTL cache under Poisson load: `simulate` with the strategies `none`, `singleflight`, `xfetch`, `swr`; TTL `jitter`; `preload` vs cold start; the closed forms. |
| `expiry.hpp` | `ExpiringStore`: Redis-style lazy expiry on access plus active expiry (20 keys per loop, repeat while > 10% expired, 25 ms slow-cycle budget, 1 ms fast cycles); `simulate_expiry` (steady state, lazy-only) and `storm` (expiry storms), `expected_stale_fraction`. |
| `races.hpp` | `explore(protocol, readers, writers)`: every interleaving of cache-aside, delete-first, set-on-write, leases and versioned tombstones; counts schedules that end stale. |
| `hot_keys.hpp` | Consistent-hash `Ring`, `TTLLRU` near cache, `shard_loads` for baseline / L1 / hot-key replication. |
| `policies.cpp`, `workloads.cpp`, `cache_sim.cpp`, `stampede.cpp`, `expiry.cpp`, `races.cpp`, `hot_keys.cpp` | The programs: each prints the tables of the header with the same name. |
| `cache_check.cpp` | 42 checks in about a second: O(1) policies == naive references, invariants, Belady == exhaustive optimum, Mattson, FIFO's anomaly, cache-aside's race and lazy-only expiry (negative controls), Che, stampede formulas, race proofs, hot keys, expiry rates and storms. |
| `cache_visual.cpp` | Terminal walkthrough: LRU and LFU after every access, S3-FIFO vs LRU under a scan, the stale-set race and its lease fix, a stampede in 50 ms buckets. |
| `make_figures.cpp` → `images/` | The ten figures below, computed from the code (~5 s; `./run caching/make_figures stampede` redraws one). |

### Suggested order

1. Read sections 1–4 (why caches work, where they live, read/write patterns, the hit-ratio
   math). Run `./run caching/workloads` to see how skewed Zipf traffic really is.
2. Run `./run caching/cache_visual` and press Enter through parts 1–3: LRU, LFU and
   S3-FIFO evolving access by access.
3. Read sections 5–6 with `policies.hpp` open, top to bottom. Run `./run caching/policies`
   for the tiny demo trace.
4. Read section 7 and run `./run caching/cache_sim` (~2 s): hit-ratio tables for every
   policy, Che vs simulation, the value of a hit-ratio point, the cost table.
5. Run `./run caching/cache_check` (~1 s): every claim so far, checked.
6. Read section 8, then run `./run caching/races` and part 4 of the visual: the
   stale-set race found by brute force, and fixed. Run `./run caching/expiry` (~1 s) for
   what a TTL really costs in memory and CPU.
7. Read sections 9–10 and run `./run caching/stampede`: stampedes, XFetch,
   stale-while-revalidate, avalanches.
8. Read sections 11–12 and run `./run caching/hot_keys`.
9. Read the case studies (13) and the principal lens (14), then answer the interview
   questions (16) out loud and do at least three exercises (17).

Run everything from the repo root; `./run` builds a program first if it needs to. Everything is
deterministic (seeded random numbers, simulated time) and uses only the C++ standard library and
the small helpers in [`../common/`](../common/).

**Symbols, for looking back.** Each one is explained where it first appears.

| Symbol | Meaning |
|---|---|
| $N$, $r$, $\alpha$ | number of keys, popularity rank of a key (1 = most popular), Zipf skew |
| $H(N,\alpha)$ | the sum of all Zipf weights, $1 + 1/2^\alpha + \dots + 1/N^\alpha$ |
| $C$ | capacity of the cache, in keys |
| $h$, $t_h$, $t_m$ | hit ratio, latency of a hit, latency of a miss |
| $Q$ | requests per second, all keys together |
| $R$, $W$ | reads and writes per second of one key |
| $p_i$, $T$ | probability that a request is for key $i$; Che's characteristic time, in requests |
| $E$, $k$, $hz$ | section 8: keys expiring per second, keys tested per sample (20), cycles per second (10) |
| $\lambda$, $\delta$, $\beta$ | section 9: requests per second for one hot key, seconds to recompute it, XFetch's setting |
| $E[\dots]$ | the average ("expected value") of a random quantity |
| $e$, $\ln x$ | $e \approx 2.718$; $\ln x$ is the power that turns $e$ into $x$: $\ln 100 \approx 4.6$ because $e^{4.6} \approx 100$ |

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

The standard model of skew is **Zipf**. Sort the keys by popularity and give the first one the
weight 1, the second 1/2, the third 1/3, and so on. With only three keys the weights add up to
$1 + 1/2 + 1/3 = 11/6$, so the keys get 55%, 27% and 18% of the requests. A number $\alpha$ sets how
steeply the weights fall: the key of rank $r$ gets $1/r^\alpha$, also written $r^{-\alpha}$ (the
example has $\alpha = 1$). With $N$ keys, the key of rank $r$ is requested with probability

```math
p(r) = \frac{r^{-\alpha}}{H(N,\alpha)}, \qquad H(N,\alpha) = \sum_{i=1}^{N} i^{-\alpha}
```

$H(N,\alpha)$ is the sum of all the weights ($\sum_{i=1}^{N}$ says: add up the terms for
$i = 1, 2, \dots, N$); dividing by it makes the probabilities add up to 1.

Published traces of web, CDN, key-value and database traffic usually fit $\alpha$ between
about 0.6 and 1.2. `workloads.hpp` computes the share of requests that the top keys receive
(this is also the best possible hit ratio of a cache that holds exactly those keys):

| $\alpha$ | top 0.1% of keys | top 1% | top 10% | the single hottest key |
|---|---|---|---|---|
| 0.6 | 5.6% | 15.2% | 39.3% | 0.40% |
| 0.8 | 17.9% | 34.0% | 59.5% | 2.19% |
| 1.0 | 42.9% | 61.9% | 81.0% | 8.27% |
| 1.2 | 70.8% | 85.2% | 94.3% | 19.64% |

*(N = 100,000 keys; `./run caching/workloads`.)* At a billion keys the same function gives,
for $\alpha = 1.0$, 67.6% of requests to the top 0.1% (a million keys) and 78.4% to the top 1%.
Three consequences to say out loud:

1. **A cache of 1% of the data can absorb half the reads** when $\alpha \geq 1$, but only 15% at
   $\alpha = 0.6$. Measure your skew before you promise a hit ratio.
2. **The tail is long.** For $\alpha \le 1$ the sum $H(N,\alpha)$ never stops growing as keys are
   added (like $N^{1-\alpha}$; like $\ln N$ at $\alpha = 1$), so a fixed-size cache gives *fewer*
   hits as the catalogue grows, with no code change. At $\alpha = 1$ the top 1,000 keys get
   $7.49 / 12.09$ = 62% of the requests among $10^5$ keys, but only $7.49 / 21.30$ = 35% among
   $10^9$ (the three numbers are $H(N, 1)$ for $N = 10^3$, $10^5$ and $10^9$).
3. **The head is dangerously hot.** At $\alpha = 1.2$ one key is 20% of all traffic, and one key
   lives on one shard (section 11).

![Zipf popularity](images/zipf_popularity.svg)

**What to look at:** left, on log-log axes Zipf is a straight line of slope $-\alpha$, because
$\log p(r) = -\alpha \log r$ plus a constant. The lines cross because each one adds up to 1: a
steeper slope gives more to the head and starves the tail. Right, the best-case hit ratio of a cache
that holds the $k$ most popular keys, which is $H(k,\alpha)/H(N,\alpha)$; the axis shows $k$ as a
share of all $N$ keys. At the dotted 1% line the four curves span 15% to 85%.

For $\alpha = 1$ the curve is a straight line on the log axis: each 10× more cache buys the same
~19 points. The reason: $H(k,1) = 1 + 1/2 + \dots + 1/k$ is close to the area under the curve $1/x$
from 1 to $k$, which is $\ln k$, and the leftover settles at 0.577 (Euler's constant), so
$H(k,1) \approx \ln k + 0.577$. Ten times more keys add $\ln 10 = 2.30$ to the sum, and
$2.30 / 12.09$ is 19%. This is the *diminishing returns* every cache sizing discussion runs into.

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
  lookup costs $t_1, t_2, t_{db}$ the average is $t_1 + (1-h_1) (t_2 + (1-h_2) t_{db})$: everybody
  pays $t_1$, the share that missed the first cache also pays $t_2$, and so on. An L1 with
  $h_1 = 0.5$ in front of an L2 with $h_2 = 0.9$ (on the L1's misses) sends $0.5 \times 0.1$ = 5% of
  the reads to the database.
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
explorer in `races.hpp` measures it: with one reader and two writers, *set-on-write* ends stale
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

**Latency.** A share $h$ of the requests hits and takes $t_h$; the rest, $1 - h$, misses and takes
$t_m$ (the miss also paid the lookup). The average is

```math
\bar{T} = h \cdot t_h + (1-h) \cdot t_m
```

With $t_h = 0.5$ ms and $t_m = 10.5$ ms: $h = 0.90$ gives $0.45 + 1.05 = 1.5$ ms; $h = 0.99$ gives
$0.495 + 0.105 = 0.6$ ms. The check verifies the formula against 40,000 sampled requests
(1.012 ms simulated vs 1.000 ms predicted at $h = 0.95$).

**Backend load** is what actually pages you. With $Q$ requests per second:

```math
\text{DB QPS} = Q \cdot (1 - h)
```

The database sees the **miss ratio**, so equal steps in hit ratio are *not* equal steps in load:

| hit ratio | DB QPS at 100,000 req/s | mean latency | simulated p50 | simulated p99 |
|---|---|---|---|---|
| 80% | 20,000 | 2.50 ms | 0.52 ms | 20.29 ms |
| 90% | 10,000 | 1.50 ms | 0.47 ms | 17.64 ms |
| 95% | 5,000 | 1.00 ms | 0.46 ms | 13.41 ms |
| 98% | 2,000 | 0.70 ms | 0.45 ms | 9.97 ms |
| 99% | 1,000 | 0.60 ms | 0.44 ms | 2.23 ms |
| 99.5% | 500 | 0.55 ms | 0.44 ms | 1.66 ms |

*(`./run caching/cache_sim`.)* The **p50** and **p99** are *percentiles*: 50% and 99% of the
requests are faster than that. The simulated latencies are random. A hit takes 0.5 ms on average
and a miss 10 ms more, both *lognormal*: most are a little below the average and a few slow ones
pull it up. That is why the p50 of a hit is not 0.5 ms but $0.5 \cdot e^{-0.125} = 0.44$ ms.

So "the value of a hit-ratio point" depends on where you are: 90% → 91% removes 10% of the
database load; 99% → 99.1% also removes 10%; 99% → 99.5% halves it. A drop from 99% to 98%
**doubles** database QPS. That is an incident, even though "it's only one point".

![Latency vs hit ratio](images/latency_vs_hit_ratio.svg)

**What to look at:** left, the x-axis is the *miss* ratio on a log scale. The p99 (green) comes
down slowly, from 25 ms to 10 ms, and falls off a cliff to ~2 ms when the miss ratio drops below
1%. As long as more than 1% of requests miss, the 99th percentile request *is* a miss. At 10%
misses it is one of the slowest tenth of the misses (17.6 ms); at 2% it is a typical one, since
half of the misses are slower (10.0 ms); below 1% it is a hit. The mean and p50 move far less. So if
your SLO is on p99, going from 90% to 98% hits almost halves it, but it stays the latency of a
miss; only a miss rate below 1% brings it down to about 2 ms. Right, database QPS falls by 10× for
each "nine" of hit ratio (10,000/s at 90%, 1,000/s at 99%, 100/s at 99.9%).

**Write ratio matters too.** With delete-on-write, the first read after a write is a miss,
*whatever the cache size*. Take a key that is read $R$ times and written $W$ times per second. If
two writes never come in a row, every write costs one miss, and the best possible hit ratio is
$1 - W/R$: one write per ten reads caps it at 90%. If reads and writes are mixed at random, some
writes follow another write and cost nothing extra. A read then misses only when the event just
before it was a write, which happens with chance $W/(R+W)$, so the cap is $R/(R+W)$. For one write
per ten reads that is $10/11$ = 91%, almost the same; for one write per two reads it is $2/3$ = 67%
instead of 50%. Twitter's 2020 study of its production cache clusters (case study in section 13)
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
to a node of a doubly linked list ordered by recency. From `policies.hpp` (`index` is the hash map
and holds the nodes themselves; its elements never move in memory, so the list can point at them):

```cpp
    bool access(Key key) override {
        if (const auto it = index.find(key); it != index.end()) {
            unlink(it->second);  // a hit makes the key the most recent one
            push_front(it->second);
            return true;
        }
        if (index.size() >= capacity) {
            Node& victim = *tail_.prev;  // the least recently used key
            unlink(victim);
            index.erase(index.find(victim.key));
        }
        Node& node = index[key];
        node.key = key;
        push_front(node);
        return false;
    }
```

The sentinels `head_` and `tail_` remove every special case. Cost per entry: two pointers plus the
map slot, ~50–100 bytes per key. The hidden cost is **concurrency**: every *hit* rewrites the list,
so a multi-threaded LRU needs a lock (or a striped/sharded design) on the read path. That is why
production systems approximate it: memcached bumps an item in its LRU at most once per 60 seconds
and uses a segmented LRU with background maintenance; Redis samples a handful of keys
(`maxmemory-samples`, default 5) and evicts the least recently used of the sample.

**CLOCK** approximates LRU with one bit per slot: a hit only sets `used_[slot]` (no lock, no
pointer surgery); on a miss the hand sweeps, clearing set bits (a second chance) and evicting the
first slot whose bit is clear. On 150 random traces the check finds it identical to "second-chance
FIFO", and below it lands within 2 points of LRU (slightly above on Zipf). Page caches
and database buffer pools use CLOCK variants for this reason: LRU quality at FIFO cost.

**LFU** evicts the least *frequently* used key. The O(1) version (Shah, Mitra & Matani, 2010)
keeps one ordered bucket per frequency and the minimum non-empty frequency:

```cpp
    void bump(Key key) {
        const i64 f = index[key]++;
        KeyQueue& bucket = buckets.at(f);
        bucket.erase(key);
        if (bucket.empty()) {
            buckets.erase(f);
            if (min_freq == f) min_freq = f + 1;  // the key moved up, so the minimum moved up with it
        }
        buckets[f + 1][key] = true;
    }
```

A new key always enters bucket 1, so after a miss `min_freq = 1`, which is why no search is ever
needed. Under a *stationary* Zipf workload LFU is excellent: frequency is exactly the popularity
signal. It has two classic failure modes, both visible in this folder:

- **Stale popularity**: yesterday's hot key keeps its huge count and is never evicted (part 2 of
  `cache_visual.cpp`); on the shifting-hot-set trace LFU scores 45.4% vs LRU's 58.5%. Fix: **aging**
  (halve all counts periodically as W-TinyLFU does, or decay them with time as Redis LFU does).
- **New keys can't compete**: a newcomer starts at 1 and is the first victim. Fix: decide
  admission on an *estimated* frequency that includes history from before it was cached (TinyLFU).

The check compares the four O(1) implementations with naive O(n) references (lists, timestamps, a
search through the whole cache for the minimum) on 150 random traces each: identical hit/miss
sequences and identical resident sets at every step.

## 6. Eviction II: ARC, W-TinyLFU, S3-FIFO and Belady's ceiling

**The problem.** LRU is flushed by one large scan (a backup, a crawler) and by loops slightly
larger than the cache; LFU fails when popularity shifts. Modern policies combine both signals and
cheaply reject "one-hit wonders" (keys requested once, a large share of keys in most traces).

**ARC** (Megiddo & Modha, FAST 2003) keeps two LRU lists of resident keys, T1 (seen once recently)
and T2 (seen at least twice), plus two **ghost** lists B1, B2 of recently evicted keys (keys only);
in the code they are `t1`, `t2`, `b1` and `b2`. The target size `p` of T1 adapts: a hit in ghost B1
means T1 was too small (`p` grows), a hit in B2 means T2 was too small (`p` shrinks). A scan only
ever enters T1; the frequently used keys sit in T2 and survive. The check verifies ARC's invariants
on 24,000 random accesses: with $c$ the capacity and $\lvert T_1 \rvert$ the number of keys in T1,
$\lvert T_1 \rvert + \lvert T_2 \rvert \le c$, $\lvert T_1 \rvert + \lvert B_1 \rvert \le c$, all
four lists together $\le 2c$, and $0 \le p \le c$. ARC was patented by IBM, which historically kept
it out of some open-source projects (PostgreSQL 8.0 shipped ARC, swapped it for 2Q in 8.0.2 over the
patent, and moved to a CLOCK sweep in 8.1 to cut lock contention); ZFS's ARC is the best-known
deployment.

**W-TinyLFU** (Einziger, Friedman & Manes, ACM TOS 2017; the policy inside Java's Caffeine
library) splits the cache into a 1% **window LRU** and a 99% **main segmented LRU** (20%
probation + 80% protected), and puts an **admission filter** between them. Every access is
counted in a count-min sketch: a few rows of small counters; a key adds 1 to one counter per row,
and the smallest of its counters is the estimate. The counters have 4 bits. When the sketch has
counted $10 \times$ capacity accesses it halves every counter and also its count of accesses, so
from then on this happens every $5 \times$ capacity accesses. A key pushed out of the window is
admitted to main only if it is more popular than main's victim:

```cpp
    void admit(Key candidate) {
        // ... while main has room, every candidate gets in
        KeyQueue& source = probation_.empty() ? protected_ : probation_;
        const Key victim = source.front().first;
        if (sketch_.estimate(candidate) > sketch_.estimate(victim)) {
            source.erase(victim);  // the newcomer has earned its place
            index.erase(victim);
            add_to_probation(candidate);
            ++admitted;
        } else {
            ++rejected;  // one-hit wonder: dropped, main untouched
        }
    }
```

The sketch costs a few bytes per cached key instead of a counter per *ever-seen* key, and the
halving gives aging for free. The check confirms the sketch's two properties on 20,000 Zipf events.
It never undercounts (0 of 2,361 keys), because keys that share a counter can only add to it. And
the error stays below $\frac{e}{w} N$, where $e \approx 2.718$, $w$ is the number of counters per
row and $N$ the number of events: $2.718 / 256 \cdot 20{,}000 = 212$ counts here. The theory allows
exceptions: with $d$ rows, a key breaks this bound with a chance of at most $e^{-d}$, 1.8% for our 4
rows. In the check none does.

**S3-FIFO** (Yang et al., SOSP 2023) uses only FIFO queues: small S (10%), main M (90%) and a
ghost G (keys only, as many as M holds). Every key has a 2-bit counter (capped at 3) that a hit
bumps. New keys enter S; when S needs room its oldest key moves to M if it was **hit twice** while
in S, otherwise it is evicted and remembered in G; a miss found in G goes straight to M; M is a
FIFO that re-inserts a key whose counter is positive, decrementing it (*lazy promotion*). The
insight is **quick demotion**: most newcomers are one-hit wonders, so evict them early; and a hit
only bumps a counter, so reads need no lock. The default `promote_hits = 2` follows the authors'
description; `promote_hits = 1` is the more permissive variant some write-ups describe, and on these
traces it differs by under a point except on the loop, where it scores 75.1% instead of 82.1%.
Part 3 of `cache_visual.cpp` shows an 8-key scan dying in S while keys 1–3, each used three times,
survive in M; an LRU of the same size loses all three.

**Belady's MIN** (1966) evicts the key used farthest in the future. No real cache can run it, but it
is the **ceiling**. The check confirms that on 200 small traces by trying every possible eviction,
and none of the seven online policies beats it on 40 larger ones. Why it holds for every trace is a
swap argument. Take any schedule that at some point evicts $x$ although another resident key $y$ is
needed later than $x$. Evict $y$ instead, then copy the old schedule with $x$ in the place where it
kept $y$. Until $x$ is needed, both hit and miss alike. Then the old schedule has to fetch $x$. The
new one still has it (unless the old one had dropped $y$ in the meantime; then both caches are the
same anyway), and the fetch it saves pays for bringing $y$ back. So a swap never adds a miss, and
enough swaps turn any schedule into Belady's. The gap to Belady is the most a smarter policy could
still win; beyond it you need memory.

Results from `./run caching/cache_sim` (10,000 keys, 60,000 requests, hit ratio over the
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

![Hit ratio vs cache size](images/hit_ratio_curves.svg)

**What to look at:** two clusters. The recency-only policies (FIFO, LRU, CLOCK) sit together at the
bottom; the frequency-aware ones (LFU, ARC, W-TinyLFU, S3-FIFO) sit together up to ~14 points
higher; Belady (dashed) is another 3–14 points above them. The gap is widest for small caches and
low skew: at $\alpha = 0.8$ and 0.1% of keys, LRU gets 2.9% and W-TinyLFU 10.5%, a 3.6× difference
in hits. At 20% of the keys and $\alpha = 1.2$ every online policy is within 4 points: with enough
memory and enough skew, the policy matters much less than the size. In hit-ratio terms the gap looks
small; in miss terms (what the database sees) 76.6% → 80.5% is 23.4% → 19.5% misses, 17% less
database load for zero extra RAM.

![Scan, loop and shifting popularity](images/scan_and_shift.svg)

**What to look at:** left, the scan-polluted trace (a 1,000-key one-time scan every 2,000 requests)
costs LRU ~8 points against the scan-resistant policies. The loop of 1,100 keys in a 1,000-entry
cache is LRU's worst case: each key is evicted just before it is needed, so every recency-based
policy (and ARC and in-cache LFU) scores exactly 0%, while W-TinyLFU's admission filter keeps most
of the loop resident (86.5%, Belady 90.9%), and S3-FIFO's ghost queue sends returning loop keys
straight to M (82.1%). On a loop of $n$ keys no policy that first stores every key it reads can
exceed $(C-1)/(n-1)$, here $999/1{,}099$ = 90.9%: one slot is always taken by the key just used, and
only the other $C - 1$ can hold keys until their next turn. Right, hit ratio per 1,500 requests on
the shifting-hot-set trace: at every phase change (dotted) all policies dip, but LFU (brown) never
recovers, because the previous phases' winners hold counts the new hot keys can't beat; it ends ~25
points below the others. ARC and S3-FIFO adapt fastest here; W-TinyLFU recovers once its sketch
halves.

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
since its previous access, plus one), and an LRU of size $C$ hits exactly when $d \le C$. In the
trace `a b c a b` the second `a` has distance 3 (`b` and `c` came in between), and so has the second
`b`: an LRU of size 3 hits both, one of size 2 hits neither. One pass computes all the distances,
and the hit ratio at size $C$ is the share of accesses whose distance is at most $C$ (a curve called
the CDF, the cumulative distribution, of the distances). `stack_distances` uses a Fenwick tree over
"is this position the latest access of its key?" to count the distinct keys in between in O(log n):

```cpp
        const auto [it, first_time] = last.try_emplace(trace[i], i);
        if (first_time) {
            out.push_back(std::nullopt);  // cold miss
        } else {
            const i64 prev = it->second;
            out.push_back(latest.prefix(i) - latest.prefix(prev + 1) + 1);  // distinct keys since prev
            latest.add(prev, -1);
            it->second = i;
        }
        latest.add(i, 1);
```

The check confirms the one-pass curve equals six separate simulations exactly (e.g. $C = 100$:
38.9%, $C = 1{,}000$: 80.9% on a Zipf 0.9 trace). Production systems use sampled versions of
this idea (SHARDS-style spatial sampling) to compute live miss-ratio curves per tenant.

**Not every policy is a stack algorithm.** FIFO isn't, and the check's negative control
reproduces **Belady's anomaly** on the classic trace `1 2 3 4 1 2 5 1 2 3 4 5`: FIFO with 3
frames has 9 misses, with 4 frames **10**; LRU goes 10 → 8. More memory, more misses. For
non-stack policies you must simulate each size.

**3. Che's approximation: a formula, no trace.** Under independent requests, LRU behaves as if every
key stayed in the cache for exactly $T$ requests after its last access. This **characteristic time**
$T$ follows from the size. A request is for key $i$ with probability $p_i$, so the chance that key
$i$ is requested at least once within $T$ requests is about $1 - e^{-p_i T}$, if $p_i$ is small (a
key that gets one request in 1,000, watched for 1,000 requests: $1 - e^{-1}$ = 63%). Add these
chances up over all keys and you have the expected number of *different* keys within $T$, which must
fill the cache. And a request hits if its key was also requested within the last $T$, so the hit
ratio is the same chance, averaged over the keys with their probabilities $p_i$:

```math
\sum_{i=1}^{N} \left(1 - e^{-p_i T}\right) = C, \qquad h_{\text{LRU}} = \sum_{i=1}^{N} p_i \left(1 - e^{-p_i T}\right)
```

`che_time` solves the first equation by *bisection*: the left side only grows with $T$, so start
with an interval that must contain $T$ and halve it 60 times. `che_lru_hit_ratio` then evaluates the
second. Against the simulated LRU (10,000 keys, $\alpha = 0.8$, 200,000 requests) it is accurate to
a fraction of a point at every size:

| Cache size | simulated LRU | Che | ideal (top-C pinned) |
|---|---|---|---|
| 10 (0.1%) | 2.83% | 2.82% | 13.15% |
| 100 (1%) | 15.63% | 15.66% | 30.00% |
| 500 (5%) | 33.25% | 33.12% | 47.56% |
| 1,000 (10%) | 43.66% | 43.67% | 57.06% |
| 2,000 (20%) | 56.87% | 56.77% | 67.98% |

With `zipf_buckets` (keys of similar popularity grouped into 2,000 log-spaced buckets) the same
formula handles a billion keys in milliseconds; the check confirms that bucketing changes the answer
by at most 0.001 percentage points. That is how the cost model of section 12 gets LRU hit ratios for
a $10^9$-object catalogue without a $10^9$-entry trace.

![LRU, Che and the ideal](images/lru_che.svg)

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

**The stale-set race.** `races.hpp` enumerates every interleaving of readers (`get`, `db.read`,
`set`) and writers (`db.write`, `delete`) and counts the schedules that leave the cache holding a
value different from the database after everyone finished (stale until the TTL). One reader (3
steps) and one writer (2 steps) can interleave in $5! / (3! \cdot 2!) = 10$ ways: all orders of 5
steps, divided by the orders within each process, which are fixed.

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
`races.hpp` (`w` is the shared world, `me` the reader's private variables):

```cpp
        if (protocol == Protocol::Lease) {
            const bool valid = me.token && w.lease == me.token;
            if (valid) {
                w.cached = {me.value, me.version};
                w.lease.reset();
            }  // else a delete intervened: the value may be old, so the cache refuses it
            ...
```

In the bad schedule the delete kills lease 1, so the late `set(v0)` is rejected (part 4 of
`cache_visual.cpp`). The token doubles as herd protection: Facebook issues a lease per key at most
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

### What a TTL costs: lazy and active expiry (Redis)

**The problem.** A TTL is a promise that a key *may* be deleted, not that its memory is freed. A
key that nobody reads again (an abandoned session, a one-off computation) still occupies RAM until
something removes it, and something has to spend CPU finding it.

**The mechanism.** Redis removes expired keys two ways. *Lazily*: a command that touches an expired
key deletes it and reports a miss. *Actively*: ten times a second (`hz 10`) a slow cycle tests 20
keys that have a TTL, deletes the expired ones, and repeats while more than 10% of a sample was
expired (Redis 6 and later; the older documentation describes a 25% rule), but never for more than
25% of the 100 ms period. When that budget runs out, or the estimated stale share is high, it also
runs 1 ms fast cycles from the event loop, at most every 2 ms (`expire.c`; raising
`active-expire-effort` from 1 toward 10 tests more keys, allows more time and accepts fewer stale
keys). `expiry.hpp` simulates that loop, sampling at random where Redis 6+ walks the table with a
cursor (the hedge below the table says what that changes), at 1 µs per tested key (an assumption):

```cpp
// expiry.hpp, ExpiringStore::active_cycle (abridged)
for (int i = 0; i < tested; ++i) {  // test 20 random keys that have a TTL
    const auto slot = static_cast<std::size_t>(rng_.below(static_cast<i64>(items_.size())));
    used += config.us_per_key;
    if (items_[slot].expires <= now) {
        remove(slot);
        ++expired;
    }
}
if (used >= budget) {
    ran_out_of_time = true;
    break;  // resume in the next cycle; fast cycles will follow
}
if (expired <= config.stale_threshold * tested) break;  // few enough stale keys in this sample
```

**How many dead keys stay behind.** Let $N$ keys have a TTL, $S$ of them already expired (*stale*),
and let $E$ more expire every second. The sampler tests $k = 20$ keys $hz = 10$ times a second. Each
of these 200 tests finds a stale key with chance $S/N$. In balance it finds as many per second as
expire:

```math
hz \cdot k \cdot \frac{S}{N} = E, \qquad \text{so} \qquad \frac{S}{N} = \frac{E}{hz \cdot k}
```

With 5 expiries per second that is 5/200 = 2.5% of the keys. It holds while the stale share stays
below the 10% that makes a cycle repeat.

**The numbers** (`./run caching/expiry`; reads touch only the newest 1,000 keys, so old keys
are never read again):

| Scenario | Expired but resident | CPU spent expiring | Why |
|---|---|---|---|
| 5 keys/s expire, ~5,125 keys | 2.47% (formula 2.50%) | negligible | the balance above; 200 tests per second reach a given key once in $N / 200$ = 26 s on average, so that is how long a never-read key lingers |
| 2,000 keys/s, slow cycle only | 30.7% | 0.65% | a cycle stops at the first sample with ≤ 2 of 20 expired, and it has to delete $E/hz = 200$ keys: that needs ~31% stale (next paragraph) |
| 2,000 keys/s, slow + fast cycles | 14.4% | 1.38% | only the stale share of the tests deletes a key, so CPU ≈ $E$ × cost per test / stale share = 2,000 × 1 µs / 0.144 |
| 2,000 keys/s, lazy only | 80% after 300 s and rising | 0 | 598,200 keys resident for ~120,000 live ones |

**Where the 31% comes from.** With a stale share $s$, a sample of 20 deletes $20 s$ keys on average,
and it is the last one of the cycle with chance $P$ = Pr(at most 2 of 20 are expired). So a cycle
takes $1/P$ samples on average and deletes $20 s / P$ keys. At $s = 0.307$ the chance $P$ is 0.0307:
33 samples of 6 keys, the 200 that expire every 100 ms. With fewer stale keys the cycles stop
earlier and delete less than that, so the share climbs back to 31%.

So **budget 10–20% of TTL'd memory for keys that are already dead** at high expiry rates, and do
not size a cache from "live keys × value size". Replicas do not expire keys on their own: they
wait for the primary's `DEL`, so their memory follows the primary's sampler.

**Hedge: Redis samples with a cursor, not at random.** Since Redis 6 the active cycle walks the
expires table incrementally with a cursor, visiting every key once per pass of about
$N / (hz \cdot k)$ seconds. At low rates an expired key therefore waits for the cursor to reach it,
about half a pass on average and at most about one. The random sampler can miss the same key again
and again, like rolling a die until a six comes up: a chance of 1 in 6 per roll takes 6 rolls on
average, and a chance of 1 in $N$ per test takes $N$ tests, which is a whole pass. With the cursor,
expect a stale fraction nearer $E / (2 \cdot hz \cdot k)$ (~1.25% in the first row, not 2.50%) and a
never-read key gone within about $N/200$ s. The 2,000 keys/s rows are set by the stop rule and the
CPU budget, not by how keys are picked, so treat them as the order of magnitude.

**Expiry storms.** Write 500,000 keys with the same 60 s TTL (a warm-up, a batch import, a
synchronized refresh) and at t = 60 s the slow cycle runs into its 25 ms budget 9 times in a row,
fast cycles fill the gaps, and up to **63%** of a 100 ms window goes to deleting keys; each slow
cycle blocks every client for **25 ms**. With TTL × U(0.8, 1.2) the same deletions spread over
24 s: the longest block is 0.8 ms and the peak share 14%. The fix is the avalanche fix of
section 10, TTL jitter, for the same reason. (Memcached reclaims expired items lazily and with a
background LRU crawler; Segcache groups items by TTL so expired data is dropped a segment at a
time.)

![Lazy and active expiry](images/expiry.svg)

**What to look at:** left, the resident share of expired keys: lazy-only (red) climbs toward 80%
and keeps going because nobody reads old keys; the slow cycle alone (orange) flattens at ~31%;
with fast cycles (green) it hovers at ~14%, just above the 10% repeat threshold (dotted). Right,
the storm: one shared TTL produces a one-second wall at 63 ms of expiry work per 100 ms, far
above the 25 ms slow-cycle budget line, while jittered TTLs turn it into a 20-second plateau
around 10 ms.

## 9. Stampedes: coalescing, leases, XFetch and stale-while-revalidate

**The problem.** A key that serves $\lambda$ requests per second expires. Recomputing it takes
$\delta$ seconds (a slow query, a fan-out, a model call). Every request that arrives during those
$\delta$ seconds also misses and also recomputes. The number of identical backend queries per
expiry is, on average (that is what $E[\dots]$ means), the first miss plus everyone who arrives
during the recompute:

```math
E[\text{calls per expiry}] = 1 + \lambda \delta
```

At $\lambda = 2{,}000$ req/s and $\delta = 200$ ms that is **401 copies of the same query within
200 ms**, and if those queries slow the database down, $\delta$ grows and the herd grows with it.
`stampede.hpp` simulates it on simulated time with seeded *Poisson* arrivals: requests that come
independently of each other at a steady average rate. Over three seeds the check measures 399 calls
per expiry against the formula's 401.

**Three protections, and none for comparison** (`./run caching/stampede`: one key, 2,000 req/s,
TTL 5 s, recompute 200 ms, 30 s simulated):

| Strategy | Backend calls | Refresh episodes | Calls per episode | Clients that waited | p99 wait | Stale responses |
|---|---|---|---|---|---|---|
| none | 2,038 | 5 | 407.6 | 2,038 | 200 ms | 0 |
| singleflight | 5 | 5 | 1.0 | 2,166 | 142 ms | 0 |
| XFetch ($\beta = 1$) | 27 | 7 | 3.9 † | 27 | 0 ms | 0 |
| stale-while-revalidate | 5 | 5 | 1.0 | **0** | 0 ms | 2,166 |

† Only 7 refresh episodes in 30 s, so 3.9 is noisy; over 300 s the same program measures 2.77
calls per episode (74 episodes), against the derived $e^{1/\beta} = 2.72$ below.

**Singleflight / request coalescing.** The first miss starts the query; concurrent misses wait on
the same in-flight result (Go's `singleflight`, a "promise cache"). The check finds exactly one
backend call per key per expiry and a maximum wait of $\delta$. The price: everyone arriving during
the recompute waits: 2,166 clients, 3.6% of the requests. They arrive at any moment of the 200 ms,
so their waits are spread evenly between 0 and 200 ms. The slowest 1% of all requests are the
slowest 28% of these waiters, so the p99 wait is about $200 \cdot 0.72 = 144$ ms (measured 142). And
it is **per process**: 500 app servers still send up to 500 queries. Fleet-wide coalescing needs the
cache to arbitrate (memcache leases) or a short distributed lock (`SET k:lock NX PX 5000`) with its
own failure modes (see fencing in [`../consensus/`](../consensus/)).

**XFetch: probabilistic early expiration** (Vattani, Chierichetti & Lowenstein, VLDB 2015). Each
request on a still-valid key recomputes early with a probability that rises as expiry approaches:

```cpp
                const double gap = k.expiry - now;
                if (!fresh) answered = start_call(key, now, Reason::Miss);
                else if (-k.delta * s.beta * std::log(1.0 - rng.random()) >= gap)
                    answered = start_call(key, now, Reason::Early);  // refresh before expiry
```

*What chance does that line give?* For a random number $u$, uniform between 0 and 1,
$-\delta\beta \ln u \ge g$ means $u \le e^{-g/(\delta\beta)}$, and a uniform number is that small
with exactly this probability. So a request that comes $g$ seconds before expiry triggers a
recompute with probability $e^{-g/(\delta\beta)}$: with $\delta\beta = 0.2$ s that is 0.7% at one
second and 37% at 0.2 seconds.

*When does the first one trigger?* With $\lambda$ requests per second, triggers come at a rate of
$\lambda e^{-g/(\delta\beta)}$ per second. The average number of triggers up to the moment when $g$
seconds are left is the area under that rate, $\lambda\delta\beta e^{-g/(\delta\beta)}$, and a
Poisson count with average $m$ is zero with probability $e^{-m}$. So the gap $G$ that is left at the
first trigger is $g$ or less with probability $\exp(-\lambda\delta\beta e^{-g/(\delta\beta)})$. This
is the *Gumbel* distribution, and its average is known ($\gamma$ is Euler's constant of section 1):

```math
E[G] = \delta\beta \left(\ln(\lambda\delta\beta) + \gamma\right), \qquad \gamma \approx 0.5772
```

For $\lambda = 500$, $\delta = 0.2$ s, $\beta = 1$: $E[G] = 0.2 (\ln 100 + 0.577) = 1.04$ s before
expiry; the check measures 1.02 s over 235 refreshes.

*How many calls per refresh?* Requests that arrive while the first early recomputation runs can
trigger too. On average that is the area under the same rate while the gap shrinks from $G$ to
$G - \delta$: $X (e^{1/\beta} - 1)$ with $X = \lambda\delta\beta e^{-G/(\delta\beta)}$. By the
formula for $G$, $X$ exceeds $x$ with probability $e^{-x}$, and such a number is 1 on average. So
the first call brings $e^{1/\beta} - 1$ others with it, and

```math
E[\text{calls per refresh}] = e^{1/\beta}
```

which is 2.72 at $\beta = 1$ (measured 2.62) and 1.65 at $\beta = 2$. The key never actually expires
under load (0 blocking misses in the check) and no coordination is needed. Larger $\beta$ refreshes
earlier with fewer duplicates. The failure mode is low traffic: at $\lambda\delta\beta \ll 1$ nobody
triggers early and you get a plain miss.

**Stale-while-revalidate** (RFC 5861 for HTTP). After a soft TTL, serve the stale value at once
and trigger one coalesced background refresh; a hard TTL bounds the staleness. No client ever
waits (the check confirms it), at the price of up to one refresh-time of extra staleness (2,166
stale responses here). CDNs use it, with `stale-if-error` (serve stale when the origin is down).

![Stampede strategies](images/stampede.svg)

**What to look at:** the y-axes differ by a factor of about 100. Top left, no protection: each
expiry produces a 200 ms burst of ~100–120 backend queries per 50 ms window (1,229 calls in 21 s for
3 expiries). Top right and bottom right, singleflight and stale-while-revalidate: exactly one query
per expiry. The difference between them is in the titles: singleflight made 1,698 clients wait, SWR
made zero wait and served 1,698 stale responses instead. Bottom left, XFetch: refreshes happen
*before* the TTL (at ~3.9 s, ~7.7 s, ... rather than at 5 s, the dotted line), occasionally two or
three at once (the $e^{1/\beta}$ duplicates), and only the 10 clients that did the recomputation
waited.

In practice you combine them: in-process singleflight + leases (or SWR) at the cache + TTL jitter.

## 10. Avalanches, cold starts and penetration

**Avalanche: many keys expire together.** A deploy, a cache flush or a migration writes thousands
of keys within seconds, all with the same TTL; exactly one TTL later they all expire together and
the database sees the cold-start load again, every TTL, forever (unless traffic randomizes it).
The same program with 2,000 keys (Zipf 0.8), 20,000 req/s, a 20 s TTL and singleflight on every key:

| Scenario | Backend calls in 60 s | Peak backend QPS (100 ms windows) |
|---|---|---|
| cold start (empty cache at t = 0) | 6,000 | 8,420 (at t = 0) |
| all keys written at t = 0, same TTL | 4,000 | 8,840 (at t = 20 s) |
| all keys written at t = 0, TTL × U(0.8, 1.2) | 4,827 | **370** (at t = 21.5 s) |

![Avalanche and TTL jitter](images/avalanche.svg)

**What to look at:** the red line is silent for 20 s and then spikes to 8,840 queries/s, the same
height as the cold start (grey) at t = 0, and again at t = 40 s: synchronized expiry *is* a cold
start, on a timer. The grey cold-start line also echoes at 20 s and 40 s, because the hot keys it
loaded at t = 0 are themselves synchronized. The green line (±20% jitter) spreads the same refreshes
over 16–24 s at ~250–370/s: a **24× lower peak** for zero cost. Jitter makes the total slightly
higher here (4,827 vs 4,000 calls in 60 s, because shorter TTLs refresh more often), which is
irrelevant next to the peak. The check reproduces the effect at a smaller scale (4,370 → 250 QPS).

**Cold start and warm-up.** A new cluster, a full restart or a region failover starts at 0% hits
(the grey spike). Never restart all cache nodes at once; warm before serving (replay recent keys,
or, like Facebook's cold cluster warmup, fill misses from a warm cluster); persist across restarts
where allowed (Redis RDB/AOF); load-test the cold path (the Amazon Builders' Library argues a
service must survive an empty cache); and put admission control on the database
([`../reliability/`](../reliability/)) so a cold cache degrades latency instead of collapsing it.

**Penetration: requests for keys that don't exist.** They are never cached, so a buggy client or
an attacker with random IDs goes straight to the database. Fixes: **negative caching** ("not
found" with a short TTL, deleted when the key is created); a **Bloom filter** of existing keys
(no false negatives; at 10 bits per key and 7 hashes, $(1 - e^{-7/10})^7$ = 0.8% false positives,
derived in [`../probabilistic/`](../probabilistic/)); ID validation and per-client rate limits.

**When the cache itself fails.** A dead node's keys go to the database (or to the next ring node,
which misses on all of them). Facebook's **gutter pool**, a small set of spare servers, takes
over failed servers' keys with short TTLs, turning a failure into gutter misses instead of a
database storm. Decide in advance whether you **fail open** (serve without the cache, shed load)
or **fail closed** (errors or degraded results): the database will not absorb 20× its load.

## 11. Hot keys and the distributed cache

**The problem.** Beyond one node you shard with consistent hashing
([`../partitioning/`](../partitioning/)). That balances **keys**, not **load**: one key always
lives on one shard.

`./run caching/hot_keys` (16 shards with 100 virtual nodes each, 100,000 keys, Zipf 1.1,
100,000 req/s):

| Scheme | Keys per shard, max/mean | Load max/mean | Hottest shard | Its top key's share of its load |
|---|---|---|---|---|
| baseline (ring only) | 1.15 | **3.03** | 18,921 req/s (mean 6,250) | 70.7% |
| + in-process L1 (100 keys, 1 s TTL, 50 app servers) | 1.15 | 1.25 | 4,346 req/s (mean 3,475) | 5.5% |
| + top-10 keys replicated as 8 copies | 1.15 | 1.46 | 9,140 req/s (mean 6,250) | 36.3% |

The single hottest key is ~14% of all requests at $\alpha = 1.1$; whichever shard owns it runs at
3× the average, and adding shards doesn't help.

![Hot keys](images/hot_keys.svg)

**What to look at:** left, shard 9 owns key 0 and runs at 18,921 req/s while the typical shard
serves 3,000–7,000: this is the shard that pages you, and capacity planning on the *mean* hides it.
Middle, a tiny in-process L1 (100 entries, 1 s TTL) absorbs 44% of all reads (a hot key costs each
app server about one fetch per second, i.e. at most 50/s fleet-wide instead of 14,000/s) and
flattens the shards to max/mean 1.25. Right, replicating the 10 hottest keys as 8 copies
(`key#0..key#7`, read a random copy) cuts the hottest shard in half but keeps some imbalance (copies
of different hot keys can collide on one shard), and every write must now update 8 copies.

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
| 30% | 1,230 | 82.0% | 12,300 | 11 | 16,500 | 28,800 |
| **29.3% (exact optimum)** | 1,201 | 81.7% | 12,007 | 11 | 16,500 | **28,507** |
| 50% | 2,050 | 89.3% | 20,500 | 7 | 10,500 | 31,000 |
| 100% | 4,100 | 100% | 41,000 | 1 | 1,500 | 42,500 |

![Cost curve](images/cost_curve.svg)

**What to look at:** the total (black) falls steeply at first (a 4 GB cache already removes a third
of the database bill) and has a broad, flat bottom between 20% and 40% of the catalogue: a sawtooth,
because database capacity comes in whole nodes (the red staircase) and each node saved makes a dip
just right of its step. `cost_optimum` finds the lowest dip exactly: **\$28,507/month at 29.3%**
(1,201 GB, 81.7% hits, 11 database nodes), the black dot; the table's grey squares at 20% and 30%
sit within \$700 of it. That is a third of the uncached \$90,000. Past it every extra GB caches
objects so rarely requested that the RAM costs more than the database reads it saves, and caching
everything costs about 49% more than the optimum.

**The break-even rule (Gray's "five-minute rule", restated for caches).** Caching one object
costs $4.1 \times 10^{-6}$ GB × \$10 = \$0.000041 per month. Serving one request per second from the
database costs \$1,500 / 5,000 = \$0.30 per month. So caching an object pays off when its request
rate exceeds

```math
r^{*} = \frac{\$0.000041}{\$0.30 \text{ per (req/s)}} = 1.4 \times 10^{-4}\ \text{req/s} \approx \text{once every 2 hours}
```

Compare that with LRU. At the ~29% optimum Che's characteristic time (section 7, counted in
requests) is $T = 1.08 \times 10^9$ requests, and at 300,000 requests per second those take 3,600 s:
LRU keeps objects requested more often than roughly once an hour. Same order of magnitude as the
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
  per 10 s per key (`Protocol::Lease` in `races.hpp`); *delete, don't update*, driven by *mcsqueal*
  daemons tailing the MySQL commit log (CDC); a *gutter pool* for failed servers' keys (section 10);
  *regional pools* for large, rarely-used items; *mcrouter* for routing; cold cluster warmup; remote
  markers against cross-region lag.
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
  (`S3FIFO` in `policies.hpp`) then showed that quick demotion of one-hit wonders matches or beats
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
  key wait on one computation: request coalescing (`singleflight` in `stampede.hpp`).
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
- **Caches hide capacity debt.** At 99% hits the database is sized for 1% of reads; a 1-point drop
  doubles its load and a 2-point drop triples it. Track "database headroom if the hit ratio drops to
  X".
- **Hit ratios decay with growth** for $\alpha \le 1$ (section 1): re-run the cost curve yearly.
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

1. [Senior] Why do caches work, and when don't they?
   <details><summary>Answer</summary>

   Temporal locality and popularity skew: at Zipf $\alpha = 1$ the top 1% of 100,000 keys get ~62% of requests. They fail for uniform access over data much larger than the cache (hit ratio ≈ cache/data), for write-heavy keys (with $W$ writes per $R$ reads the hit ratio is at most $1 - W/R$ if writes never come twice in a row, and $R/(R+W)$ if they mix with the reads at random) and for mostly-unique requests.

   **Follow-up:** Keys are accessed uniformly, but each is read about 50 times in the minute after it is written; does a cache help? — Yes: that is temporal locality, not popularity skew. A cache holding the last minute of writes catches ~49 of 50 reads; size it by write rate × reuse window (Little's law), not by the number of keys.

   </details>

2. [Senior] Derive database load and mean latency as a function of the hit ratio $h$.
   <details><summary>Answer</summary>

   DB QPS = $Q(1-h)$; mean latency = $h t_h + (1-h) t_m$. At 100k req/s, 0.5 ms hits, 10.5 ms misses: 90% → 10,000 QPS and 1.5 ms; 99% → 1,000 QPS and 0.6 ms. Load follows the miss ratio, so 99% → 98% doubles it.

   **Follow-up:** The miss latency itself grows as misses rise; what happens to the formula? — $t_m$ becomes a function of database load $Q(1-h)$: near saturation a small drop in $h$ queues the database and inflates $t_m$ for every miss, so latency explodes before throughput does ([`../estimation/`](../estimation/) queueing). Keep headroom on the database, not just on the hit ratio.

   </details>

3. [Staff] Why is p99 still the latency of a miss at 98% hits?
   <details><summary>Answer</summary>

   While more than 1% of requests miss, the 99th-percentile request is a miss. At 90% hits it is one of the slowest tenth of the misses (simulated p99 17.6 ms), at 98% a typical miss (10.0 ms); only at 99% does it become a hit (2.2 ms). Move p99 by getting misses under 1% or by making misses faster.

   **Follow-up:** How do you get p99 under 2 ms without reaching 99% hits? — Make the misses not block: serve stale while revalidating, precompute hot values, coalesce concurrent misses, or speed up the miss path itself (a faster store, a covering index). p99 follows the slowest 1% of requests, so remove misses from that 1% or make them cheap.

   </details>

4. [Senior] Implement LRU with O(1) operations.
   <details><summary>Answer</summary>

   A hash map from key to a node of a doubly linked list in recency order, with head/tail sentinels. Hit: unlink, push after head. Miss: evict `tail.prev` (and its map entry), insert at head. `LRU::access` in `policies.hpp`, checked against a timestamp-scan reference.

   **Follow-up:** Every hit reorders a shared list; how do production caches avoid a global lock per hit? — Stripe the cache into many independent LRUs, use CLOCK-style reference bits, buffer hits and replay them in batches (Caffeine), or promote an item only if it was not promoted recently (memcached bumps an item at most about once a minute).

   </details>

5. [Senior] Implement LFU in O(1). What are its failure modes?
   <details><summary>Answer</summary>

   Key → frequency; frequency → ordered set of keys; track `min_freq`. Hit: move to bucket $f+1$ (bump `min_freq` if the bucket emptied). Miss: evict the oldest key of `min_freq`, insert at 1. Failures: stale popularity (45.4% vs LRU 58.5% on a shifting hot set) and new keys can't compete; fix with aging and sketch-based admission.

   **Follow-up:** How do you add aging to LFU cheaply? — Halve every counter periodically (TinyLFU's reset), decay counters with time (Redis's LFU mode decays its 8-bit logarithmic counter every `lfu-decay-time` minutes), or keep frequency only in a sketch that is reset.

   </details>

6. [Senior] What is CLOCK and why do buffer pools like it?
   <details><summary>Answer</summary>

   One reference bit per slot and a rotating hand: a hit sets the bit; eviction clears set bits (second chance) and takes the first clear slot. A hit is one store, no list update, no lock, and the hit ratio is within 2 points of LRU.

   **Follow-up:** When does CLOCK do worse, and what do real systems add? — When most reference bits are set the hand sweeps far (CPU) and degenerates to FIFO. Counters instead of bits (GCLOCK; PostgreSQL's usage count capped at 5) and CLOCK-Pro's hot/cold separation fix it.

   </details>

7. [Staff] What is Belady's MIN good for if no one can run it?
   <details><summary>Answer</summary>

   It evicts the key used farthest in the future and is optimal (checked by exhaustive search). The gap between your policy and Belady is the most a smarter policy can win at that size; beyond it you need memory.

   **Follow-up:** Belady reaches 90% and your W-TinyLFU 86% at this size; what next? — The policy headroom is 4 points, so the next gains come from memory (the hit-ratio curve), smaller objects (more per GB) or prefetching, which Belady's model of on-demand fetches does not capture.

   </details>

8. [Staff] How do ARC, W-TinyLFU and S3-FIFO resist scans?
   <details><summary>Answer</summary>

   ARC: scans only enter T1; repeated keys live in T2. W-TinyLFU: newcomers pass a 1% window and enter main only if the count-min sketch rates them above the victim. S3-FIFO: newcomers sit in a 10% FIFO and leave (as ghosts) unless hit twice there. All three ~45% vs LRU 36% on the scan-polluted trace.

   **Follow-up:** An attacker requests a flood of unique keys to flush your hot set; what protects you? — Admission: W-TinyLFU's sketch and S3-FIFO's small queue refuse one-hit keys (45% vs LRU's 36% on the scan trace), plus per-client rate limits and validating IDs before they reach the cache.

   </details>

9. [Senior] Why does LRU score 0% on a loop slightly larger than the cache?
   <details><summary>Answer</summary>

   With $C$ slots and $C+1$ keys in a loop, the LRU victim is always the next key needed. A policy
   that refuses some keys wins: W-TinyLFU gets 86.5% (Belady 90.9%) on 1,100 keys in 1,000 slots.

   **Follow-up:** A nightly job loops over 1.1× the cache; options besides changing the eviction policy? — Bypass the cache for the job (a flag or a separate pool), give it a small private ring buffer like PostgreSQL's sequential scans, or grow the cache past the loop size.

   </details>

10. [Staff] What is the LRU inclusion property and why does it matter?
    <details><summary>Answer</summary>

    LRU of size $C$ always holds a subset of LRU of size $C+1$, so each access has a stack distance and hits iff distance ≤ $C$: one pass (Mattson) gives the whole hit-ratio curve. FIFO lacks it (Belady's anomaly: 9 → 10 misses from 3 to 4 frames).

    **Follow-up:** Your cache runs W-TinyLFU, not LRU; how do you get its hit-ratio curve? — Mattson's single pass needs the inclusion property, so simulate several sizes on a sampled trace (SHARDS-style spatial sampling with scaled-down sizes) or run shadow caches of other sizes beside production.

    </details>

11. [Staff] Estimate an LRU hit ratio without a trace.
    <details><summary>Answer</summary>

    Che: solve $\sum_i (1 - e^{-p_i T}) = C$ for $T$, then $h = \sum_i p_i (1 - e^{-p_i T})$. With Zipf probabilities (bucketed for huge $N$) it matches simulation within ~0.3 points; compare with $H(C,\alpha)/H(N,\alpha)$ to see what a frequency-aware policy could add.

    **Follow-up:** Che predicts 47% at a 1% cache, production shows 30%; why? — The independent-reference model is violated: popularity drifts, one-hit wonders and scans, $\alpha$ estimated wrong, size-varying objects (byte vs object hit ratio) or TTLs expiring items before eviction would. Fit $\alpha$ from logs and replay real traces.

    </details>

12. [Senior] Compare cache-aside, write-through and write-behind.
    <details><summary>Answer</summary>

    Cache-aside: fill on miss, delete on write; the cache is optional; stale-set race. Write-through: synchronous writes to both; fresher, two non-atomic writes. Write-behind: write the cache, flush later; fast, but loses data if the cache dies, so only with an accepted loss window.

    **Follow-up:** Design a write-behind counter service that may lose at most 1 s of increments when a node dies. — Accumulate deltas in the cache, flush every second with an idempotency key per (node, interval), replicate or journal the pending deltas if 1 s is too much, and state the loss bound in the API contract.

    </details>

13. [Senior] Why delete on write instead of updating the cache?
    <details><summary>Answer</summary>

    Two writers can update the DB in one order and the cache in the other; the cache stays wrong until the TTL. Deletes commute. With 1 reader + 2 writers, set-on-write ends stale in 68/210 interleavings vs 24/210 for delete; leases take it to 0.

    **Follow-up:** Deletes now come from the commit log (CDC) with retries until acknowledged; can an entry still end up stale, and for how long? — Yes: a reader that missed *before* the write can still `set` the old value *after* the CDC delete lands (the stale-set race of question 14), and nothing deletes it again. Without leases or versioned sets it stays stale until its TTL, so the TTL is the real staleness bound; with them, staleness is bounded by the CDC lag (alert on its p99).

    </details>

14. [Staff] Walk through the stale-set race and two fixes.
    <details><summary>Answer</summary>

    Reader misses, reads v0, pauses; writer writes w1 and deletes; reader sets v0: stale until the TTL. Leases: the miss returns a token, the delete invalidates it, the late set is rejected. Versioned tombstones: the delete leaves a version, older sets are rejected. Both: 0 stale outcomes in all 25,200 interleavings of 2 readers + 2 writers.

    **Follow-up:** The lease holder crashes before filling; what do other readers see? — The lease expires after a bound (seconds); meanwhile readers wait, retry or get a stale value marked as such, and the next miss after expiry gets a fresh lease. The bound is your worst-case extra latency for that key.

    </details>

15. [Senior] What is a stampede? Quantify it.
    <details><summary>Answer</summary>

    A hot key expires and every request during the recompute also recomputes: $1 + \lambda\delta$ calls per expiry, 401 at 2,000 req/s and 200 ms (measured 399). If those queries slow the backend, $\delta$ and the herd grow together.

    **Follow-up:** What if the recompute time grows with the number of concurrent recomputes? — Positive feedback: a bigger herd slows the database, $\delta$ grows, the next herd is bigger, until the database collapses. Coalescing breaks the loop because the herd size no longer depends on $\delta$ (exercise 8).

    </details>

16. [Staff] Compare singleflight, leases, XFetch and stale-while-revalidate.
    <details><summary>Answer</summary>

    Singleflight: one call per key per process, others wait ≤ δ. Leases: the same fleet-wide, arbitrated by the cache. XFetch: clients refresh early with probability $e^{-g/(\delta\beta)}$; about $e^{1/\beta}$ calls per refresh, no blocking. SWR: serve stale after the soft TTL, refresh once in the background; nobody waits.

    **Follow-up:** Which for an expensive ML feature that may be at most 30 s stale and must never block? — Stale-while-revalidate with a soft TTL well under 30 s and a hard TTL of 30 s, one coalesced background refresh; XFetch if clients cannot coordinate; never singleflight on the user path.

    </details>

17. [Staff] Derive XFetch's lead time and duplicate count.
    <details><summary>Answer</summary>

    Triggers form a Poisson process of rate $\lambda e^{-g/(\delta\beta)}$; the first gap is Gumbel with mean $\delta\beta(\ln(\lambda\delta\beta) + 0.577)$ = 1.04 s at λ = 500, δ = 0.2 s (measured 1.02). Integrating over its recompute window gives $e^{1/\beta} - 1$ extra calls: 2.72 per refresh at β = 1 (measured 2.62).

    **Follow-up:** How do you pick $\beta$, and why does XFetch fail at low traffic? — Larger $\beta$ refreshes earlier with fewer duplicates ($e^{1/\beta}$) but recomputes more often; with $\lambda\delta\beta \ll 1$ nobody triggers early and the key simply expires, so pair it with singleflight or SWR for cold keys.

    </details>

18. [Senior] What is an avalanche and how do you prevent it?
    <details><summary>Answer</summary>

    Keys written together with one TTL expire together, recreating the cold-start load every TTL. TTL jitter (±10–20%), staggered warm-up and rolling restarts. ±20% jitter cut the simulated peak from 8,840 to 370 QPS.

    **Follow-up:** TTLs are jittered, yet every deploy still spikes the database; why? — The deploy flushes or restarts the cache: that is a cold start, not synchronized expiry. Use rolling restarts with warm-up, keep the cache tier out of application deploys, and protect the database with admission control.

    </details>

19. [Senior] What is cache penetration and how do you stop it?
    <details><summary>Answer</summary>

    Requests for nonexistent keys are never cached and always hit the DB (bugs, random-ID attacks). Negative caching with a short TTL, a Bloom filter of existing keys (~1% false positives at 10 bits/key), ID validation and per-client rate limits.

    **Follow-up:** IDs are deleted often; what breaks with a Bloom filter of existing IDs? — A standard Bloom filter cannot delete, so deleted IDs keep passing and the false-positive rate grows; rebuild it periodically, use a counting or cuckoo filter, and negative-cache the deleted IDs.

    </details>

20. [Staff] Consistent hashing balances keys. Why can one shard still melt?
    <details><summary>Answer</summary>

    Load follows popularity: at Zipf 1.1 one key is ~14% of traffic and lives on one shard (load max/mean 3.03 with keys at 1.15). Fix with an in-process L1 with a short TTL (1.25), replicated hot keys `key#i` (1.46), read replicas or split values; detect with a sketch or top-k.

    **Follow-up:** The hot key is write-hot (a counter), not read-hot; does an L1 help? — No: writes must reach the owner. Split the counter into N sub-keys (`k#i`) and sum on read, batch increments in the client, and cache the summed value for readers.

    </details>

21. [Senior] Memcached or Redis for a 2 TB look-aside cache? For a leaderboard?
    <details><summary>Answer</summary>

    Look-aside blobs: either; Memcached is multi-threaded and minimal, Redis adds replication and persistence but needs more shards. Leaderboard: Redis sorted sets (`ZADD`, `ZREVRANGE`); Memcached has only opaque values.

    **Follow-up:** Redis sits at 100% of one core while the host's other cores idle; options? — Shard into more Redis processes (Cluster), enable I/O threads (Redis 6+, network I/O only), pipeline and shrink values, or use a multi-threaded engine such as memcached for pure look-aside data.

    </details>

22. [Staff] Hit ratio fell from 97% to 94% after a deploy. What happened and what do you check?
    <details><summary>Answer</summary>

    Misses went 3% → 6%: database reads doubled. Check key or serialization changes (a cold namespace), TTL changes, a new L1 changing the L2's mix, a scan job, evictions and memory, hot shards. Roll back first if the database is near capacity.

    **Follow-up:** You roll back, yet the hit ratio stays at 94% for hours; why, and how long until it recovers? — The bad deploy filled memory with entries nobody will read again (a new key format) and evicted the hot set; rolling back does not restore it. Recovery is a re-warm: the dead entries must age out and the hot set refill at the miss rate, so with 50 million hot keys and 6,000 misses/s it takes on the order of $5 \times 10^7 / 6{,}000 \approx 8{,}300$ s, about 2.3 hours (less for the hottest keys, which come back first). Protect the database meanwhile (admission control, coalescing) or flush the dead namespace explicitly to speed it up.

    </details>

23. [Staff] A Redis instance's memory keeps growing although the number of live keys is flat. What
    is happening, and what do you do?
    <details><summary>Answer</summary>

    Expired keys that nothing has removed yet. Lazy expiry frees only keys that are read; active expiry tests 20 keys ten times a second and stops when ≤ 10% of a sample is stale, so at high expiry rates 10–30% of keys with a TTL can be dead but resident (`./run caching/expiry`: 14.4% with fast cycles, 30.7% with the slow cycle alone, 80% and rising with lazy expiry only). Check `expired_keys`, `expired_stale_perc` and `expired_time_cap_reached_count` in `INFO stats` and `expires` per database; then raise `active-expire-effort` (more CPU), spread TTLs, shorten TTLs that outlive their use, and rule out fragmentation and replication buffers.

    **Follow-up:** After a nightly import of 5 million keys with one TTL, p99 jumps to ~25 ms at the same time every night; why and how do you fix it? — An expiry storm: the slow cycle hits its 25 ms budget every 100 ms and blocks all clients while it deletes the batch (63% of the main thread in the 500,000-key simulation). Jitter the TTLs ±10–20%, enable `lazyfree-lazy-expire` so freeing memory happens on a background thread, or delete the old batch gradually with `UNLINK`.

    </details>

24. [Principal] How big should the cache be?
    <details><summary>Answer</summary>

    Hit-ratio curve (replay, Mattson, or Che with measured α) → DB nodes via $Q(1-h)$ → plus RAM cost → minimize. The model (300k req/s, $10^9$ × 4 KB, α = 0.9) is flat at 20–40% of the catalogue, ~\$29k/month vs \$90k uncached; break-even is about one request per object per 2 hours.

    **Follow-up:** Finance freezes cache spend while traffic doubles; what do you do? — At the same hit ratio the database load doubles. The break-even request rate of section 12 stays the same (it does not contain $Q$), but every object is now requested twice as often, so objects half as popular reach it and the optimal cache grows: in the model from 29% to 69% of the catalogue. Show the \$ curve. Within a frozen budget: compress and slim objects, switch to a frequency-aware policy (~17% fewer misses), move the cold tail to flash at a fraction of the \$/GB.

    </details>

25. [Principal] The database is sized for the 2% of reads that miss. What do you own?
    <details><summary>Answer</summary>

    A flush, failover or bad deploy sends 50× load to the database: a hidden single point of failure. Capacity for a partly cold cache, warm-up, cross-zone replicas, coalescing + SWR, load shedding at the database, game days that empty the cache, and an SLO on the tolerable hit-ratio drop.

    **Follow-up:** How do you prove the database survives a cold cache without causing the outage you fear? — Game days with a bounded blast radius: flush one shard or zone at low traffic, then larger; regular cold-path load tests in staging; verify that admission control sheds load before the database saturates, and alert on database headroom.

    </details>

26. [Principal] Product wants "always fresh" profiles and a 99.5% hit ratio.
    <details><summary>Answer</summary>

    Make freshness a number per data class: the writer's own reads need read-your-writes (primary or versioned keys); others tolerate seconds. CDC deletes + leases give staleness ≈ invalidation lag; and writes cap $h$, at $1 - W/R$ if they never come twice in a row (section 4), so check that 99.5% is reachable at all.

    **Follow-up:** Product accepts 'my own writes immediately, everyone else's within 2 s'; design it. — Clients carry the version of their last write and the cache serves them only versions at least that new (else read the primary); CDC deletes with a p99 invalidation-lag SLO under 1 s; L1 TTLs of 1–2 s; alert on invalidation lag.

    </details>

27. [Principal] Design caching for a global read-heavy API in 3 regions.
    <details><summary>Answer</summary>

    CDN edge for public responses (versioned URLs, SWR, tiered cache); per-region distributed cache replicated across zones; in-process L1 for hot keys. CDC invalidation per region, TTL as the bound, markers for cross-region lag. Coalescing + leases, jitter, negative caching. Watch DB QPS and p99 per region; rehearse a regional cold start.

    **Follow-up:** A region fails and its users move to a neighbour whose cache has never seen their keys; what happens and how do you prepare? — The neighbour's database sees the evacuees' cold misses on top of its own load. Keep N+1 database capacity per region or a replicated cache for hot keys, warm from the failed region's key list, and shed low-priority traffic first.

    </details>

## 17. Exercises

1. **Break LRU.** In `LRU::access` (`policies.hpp`) delete the two lines that relink a node on a
   hit, `unlink(it->second)` and `push_front(it->second)`. Predict which checks fail.
   <details><summary>Observed</summary>

   LRU becomes FIFO and five lines fail: "LRU == naive reference" (102 mismatches), "LRU linked
   list order == recency order", "LRU(C) contents subset of LRU(C+1)", "Mattson one-pass curve
   == LRU simulated", and even the Belady's-anomaly negative control, because "LRU" now shows the
   anomaly too (9 → 10 misses). The LRU "hit <=> resident" invariant still passes: a wrong
   policy can be perfectly self-consistent, which is why the naive reference exists.

   </details>
2. **Break the lease.** In `writer_steps` (`races.hpp`) delete the line
   `if (protocol == Protocol::Lease) w.lease.reset();` from `remove`.
   Predict the stale count for `lease` with 1 reader + 1 writer, then run the check.
   <details><summary>Observed</summary>

   Only "lease: zero stale outcomes in every interleaving" fails, and the check prints the stale
   counts: `1R+1W: 1 stale of 10, 2R+1W: 70 stale of 560, 1R+2W: 24 stale of 210, 2R+2W: 3,404
   stale of 25,200`. With 1 reader + 1 writer that is the same 1 of 10 as plain cache-aside. A
   lease that survives the delete lets the late `set` through.

   </details>
3. **Break XFetch.** In `simulate` (`stampede.hpp`) replace
   `-k.delta * s.beta * std::log(1.0 - rng.random())` with the constant `k.delta * s.beta`. What
   happens to calls per refresh and lead time? Which checks fail?
   <details><summary>Observed</summary>

   Every request in the last $\delta\beta$ = 0.2 s triggers. Exactly the two XFetch lines fail:
   the first early-recompute lead collapses to 0.20 s (formula 1.04 s) and calls per refresh jump
   to 99.99 (vs $e^{1/\beta}$ = 2.72) with 123 blocking misses: a stampede moved 0.2 s earlier. The
   randomness *is* the mechanism.

   </details>
4. **Add 2Q** (Johnson & Shasha, VLDB 1994): A1in FIFO, A1out ghosts, Am LRU. Add it to `ONLINE` and
   `make()` in `policies.hpp` (the invariant checks then cover it) and to the scan-resistance check;
   it should beat LRU by > 3 points on `scan_polluted`. *Success:* 0 invariant violations over
   24,000 accesses, and on `scan_polluted(5000, 1.0, 40'000, 2000, 1000, 7)` at capacity 300 a hit
   ratio ≥ 38.6% (LRU 35.6%; ARC 43.0%, W-TinyLFU 43.3%, S3-FIFO 43.4% for comparison).
5. **Add a doorkeeper to W-TinyLFU**: a Bloom filter that absorbs each key's first occurrence.
   Measure hit ratio on Zipf 0.8 with half the sketch width. *Success:* on
   `zipf_trace(20'000, 0.8, 200'000, 1)` the reference is 37.6% at capacity 500 and 54.6% at 2,000
   with the full sketch, 37.5% and 54.3% with half its width and no doorkeeper (LRU: 26.1% and
   44.6%); with the doorkeeper and half width, match the full-width numbers within 0.3 points.
6. **Size-aware caching**: give keys lognormal sizes and a byte budget; compare LRU with a
   GDSF-style frequency/size priority on byte hit ratio vs object hit ratio. *Success:* reference
   from a 40-line throwaway run: the sizes of keys 0 to 19,999 in KB, in this order, from
   `Random(1)` with `lognormvariate(std::log(4.0), 1.2)` (median 4 KB); requests
   `zipf_trace(20'000, 0.8, 200'000, 11)`; budget 5% of all bytes; hits counted over the second
   half. LRU gets 34.4% of the objects and 34.0% of the bytes, GDSF (priority = clock + frequency /
   size) 53.3% and 35.6%. Reproduce within 1 point. (With other seeds the byte numbers move by 10
   points and more, because a few popular large objects decide them.) Then make sizes correlate with
   popularity and show when GDSF's byte hit ratio falls below LRU's.
7. **Segcache-style TTL buckets.** Replace sampling in `expiry.hpp` with time buckets: keys go to
   the bucket of their expiry second and a background task drops whole expired buckets. Compare
   expired-but-resident memory and CPU with `ExpiringStore` at 2,000 expiries/s, and add a check
   that no live key is ever dropped. *Success:* `ExpiringStore` at 2,000 writes/s with TTLs
   uniform in 20–60 s holds ~94,000 keys of which 14.6% are expired (with fast cycles; a 120 s run,
   measured from t = 70 s); 1-second
   buckets must hold at most one bucket of expired keys (~2,000, ≤ 2.5%), spend CPU only on keys
   actually deleted, and drop 0 live keys over 20,000 random operations.
8. **Self-amplifying stampede**: make backend service time grow with the number of in-flight calls
   in `simulate` (`stampede.hpp`); show `none` collapses and `singleflight` doesn't. Add a check.
   *Success:* with service time = 0.2 s × (1 + in-flight / 100), `none` must exceed its linear
   prediction $1 + \lambda\delta$ = 401 calls per expiry (2,000 req/s, $\delta$ = 0.2 s) and keep
   growing expiry after expiry, while `singleflight` stays at exactly 1 call per expiry with its
   max wait under 2× the compute time.
9. **Hot-key detection**: replace the test `key < fleet.hot_k` in `hot_keys.hpp` with a count-min
   sketch + top-k heap refreshed every second; measure detection delay and max/mean load.
   *Success:* with the section-11 defaults, replicating the oracle top-10 keys gives max/mean
   1.46 (baseline 3.03); the detected set must reach ≤ 1.55 within 2 refreshes of a change in the
   hot set, with the sketch under 64 KB.
10. **Design: a flash-sale product page** at 500k req/s for 10 minutes that must never oversell.
    One-page doc with the `../principal/` templates: what to cache (the page, not the stock), TTLs,
    stampede and hot-key protection, what reads the source of truth. Compare with
    [`../interviews/14-ticket-booking.md`](../interviews/14-ticket-booking.md).
    Success criteria:
    - names what is cached and what is never cached (stock and payment read the source of truth);
    - per-key load of the hottest page with and without an L1 and coalescing (reference: without
      them the owning shard gets all 500,000 req/s, well beyond a single-threaded Redis shard
      (on the order of 100,000 simple GETs/s); with a 1-s L1 on ~100 app servers it gets
      ≤ 100 req/s, section 11);
    - a stampede and expiry plan (SWR or leases, TTL jitter) with the backend calls per expiry
      (reference: 1 with singleflight or SWR vs $1 + \lambda\delta$ without, section 9);
    - \$/month of the cache tier for the sale window, with the arithmetic;
    - blast radius and fallback if the cache tier fails mid-sale.
11. **Design: move 30 teams from private Redis instances to a shared cache platform**: namespaces,
    per-tenant quotas, eviction isolation, client defaults (coalescing, jitter, timeouts), CDC
    invalidation, cost showback, cut-over (dual-read, warm, switch).
    Success criteria:
    - quantifies today's waste (sum of per-team peaks vs pooled peak) and the \$/month saved
      (reference: if each team sizes for its mean plus a reserve as large as the mean, and the peaks
      are independent, the pool needs $30 + \sqrt{30} \approx 35.5$ team-means instead of 60, ~41%
      less. The means add up to 30, but for independent teams it is the *squares* of the swings
      (the variances) that add up, so 30 teams together swing $\sqrt{30} \approx 5.5$ times as much
      as one team, not 30 times);
    - names the trade-off between isolation (noisy neighbours, eviction) and pooling;
    - per-tenant SLOs and the alerts that enforce them;
    - a migration order with a rollback plan per team;
    - scores >= 3 on each signal of
      [`../principal/templates/interview_scorecard.md`](../principal/templates/interview_scorecard.md).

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
