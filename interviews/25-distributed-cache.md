# Design a distributed cache (Memcached / Redis cluster)

> **Asked at:** Meta, Amazon (ElastiCache-style), Google, Microsoft (Azure Cache), Netflix, Twitter/X-style infra teams, and as an infra deep dive anywhere · **Difficulty:** ★★☆ · **Time:** 45–60 min
> **Concepts:** [`caching`](../caching/), [`partitioning`](../partitioning/), [`replication`](../replication/), [`consensus`](../consensus/), [`networking`](../networking/), [`reliability`](../reliability/), [`probabilistic`](../probabilistic/), [`estimation`](../estimation/)
> **Prerequisite reading:** [`caching/`](../caching/) sections 8–12 (races, stampedes, hot keys, cost); [`partitioning/`](../partitioning/) sections 4–7 (consistent hashing, slots, routing)

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

You are not designing "a cache in front of a database"; you are designing the **platform** that
two hundred teams use as one, with a hit ratio their databases are sized for. The hash ring is
the easy part. The hard parts are what a lost node or zone does to the databases behind it, the
stale-set race that every team will otherwise rediscover, the key that gets a million reads a
second, and the cross-zone network bill that can rival the RAM bill.

---

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants to see |
|---|---|---|
| 0–5 | Clarify: platform or single use, data model, sizes, consistency contract, durability, AZs | You treat it as a multi-tenant platform with an explicit consistency contract |
| 5–10 | Estimates: memory, ops/s, nodes, NIC, connections, database miss load | Memory-bound fleet; the database's survival depends on hit ratio |
| 10–15 | API: get/set/delete with leases and versions; control plane | Leases and versioned deletes in the API, not left to clients |
| 15–25 | High-level design: clients, routing, shards, invalidation, control plane | Routing choice and its connection math |
| 25–45 | Deep dives: partitioning and resharding, failure domains, consistency, hot keys, memory | Numbers behind each choice |
| 45–55 | Scale, failures, cost, observability | AZ-aware topology as a cost decision |
| 55–60 | Wrap-up | What the platform guarantees and what it doesn't |

## 1. Clarify the problem

| Question | Why it matters |
|---|---|
| A shared platform for many services, or one application's cache? | Multi-tenancy, quotas, isolation, a stable contract |
| Data model: opaque blobs, or structures (hashes, sorted sets, counters)? | Memcached-like vs Redis-like nodes |
| Value sizes, item count, read/write mix? | Memory, slab classes, network |
| What staleness may readers see after a database write? | Invalidation design: TTL only, deletes, leases, versions |
| Is the cache ever the system of record? | If yes, it is a database: persistence, replication, consensus |
| What must survive: a node, an availability zone, a region? | Replication and the database's headroom |
| Latency target and client languages? | In-AZ placement, client library vs proxy |

**Functional requirements.** `get`/multi-get, `set` with TTL, `delete`, compare-and-set,
counters; **lease-based fills** and **versioned deletes** to prevent stale sets; namespaces per
tenant with memory and ops quotas; namespace flush; online scale-out/in; per-tenant replication
tier; hot-key protection built into the client.

**Non-functional requirements.**

| Property | Target |
|---|---|
| Latency (≤ 1 KB values) | p50 < 300 µs, p99 < 1 ms at the client for AZ-local reads; p99 < 2 ms for reads that must cross an AZ (near-pool misses on keys owned in another AZ, section 6.2, ~16% of gets) |
| Throughput | 10 M ops/s peak (90% gets), scaling to 100 M |
| Hit ratio | ≥ 95% for tier-1 tenants (their databases are sized for it) |
| Availability | 99.99% for the get path; a node loss must not overload a database |
| Consistency | Bounded staleness: a committed database write is reflected in-region within CDC lag + client L1 TTL (p99 ~1 s + 1 s ≈ 2 s), plus the gutter TTL (~10 s) for keys of a failed node; a stale value never outlives its TTL; no stale-set race |
| Durability | None promised. Warm restarts are an optimization, not a contract |

**Reading the targets:** p50 < 300 µs, p99 < 1 ms means that half of the reads take less than 300 µs
and 99 of every 100 less than 1 ms. 99.99% availability allows about 4.3 minutes of failure in 30
days.

**Out of scope:** using the cache as a primary store, cross-region strong consistency, a query
language.

## 2. Back-of-the-envelope estimates

Assumptions: **10 billion items**, key ~50 bytes, value ~1 KB average, ~50 bytes per-item metadata;
**10 M ops/s at peak** (9 M gets, 0.5 M sets, 0.5 M deletes), 5 M ops/s average; 10,000 client
processes; 3 availability zones.

- **Memory:** $10^{10} \times (50 + 1{,}024 + 50)\ \text{B} \approx 11$ TB.
- **Nodes for memory:** 128 GiB (137 GB) instances with ~100 GB usable for items (OS, connection
  buffers and slab fragmentation take the rest): $11{,}000 / 100 = 110$, so **110 nodes**.
- **Nodes for throughput:** assume ~300,000 ops/s per 16-vCPU multi-threaded node at 1 KB, 70% target: $10^7 / 210{,}000 = 48$ nodes. **Memory-bound by 2.3x**, so CPU headroom absorbs skew.
- **Network:** $10^7 \times 1.1\ \text{KB} = 11$ GB/s $= 88$ Gb/s aggregate; per node $0.1$ GB/s $= 0.8$ Gb/s. But one hot key at 1 M gets/s x 1 KB = **8 Gb/s on one node**: most of a 10 Gb/s NIC.
- **Database miss load:** at 95% hits, $0.05 \times 9 \times 10^6 = 450{,}000$ reads/s reach the databases.
  - A lost part of the cache adds only the reads that used to hit (95% of them); the others missed
    already.
  - Lose one node (1/110 of keys): $+0.95 \times 9 \times 10^6 / 110 = +78{,}000$/s, **+17%**.
  - Lose one AZ with keys spread across AZs and no replicas:
    $+0.95 \times 3 \times 10^6 = +2.85 \times 10^6$/s, i.e. 3.3 M/s in total, **7.3x normal**. No
    database fleet is sized for that.
- **Connections:** every client to every node: $10{,}000 \times 110 = 1.1$ M connections, 10,000 per node (tens of KB of buffers each: hundreds of MB per node).
- **Latency budget:** in-AZ RTT 100–500 µs, server work ~10 µs; a cross-AZ hop adds ~0.5–1 ms ([`estimation/`](../estimation/) section 2).
- **Monthly traffic (average load):** reads $4.5 \times 10^6/\text{s} \times 1.1\ \text{KB} = 4.95$ GB/s $\times 2.59 \times 10^6$ s = **12.8 PB/month**; writes ~0.3 GB/s = 0.78 PB/month.

**So what.** (1) The fleet is memory-bound: memory efficiency (policy, overhead, compression,
flash) is the cost lever. (2) The databases survive a node loss but **not an AZ loss** without
replication or spare capacity: failure domains drive the topology. (3) Hot keys are a NIC
problem, solved in the client. (4) 12.8 PB/month of reads makes **cross-AZ placement a six-figure
monthly decision** (section 6.2).

## 3. API design

A memcached/RESP-compatible wire protocol (existing clients work), with two semantics added and
exposed by the platform's client library:

```text
get(keys[])                      -> hits: {key: (value, version, ttl_left)}
                                    misses: {key: LEASE(token) | WAIT(ms) | STALE(value, token)}
set(key, value, ttl, lease=token)-> STORED | REJECTED_LEASE_INVALID
set_if_newer(key, value, ttl, version)
                                 -> STORED | REJECTED_OLDER_VERSION
delete(key, version)             -> leaves a tombstone holding `version` for 10 s
cas(key, value, ttl, cas_token)  -> STORED | EXISTS | NOT_FOUND
incr(key, delta, initial, ttl)   -> new value
```

- **Leases:** the first miss on a key gets `LEASE(token)`; concurrent missers get `WAIT(ms)` (or
  the previous value as `STALE` if the tenant allows it) instead of all hitting the database. A
  `delete` invalidates outstanding leases, so a fill computed from pre-delete data is rejected.
  At most one lease per key per 10 s, as in Facebook's design.
- **Versions:** writers that know the row version (or commit LSN) use `set_if_newer`/`delete` with
  versions; the tombstone makes a late, older fill lose. Both mechanisms are proven race-free on
  every interleaving by [`caching/races.hpp`](../caching/races.hpp).
- **Errors:** `SERVER_ERROR out of memory` never happens to clients (eviction instead);
  `TIMEOUT` after the client deadline (default 5 ms) is treated as a miss, never retried in a loop.

**Control plane:**

```http
POST /v1/caches
{"tenant": "feed-service", "name": "feed-items", "memory_gb": 800, "max_ops_per_s": 1500000,
 "value_max_bytes": 1048576, "max_ttl_s": 86400, "eviction": "s3fifo",
 "tier": "owner-plus-near-pool", "protocol": "memcached"}

201 Created
{"cache_id": "c_8f2a", "namespace": "feed-items:v1", "endpoints": "client-lib://c_8f2a"}
```

`POST /v1/caches/{id}:flush` bumps the namespace version (`feed-items:v2`): an O(1) flush, old
entries age out by eviction. Resizing and tier changes are online operations (section 6.1).

## 4. Data model and storage choice

**Inside a node** (memcached-style): a hash table of item pointers; items in **slab classes**
(chunk sizes growing by a factor of 1.25) to avoid fragmentation from malloc; each item holds key,
value, flags, expiry, a 64-bit version/CAS value, eviction-policy links (~50 B of overhead).
Eviction per slab class with a frequency-aware policy (section 6.5). TTLs are lazy (checked on
read) plus a background crawler that reclaims expired items.

**Cluster metadata** (in etcd, versioned; [`consensus/`](../consensus/)):

```text
/cache/c_8f2a/slotmap/v918     -> 16,384 slots -> owner node (exactly one, in some AZ)
/cache/c_8f2a/near/az1/v77     -> 16,384 slots -> near-pool node in az1 (one map per AZ)
/cache/c_8f2a/config           -> quotas, tier, eviction, max_ttl, namespace version
/cache/nodes/{node}            -> {az, pool: owner|near|gutter, state: joining|serving|draining}, lease
```

| Access pattern | Rate | Key / mechanism | Notes |
|---|---|---|---|
| Get / multi-get | 9 M/s | `hash(key) mod 16,384` → slot → owner if it is in the client's AZ, else the AZ's near pool first, then the owner | Multi-get batched per node |
| Fill after miss | ~450,000/s | same slot, with lease token | Rejected if a delete intervened |
| Invalidate after a DB commit | ~0.5 M/s | CDC → invalidation service → owner + the three near pools | Versioned tombstone in each |
| Read slot map | on change + every 30 s | etcd watch | Epoch in every request; `MOVED` on mismatch |
| Hot-key detection | continuous | top-k sketch in each client | [`probabilistic/`](../probabilistic/) Space-Saving |

**Why slots rather than a raw ring.** Hash keys to a fixed 16,384 slots (Redis Cluster's choice) and
assign slots to nodes. The map is small (16,384 entries), balancing is exact (move whole slots), and
resharding means "move slot 7,301 from A to B", which is easy to reason about, throttle and resume.
A ring with virtual nodes gives the same minimal movement but statistical balance. A node's share is
the sum of $v$ random pieces: the sum grows like $v$, its random error only like $\sqrt{v}$, so
std/mean ≈ $1/\sqrt{v}$, 6% at 256 vnodes per node. The largest share is 1.10x the mean with 10
nodes ([`partitioning/hashing.hpp`](../partitioning/hashing.hpp), section 4) and about 1.17x with our
110, because the largest of more random shares is larger.

## 5. High-level design

```mermaid
flowchart LR
    APP["App process<br/>client lib: L1, singleflight,<br/>slot map, hot-key sketch"] --> AZL["Owner shards in the same AZ"]
    APP -. "non-native clients" .-> PX["Proxy tier<br/>mcrouter-style"]
    PX --> AZL
    subgraph AZ1["AZ 1"]
        AZL
        HOT1["Near pool AZ 1<br/>hot keys, filled on read,<br/>TinyLFU admission"]
    end
    subgraph AZ2["AZ 2"]
        TAIL2["Owner shards<br/>one copy per key"]
        HOT2["Near pool AZ 2"]
    end
    APP -->|"key owned in another AZ"| HOT1
    APP -. "near miss: read owner, fill near" .-> TAIL2
    APP -. "owner down" .-> GUT["Gutter pool<br/>short TTL"]
    APP -. "miss, with lease" .-> DB[("Databases")]
    DB -- "binlog / WAL" --> INV["Invalidation service<br/>CDC tailer"]
    INV -- "versioned deletes" --> AZL
    INV -- "versioned deletes" --> HOT1
    INV -- "versioned deletes" --> HOT2
    CP["Control plane<br/>etcd slot maps, quotas,<br/>rebalancer, autoscaler"] -. "watch" .-> APP
    CP -. "slot moves" .-> AZL
```

- **Client library** (the most important component): consistent slot routing with an
  epoch-checked map, a small in-process L1 for detected hot keys, singleflight per process,
  deadlines, multi-get batching per node, AZ-aware reads, and fallback to the gutter pool.
- **Proxy tier** for clients that cannot run the library (and to cap connection counts); costs
  one extra hop (~100–200 µs).
- **Owner shards** (one copy of every key, slots spread over the three AZs) and an AZ-local **near
  pool** per AZ that caches the hottest *keys* owned in other AZs, filled on read with TinyLFU
  admission: the topology chosen in section 6.2.
- **Gutter pool:** a few spare nodes that temporarily serve the keys of failed nodes with short
  TTLs, so a failure does not dump its keys on the databases.
- **Invalidation service:** tails each database's commit log and issues versioned deletes to
  every copy of the affected keys (the owner and all three near pools); applications don't have to remember to delete.
- **Control plane:** slot maps, quotas, autoscaling, the rebalancer that migrates slots, node
  health.

```mermaid
sequenceDiagram
    participant A as App
    participant C as Cache node
    participant D as Database
    participant I as Invalidation service
    A->>C: get user:42
    C-->>A: miss, LEASE token 9
    A->>D: SELECT user 42
    D-->>A: row, version 17
    Note over D,I: concurrently, a writer commits version 18
    D->>I: binlog: user 42 at version 18
    I->>C: delete user:42 version 18, tombstone
    A->>C: set user:42, version 17, lease 9
    C-->>A: REJECTED, lease invalidated by delete
    A->>A: return row to caller, do not cache
```

The same race without leases is 1 bad schedule out of 10 for one reader and one writer, and 3,964 of
25,200 for two of each ([`caching/races.hpp`](../caching/races.hpp)); with leases or versioned
tombstones it is 0 in every interleaving. The totals are counted: 3 reader steps and 2 writer steps
mix in $5!/(3! \times 2!) = 10$ orders, two of each in
$10!/(3! \times 3! \times 2! \times 2!) = 25{,}200$.

## 6. Deep dives

### 6.1 Partitioning, routing and resharding

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| `hash mod N` | Node = hash % N | Trivial | Adding one node to 10 moves 91% of keys (a key stays only if hash mod 10 = hash mod 11, 1 time in 11): a fleet-wide cold start | Never for a cache that scales |
| Ring + vnodes | Tokens on a ring, client walks clockwise | Minimal movement: about $1/(N+1)$ of the keys | Statistical balance; harder to reason about ranges | Memcached clients (ketama) |
| **Fixed slots** | 16,384 slots, explicit slot → node map | Exact balance by moving slots; resumable migrations; small map | A map to distribute and version | **Our choice** (Redis Cluster model) |
| Rendezvous / jump hash | Highest-weight node per key / jump function | No tokens to store, minimal movement | Rendezvous tries every node for every key; jump can only add or remove the *last* bucket (taking out a middle one moves most keys) | Small or numbered sets, replica selection |

**Routing.** Smart clients talk to owners directly (no extra hop) and handle `MOVED`/`ASK`
redirects when their map is stale, exactly the epoch-checked routing in
[`partitioning/rebalance.hpp`](../partitioning/rebalance.hpp) (`Cluster` answers `MOVED`, `Client`
fixes its map; the check moves 50 partitions under 3,000 reads with 0 wrong answers). Proxies
(mcrouter, Twemproxy, Envoy) cut connections from $10{,}000 \times 110 = 1.1$ M to roughly
$10{,}000 \times 2 + 200 \times 110 = 42{,}000$ (each client to two proxies, 200 proxies to every
node) for one more hop: offer both, default to the library.

**Resharding without a cold start.** Adding nodes moves slots, and in a pure cache a moved slot
arrives empty. Moving 10% of slots at once turns 10% of the hits into misses, so the hit ratio falls
by 9.5 points: +855,000 database reads/s. Instead: (1) move a few slots at a time (rate-limited by
the database's spare capacity); (2) during a move, the new owner fills misses by reading the **old
owner** first ("warm migration"), and deletes go to both; (3) cut over when the copy is done (Redis
Cluster's `MIGRATING`/`IMPORTING` states with `ASK` redirects serve the same purpose). The
rebalancer's speed limit is a function of database headroom, not of network bandwidth.

### 6.2 Failure domains: replicas, gutters and the AZ-aware topology

A cache that the databases are sized behind is a **capacity component**: losing it is a database
outage. Section 2 showed the stakes: a node loss is +17% database load, an unreplicated AZ loss is
7.3x.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| No redundancy | Lost keys miss until refilled | Cheapest | AZ loss = 7.3x DB load | Small, non-critical tenants |
| Rehash to survivors | Ring successors take the failed node's keys | Automatic | Hot keys land on one neighbour (cascades); a node that returns serves **stale** data it missed deletes for | Avoid |
| **Gutter pool** | Failed node's keys go to spare nodes, short TTL (seconds) | Failures don't reach the DB; no stale return | Spare capacity; gutter itself can get hot | **Always**, for node failures |
| Primary + replica per shard | Async replica promoted on failure (Redis) | Fast failover, warm | 2x memory; async = lost recent writes, fine for a cache | Structured data (counters, sorted sets) |
| Full copy per AZ | Write all AZs, read local (EVCache-style) | AZ loss is invisible; no cross-AZ reads | 3x memory, writes to 3 copies | Tier-1 tenants with modest data |
| **Owner once + AZ-local near pool of hot keys** | Every key has one owner; each AZ runs a small near pool that caches the hottest keys owned elsewhere, filled on read, TinyLFU admission | Most reads AZ-local; AZ loss costs only the near pools' misses | Two pools, a fan-out for deletes | **Large tenants (our default)** |

**Why "replicate the hot slots" cannot work.** Slots are `hash(key) mod 16,384`, and a good hash
spreads popular keys over them at random: any 20% of the slots hold ~20% of the reads, and even the
hottest 20% hold only about a third (32% with Zipf 0.9 over 10 billion keys), not 80%. Hotness is a
property of **keys**, so the AZ-local tier must be key-based: a look-aside **near pool** per AZ. A
client reading a key owned in its own AZ goes to the owner; otherwise it asks its AZ's near pool
and, on a miss, reads the owner across the zone and offers the value to the near pool. Admission is
W-TinyLFU ([`caching/`](../caching/) section 6): a count-min sketch admits the key only if it is
requested more often than the item it would evict, so one-hit wonders never churn the pool. Fills
are `set_if_newer` with the owner's version, and CDC deletes go to the owner **and** all three near
pools, so the stale-set protection of 6.3 covers every copy.

**Sizing the near pool from the hit-ratio curve.** Each near pool caches only keys owned in the
other two AZs, 2/3 of the 11 TB. Give it 20% of that: $0.2 \times 7.3 \approx 1.5$ TB = 15 nodes per
AZ. Popularity is independent of which AZ owns a key, so the Che curve for Zipf $\alpha \approx 0.9$
in [`caching/`](../caching/) section 12 applies: a cache holding 20% of the catalogue hits **76.7%**
with LRU (frequency-aware admission adds a few points; plan on 77%). Zipf means that the $i$-th most
popular key gets a share of the reads proportional to $1/i^{\alpha}$; Che's formula turns such
shares into the hit ratio of an LRU cache. Reads that cross a zone:
$2/3 \times (1 - 0.767) \approx 0.155$, or 15.5%; local: ~84.5%.

**The cost of each topology** (approximate list prices: a 128 GiB memory-optimized node ~\$580/month;
 cross-AZ transfer ~\$0.01/GB each direction, so \$0.02 per GB crossing; traffic from
section 2; deletes are ~100 B, sets carry the 1.1 KB value):

| Topology | Nodes | RAM \$/month | Cross-AZ reads | Cross-AZ writes | Total \$/month | DB load on AZ loss |
|---|---|---|---|---|---|---|
| A. One copy, AZ-unaware | 110 | 63,800 | 2/3 x 12.8 PB x \$0.02 = 171,000 | 2/3 x 0.78 PB x \$0.02 = 10,400 | **~245,000** | 7.3x |
| B. Full copy per AZ | 330 | 191,400 | 0 | 2 x 0.78 PB x \$0.02 = 31,200 | **~223,000** | ~1x |
| C. Owners once + near pool per AZ | 110 + 3 x 15 = 155 | 89,900 | 0.155 x 12.8 PB x \$0.02 = 39,800 | sets and deletes to the owner 10,400 + deletes to the 2 near pools in other AZs ($2 \times 25$ MB/s) 2,600 = 13,000 | **~143,000** | ~2.2x |

The surprise is column four: in topology A, **cross-zone bandwidth costs 2.7x the RAM**. C is 42%
cheaper than A and keeps ~85% of reads local (lower latency too). Its AZ-loss impact: the keys owned
in the lost AZ get 3 M reads/s, and the survivors' near pools already hold the hottest of them, so
only their 23.3% misses reach the databases: $0.30 + 0.233 \times 3 \approx 1.0$ M database reads/s
(2.2x; 0.30 M/s is the normal 5% miss rate on the surviving AZs' keys). The gutter pool absorbs
repeats within its TTL and database headroom is planned for the rest. Choose B for tenants whose
databases cannot take 2.2x.

**Never let a failed node come back with its old data.** While node X was out, deletes for its
keys went to the gutter or nowhere; if X rejoins with its memory intact, it serves values that
were invalidated during its absence. A rejoining node starts empty (or bumps an epoch that
invalidates its contents); Slack's cache control plane flushes rejoining memcached nodes for exactly
this reason. Facebook chose a gutter pool over rehashing for related reasons: rehashing moves hot
keys onto a neighbour and can cascade.

### 6.3 The consistency contract

Every team using a cache-aside pattern meets the same races; a platform should make the safe path
the default.

| Mechanism | What it fixes | Cost |
|---|---|---|
| TTL on every item (platform-enforced `max_ttl`) | Bounds staleness when everything else fails | Misses on expiry; jitter ±20% to avoid avalanches ([`caching/stampede.hpp`](../caching/stampede.hpp): 24x lower peak) |
| Delete, never update, on write | Two concurrent "update cache" writers ordering wrongly | One miss per write |
| **CDC-driven deletes** | Writers that crash between the DB commit and the delete | An invalidation pipeline (Facebook's mcsqueal pattern) |
| **Leases** | The stale-set race (a slow reader fills an old value after the delete) | A token round trip on misses |
| **Versioned tombstones** | Same race, plus out-of-order replicated deletes | Versions must be available (row version or commit LSN) |
| Fill from the primary for recently written keys | Replica lag re-caching an old value | Load on primaries; or remote markers |

**The contract to publish:** "After a database commit, readers in the same region stop seeing the
old value within CDC lag + client L1 TTL (p99 ~1 s + 1 s ≈ 2 s; the L1 holds only detected hot
keys and is not invalidated); while a node is down, its keys served from the gutter may be stale
for up to the gutter TTL (~10 s); no reader ever re-caches a value older than one already
invalidated; every value expires within `max_ttl`." Each extra copy is a term in that sum: the near
pools add nothing only because CDC deletes reach them too. Never cache what must be linearizable (a
balance you debit, a seat you sell): cache the display copy, not the decision copy.

**Cross-region.** Each region's cache is invalidated by that region's database replica stream, so
a region never deletes before its own replica has the new data. A user who writes in region A and
reads in region B can still see the old value until B's replica catches up; for read-your-writes,
route that user's reads to A briefly or mark the key (Facebook's "remote markers"). See
[`replication/`](../replication/) on replication-lag anomalies.

### 6.4 Hot keys and stampedes

Consistent hashing balances **keys**, not **load**. [`caching/hot_keys.hpp`](../caching/hot_keys.hpp)
(16 shards, Zipf 1.1, 100,000 req/s) measures the hottest shard at **3.03x** mean load; the single
top key is ~14% of all requests and adding shards does not help.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| **Client L1 for detected hot keys** | Top-k sketch per client; hot keys cached in-process for 1 s | Removes 44% of reads in the module's run, max/mean 3.03 → 1.25; a hot key costs ~1 fetch/s per process | ≤ 1 s extra staleness | **Default** |
| Hot-key replication | `key#0..key#7` on 8 nodes, random reads | 8x spread for write-rare keys | Writes and deletes touch 8 copies; max/mean only to 1.46 in the module's run | Very hot, rarely written keys |
| Read replicas per slot | More copies of one slot | Transparent | Memory | Hot slots of structured data |
| Split the value | Shard a huge value (a big list) across keys | Spreads bytes and CPU | Reassembly logic | Large hot values |

**Stampedes.** A hot key expiring at $\lambda$ req/s with recompute time $\delta$ triggers
$1 + \lambda\delta$ database queries: the first miss, plus everyone who arrives while the value is
recomputed. At 2,000 req/s and 200 ms that is $1 + 2{,}000 \times 0.2 = 401$
([`caching/stampede.hpp`](../caching/stampede.hpp)). The platform's defences, layered: singleflight in
each client (one query per process), leases in the server (one query fleet-wide), and optionally
stale-while-revalidate for tenants that accept a few hundred ms of extra staleness (zero waiting
clients in the module's simulation), plus XFetch-style early refresh for hot keys. TTL jitter
prevents synchronized expiry of many keys at once.

### 6.5 Memory efficiency: the fleet is memory-bound

| Lever | Effect | Trade-off |
|---|---|---|
| **Eviction policy** | A frequency-aware policy (W-TinyLFU, S3-FIFO) cut misses ~17% at equal size versus LRU in [`caching/`](../caching/) section 6; S3-FIFO also has lock-free hits | Workload-specific; verify on the tenant's trace ([`caching/cache_sim.hpp`](../caching/cache_sim.hpp)) |
| Per-item overhead | 50 B of metadata on 100 B items is a third of memory; compact headers and segment-based TTL eviction (Twitter's Segcache) shrink it | Engineering effort in the node |
| Slab rebalancing | Memory stuck in slab classes for sizes no longer stored ("calcification") is moved to classes that need it | Background work |
| Compression for values > 1 KB | 2–4x on JSON-like values | CPU on clients |
| **Flash tier** | Cold items on NVMe at ~100 µs instead of ~1 µs, at a fraction of the cost per GB (Netflix EVCache SSD, Meta CacheLib, memcached extstore) | Higher tail latency for tail items |
| Right-sizing TTLs | TTLs shorter than the item's natural reuse interval throw away hits you paid RAM for | Product staleness requirements |

**Sizing with the cost model.** The break-even rule from [`caching/`](../caching/) section 12: keep
an item in RAM if it is requested more often than (RAM cost of the item) / (database cost of one
request per second). At their assumptions that is \$0.000041 / \$0.30 per month = 0.00014
requests/s, about once every 2 hours. Items read less often belong on flash or nowhere. Use the
per-tenant hit-ratio curve (Mattson's stack distances in `cache_sim.hpp` give every LRU size in one
pass) to set each tenant's quota at the knee.

## 7. Scaling and evolution

**10x (100 M ops/s, 110 TB).** ~1,100 nodes. Problems that appear: connection fan-in (each node
would see 100,000+ client connections: proxies or connection-pooled sidecars become mandatory);
slot granularity (16,384 slots over 1,100 nodes is ~15 slots each, so moving one slot shifts 7% of
a node's load: fine); control-plane churn (several node failures a day at this size is normal:
automate replacement fully). Split the fleet into **pools per tenant tier** of a few hundred nodes,
each with its own slot map: a bad deploy or a hot key then has a bounded blast radius
(cells, [`reliability/`](../reliability/) section 14).

**100x.** Flash becomes the default for the tail; RAM holds the hot set only. Shuffle-shard tenants
onto pools so one tenant's overload affects few others ([`reliability/shuffle_sharding.hpp`](../reliability/shuffle_sharding.hpp)).

**Multi-region.** Independent regional clusters, each invalidated by its own database replica's
commit stream; no cross-region cache replication (the database replication already moves the
data). Cold regions after a failover are warmed from a peer cluster by replaying recent hot keys.

**Evolution.** v1: managed Redis/Memcached per team. v2: a shared platform with the client library,
CDC invalidation and gutter pools. v3: tiered pools, flash, per-tenant cost reporting. Keep the
wire protocol compatible throughout: protocol compatibility is what lets you swap engines
(Memcached, Redis, Valkey, a custom node) underneath 200 teams.

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | Impact |
|---|---|---|---|
| Node crash | Client errors + control-plane health | Clients route its slots to the gutter; replacement joins **empty**; slots refilled gradually | +17% DB load without gutter, ~0 with |
| Gray failure (slow node) | Client-side latency outlier detection | Clients eject it locally (deadline 5 ms); control plane confirms and replaces | p99 spike limited to its keys |
| AZ loss | Many nodes unreachable | Survivors' near pools already hold the hottest keys the lost AZ owned; their misses go to gutter + DB headroom | ~2.2x DB load (topology C) |
| Node returns after partition | Epoch mismatch | Rejoin empty or with a bumped epoch | None (stale data never served) |
| Mass expiry / flush | Hit-ratio drop | TTL jitter; namespace-version flush rolled out per slot; DB admission control | Latency, not outage |
| Fleet-wide restart (bad deploy) | Hit ratio collapses | Never restart > a few % of nodes at once; warm from peers; deploy per pool | Prevented by process |
| Invalidation pipeline lag | CDC lag metric | Alert; TTL bounds staleness; tenants with strict needs fall back to short TTLs | Stale reads up to the lag |
| Hot key saturates a NIC | Node network metrics + client top-k | Client L1 kicks in automatically | Seconds of elevated latency |
| Reconnect storm after a network blip | Connection rate per node | Jittered reconnects, connection limits per node | Brief errors |

## 9. Security, privacy and abuse

- **Tenant isolation:** namespace prefixes enforced by the server (not by client convention), per-
  tenant ACLs and quotas on memory and ops/s; a tenant over quota gets throttled, not others.
- **Transport:** mTLS between clients and nodes (TLS costs CPU: budget it in the 300,000 ops/s per
  node assumption); disable administrative commands (`FLUSHALL`, `KEYS`, `CONFIG`) for tenants.
- **Data at rest:** RAM contents are not persisted; the flash tier encrypts with per-tenant keys
  so a decommissioned SSD leaks nothing.
- **Personal data:** keys often contain identifiers (emails in keys show up in logs and hot-key
  dashboards): hash them. Deletion requests must reach caches too: `max_ttl` bounds how long a
  deleted user's data can survive, and CDC deletes remove it sooner.
- **Cache poisoning:** only the owning service may write its namespace; never cache responses keyed
  by attacker-controlled input without validation.

## 10. Observability and SLOs

| SLI | SLO / alert |
|---|---|
| Get latency at the client, per tenant and AZ, split local vs cross-AZ | p99 < 1 ms local, < 2 ms cross-AZ |
| Error + timeout rate per tenant | < 0.01% |
| **Hit ratio per tenant** | Alert on a drop of > 3 points in 5 min (from 95% to 92%, misses grow by 60%): the database is about to feel it |
| Near-pool hit ratio per AZ (on keys owned elsewhere) | ~77% planned; a fall means more cross-AZ reads (latency and \$) and a larger AZ-loss blast |
| Database read rate attributable to misses | Alert relative to the database's capacity plan |
| Eviction rate and **eviction age** (how long items live before eviction) | Falling eviction age = undersized cache |
| Invalidation lag (commit to delete) | p99 < 1 s |
| Lease rejections, stale-served counts | Trend; spikes reveal write bursts on hot keys |
| Top-k hot keys per pool, per-node NIC utilization | Alert at 70% NIC |
| Memory fragmentation, slab calcification | Alert when usable memory < 85% |

The hit-ratio alert is the most important one: by the time database CPU alarms, the cache has
already failed.

## 11. Cost

Approximate list prices (labelled): 128 GiB memory-optimized instance ~\$580/month on demand
(reserved ~40% less); cross-AZ transfer ~\$0.02 per GB crossing; 4-vCPU proxy ~\$100/month.

| Item | Arithmetic | \$/month |
|---|---|---|
| Cache nodes, topology C | 155 x \$580 | 89,900 |
| Cross-AZ traffic, topology C | 39,800 reads + ~13,000 writes | ~52,800 |
| Gutter pool (~2% of nodes) | 3 x \$580 | 1,700 |
| Proxy tier for non-library clients | 40 x \$100 | 4,000 |
| Control plane, CDC tailers | ~15 instances | ~2,000 |
| **Total** | | **~150,000** |

**Levers, in order:** (1) **topology**: AZ-unaware placement would cost ~\$245,000; (2) reserved
instances for the steady baseline (\~\$36,000/month off the RAM line); (3) memory efficiency (a
better policy or compression can remove 10–20% of nodes at the same hit ratio); (4) flash for the
tail; (5) per-tenant showback, so teams see the cost of their keys and TTLs. Compare against the
alternative: the 450,000 reads/s that miss today would be 9 M/s without the cache, a database fleet
roughly 20x larger.

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | Consistent hashing over memcached nodes; LRU; TTLs | A platform: tenants, quotas, published consistency contract | Treats the cache as a capacity component whose failure is a database outage; defines what the platform guarantees and refuses (never the decision copy) |
| Data and storage | Ring with vnodes | Fixed slots, warm migration, slab classes, eviction policy by trace | Memory-bound economics: break-even rule, flash tier, hit-ratio curves per tenant to set quotas |
| Scaling | Add nodes | Hot-key L1, proxies for connection fan-in, leases against stampedes | Pools/cells per tier and shuffle sharding to bound blast radius; resharding speed set by database headroom |
| Failure handling | Replicas | Gutter pool, rejoin-empty rule, AZ replication | Quantifies DB load per failure (+17% node, 7.3x AZ) and picks topology per tenant to match DB headroom |
| Cost / operability | RAM cost | Node count, reserved pricing | Finds the cross-AZ bill (2.7x RAM in a naive topology) and designs AZ-aware placement; showback per tenant |
| Evolution | Not discussed | Engine choice | Protocol compatibility as the migration lever across engines and licenses |

**Principal-only insights:**

1. **The database is sized for the hit ratio, so the cache's failure modes are database outages.**
   Every topology decision is "what does this do to database load when it fails?"; the numbers (+17%
   per node, 7.3x per AZ) make the case for gutters and AZ-local near pools of hot keys (hotness
   lives in keys, not in hash slots).
2. **Network placement can cost more than memory.** At 12.8 PB/month of reads, AZ-unaware routing
   costs ~\$171,000/month in cross-zone transfer, 2.7x the RAM. Topology is a finance decision.
3. **Consistency belongs to the platform, not to 200 teams.** Leases, versioned deletes, CDC
   invalidation and `max_ttl` are built in, with a published staleness contract; otherwise every
   team reintroduces the stale-set race.
4. **Changes are the main risk, not hardware.** Restarts, flushes, resharding and client-library
   rollouts all reduce the hit ratio; rate-limit them by database headroom and roll out per pool.
5. **Own the protocol, not the engine.** Licenses change (Redis in 2024, which led to the Valkey
   fork) and engines improve; a stable wire protocol and client library let you swap engines
   without migrating 200 services.
6. **Misses are not equal.** A 1-point hit-ratio drop (95% to 94%) is 20% more misses: harmless for
   a primary-key lookup and fatal for a key whose fill is a scatter query over every shard (Slack,
   2-22-22). Weight the hit-ratio SLI by miss cost per key class, and make tenants declare the fill
   cost of expensive keys so resharding, restarts and gutter TTLs protect those first.

## 13. Common mistakes and red flags

- `hash mod N` (91% of keys move when going from 10 to 11 nodes).
- "Replicate for availability" without computing database load on node and AZ loss.
- Updating the cache on write instead of deleting; no answer to the stale-set race.
- Letting a failed node rejoin with its old contents.
- No hot-key strategy beyond "more shards"; ignoring the NIC.
- Resharding a cache "online" without noticing that moved slots arrive empty.
- Treating the cache as durable or as the source of truth for decisions.
- Ignoring connection counts (1.1 M connections) and cross-AZ transfer costs.

## 14. Follow-up questions

1. Memcached or Redis for this platform?
   <details><summary>Answer</summary>

   Memcached-style nodes for the bulk look-aside workload: multi-threaded, slab allocation,
   simple semantics, efficient at large memory. Redis-style nodes for tenants needing data
   structures (sorted sets, counters, streams), Lua, or replicas with failover. A platform can
   offer both behind one control plane; the client library and contract matter more than the
   engine.

   </details>

2. How do you add 10 nodes to a 110-node cluster without hurting the databases?
   <details><summary>Answer</summary>

   Move slots gradually (10/120, about 8% of slots, must move overall), a few at a time, at a rate the
   databases' spare capacity allows. During each move the new owner fills misses from the old
   owner (warm migration) and deletes go to both, so the hit ratio barely moves. Cut over per
   slot with an epoch bump; clients follow `MOVED` redirects.

   </details>

3. A node dies. Walk through the next 60 seconds.
   <details><summary>Answer</summary>

   Clients see timeouts (5 ms deadline) and route its slots to the gutter pool; gutter misses go to
   the database with short TTLs, so DB load rises modestly instead of +17%. The control plane
   confirms the failure, provisions a replacement that joins empty, assigns the slots back, and the
   gutter entries expire. The old node, if it reappears, is not allowed to serve its stale contents.

   </details>

4. How do you prevent a slow reader from caching stale data after a write?
   <details><summary>Answer</summary>

   Leases: a miss returns a token, a delete invalidates outstanding tokens, and a set with an
   invalid token is rejected. Or versioned tombstones: the delete leaves the version it
   invalidated and older fills lose. Exhaustive interleaving checks in `caching/races.hpp` show 0
   stale outcomes for both, versus 1 in 10 for plain cache-aside.

   </details>

5. A celebrity's profile gets 1 M reads/s. What happens and what do you do?
   <details><summary>Answer</summary>

   One node serves ~8 Gb/s for that key and saturates its NIC, slowing every other key on it.
   The client's top-k sketch flags the key and caches it in-process for 1 s: fleet-wide that is
   about one fetch per second per process. For write-rare keys, also replicate to N nodes and read
   a random copy.

   </details>

6. Why not just replicate everything to every AZ?
   <details><summary>Answer</summary>

   It works (topology B) but triples RAM: ~\$191,000/month versus ~\$90,000 for one owner copy plus
   a 15-node near pool per AZ that caches the hottest keys owned elsewhere (by key, with TinyLFU
   admission; replicating "hot slots" would not work because hashing spreads hot keys over all
   slots). The near pools hit ~77% of reads for remote-owned keys, so ~85% of reads stay local and
   an AZ loss costs ~2.2x DB load. Choose full replication only for tenants whose databases cannot
   absorb that.

   </details>

7. How do you flush one tenant's cache instantly?
   <details><summary>Answer</summary>

   Bump the namespace version stored in config (`feed-items:v1` → `v2`); all clients start using
   new keys immediately and old entries age out through eviction. O(1), no scan. Roll it out per
   slot range if the tenant's database cannot take a sudden 0% hit ratio.

   </details>

8. How would you support read-your-writes across regions?
   <details><summary>Answer</summary>

   Each region invalidates from its own replica's commit stream, so it never deletes before its
   database has the new row. For the writing user, either pin their reads to the write region for
   a short window, or set a marker key in the remote region that forces reads to the primary until
   replication catches up (Facebook's remote markers).

   </details>

9. Should the cache persist to disk?
   <details><summary>Answer</summary>

   As an optimization only: snapshots or a flash tier speed up warm restarts and reduce cold-start
   load. Never as a durability promise: tenants must treat every value as recomputable. If a team
   needs durability, they need a database (or a Redis deployment operated as one, with replication
   and an explicit RPO).

   </details>

10. How do you pick a tenant's memory quota?
    <details><summary>Answer</summary>

    From its hit-ratio curve (Mattson stack distances over a sampled trace give every size at
    once) and the break-even rule: add memory while the database cost saved per GB exceeds the RAM
    cost per GB. The knee of the curve is usually far below "cache everything"; in the caching
    module's model the total cost is flat between ~20% and 40% of the catalogue.

    </details>

### Variants to practice

1. **A new tier-1 tenant caches rendered pages and feature vectors averaging 200 KB, up to 1 MB, at 1 M gets/s.**

   <details><summary>What changes</summary>

   The fleet stops being memory-bound and becomes network-bound: $10^6 \times 200$ KB = 200 GB/s,
   1.6 Tb/s, which needs ~90 nodes at 70% of a 25 Gb/s NIC however little memory the values use. The
   decision that flips is topology: AZ-unaware placement would send 2/3 of those bytes across zones,
   about 345 PB/month or \$6.9M/month at \$0.02/GB, so full copies per AZ (topology B of 6.2) are
   now far cheaper than the transfer, even at 3x memory. Latency changes too: serializing 1 MB on a
   25 Gb/s link takes 0.32 ms before any queueing, so the 1 ms p99 becomes a per-size-class SLO, and
   big values head-of-line block small gets on a single-threaded event loop. Give large values their
   own pool with multi-threaded I/O and chunked items (memcached's default item limit is 1 MB), and
   compress on the client ([`networking`](../networking/)).

   </details>

2. **A tenant requires linearizable reads: after a database commit returns, no reader in the region may see the old value.**

   <details><summary>What changes</summary>

   The published contract of 6.3 is bounded staleness (~1 s of CDC lag), and the client L1 for hot
   keys adds up to 1 s more (and the gutter TTL during failures); all violate the requirement, which is the "decision copy" the platform
   refuses to cache. If you must serve it, the decision that flips is where invalidation sits:
   synchronously on the write path, so the database commit does not return until every copy of the
   key (the owner and the three near pools) has a versioned tombstone, or the cache becomes the write-through
   leader for its keys ([`consensus`](../consensus/) section 9 on linearizable reads). An
   unreachable copy now blocks writes instead of costing a miss, so write availability depends on
   every copy of the key being reachable, and the L1 must be off for the tenant, losing the 44% read
   reduction that tames a 1M-reads/s hot key. Price it as a separate tier and steer most tenants to
   reading the database for the decision.

   </details>

3. **The working set grows to 200 TB of mostly small items (about 180 billion of them) while traffic stays at 10 M ops/s.**

   <details><summary>What changes</summary>

   Memory-bound by 2.3x becomes memory-bound by ~40x: 2,000 RAM nodes, about \$1.16M/month, to serve
   a load 48 nodes could handle. The decision that flips is the medium: the break-even rule of 6.5
   sends everything read less often than every couple of hours to NVMe at ~100 µs, a fraction of the
   price per GB. The trap is the index: a per-item RAM index of even 16 bytes is ~2.9 TB for 180
   billion items, so small objects need a set-associative flash layout with no per-item index
   (CacheLib's small-object cache, Kangaroo), with only large objects in a log-structured, indexed
   region ([`storage_engines`](../storage_engines/)). Flash endurance becomes a design input, so
   admit to flash only items that survived the RAM tier or pass a probabilistic admission filter,
   and the p99 for tail items rises to the flash read time plus the network.

   </details>

4. **The databases behind the cache become multi-leader across three regions, and writes to the same row can happen in any region.**

   <details><summary>What changes</summary>

   Versioned tombstones and `set_if_newer` assume one total order of versions per row (a row version
   or commit LSN); with multi-leader replication two regions mint versions independently, and a
   regional cache invalidated by its local replica stream can see them in either order. The decision
   that flips is the version type: the cache must compare versions with exactly the rule the
   database uses to resolve conflicts, for example a hybrid logical clock plus region id under
   last-writer-wins, or the platform must refuse to compare and simply delete on every replicated
   write ([`replication`](../replication/) sections 5 and 9). Otherwise a late fill of the losing
   write's value can be cached after the winner's delete and live until `max_ttl`. Leases still
   prevent the local stale-set race; the new hazard is a correct-looking version that the database
   itself would discard.

   </details>

## 15. Real-world references

- **Facebook memcache:** Nishtala et al., *Scaling Memcache at Facebook*, USENIX NSDI 2013: look-
  aside caching with leases (one per key per 10 s), deletes driven by commit-log tailers
  (mcsqueal), mcrouter for routing, a gutter pool instead of rehashing on failure, regional pools,
  cold-cluster warmup and remote markers. The central case study in [`caching/`](../caching/)
  section 13. *Introducing mcrouter* (Facebook engineering blog, 2014) describes the open-sourced
  router.
- **Meta TAO:** Bronson et al., *TAO: Facebook's Distributed Data Store for the Social Graph*,
  USENIX ATC 2013: a write-through, graph-aware cache with a leader per shard.
- **Meta CacheLib:** Berg et al., *The CacheLib Caching Engine: Design and Experiences at Scale*,
  USENIX OSDI 2020: a hybrid DRAM + flash caching library behind many Meta caches.
- **Netflix EVCache:** *Announcing EVCache* (Netflix Tech Blog, 2013) and *Evolution of Application
  Data Caching: From RAM to SSD* (2018): a copy per availability zone with local reads, and an
  SSD-backed tier for capacity.
- **Twitter:** Twemproxy (a memcached/Redis proxy) and Pelikan; Yang, Yue and Rashmi, *A large
  scale analysis of hundreds of in-memory cache clusters at Twitter*, OSDI 2020; *Segcache*, NSDI
  2021; *FIFO queues are all you need for cache eviction* (S3-FIFO), SOSP 2023.
- **Redis Cluster specification** (redis.io): 16,384 hash slots, CRC16 keys, hash tags, `MOVED` and
  `ASK` redirects, asynchronous replication and replica promotion. **Valkey** (Linux Foundation,
  2024): the fork created after Redis changed its license.
- **Consistent hashing:** Karger et al., *Consistent Hashing and Random Trees*, STOC 1997.
- **Outages:** Facebook, *More Details on Today's Outage* (September 2010): a cache-repair feedback
  loop that overwhelmed the databases. Slack, *Slack's Incident on 2-22-22* (2022): a Consul agent
  upgrade restarted agents one by one on 25% of the fleet at daily peak; each restart deregistered a
  memcached node, which the cache control plane replaced with an empty spare (rejoining nodes are
  flushed, the rule of 6.2). The falling hit rate exposed an expensive query that, on a miss, had to
  scatter to every shard of a user-sharded Vitess keyspace; the database tier overloaded and
  recovery required throttling client boots while the cache refilled. Lesson: a "safe", slow
  rolling change is still a hit-ratio change, and the cost of a miss is not uniform.
- **Amazon Builders' Library:** *Caching challenges and strategies*: caches as modal
  dependencies, cold-cache load testing, request coalescing.
