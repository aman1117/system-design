# Partitioning: splitting data across machines, moving it safely, and naming it uniquely

When one machine can no longer hold your data or absorb your writes, you split the data into
partitions (shards) and spread them over many machines. That one decision drives everything
else: where a key lives, what happens when you add a machine, why one celebrity melts one shard,
why a query by a secondary attribute suddenly touches every server, how you move terabytes
without losing a write, and how you mint IDs without a central counter. In this folder you build
every piece from scratch: mod-N, a consistent-hash ring with virtual nodes, rendezvous, jump and
Maglev hashing, a minimal-move rebalancer, range splitting, MOVED-style routing, a hot-key
detector, local and global secondary indexes, four live-resharding strategies, and Snowflake,
Instagram, UUIDv7, ULID and ticket-server ID generators. No database, no client library: you
see every line, and `partition_check.cpp` tests each one against a brute-force reference, an
exact formula or an invariant.

> **Prerequisite:** [`../estimation/`](../estimation/) (QPS and storage arithmetic, tail
> latency), [`../storage_engines/`](../storage_engines/) (B-trees and LSM-trees: section 12
> here shows what your ID choice does to a B-tree), [`../databases/`](../databases/) (indexes,
> transactions), [`../caching/`](../caching/) (distributed caches are the first place you meet
> consistent hashing).
>
> **Used by:** [`../interviews/03-key-value-store.md`](../interviews/03-key-value-store.md),
> [`../interviews/04-unique-id-generator.md`](../interviews/04-unique-id-generator.md),
> [`../interviews/01-url-shortener.md`](../interviews/01-url-shortener.md),
> [`../interviews/05-news-feed.md`](../interviews/05-news-feed.md),
> [`../interviews/06-chat-system.md`](../interviews/06-chat-system.md),
> [`../interviews/15-distributed-message-queue.md`](../interviews/15-distributed-message-queue.md),
> [`../interviews/21-leaderboard.md`](../interviews/21-leaderboard.md),
> [`../interviews/22-search-engine.md`](../interviews/22-search-engine.md),
> [`../interviews/25-distributed-cache.md`](../interviews/25-distributed-cache.md).
> Next module: [`../replication/`](../replication/) (each partition is then copied N times).

<!-- maths -->
> **Maths for this module:** [Remainders and modular arithmetic](https://github.com/aman1117/math/blob/main/number_theory/README.md#remainders-and-modular-arithmetic) (hash mod n) · [Consistent hashing](https://github.com/aman1117/math/blob/main/sketches/README.md#consistent-hashing) (moving few keys) · [Balls into bins](https://github.com/aman1117/math/blob/main/probability/README.md#balls-into-bins) (how uneven it gets) · [Standard deviation](https://github.com/aman1117/math/blob/main/expectation/README.md#standard-deviation) (the spread between nodes) · [Harmonic sums](https://github.com/aman1117/math/blob/main/sequences_sums/README.md#harmonic-sums) (jump hash) · [Zipf, Pareto and the 80/20 rule](https://github.com/aman1117/math/blob/main/distributions/README.md#zipf-pareto-and-the-8020-rule) (hot keys) · [The birthday problem](https://github.com/aman1117/math/blob/main/probability/README.md#the-birthday-problem) (unique ids). [Every section, with the lessons that explain it](https://github.com/aman1117/math/blob/main/where_used/system-design.md#partitioning).
<!-- /maths -->

## Files

| File | What it teaches |
|------|-----------------|
| `hashing.hpp` | Stable 64-bit hash `h64` (BLAKE2b) and five placement functions with one `lookup(key)`: `ModN`, `HashRing` (vnodes, binary search with wrap-around, exact `ownership()`), `Rendezvous` (weighted, `top(key, r)` replica sets), `jump_hash`, `Maglev`; `fraction_moved()`, `ring_share_cv_theory()`. |
| `rebalance.hpp` | Fixed partitions with minimal-move `rebalance()`, `RangePartitioner` (split at the median, `scan`), `hot_spot_share()` for monotonic keys, routing: `Cluster` answers `MOVED`, `Client` fixes its cached map. |
| `hotkeys.hpp` | `Zipf` sampler, per-shard load, salting (`salted_requests`) and its read cost (`read_cost`), hot-key replicas, `SpaceSaving` top-k with a hard error bound. |
| `secondary_index.hpp` | `LocalIndexTable` (scatter-gather) vs `GlobalIndexTable` (term-partitioned, sync or lagged async), brute-force reference, `scatter_gather()` tail latency. |
| `resharding.hpp` | Live migration under writes: `copy_then_switch`, `double_write_blind`, `double_write_versioned`, `snapshot_plus_log`; counts rows that end up wrong. |
| `ids.hpp` | `Snowflake` (overflow, clock steps, `SimClock`), `instagram_id`, `UUIDv7`, `ULID`, `uuid4`, `TicketServer`, birthday bound, `LeafLevel` (B+-tree leaves + buffer pool). |
| `partition_check.cpp` | 36 checks in about a second against brute force, formulas or invariants, with six negative controls. |
| `ring_visual.cpp` | Terminal walkthrough: keys on an ASCII ring, a node joins and leaves, the same under mod-N, why vnodes. |
| `make_figures.cpp` → `images/` | The nine figures below, computed from this folder's code. |

The first six files are headers with all the logic. Each has a small program of the same name
(`hashing.cpp`, `rebalance.cpp`, ...) that runs it and prints the numbers quoted below.

### Suggested order

1. Read sections 1–3 (why partition, range vs hash, the mod-N trap).
2. Run `./run partitioning/ring_visual` and press Enter through the six steps (~1 min).
   Watch which keys move when D joins, then compare with mod-N.
3. Read sections 4–5 with `hashing.hpp` open. Run `./run partitioning/hashing`.
4. Read sections 6–7 and run `./run partitioning/rebalance`.
5. Read section 8 and run `./run partitioning/hotkeys`.
6. Read sections 9–10 and run `./run partitioning/secondary_index`.
7. Read section 11 and run `./run partitioning/resharding`.
8. Read sections 12–13 and run `./run partitioning/ids`.
9. Run `./run partitioning/partition_check`: every claim so far, checked in about a second.
10. Read the case studies (section 14) and the principal lens (15), then answer the interview
    questions out loud and do the exercises (break one line, watch the check fail).

To redraw the pictures: `./run partitioning/make_figures`. Run every command from the repo root.
`./run` compiles a program the first time you use it, which takes some seconds; after that, each
one finishes in a second or two.

---

## 1. Why partition: the limits of one machine

**The problem.** A single database server has hard ceilings: disk (a few tens of TB of fast
local NVMe is a big box), RAM for the working set (hundreds of GB to a few TB), write throughput
(one WAL, one buffer pool, one set of cores: order of 10^4 to 10^5 small transactional writes
per second for a well-tuned relational box) and blast radius (when it is down, everyone is down).
Replication ([`../replication/`](../replication/)) copies the whole dataset to more machines: it
multiplies **read** throughput and availability, but every replica still stores **all** the
data and applies **every** write. Partitioning is the only thing that divides storage and write
load.

| Limit | Replication fixes it? | Partitioning fixes it? |
|---|---|---|
| Read QPS | yes (more replicas) | yes |
| Write QPS | no (every replica applies every write) | **yes** |
| Data size | no (every replica stores everything) | **yes** |
| Availability | yes (failover) | partly (a failure takes out 1/P of the data, not all) |
| Latency to far-away users | yes (regional replicas) | yes, if you partition by geography |

Real systems do both: the data is split into P partitions, and each partition is replicated to
R nodes. A node typically holds many partitions, some as leader and some as follower.

```mermaid
flowchart LR
    C["Client"] --> R["Router<br/>(key -> partition -> node)"]
    R --> N1["Node 1<br/>P0 leader, P3 follower"]
    R --> N2["Node 2<br/>P1 leader, P0 follower"]
    R --> N3["Node 3<br/>P2 leader, P1 follower"]
    R --> N4["Node 4<br/>P3 leader, P2 follower"]
    M["Metadata store<br/>partition map + epoch"] -.-> R
    M -.-> N1
    M -.-> N4
```

**Vocabulary.** One concept, many names: *partition* (Kafka, DDIA), *shard* (MongoDB,
Elasticsearch, Vitess), *tablet* (Bigtable, Spanner calls them *splits*), *region* (HBase),
*range* (CockroachDB), *vnode* (Cassandra, Riak), *vBucket* (Couchbase), *hash slot* (Redis
Cluster). The two questions are always the same: **which partition holds key k**, and **which
node holds partition p**. Keep them separate: good designs make the first mapping permanent and
change only the second.

**Letters.** N is always the number of nodes, v the virtual nodes per node, P the number of
partitions, S the number of shards and R the replicas of each. A small n is local to its section:
the number of keys, buckets, requests, shards asked or IDs.

**How many shards: the estimate.** Take the maximum over every resource, then add headroom:

```math
P_{\text{needed}} = \max\left(\frac{\text{data}}{\text{data per shard}},\;
\frac{\text{peak write QPS}}{\text{writes/s per shard}},\;
\frac{\text{peak read QPS}}{\text{reads/s per shard} \cdot R}\right) \times \text{headroom}
```

Worked example: 30 TB today growing 1 TB/month, a comfortable shard holds 2 TB (so a rebuild or
backup finishes in hours, not days); 120k writes/s at peak, a shard does 8k/s with margin.
Storage: 30 / 2 = 15 shards today, (30 + 36) / 2 = 33 in three years. Writes: 120,000 / 8,000 =
15. The maximum is 33. Add 30% headroom for uneven load and failed nodes: 33 × 1.3 ≈ 43 shards,
rounded up to 48 or 64. You do not need them all today, so you provision for growth: either many
small **logical** partitions up front (say 256 or 512 packed onto 16 machines today) or a system
that splits automatically. Section 6 is about that choice.

**When not to partition.** Partitioning costs you cross-partition joins, transactions, unique
constraints and secondary indexes (sections 9–10), plus the operational machinery of
rebalancing. If the data fits on one big machine with replicas for reads, stay there: a single
primary with read replicas runs a surprising share of the internet. Partition when a specific
limit in the table above is within ~12–18 months of being hit, not because it sounds scalable.

## 2. Partition by key range

**The mechanism.** Keep keys sorted and give each partition a contiguous range
`[low, next_low)`. Lookup is a binary search over the boundaries; a range scan
(`WHERE ts BETWEEN a AND b`, "all messages of channel 7 after id X") touches only the
partitions that overlap the range. Bigtable, HBase, Spanner, CockroachDB, TiKV and MongoDB's
ranged sharding work this way. When a range grows too big it splits at its median
(`RangePartitioner::insert` in `rebalance.hpp`):

```cpp
int insert(const std::string& key) {
    const int i = range_index(key);  // binary search over the low bounds of the ranges
    Names& rows = data[i];
    ...
    rows.insert(at, key);
    if (rows.size() > max_keys) {
        const auto middle = rows.begin() + std::ssize(rows) / 2;
        Names upper(middle, rows.end());
        rows.erase(middle, rows.end());
        lows.insert(lows.begin() + i + 1, upper.front());  // the new boundary is the median key
        data.insert(data.begin() + i + 1, std::move(upper));
        ++splits;
    }
    return i;
}
```

The check inserts 20,000 random keys with `max_keys = 200`: 137 splits, 138 ranges, every
range under the limit, ranges sorted and disjoint, and 200 random range scans equal to a
brute-force filter of the sorted key list. Splits are cheap metadata operations on one node;
moving a split range to another node is the expensive part (section 6).

**The failure: monotonic keys.** If the key increases with time (a timestamp, an
auto-increment ID, a Snowflake ID used as the leading key), every new write is larger than every
existing key, so every new write goes to **the last range**. `hot_spot_share()` writes 20,000
timestamp keys over 16 partitions and asks how many of the last 1,000 writes landed on the
busiest partition:

| Partitioning | Share of new writes on the busiest partition |
|---|---|
| range on the timestamp | **100%** |
| hash of the timestamp | 8.0% (ideal 1/16 = 6.25%) |

Splitting does not help: when the hot range splits, the writes follow the new last range. The
hot spot moves; it never spreads.

Why 8.0% and not 6.25%? That is ordinary chance, not a bad hash. 1,000 writes into 16 partitions
give each one 62.5 on average, give or take $\sqrt{1000 \cdot \frac{1}{16} \cdot \frac{15}{16}} \approx 8$, and the
fullest of the 16 has about 77 (7.7%).

![Where monotonic-key writes land](images/range_vs_hash.svg)

**What to look at:** 40 windows of 1,000 time-ordered writes over 16 partitions; the darker a
cell, the larger that partition's share of the window's writes. On the left (range partitioning
on the timestamp) a window is one dark cell (two where it crosses a boundary): a single partition
takes 100% of the writes while 15 sit idle, and the hot cell walks up the diagonal as time passes.
In the middle, hashing the timestamp spreads every window evenly (each cell ~6%), but a "last
hour" query now has to visit all 16 partitions. On the right, the key is the compound
`(sensor_id, timestamp)` range-partitioned by sensor: writes are even (the 500 sensors are
spread over the ranges) **and** "sensor 42, last hour" is still one contiguous scan on one
partition. That is the row-key design rule of Bigtable/HBase and the partition-key +
clustering-key split of Cassandra and DynamoDB: **the first component spreads load, the rest
orders data within a partition.**

**Trade-offs.** Range partitioning gives you efficient scans, ordered iteration and natural
splitting, at the price of hot spots for skewed or monotonic keys and the need for a
split/merge/move control plane. **Do not** use a raw time or sequence as the leading key of a
range-partitioned table that takes heavy writes; prefix it with something high-cardinality
(an entity id, or a small hash "bucket" prefix if you only need time-ordered scans per bucket).

## 3. Partition by hash, and the mod-N trap

**The mechanism.** Apply a hash function to the key and partition by the hash. A good hash
turns any key distribution (sequential IDs, similar strings) into a uniform one, so load is even
as long as no single key is hot (section 8). You lose range scans on the key: adjacent keys land
on unrelated partitions, so "all users with id between 1,000 and 2,000" becomes a query to every
partition.

**Use a stable hash.** The hash that a language builds in is made for hash tables inside one
process, not for placement. Many languages (Python, Ruby, Rust's `HashMap`) mix in a random salt
that is new in every process, so that an attacker cannot prepare keys that all collide. C++ only
promises that `std::hash` gives the same answer within one run of one program. With such a hash,
two app servers would disagree on where a key lives. The check shows it by starting three
processes: `'user:42'` lands on node `[1, 2, 7]` with a salted hash mod 10 and on node
`[2, 2, 2]` with `h64`. Java's `String.hashCode` is stable but weak; production systems use
MurmurHash3 (Cassandra's default partitioner), xxHash, CRC16 (Redis Cluster), or a
cryptographic hash (MD5 in Dynamo's original design). This folder uses 64-bit BLAKE2b
(`hashing.hpp`): 8 bytes of digest, read as one number:

```cpp
inline u64 h64(std::string_view s) { return from_be(blake2b(s, 8)); }
```

**The trap: `hash(key) mod N`.** It is even and O(1), and it falls apart the day N changes.
A key with hash $h$ stays on the same node after N → N+1 only if $h \bmod N = h \bmod (N+1)$. Try
N = 2: for h = 0, 1, 2, 3, 4, 5 the remainders mod 2 are 0 1 0 1 0 1 and mod 3 they are
0 1 2 0 1 2. Only h = 0 and h = 1 agree: 2 of 6 stay. In general, if both remainders are the same
number $r$, then $h - r$ is divisible by $N$ and by $N+1$. Two neighbours have no common factor, so
$h - r$ is divisible by $N(N+1)$. So among any $N(N+1)$ consecutive hash values exactly $N$ stay,
one for each $r = 0, 1, \ldots, N-1$:

```math
P(\text{stay}) = \frac{N}{N(N+1)} = \frac{1}{N+1}, \qquad
P(\text{move}) = \frac{N}{N+1}
```

Going from 10 to 11 nodes moves 10/11 = 90.9% of the keys; the code measures 91.1% on 20,000
keys. The ideal is the opposite: only the keys the new node should own, $1/(N+1)$ = 9.1%, should
move, and they should all move **to the new node**. With mod-N, most moves are between old nodes:
pure waste, and for a cache it means a cold cache and a stampede on the database
([`../caching/`](../caching/)) the moment you add capacity.

![Keys moved when one node is added](images/keys_moved.svg)

**What to look at:** the gap between the top curve (mod-N, measured on top of its $N/(N+1)$
theory line, approaching 100% as N grows) and the bundle at the bottom hugging the dashed ideal
$1/(N+1)$: the ring, rendezvous and jump hashing move ~3.3% of keys at N = 32. Maglev sits a
little above the ideal (5.0% at N = 32 with a 5,003-slot table): it trades minimal disruption
for perfect balance and O(1) lookup (section 5). The y-axis is logarithmic: the difference
between the two groups is 30x of data movement at N = 32.

`./run partitioning/hashing` prints the same comparison at N = 10 → 11 on 20,000 keys:

| Scheme | Keys moved | Max/mean load |
|---|---|---|
| mod-N | 0.911 | 1.030 |
| ring, 100 vnodes | 0.095 | 1.163 |
| rendezvous | 0.089 | 1.032 |
| jump | 0.091 | 1.034 |
| Maglev | 0.102 | 1.033 |

Note the ring's 1.163: minimal movement, but the worst balance of the five. Section 4 explains
why and how to fix it. The other four are as even as a random hash can be: with 20,000 keys on 10
nodes each node gets 2,000, give or take $\sqrt{20000 \cdot 0.1 \cdot 0.9} \approx 42$, and the fullest of the
ten is about 3.4% above the mean by chance alone.

**When mod-N is fine:** when N never changes (a fixed number of logical partitions, section 6:
`hash(key) mod 16384` in Redis Cluster is exactly this, applied to *slots* rather than nodes), or
for stateless load balancing where a key moving costs nothing.

## 4. Consistent hashing: the ring and virtual nodes

**The mechanism** (Karger et al., 1997). Hash both nodes and keys onto the same circle of
$2^{64}$ positions. A key belongs to the first node token found walking clockwise from the key's
position. When a node joins, it takes over only the arcs that end at its tokens, and only from
the node that owned them; when it leaves, its arcs go to their clockwise successors. Everything
else stays put. `HashRing` in `hashing.hpp` (a token has a position `at` and an `owner`):

```cpp
void add(const std::string& node) {
    for (int i = 0; i < vnodes; ++i) tokens.push_back({h64(node + "#vn" + std::to_string(i)), node});
    std::ranges::sort(tokens);  // keep them in clockwise order
}

const std::string& lookup_hash(u64 key_hash) const {
    auto next = std::ranges::upper_bound(tokens, key_hash, {}, &Token::at);
    if (next == tokens.end()) next = tokens.begin();  // past the last token: wrap around
    return next->owner;
}
```

Two details matter in production: the **wrap-around** (`next == tokens.end()`), and the
**boundary convention** (does a key exactly equal to a token belong to that token, or the next
one?). Every client must use the same convention; the check compares the binary search with a
brute-force linear scan on 420 probes, including both ends of the circle and 20 that sit exactly
on a token.

**Movement.** The check grows 10 nodes to 11 on 12,000 keys: the ring moves 9.4% of keys, all of
them to the new node (ideal 9.1%). The ring visual shows it on 14 named keys: D joins and 6 keys
move, every one of them from C to D; under mod-N 3 → 4, 11 of 14 move (75.4% over 10,000 keys,
theory 3/4).

**The catch: balance.** With one token per node, the arcs are wildly unequal: one random arc can
easily be 3 times the average, or a tenth of it. A node with $v$ tokens owns the sum of $v$ arcs, and
a sum of many random pieces is steadier, because long and short pieces cancel. Its relative spread
(standard deviation / mean) shrinks like $1/\sqrt{v}$: four times the tokens, half the spread.

The exact result: when $Nv$ tokens fall uniformly at random on the circle, a node's share follows
the Beta($a$, $b$) distribution with $a = v$ (its own tokens) and $b = (N-1)v$ (all the others).
Beta is a distribution of fractions between 0 and 1, with mean $\frac{a}{a+b}$ and variance
$\frac{ab}{(a+b)^2(a+b+1)}$. Here the mean is $1/N$. Take the square root of the variance and divide
by the mean:

```math
\frac{\text{std}}{\text{mean}} = \sqrt{\frac{b}{a(a+b+1)}} = \sqrt{\frac{N-1}{Nv+1}} \;\approx\; \frac{1}{\sqrt{v}}
```

So with $N = 10$: one token per node gives std/mean 0.905 (the hottest node routinely owns 2–3x
its share); 100 tokens give 0.095; 1,000 give 0.030. Halving the imbalance costs 4x the tokens.
This is why every real ring uses **virtual nodes**: many tokens per physical node.

![Ring balance vs virtual nodes](images/vnode_balance.svg)

**What to look at:** on the left, the measured spread of node shares (30 rings of 10 nodes per
point, exact arc lengths, not sampled keys) sits on the dashed $\sqrt{(N-1)/(Nv+1)}$ line with
slope −1/2 on log-log axes; the check fits the slope at −0.50. On the right, the number you
actually provision for: the hottest node's load divided by the mean. One token per node: 2.84
on average (you would need 2.84x the capacity of a perfectly balanced cluster). 16 tokens: 1.42.
256 tokens: 1.10. 1,024 tokens: 1.05. Past a few hundred tokens you pay memory and gossip
overhead for very little. (The first number has a formula: the longest of $N$ random arcs is on
average $1 + \frac{1}{2} + \cdots + \frac{1}{N}$ times the mean arc, which is 2.93 for 10 nodes.)

**Virtual nodes buy three more things:**

- **Heterogeneous hardware:** give a 2x machine 2x the tokens.
- **Spreading a failed node's load:** when a node with many tokens dies, its arcs go to many
  different successors. The visual removes one of 10 nodes: with 2 tokens per node, 77% of its
  keys land on one unlucky neighbour; with 100 tokens they spread over all 9 survivors and the
  biggest receiver gets 18%. Without vnodes, a failure doubles one neighbour's load and can
  cascade.
- **Parallel rebuild:** a replacement node streams its data from many peers at once.

**Replicas on the ring.** Dynamo's *preference list*: store a key on the first $R$ **distinct
physical** nodes clockwise from its position (skip tokens of nodes already chosen). That gives
replication ([`../replication/`](../replication/) section on leaderless quorums) without a
separate placement scheme. Exercise 6 has you build and check it.

**Trade-offs.** The ring needs per-client state ($N \cdot v$ tokens), O(log Nv) lookups, and its
balance is statistical, not exact. Random token assignment also makes the ring hard to reason
about operationally (which node backs up which range?), which is why Dynamo moved to equal-sized
partitions (case study 14.1) and Cassandra 4.0 lowered the default `num_tokens` from 256 to 16
with a smarter token allocator.

## 5. Rendezvous, jump and Maglev hashing

The ring is one answer to "minimal movement + even spread". Three others are worth knowing,
because each wins on a different axis.

### 5.1 Rendezvous (highest random weight) hashing

Thaler & Ravishankar (1996 technical report; journal version 1998). Every node computes a score
for the key; the highest score wins. `Rendezvous::score` in `hashing.hpp`:

```cpp
double score(std::size_t node, u64 key_hash) const {
    const u64 s = mix64(key_hash ^ seeds[node]);
    if (weights.empty()) return static_cast<double>(s);
    const double u = (static_cast<double>(s) + 0.5) / 0x1p64;  // the hash as a number in (0, 1)
    return weights[node] / -std::log(u);
}
```

**Why it is minimal:** removing node X changes the argmax only for keys whose argmax *was* X;
adding Y changes it only for keys where Y's new score beats everyone. The check confirms both:
removing `node3` moves 1,209 keys, all of which were `node3`'s; adding a node moves
8.7% of keys, all to the new node. Balance is as good as the hash (max/mean 1.032), with no
virtual nodes and no state beyond the node list.

The **weighted** variant scores $w_i / (-\ln u_i)$, where $w_i$ is the node's weight and $u_i$ its hash
of the key, scaled to a number between 0 and 1. Why a logarithm? $-\ln(u)/w$ is a random waiting
time, for a bell that rings $w$ times per minute on average. If every node has such a bell, node
$i$'s rings first with probability $w_i / (w_1 + w_2 + \cdots)$, and the shortest waiting time is the
highest score. So each node gets a share proportional to its weight: the check measures
[0.103, 0.200, 0.297, 0.401] for weights 1:2:3:4. To judge the small differences it uses the
**chi-square** sum: add up (observed − expected)² / expected over the four nodes. The result is 2.3;
with 4 groups ("3 degrees of freedom"), more than 7.8 happens by chance only 5% of the time.

And `top(key, r)` gives a natural replica set: the r highest scores, with the (r+1)-th taking
over when one fails.

**Cost:** O(N) hash computations per lookup. At 10 nodes that is nothing; at 1,000 nodes it is
1,000 hashes per request, so large systems use it hierarchically (rendezvous over 30 racks, then
over the 30 nodes in the rack) or over a small candidate set. Used for: proxy and CDN cache
selection, picking which of a few servers holds an object, and replica placement.

### 5.2 Jump consistent hash

Lamping & Veach (Google, 2014). No state at all, a few lines, perfectly balanced:

```cpp
inline int jump_hash(u64 key, int num_buckets) {
    i64 b = -1, j = 0;
    while (j < num_buckets) {
        b = j;
        key = key * 2862933555777941757ULL + 1;
        j = static_cast<i64>(static_cast<double>(b + 1) * (0x1p31 / static_cast<double>((key >> 33) + 1)));
    }
    return static_cast<int>(b);
}
```

**Why it works:** think of growing the cluster one bucket at a time. When bucket $n$ is added
(the buckets are numbered from 0, so there are now $n+1$), each key should jump to it with
probability $1/(n+1)$, and otherwise stay. Instead of simulating every step, the loop computes
directly the *next* bucket this key jumps to, skipping all the steps in between:

- A key in bucket $b$ ignores the buckets $b+1, \ldots, j-1$ with probability
  $\frac{b+1}{b+2} \cdot \frac{b+2}{b+3} \cdots \frac{j-1}{j} = \frac{b+1}{j}$: all the factors in
  between cancel. So its next bucket is $j$ or later with probability $(b+1)/j$.
- Take a random number $u$ between 0 and 1. Then $(b+1)/u$ is at least $j$ with exactly that
  probability, because this means $u \leq (b+1)/j$. So $(b+1)/u$, rounded down, is the next bucket.
  Example: in bucket 0 with $u = 0.3$, the key jumps next to bucket 3 (1/0.3 = 3.33).
- In the code, `(key >> 33) + 1` divided by `0x1p31` ($2^{31}$) is $u$, from a pseudo-random sequence
  that starts at the key itself.

The loop runs once per jump. A key takes bucket 0 for sure, bucket 1 with chance 1/2, bucket 2
with chance 1/3, and so on, so the expected number of iterations is $1 + \frac{1}{2} + \cdots + \frac{1}{n}$.
This sum is called the **harmonic number** $H(n) \approx \ln n + 0.58$: 7.5 for 1,024 buckets (measured
in the lookup figure below). The check tests the defining property on 189,000 (key, n) pairs:
$\text{jump}(k, n+1)$ is either $\text{jump}(k, n)$ (the key stays) or $n$ (it moves to the new bucket),
with zero violations. It also tests that 20,000 keys fill 10 buckets evenly: chi-square 9.8 with 9
degrees of freedom, where a fair hash exceeds 21.67 only 1% of the time.

**The catch:** buckets are numbered 0..n-1 and you can only add or remove the **last** one. If
node 3 of 10 dies you cannot remove bucket 3. So jump hash maps keys to **logical shards**
(stable, numbered, each replicated), not to physical machines that come and go. The paper itself makes
this point: jump hash suits data storage, where a bucket is a replicated shard that never
vanishes, rather than caches over servers that fail arbitrarily.

### 5.3 Maglev hashing

Eisenbud et al. (Google, NSDI 2016), designed for a software network load balancer that must
pick a backend per packet at line rate. Each backend gets a pseudo-random order of the $M$ table
slots: its hash gives an `offset` and a `skip`, and it prefers the slots offset, offset + skip,
offset + 2 · skip, ... (mod $M$). $M$ must be prime, so that every skip visits every slot. With
$M = 5$ and skip 2 the order is 0, 2, 4, 1, 3; with $M = 6$ it is 0, 2, 4, 0, 2, 4, and slots 1, 3
and 5 are never reached. The backends take turns claiming their next preferred free slot until the
table is full (`Maglev::_populate`, 15 lines).

**Properties:** lookup is one array read, `table[hash % M]`. Because backends take strict turns,
each one ends with $\lfloor M/N \rfloor$ or $\lceil M/N \rceil$ slots: the check measures 6,553
to 6,554 slots for 10 backends in a 65,537-slot table. Disruption is **near** minimal: removing
one of 10 backends reassigns its slots plus 0.24% of the other slots. The paper's guidance is to
make $M$ much larger than $N$ (on the order of 100x) to keep both imbalance and disruption small;
the keys-moved figure above shows the extra movement with a small 5,003-slot table.

### 5.4 Choosing

![Lookup cost and memory per scheme](images/lookup_cost.svg)

**What to look at:** left, work per lookup vs N: Maglev is flat at one table read; jump grows
as $H(N)$ (7.5 iterations at N = 1,024, the dotted line is the exact harmonic number); the ring
needs $\log_2(100N)$ ≈ 17 binary-search steps at N = 1,024; rendezvous needs N = 1,024 hash
computations. Right, routing state per client: the ring's 100 tokens per node (8 bytes for the
position, 8 for the owner) reach 1.6 MB at 1,024 nodes, Maglev's table is a constant 128 KB,
rendezvous and jump need only the node list.

| Scheme | Lookup | State | Moves on resize | Balance | Arbitrary node removal | Use when |
|---|---|---|---|---|---|---|
| mod-N | O(1) | none | N/(N+1) | perfect | yes (but moves all) | N never changes (fixed slots) |
| Ring + vnodes | O(log Nv) | N·v tokens | ~1/(N+1) | ~1/√v | yes | Dynamo/Cassandra-style peer clusters, caches |
| Rendezvous | O(N) | node list | exactly minimal | as good as the hash | yes | small N, weighted nodes, replica sets, CDNs |
| Jump | O(ln N) | none | exactly minimal | perfect | **no** (last bucket only) | key → numbered logical shard |
| Maglev | O(1) | M slots | near minimal | ±1 slot | yes | per-packet/per-request load balancing |

In interviews, say: *"I map keys to a fixed set of logical partitions with a hash, and
partitions to nodes with an explicit, versioned assignment"* (section 6); reach for the ring
or rendezvous when there is no central assignment (peer-to-peer caches, client-side sharding
over memcached), and for Maglev when lookups are on the packet path.

## 6. How many partitions? Fixed, dynamic, or proportional to nodes

**The problem.** Section 3 said "never change the key → partition mapping". So the number of
partitions is a decision you make once, and it has to work for the cluster you have today and
the one you will have in five years. Three strategies exist:

| Strategy | How it works | Pros | Cons | Who |
|---|---|---|---|---|
| **Fixed, many partitions** | P chosen up front with P >> N (e.g. 16,384); `hash(key) mod P` never changes; whole partitions move between nodes | Simple, keys never rehash, moves are whole-partition copies, easy to reason about | P is a guess: too few → huge partitions and a cap on N; too many → per-partition overhead; partition size grows with data | Redis Cluster (16,384 slots), Couchbase (1,024 vBuckets), Elasticsearch (primary shard count set at index creation), Riak, Notion (480 logical shards) |
| **Dynamic splitting** | Partitions split when too big (or too hot) and merge when small | Partition size stays bounded, adapts to data, works for range partitioning | Needs a control plane; an empty table starts as one partition (pre-split!); split storms | Bigtable (~100–200 MB tablets in the 2006 paper), HBase, Spanner, CockroachDB, DynamoDB, MongoDB |
| **Proportional to nodes** | A fixed number of partitions (tokens) **per node**; a new node splits some existing ranges and takes half | Partition size shrinks as you add nodes | Random splits, balance is statistical (section 4) | Cassandra (`num_tokens` per node) |

**The trap of changing P.** If the partition count is part of the key → partition function, you
cannot change it without moving keys. Kafka is the classic case: a producer picks
`murmur2(key) mod partitions`, a topic's partition count can only grow, and growing it sends
existing keys to new partitions, so per-key ordering breaks across the change and stateful
consumers keyed by partition see keys arrive on a partition they never owned. Size P for the
consumer parallelism you will need in years, or create a new topic and migrate
([`../messaging/`](../messaging/)).

**Minimal-move rebalancing for fixed partitions.** When membership changes, you want the new
assignment to be balanced (every node holds $\lfloor P/N \rfloor$ or $\lceil P/N \rceil$
partitions) and to move as few partitions as possible. The trick is in who gets the
$P \bmod N$ "extra" partitions: give them to the nodes that **already hold the most**, so they
have to give away the least. `targets` in `rebalance.hpp`:

```cpp
inline Dict<std::string, int> targets(const Dict<std::string, int>& held, const Names& nodes, int p) {
    const int n = static_cast<int>(nodes.size()), base = p / n, extra = p % n;
    Names ranked = nodes;  // fullest first, then by name
    std::ranges::sort(ranked, {}, [&](const std::string& node) { return std::pair(-held.get(node), node); });
    Dict<std::string, int> out;
    for (int i = 0; i < n; ++i) out[ranked[i]] = base + (i < extra ? 1 : 0);
    return out;
}
```

Orphaned partitions (from removed nodes) and the excess of over-full nodes go into a pool;
under-full nodes take from the pool; nothing else moves. With $P = 256$:

| Change | Partitions moved | Ideal | Per-node counts after |
|---|---|---|---|
| add n4 (4 → 5 nodes) | 51 (19.9%) | 1/5 = 20% | 51, 51, 51, 51, 52 |
| add n4, n5 (4 → 6) | 84 (32.8%) | 2/6 = 33% | 42, 42, 43, 43, 43, 43 |
| remove n3 (4 → 3) | 64 (25.0%) | its 64 partitions | 85, 85, 86 |

The check runs 240 random membership changes (P from 64 to 500, 1–9 nodes) and compares every
move count with a brute force that tries **every** choice of which nodes get the extra
partition: all 12,144 moves are minimal and every assignment is balanced.

**What a partition move really is.** Changing an entry in a map is the easy part. The data has
to be copied while the partition keeps serving reads and writes, then ownership must change
atomically, then the old copy is deleted:

```mermaid
flowchart LR
    A["Pick partition p<br/>new owner B"] --> S["Snapshot p on A<br/>stream to B"]
    S --> L["Stream changes since<br/>the snapshot to B"]
    L --> F["Brief fence: A stops<br/>accepting writes for p"]
    F --> D["Drain last changes<br/>to B"]
    D --> E["Metadata: p owned by B<br/>epoch + 1"]
    E --> R["A answers MOVED for p<br/>clients refresh"]
    R --> X["Delete p on A<br/>after a grace period"]
```

This is section 11's snapshot-plus-log migration applied to one partition. Budget the time:
moving 1/5 of a 30 TB cluster is 6 TB; throttled to 200 MB/s so foreground latency survives,
that is $6 \times 10^{12} / (2 \times 10^{8}) = 30{,}000$ s, about 8.3 hours. Rebalancing is a
background job measured in hours, which is why you add capacity **before** you need it.

**Automatic or manual?** Fully automatic rebalancing is convenient and dangerous: if a node is
merely slow (GC pause, overloaded), the failure detector may declare it dead and start moving its
partitions, which puts **more** load on it and on the network, which makes more nodes look dead.
Many systems keep a human (or at least rate limits and a "rebalance budget") in the loop: Couchbase
and Cassandra require an explicit operator action to rebalance; DynamoDB, Spanner and CockroachDB
automate it behind conservative heuristics.

**Choosing P.** Pick P so that a partition at the largest data size you plan for is still
small enough to move in minutes to tens of minutes, and so that P is at least ~10 times the
largest node count $N$ you plan for. Why 10? The fullest node holds at most one partition more than
the average $P/N$, so max/mean is at most $1 + N/P$: 1.1 for $P = 10N$, but 1.5 for $P = 2N$.

A number with many divisors helps when you map logical shards onto physical machines in equal
groups: Notion picked 480 (divisible by 2, 3, 4, 5, 6, 8, 10, 12, 15, 16, 20, 24, 30, 32, ...) so
it could run 480 logical shards on 32 machines (15 each) and later on other divisors.

## 7. Request routing: how a request finds its partition

**The problem.** Partitions move. Every request must reach the node that owns its key **now**,
and a node must never serve a key it no longer owns (it would return stale data or accept a
write that is then lost).

Three places to put the routing decision:

| Option | How | Pros | Cons | Examples |
|---|---|---|---|---|
| **Any node forwards** | Client talks to any node; that node (coordinator) forwards | Simple clients | Extra hop; every node needs the map | Cassandra coordinators, Dynamo |
| **Routing tier** | A stateless proxy layer holds the map | Clients stay dumb; one place to change logic | Extra hop and fleet to run | Vitess VTGate, MongoDB `mongos`, mcrouter / Twemproxy |
| **Smart client** | Client library caches the map and talks to the owner directly | No extra hop | Every client language needs the library; stale maps | Redis Cluster clients, Kafka producers/consumers |

And three ways to know the map: a **coordination service** (ZooKeeper, etcd: HBase, Kafka before
KRaft, Vitess's topology server), **gossip** among the nodes (Cassandra, Redis Cluster), or a
**metadata service** of your own backed by a consensus group (Bigtable's METADATA tablets via
Chubby, DynamoDB's request routers + metadata).

The safety mechanism is the same everywhere: the map has a **version (epoch)**, the owner
checks ownership on every request, and a non-owner refuses with a redirect (`Cluster::request`
returns `{Reply::MOVED, owner}`; `Client::call` updates that one map entry and retries):

```mermaid
sequenceDiagram
    participant C as Client (cached map v7)
    participant A as Node A
    participant B as Node B
    participant M as Metadata (map v8)
    Note over A,B: partition 42 moved A to B, map is now v8
    C->>A: GET user:42 (partition 42)
    A-->>C: MOVED 42 to B
    C->>C: update cached entry for 42
    C->>B: GET user:42
    B-->>C: value
    C->>M: (async) refresh whole map
```

The check writes 3,000 keys over 128 partitions on 3 nodes, rebalances to 5 nodes (50
partitions move) **without telling the client**, then reads all 3,000 keys: 0 wrong answers and
exactly 50 redirects, one per moved partition, after which the client's map is current. Redis
Cluster does exactly this with `MOVED slot host:port`, plus an `ASK` redirect for the window in
which a slot is half-migrated (keys already moved are served by the target, the rest by the
source).

**The hard part is the owner's side.** "Check ownership on every request" requires the owner to
*know* it still owns the partition. If node A is partitioned from the metadata store and B has
been given partition 42, A must stop serving before B starts: that is a **lease** with an
expiry, or an epoch number checked by the storage layer (fencing). Without it you get two owners
and lost writes. The full treatment is in [`../consensus/`](../consensus/) (leases, fencing
tokens).

## 8. Hot keys and the celebrity problem

**The problem.** Hashing spreads **keys** evenly. It does not spread **load** when some keys
are far more popular than others, and real workloads are skewed: the popularity of the k-th most
popular item is roughly proportional to $1/k^\alpha$ (Zipf). For a single key, no placement
function helps: it lives on one partition.

**The bound.** Start with three keys and $\alpha = 1$: their weights are 1, 1/2 and 1/3, together
11/6, so their shares of the traffic are 55%, 27% and 18%. With $n$ keys, the weight of the top key
is 1 and the sum of all weights is called $H_{n,\alpha}$, so its share is

```math
p_1 = \frac{1}{H_{n,\alpha}}, \qquad H_{n,\alpha} = \sum_{k=1}^{n} \frac{1}{k^{\alpha}}, \qquad
H_{n,1} \approx \ln n + 0.577
```

For $n = 100{,}000$ and $\alpha = 1$: $H \approx 11.51 + 0.58 = 12.09$, so $p_1 = 1/12.09$ = 8.27%. With
$S$ shards the mean shard gets $1/S$ of traffic, so the shard holding the top key has at least
$S \cdot p_1$ times the mean: 1.32 with 16 shards. More importantly, once $S > 1/p_1 \approx 12$,
**adding shards does not reduce the hottest shard's absolute load** below 8.27% of all traffic:
at 1M requests/s, that is ~83,000 requests/s on one shard, whatever you do with hashing.
`./run partitioning/hotkeys` measures it on 200,000 requests over 16 shards:

| Zipf α | Top key's share | Max/mean shard load |
|---|---|---|
| 0.6 | 0.40% | 1.04 |
| 0.8 | 2.19% | 1.26 |
| 1.0 | 8.27% | 2.09 |
| 1.2 | 19.64% | 3.68 |

The check confirms the sampler (top key 0.0839 measured vs 0.0827 theory on 60,000 requests)
and the bound ($S \cdot p_1$ = 1.32 ≤ measured max/mean 2.15: other popular keys pile onto shards
too).

**Step 1: find the hot keys.** You cannot keep an exact counter per key at millions of
requests per second. `SpaceSaving` (Metwally et al., 2005) keeps only $k$ counters; a new key
evicts the minimum and inherits its count + 1 (recording that count as its possible error).

After $n$ requests it guarantees that every key with true count $> n/k$ is in the table and that
each estimate over-counts by at most $n/k$. The reason: every request adds 1 to exactly one counter,
so the $k$ counters always add up to $n$, and the smallest is at most $n/k$. A new key inherits
exactly that smallest value, and that is all it can be wrong by. And an evicted key was seen at
most as often as its counter said, so at most $n/k$ times.

The check streams 20,000 Zipf requests over 5,000 keys with $k = 50$ ($n/k = 400$): all 5 keys above
400 are found and every estimate is within bounds. With $k = 64$ on the α = 1.1 workload it reports
exactly `key0` ... `key7` as the top 8. In production this runs per node per time window and feeds a
"hot key" list to the routing layer ([`../probabilistic/`](../probabilistic/) covers Count-Min and
friends).

**Step 2: change the key, not the hash.**

| Mitigation | How | Cost | Use when |
|---|---|---|---|
| **Salting / write sharding** | Write to `key#r` with random $r < s$; readers read all $s$ sub-keys and combine | Each read becomes $s$ reads | Write-heavy keys: counters, likes, append-only logs (sum the sub-counters) |
| **Hot-key read replicas** | Copy the key to $r$ shards; each read picks one | Writes go to $r$ copies; staleness | Read-heavy keys: a celebrity's profile, a config blob |
| **Cache in front** | Local in-process L1 cache for the top keys | Staleness bounded by TTL | Read-heavy, tolerant of seconds of staleness ([`../caching/`](../caching/)) |
| **Split the entity** | Break the celebrity's follower list / a huge channel into chunks keyed `(id, chunk)` | Application logic | Large collections under one key |
| **Isolate** | Move the hot partition (or tenant) to its own node | A node per whale | Few, stable whales |
| **Change the design** | E.g. don't fan out a celebrity's tweets on write; pull them at read time | Read-time merge | Feeds ([`../interviews/05-news-feed.md`](../interviews/05-news-feed.md)) |

![Hot keys before and after salting](images/hotkey_salting.svg)

**What to look at:** left, per-shard load for α = 1.1 over 16 shards: before salting the shard
holding `key0` runs at 2.79x the mean (the shard you must provision for); salting the top 8 keys
into 16 sub-keys brings the maximum to 1.25x. Right, the bill: as skew grows, plain hashing's
max/mean follows its $S \cdot p_1$ lower bound upward (4.6x at α = 1.3), salting keeps it at 1.4x
or less, but the dotted line shows the average number of shard reads per logical read climbing to
6.06 at α = 1.1 and above 9 at α = 1.3, because the salted keys are a large fraction of all
traffic and each read fans out 16 ways. You can predict this bill: a read costs 1 shard request,
plus 15 more if its key is salted. At α = 1.1 the 8 salted keys get 33.8% of the traffic, so the
average is 1 + 15 × 0.338 = 6.1. **Salting moves the problem from writes to reads:** salt
with the smallest $s$ that fixes the write hot spot, and only for keys that are write-hot.

**Systems that do this for you:** DynamoDB's adaptive capacity lets a hot partition borrow
unused throughput and splits partitions by observed traffic ("split for consumption"), case study
14.2; but a single item is still bounded by one partition's limit (documented as 3,000 read units
and 1,000 write units per second per partition), so a single hot item still needs the
application-level fixes above.

## 9. Secondary indexes: local (scatter-gather) vs global (term-partitioned)

**The problem.** You partitioned `cars` by `car_id`. Now the product wants "all red cars" or
"all listings in city 7". The rows matching a secondary attribute are spread over every
partition. Two ways to index them (the DDIA terminology: document-partitioned vs
term-partitioned):

**Local index:** each partition indexes only its own rows. A write updates the row and the
index in **one** partition (one local transaction, always consistent). A query by the indexed
attribute must ask **every** partition and merge: scatter-gather.

**Global index:** the index itself is partitioned by the indexed **term** (`color=red` lives on
index partition `hash("color=red") mod P`). A query reads **one** index partition. A write must
update the row's partition **and** the index partition of every term it adds or removes, which
are usually on other machines: either a distributed transaction (Spanner, CockroachDB) or an
asynchronous update that leaves the index briefly stale (DynamoDB global secondary indexes).

`./run partitioning/secondary_index` loads 20,000 rows with three indexed fields over 16
partitions:

| | Local index | Global index |
|---|---|---|
| Partitions touched per insert | 1.00 | 3.80 (row + up to 3 index partitions) |
| Partitions touched per query `color=red` (3,285 rows) | 16 | 1 |
| Partitions touched per query `city=city7` (512 rows) | 16 | 1 |
| Consistency of the index | always (same local transaction) | synchronous = distributed txn; async = stale |

Why 3.80 and not 4? Sometimes two of the three terms live on the same index partition. One given
partition is missed by all three terms with chance $(15/16)^3$, so of the 16 partitions
$16 \cdot (1 - (15/16)^3) = 2.82$ are touched on average, plus the row's own: 3.82.

Both return exactly the brute-force answer. The check then applies 600 random updates and
re-queries after each: local and synchronous-global always match brute force (8 vs 1 partitions
per query, 1.00 vs 2.68 partitions per update); a global index with 40 pending asynchronous
updates **missed a recent write in 282 of 600 queries**, and matched exactly once its queue
drained. That is the read-your-writes anomaly of async global indexes: a user creates a listing,
searches for it, and it is not there yet. Also note that a global index query returns row IDs;
fetching the rows themselves can again touch many partitions unless the index stores (projects)
the attributes the query needs, as DynamoDB GSIs let you do.

**The tail-latency tax of scatter-gather.** A query that fans out to $n$ partitions finishes
when the **slowest** one answers. Say each partition is slow (a GC pause, a compaction, a noisy
neighbour) with probability $q$, so it is fast with probability $1 - q$. If the partitions are
independent of each other, the probabilities multiply: all $n$ are fast with probability
$(1 - q)^n$. In every other case the query is slow:

```math
P(\text{query slow}) = 1 - (1 - q)^{n}, \qquad q = 1\%,\; n = 100:\; 1 - 0.99^{100} = 63.4\%
```

This is Dean and Barroso's "The Tail at Scale" (2013) example: a 1-in-100 event per server
becomes the common case for a fan-out of 100. `scatter_gather()` simulates shards at ~2 ms with a
1% chance of a 50–150 ms hiccup. (p50 is the median: half of the queries are faster. p99 is the
time that 99 of 100 queries beat.)

| Fan-out | p50 (ms) | p99 (ms) | P(slow) simulated | $1 - 0.99^n$ |
|---|---|---|---|---|
| 1 | 2.0 | 53.4 | 0.011 | 0.010 |
| 4 | 2.9 | 126.6 | 0.042 | 0.039 |
| 16 | 3.8 | 144.3 | 0.144 | 0.149 |
| 64 | 5.9 | 148.4 | 0.473 | 0.474 |
| 100 | 80.1 | 148.9 | 0.629 | 0.634 |
| 256 | 123.5 | 149.6 | 0.924 | 0.924 |

![Scatter-gather tail latency](images/scatter_gather.svg)

**What to look at:** on the left, the query's p99 is already 127 ms at a fan-out of 4 (a single
shard's p99 is 53 ms) and saturates near the worst hiccup; worse, the **median** jumps from 6 ms
at 64 shards to 80 ms at 100 shards, because more than half of all queries now include a
hiccup. On the right, the simulated probability sits on the $1 - 0.99^n$ curve; the arrow marks
63% at $n = 100$. A local secondary index that was fine at 8 shards becomes a latency problem at
100, with no code change: you just grew.

**Mitigations** (all from "The Tail at Scale"): **hedged requests** (after the p95 latency, send
a duplicate to another replica and take the first answer: a few % extra load for a large p99
cut, exercise 7), **tied requests** (send both, cancel the loser), **partial results** with a
deadline (search engines return the 98% of shards that answered), and **reducing fan-out**:
co-partition by the attribute you query most, or keep a global index for the hot query paths.

| Option | Write cost | Read cost | Freshness | Use when |
|---|---|---|---|---|
| Local index | 1 partition | all P partitions, tail ~ max of P | exact | Low query rate, few partitions, or queries that also filter by partition key |
| Global index, sync | 1 + terms partitions, distributed txn | 1 index partition (+ row fetches) | exact | Read-heavy secondary lookups that must be exact (unique email) |
| Global index, async | 1 partition + async fan-out | 1 index partition | lagged (ms to s) | High-volume lookups that tolerate lag (search, GSIs) |
| Separate search system | async via CDC | 1 query to the search cluster | lagged | Full-text, faceting ([`../search_geo/`](../search_geo/)) |

## 10. Cross-shard queries, joins and transactions

**The problem.** Within a partition you have a normal database: joins, transactions,
constraints. Across partitions you have a distributed system. The single most important design
decision is therefore the **partition key**: choose it so that the queries and transactions
that matter stay inside one partition.

**Choosing the partition key, as a checklist:**

1. List the access patterns with their rates (reads/s, writes/s) and latency targets.
2. The key must appear in (nearly) every high-rate query; that query becomes single-partition.
3. It must have high cardinality and no single dominant value (section 8), and should not be
   monotonic if you range-partition (section 2).
4. Entities that are read or updated together should share it (**colocation**): a user and their
   settings; a tenant and all its rows; a channel and its messages.
5. Estimate the largest partition (the biggest tenant, the busiest channel): it must fit one
   node, now and in three years, or you need a sub-key (`(channel_id, bucket)`, case 14.3).

**Colocation in real systems:** Spanner's interleaved tables store child rows physically under
their parent row; Megastore's entity groups bounded ACID scope; Citus and Vitess colocate tables
that share a distribution column (or keyspace ID) so joins on it stay local; small, rarely
written tables (countries, plans) are **replicated to every shard** ("reference tables") so
joins with them are always local.

**What crosses partitions anyway:**

| Operation | Technique | Cost |
|---|---|---|
| Aggregation (count, sum, top-k) | Scatter, compute partial aggregates per shard, merge (avg = sum/count; percentiles via mergeable sketches, [`../probabilistic/`](../probabilistic/)) | Fan-out tail (section 9) |
| Join on a non-partition key | Broadcast the small side, or repartition (shuffle) both sides by the join key: what batch engines do ([`../stream_processing/`](../stream_processing/)) | Network = data size |
| Global uniqueness (unique email) | A separate table partitioned by the unique attribute, written in the same distributed transaction, or a "reservation" row claimed first | A second partition per write |
| Multi-partition transaction | Two-phase commit (2PC) across partition leaders, as in Spanner, CockroachDB, Vitess's (optional) 2PC ([`../consensus/`](../consensus/)) | ≥ 2 extra round trips, locks held across them; a coordinator failure can block |
| Multi-partition business process | Saga: a sequence of local transactions with compensations ([`../architecture/`](../architecture/)) | No isolation between steps; compensation logic |

**When not to fight it:** if more than a small fraction of your transactions are cross-shard,
your partition key is wrong, or the data should not be partitioned yet. A rule of thumb many
teams use: design so that the 95%+ path is single-shard, and make the remaining cross-shard
operations explicit, asynchronous where possible, and observable.

## 11. Resharding a live system

**The problem.** You picked 4 shards in 2019; now you need 16, or a different partition key.
The data is terabytes, the service cannot go down for the copy, and writes keep arriving while
you copy. Every production migration (Vitess `Reshard`/`MoveTables`, Notion's 2021 Postgres
resharding, Stripe's "online migrations" playbook, Figma's and Slack's moves) is a variant of
**copy + capture concurrent writes + catch up + verify + short cutover**. The interesting part is
how each shortcut loses data. `resharding.hpp` runs four strategies against the same random write
workload, tick by tick: 5,000 rows, copied in batches of 100, while the application writes 20
rows per tick. A copy job reads a batch in one tick and writes it in the next (real copy jobs
have exactly this read → write gap).

| Strategy | Rows wrong after cutover | Ticks | Write pause |
|---|---|---|---|
| `copy_then_switch` | **513** | 51 | 0 |
| `double_write_blind` | **25** | 51 | 0 |
| `double_write_versioned` | 0 | 51 | 0 |
| `snapshot_plus_log` | 0 | 58 | 1 tick |

**Why each one fails or works:**

1. **Copy, then switch.** Every write to a row *after* the copier passed it never reaches the
   target. 513 of 5,000 rows (10%) silently revert to old values after cutover. Across 5 seeds the
   check sees 491–513 wrong rows.
2. **Double write + blind backfill.** Turn on dual writes first (every app write goes to source
   **and** target), then backfill. Better, but: the copier reads row k (value v1), the app writes
   v2 to both stores, then the copier's write of v1 lands on the target and overwrites v2. 14–25
   wrong rows per run. This race is easy to miss in testing because it needs a write to hit the
   exact row in the copier's read → write window.
3. **Double write + versioned backfill.** Same, but the backfill only writes if its row is newer
   than what the target holds: 0 wrong rows in every run. Two ways to say "newer", each with a
   precondition. `INSERT ... ON CONFLICT DO NOTHING` (insert only if absent) is safe **only if
   every dual write is a full-row upsert**, so any row already on the target is at least as new as
   the backfill's copy; a dual write that is a plain `UPDATE` matches nothing on a row not yet
   copied, is silently lost, and the backfill then inserts the stale row. The general fix compares
   a **monotonic per-row version or the source's LSN**, never `updated_at`: application clocks
   skew and two writes in the same millisecond tie, so a timestamp compare can keep the older row.

   ```cpp
   inline void put_if_newer(Table& store, const std::string& key, const Row& row) {
       const auto it = store.find(key);
       if (it == store.end() || it->second.version < row.version) store[key] = row;
   }
   ```
4. **Snapshot + change-log replay.** Take a consistent snapshot at log position L (a binlog GTID,
   a WAL LSN, a CDC offset), copy the snapshot, then replay the change log from L until the lag
   is small, block writes briefly, drain the tail, flip the routing. 0 wrong rows, with a write
   pause of one tick. No application change is needed (the database's own log captures every
   write), which is why this is what Vitess VReplication, most CDC-based migrations, and
   database-native tools do.

![Rows lost or corrupted by each migration strategy](images/resharding.svg)

**What to look at:** left, the mean over 5 runs: copy-then-switch corrupts 500 rows, blind
backfill 18, the two correct methods 0. Right, the damage as the application write rate during
the migration grows from 5 to 80 writes per tick: copy-then-switch climbs to about 1,600 wrong
rows (a third of the table), blind backfill grows slowly, the correct methods stay at exactly
zero at every rate. A migration that "worked fine in staging" at low write rates can lose data
in production.

```mermaid
sequenceDiagram
    participant App
    participant R as Router
    participant S as Old shards
    participant T as New shards
    participant V as Verifier
    App->>R: writes keep flowing
    R->>S: write
    S-->>T: snapshot at log position L, then stream changes after L
    V->>S: checksum ranges
    V->>T: checksum ranges
    Note over V: diff must be zero (or explained)
    R->>T: shadow reads compared with old shards
    Note over R: cutover - pause writes about 1 s, drain the stream, flip the map epoch
    App->>R: writes
    R->>T: write
    T-->>S: reverse replication kept for rollback
```

**The production playbook** (Vitess's `Reshard` workflow follows these steps; Stripe's 2017
"Online migrations at scale" post describes the dual-write variant as four phases: dual-write,
move reads, move writes, remove the old path):

1. **Copy + capture:** snapshot + change stream, or dual writes + versioned backfill.
2. **Verify:** compare row counts and per-range checksums (Vitess `VDiff`); run **shadow reads**
   that query both and log mismatches.
3. **Move reads first** (reads are safe to roll back), then **move writes** in a short fenced
   cutover (seconds), bumping the map epoch so old owners refuse writes (section 7).
4. **Keep reverse replication** from new to old running so you can roll back without data loss.
5. **Clean up** only after days of confidence.

Throttle the copy (it competes with production I/O), make every step resumable, migrate tenant
by tenant or range by range so the blast radius of a mistake is small, and remember **deletes**:
a backfill that only inserts can resurrect a row deleted during the copy unless deletes leave
tombstones (exercise 10).

## 12. Unique IDs without a central counter

**The problem.** A single database's `AUTO_INCREMENT` gives unique, ordered, compact IDs, but
once rows are written on many shards, two shards will both hand out id 1,001. You need IDs that
are unique across machines without a network round trip per ID, and usually also **roughly
time-ordered** (B-tree insert locality, newest-first by primary key, cursor pagination),
**64-bit** (a `BIGINT`, half the index of 128 bits; note JavaScript numbers are exact only to
53 bits, so send IDs as strings), and **not leaking** what you care about (sequential IDs reveal
volume and are enumerable; time-based IDs reveal creation time).

**UUIDv4 (122 random bits)** needs no coordination at all. Uniqueness is only probabilistic, and
the **birthday bound** says how probable. In a class of 23 people the chance that two share a
birthday is already 50%, because what counts is the number of *pairs*: 23 people make 253 pairs, and
each pair matches with chance 1/365. In the same way, $n$ IDs make about $n^2/2$ pairs, and two IDs of
$b$ random bits are equal with chance $1/2^b$. So the expected number of equal pairs is
$n^2/2^{b+1}$, and the chance of having none is about $e$ to the minus that number:

```math
P(\text{any collision among } n) \approx 1 - e^{-n^2 / 2^{b+1}}
```

`./run partitioning/ids` evaluates it: random **64-bit** IDs collide with probability $2.7 \times 10^{-8}$ at a
million IDs but **2.7%** at a billion, which is why you do not use random 64-bit IDs at scale;
122 random bits give $9.4 \times 10^{-14}$ even at $10^{12}$ IDs. (The check confirms the formula
by Monte Carlo on small IDs: 0.445 simulated vs 0.456 predicted for 400 random 17-bit IDs.) The
real cost of UUIDv4 is elsewhere: it is **random**, so as a B-tree primary key every insert
lands on a random leaf page.

**Snowflake (Twitter, 2010)** packs a timestamp, a worker id and a per-millisecond sequence into
63 bits:

![ID bit layouts](images/id_layouts.svg)

**What to look at:** all three layouts put the **timestamp in the most significant bits**,
which is what makes them sort by time. Snowflake: 41 bits of milliseconds ($2^{41}$ ms = 69.7
years from a custom epoch), 10 bits of worker id (1,024 generators), 12 bits of sequence (4,096
IDs per millisecond per worker, 4.1 million per second). Instagram moves the bits around: 13 bits
of **logical shard id** (8,192 shards) and 10 bits of sequence, so the ID tells you which shard
owns the row. UUIDv7 (RFC 9562, 2024) keeps 48 bits of Unix milliseconds and fills the remaining
74 bits with a counter and randomness: no worker id to assign, at the cost of 128 bits.

The generator, `Snowflake::next_id` in `ids.hpp`, with its two hard cases:

```cpp
i64 next_id() {
    i64 now = clock_.now();
    if (now < last_ms && options.handle_backwards) {
        if (last_ms - now > options.max_backward_ms)
            throw ClockMovedBackwards(f("clock moved back {} ms", last_ms - now));
        now = wait_until(last_ms);  // small step: wait it out
    }
    if (now == last_ms) {
        sequence = (sequence + 1) & MAX_SEQUENCE;
        if (sequence == 0) now = wait_until(last_ms + 1);  // 4,096 IDs in this ms: go on in the next one
    } else {
        sequence = 0;
    }
    last_ms = now;
    return ((now - options.epoch_ms) << (WORKER_BITS + SEQUENCE_BITS)) | (worker << SEQUENCE_BITS) | sequence;
}
```

(`x << 22` moves the bits of x 22 places to the left, and `|` fills the gap with the other fields.)

- **Sequence overflow:** more than 4,096 requests in one millisecond → wait for the next
  millisecond. The check drives a worker at 6,000 calls/ms for **1,000,000 IDs**: 169 waits, every
  ID strictly greater than the previous one.
- **Clock going backwards** (an NTP step, a VM migration, a leap-second fix): if the clock steps
  back and you keep going, you re-issue `(ms, worker, seq)` triples you already used. The check's
  negative control disables the handling: a 5 ms step back produces **150 duplicate IDs**. With
  handling, small steps (4 ms and 9 ms in the 1M run) are waited out; a 50 ms step, beyond the
  10 ms tolerance, makes the generator **refuse** (`ClockMovedBackwards`) rather than risk
  duplicates: alert, take the worker out of rotation, let clients retry on another worker.
  Run NTP in slew mode (adjust the rate, never step) and use leap smearing to make this rare.
- **Worker-id assignment** is the coordination you could not remove: two processes with the same
  worker id produce duplicates. Assign ids from config, or lease them from a coordination service
  (ZooKeeper/etcd) and stop generating when the lease is lost.
- **The naive alternative**, "the current time in ms", collides 2,999 times in 4,000 IDs at 4
  IDs/ms.

Across workers, IDs are only **k-sorted**: sorting by ID sorts by millisecond, but within one
millisecond worker 3's IDs come before worker 9's regardless of real order (the check verifies
both on 40,000 IDs from 8 workers). And the IDs are only as ordered as the workers' clocks.

**Ticket servers (Flickr, 2010)** go the other way: a dedicated MySQL table whose only job is
`REPLACE INTO Tickets64 (stub) VALUES ('a'); SELECT LAST_INSERT_ID();`. Two servers with
`auto_increment_increment = 2` and offsets 1 and 2 give odd and even IDs; if one dies, the other
keeps going. Simple and compact, but a network call per ID (batch them), not time-ordered across
the two servers, and the database is a central dependency. The check takes server 2 down for
3,000 of 10,000 tickets: all unique, all odd during the outage.

**What the ID does to your B-tree.** `LeafLevel` simulates the leaf level of a B+-tree with
64-key pages and an LRU buffer pool. A full page splits 50/50, except an insert at the very right
end, which starts a fresh page (InnoDB and PostgreSQL both special-case this rightmost split):

| 60,000 inserts | Leaf fill factor | Leaf pages | Distinct pages touched by the last 1,000 inserts | Buffer-pool miss rate (64-page pool) |
|---|---|---|---|---|
| UUIDv4 (random) | 0.70 | 1,347 | 693 | 0.97 |
| UUIDv7 (time-ordered) | 1.00 | 938 | 17 | 0.02 |

Random keys leave pages $\ln 2$ = 69% full on average (the classic result for random insertion into
B-trees; the check measures 0.698 on 40,000 keys). A page that is full splits into two halves, so
with room for $C$ keys every page holds between $C/2$ and $C$. A fuller page also catches more of the
random inserts, so it passes through the large sizes faster and we see fewer of them: the number of
pages with $x$ keys falls like $1/x^2$. The average of $x$ from $C/2$ to $C$ with these weights is
$C \ln 2$. Random keys also touch a random page on every insert (1,000 inserts reached 693 of the
1,347 pages), so once the index outgrows memory **almost every insert is a page read**.
Time-ordered keys append to the rightmost page: full pages, ~1 miss per page of 64 inserts.

![What random vs time-ordered IDs do to a B+-tree](images/btree_ids.svg)

**What to look at:** left, page misses per insert vs buffer-pool size: UUIDv4 stays near 1 miss
per insert until the pool holds a good part of the tree (897 pages), UUIDv7 and Snowflake stay
near 0.02 at any pool size. Right, the fill factor: UUIDv4 sits on the $\ln 2$ line, UUIDv7 at 1.00,
and Snowflake from 16 interleaved workers at **0.53**: k-sorted is not sorted. Within each
millisecond, inserts from 16 workers land in the middle of the rightmost page, so our simple
split rule falls back to 50/50 splits. Real engines use smarter split-point heuristics, but the
lesson holds: if insert locality matters, measure it with your actual ID generator.

| Scheme | Bits | Ordered | Coordination | Main risk | Use when |
|---|---|---|---|---|---|
| DB auto-increment per shard (offset/step) | 64 | per shard | none at runtime | resharding changes the step | few, fixed shards |
| Ticket server | 64 | per server | network call per ID (batch) | central dependency | moderate rate, simplicity |
| Snowflake | 64 | k-sorted | worker-id assignment | clock steps, worker-id reuse | high rate, 64-bit keys (Twitter, Discord) |
| Instagram-style | 64 | k-sorted | shard id = worker id | same as Snowflake | the ID should name its shard |
| UUIDv7 / ULID | 128 | k-sorted | none | 128-bit index, leaks time | default for new systems without a 64-bit constraint |
| UUIDv4 | 128 | no | none | B-tree locality, size | public tokens where unguessability matters |
| MongoDB ObjectId | 96 | k-sorted (seconds) | none | 1-second resolution | MongoDB |

Design the full service in
[`../interviews/04-unique-id-generator.md`](../interviews/04-unique-id-generator.md).

## 13. Tenant-based sharding, directories and cells

**The problem.** In a B2B SaaS almost every query is scoped to one tenant (workspace, org,
shop). Sharding by `tenant_id` makes those queries single-shard and keeps a tenant's data
together for joins, exports and deletion. But tenant sizes follow a power law: one enterprise
customer can be 10,000x a free one (section 8, again), and a hash cannot move one big tenant.

**Directory-based partitioning** solves that: a lookup table `tenant_id -> shard` (cached
aggressively, stored in a small strongly consistent database). You can place whales on their own
shards, move a single tenant with the section 11 playbook, and keep data in the tenant's region
for data-residency laws. The cost is the directory itself: it must be highly available and
cached everywhere, and a stale cache must be caught by the shard (section 7's ownership check).
Many systems combine both: hash `tenant_id` into a fixed set of logical shards by default, with
directory overrides for the largest tenants.

**Cells** take the idea one level up: a cell is a complete, independent copy of the whole stack
(app servers, databases, caches, queues) serving a subset of tenants, with a thin routing layer
in front. A bad deploy or a poisoned tenant takes out one cell, not the service: the blast
radius is $1/\text{cells}$. Shopify's "pods", Slack's cellular architecture and AWS's
cell-based architecture guidance are this pattern; it is covered with the routing layer and
migration between cells in [`../architecture/`](../architecture/).

**When not to shard by tenant:** consumer apps with cross-user interactions (a social graph has
no tenant boundary), or when a single tenant is bigger than a shard (then you need a sub-key
inside the tenant: Slack moved some tables from workspace-sharding to channel-sharding, case
14.6).

## 14. Case studies

### 14.1 Amazon Dynamo: from random tokens to fixed, equal partitions

- **Context:** Amazon's internal key-value store behind services such as the shopping cart:
  always writable, no central coordinator, incremental scalability.
- **Problem:** spread data over a changing set of heterogeneous nodes with minimal movement.
- **What they did:** consistent hashing with virtual nodes (section 4, `HashRing`), MD5 of the key
  as its position, and a preference list of the first N **distinct physical** nodes clockwise.
  The paper compares three strategies: random tokens defining the partitions; random tokens with
  equal-sized partitions; and Q equal-sized partitions with Q/S tokens on each of S nodes. The
  last had the best load balance and made bootstrap, recovery and archival simpler, because
  partitions became fixed units moved as files: section 6's fixed partitions (`rebalance.hpp`).
- **Trade-off / what it cost:** a partition assignment everyone must agree on (spread by gossip),
  and a Q chosen up front.
- **Lesson for your interviews:** "Separate key → partition (fixed, hashed) from partition →
  node (explicit, movable). Even Dynamo started with random tokens and moved to this."
- **Source:** DeCandia et al., "Dynamo: Amazon's Highly Available Key-value Store", SOSP 2007.

### 14.2 Amazon DynamoDB: throughput dilution and adaptive capacity

- **Context:** the managed successor; its 2022 paper reports a peak of 89.2 million requests per
  second during Prime Day 2021.
- **Problem:** provisioned throughput was divided evenly among a table's partitions. A size split
  halved each child's share ("throughput dilution"), and with skewed access the hot partition was
  throttled while the table as a whole was under its limit.
- **What they did:** bursting (unused capacity kept for up to 300 seconds), adaptive capacity
  (boost hot partitions), then global admission control (table-level token buckets shared by the
  request routers), and **split for consumption**: split partitions on observed traffic, not
  only size (sections 6 and 8). Each partition is a Multi-Paxos replication group.
- **Trade-off / what it cost:** a far more complex control plane; splits cannot help a single hot
  item or sequential access to a key range.
- **Lesson for your interviews:** "Plan for skew, not average load. Per-partition limits remain
  (the docs list 3,000 RCU / 1,000 WCU per partition), so one hot item needs application fixes."
- **Source:** Elhemali et al., "Amazon DynamoDB: A Scalable, Predictably Performant, and Fully
  Managed NoSQL Database Service", USENIX ATC 2022.

### 14.3 Discord: bucketed message partitions, then hot-partition defence

- **Context:** chat history for millions of servers: billions of messages in 2017, trillions by
  2023.
- **Problem:** moving from MongoDB to Cassandra (2017), they needed a key that reads a channel's
  history in order without partitions growing forever.
- **What they did:** primary key `((channel_id, bucket), message_id)`: the channel plus a static
  ~10-day time bucket derived from the Snowflake `message_id` (Discord's Snowflakes use a 2015
  epoch), clustered by ID: section 2's compound key, where the bucket bounds partition size. In
  2023 they described hot partitions (busy channels in huge servers) causing latency spikes and
  cascading GC and compaction trouble; they moved from 177 Cassandra nodes to 72 ScyllaDB nodes
  and put Rust "data services" in front that **coalesce** concurrent reads of the same channel,
  routed by **consistent hashing on `channel_id`** so those reads meet (sections 4 and 8).
- **Trade-off / what it cost:** an extra service tier; long histories span many buckets.
- **Lesson for your interviews:** "Bound partition size in the key itself, and absorb hot
  partitions above the database by coalescing requests routed by key."
- **Source:** "How Discord Stores Billions of Messages" (2017) and "How Discord Stores Trillions
  of Messages" (2023), Discord engineering blog.

### 14.4 Twitter Snowflake: k-sorted 64-bit IDs without a database

- **Context:** 2010, moving tweet storage from MySQL to Cassandra, which has no auto-increment.
- **Problem:** unique, 64-bit, roughly time-sortable IDs at high rate, with no central database.
- **What they did:** section 12's 41/10/12 layout (the 10 bits split into datacenter and worker
  in the original code) with a custom epoch, served by a small Thrift service and open sourced.
  When tweet IDs outgrew the 53 bits JavaScript represents exactly, the API added string `id_str`
  fields next to the numeric IDs.
- **Trade-off / what it cost:** correctness rests on clocks and unique worker ids; only k-sorted;
  IDs reveal creation time.
- **Lesson for your interviews:** "Timestamp in the high bits for order, worker id for
  coordination-free uniqueness, and explicit handling of sequence overflow and clock steps."
- **Source:** "Announcing Snowflake", Twitter Engineering blog, 2010; `twitter-archive/snowflake`.

### 14.5 Instagram: IDs that name their shard

- **Context:** 2012, PostgreSQL, fast growth, a small team.
- **Problem:** time-sortable 64-bit IDs without running a new service (they weighed Snowflake's
  extra moving parts against ticket servers and app-generated UUIDs).
- **What they did:** several thousand **logical** shards (Postgres schemas) on far fewer physical
  servers, and IDs made **inside the database** by a PL/pgSQL function: 41 bits of ms since a
  custom epoch, 13 bits of logical shard id, 10 bits of a per-schema sequence mod 1,024
  (`instagram_id` in `ids.hpp`). Moving a logical shard changes only the logical → physical map.
- **Trade-off / what it cost:** a row can never change logical shard; 1,024 IDs per shard per ms.
- **Lesson for your interviews:** "Many logical shards on few machines from day one; resharding
  then moves whole logical shards and never rewrites keys."
- **Source:** "Sharding & IDs at Instagram", Instagram Engineering blog, 2011.

### 14.6 Vitess at YouTube, and Slack's move off workspace sharding

- **Context:** Vitess was built at YouTube from 2010 to scale MySQL and is a CNCF graduated
  project. Slack originally kept each workspace on one MySQL shard pair.
- **Problem:** sharding logic leaking into application code (YouTube); very large enterprise
  workspaces becoming hot shards, and features crossing workspace boundaries (Slack).
- **What they did:** Vitess maps each row to a **keyspace ID** through a *vindex* (a hash, or a
  lookup table that is effectively a global index, section 9); shards own keyspace-ID ranges
  (`-80`, `80-`); the **VTGate** tier routes (section 7); resharding is VReplication copy +
  binlog streaming, `VDiff` verification and `SwitchTraffic` for reads then writes (section 11).
  Slack migrated to Vitess and re-sharded tables by keys such as channel id.
- **Trade-off / what it cost:** a routing tier, some SQL restrictions, scatter queries for
  anything not keyed by the sharding key.
- **Lesson for your interviews:** "Tenant sharding is a great default until one tenant outgrows a
  shard; have the sub-key and a resharding tool ready before you need them."
- **Source:** vitess.io documentation; "Scaling Datastores at Slack with Vitess", Slack
  Engineering blog, 2020.

### 14.7 Notion: 480 logical shards on 32 databases

- **Context:** 2021, one Postgres monolith under pressure (vacuum stalls, the transaction-ID
  wraparound threat).
- **Problem:** shard without downtime, on a key that keeps a user's working set together.
- **What they did:** partition by **workspace ID** (nearly every block belongs to one
  workspace); 480 logical shards (schemas) over 32 physical databases, 15 each; 480 for its many
  divisors (section 6). Migration per section 11: write to both via an audit log, backfill,
  verify by comparison, switch over. A later post (2023) re-sharded the same 480 logical shards
  onto more machines.
- **Trade-off / what it cost:** routing logic in the application; cross-workspace queries fan out.
- **Lesson for your interviews:** "Pick a logical shard count with many divisors, far above
  today's machine count; growth then moves schemas, never rehashes rows."
- **Source:** "Herding elephants: Lessons learned from sharding Postgres at Notion", Notion
  blog, 2021.

### 14.8 Pinterest: sharded MySQL with the shard in the ID

- **Context:** a fast-growing MySQL fleet in the early 2010s.
- **Problem:** scale writes and storage while staying simple and debuggable.
- **What they did:** many virtual shards (MySQL databases) packed onto fewer hosts; every
  object's 64-bit ID embeds its shard ID, a type and a local auto-increment ID, so the ID alone
  routes a request; relationships live in mapping tables on the "from" object's shard; no
  cross-shard joins; rows never move between virtual shards, only virtual shards move between
  hosts.
- **Trade-off / what it cost:** no joins or cross-shard transactions; the application owns
  relationship logic.
- **Lesson for your interviews:** "Boring wins: fixed virtual shards, self-routing IDs, and no
  cross-shard joins in the request path."
- **Source:** "Sharding Pinterest: How we scaled our MySQL fleet", Pinterest Engineering blog,
  2015.

### 14.9 Outage: Foursquare's 2010 MongoDB shard imbalance

- **Context:** October 2010, check-in data in MongoDB sharded by user id over two shards.
- **Problem:** data grew unevenly and one shard's working set outgrew its RAM; the shard went
  disk-bound, could not keep up, and the site was down for roughly 11 hours.
- **What happened next:** a third shard was added and chunks migrated off, but the hot shard's
  memory use did not drop: documents were small, so the freed space was scattered across pages
  still partly in use, and the shard needed an offline compaction.
- **Trade-off / what it cost:** a long outage, and proof that rebalancing first adds load to the
  node that is already struggling (section 6).
- **Lesson for your interviews:** "Monitor per-shard size, working set and load, not averages;
  add capacity well before a shard saturates."
- **Source:** "Foursquare outage post mortem", Eliot Horowitz (10gen), mongodb-user mailing
  list, October 2010.

## 15. Principal-level lens

| Topic | Senior | Staff | Principal |
|---|---|---|---|
| Partition key | Picks a key that spreads load | Derives it from access patterns with rates; bounds the largest partition | Names what the key makes impossible (cross-tenant analytics, unique constraints) and how the org will live with it for 5 years |
| Placement | "Consistent hashing" | Fixed logical partitions + explicit map; knows ring vs jump vs rendezvous trade-offs | Chooses the scheme that the team can operate and debug at 3 a.m.; keeps placement out of application code |
| Hot spots | Adds a cache | Detects hot keys (top-k), salts or replicates the specific keys | Designs product semantics around skew (pull vs push for celebrities, per-tenant limits, whale isolation) |
| Resharding | "We'll add shards later" | Has a dual-write/CDC playbook with verification and rollback | Makes resharding a routine, tested, tenant-by-tenant capability before it is urgent; budgets the hours of data movement |
| IDs | UUIDs | Snowflake with clock handling | Picks the ID for the index, the API (53-bit JS limit), privacy and the 10-year horizon; owns worker-id assignment |
| Cost and operability | Counts machines | Sizes for the hottest shard, not the mean | Prices imbalance and fan-out in dollars and on-call pages; designs dashboards per shard |

**Principal-level judgement:**

- **You provision for the hottest shard.** Cluster cost = $N \times$ (max/mean) $\times$ the mean
  shard's needs. Going from max/mean 1.42 (16 vnodes) to 1.10 (256) saves ~23% of the fleet; on
  a \$2M/year storage fleet that is ~\$450k/year for a config change. Skew is a cost line.
- **Separate the two mappings.** key → logical partition must never change; logical partition →
  machine must be cheap to change. Almost every successful case study (Dynamo, Instagram,
  Pinterest, Notion, Vitess) converges on this; most painful migrations come from violating it.
- **The partition key is an organizational decision.** It decides which queries are cheap for the
  next five years and which teams must build fan-out or a separate index. Write it in the design
  doc with the queries it forbids ([`../principal/`](../principal/)).
- **Fan-out grows silently.** A scatter-gather query that is fine at 8 shards is a p99 problem at
  100 (section 9). Track fan-out per query type as a metric and set a budget.
- **Resharding is a capability, not a project.** If the first reshard happens under pressure, it
  is an incident. Build the copy/verify/cutover/rollback machinery while the system is small, and
  rehearse it.
- **Blast radius beats raw scale.** Sharding by tenant into cells limits a bad deploy or a
  poisoned tenant to 1/cells of customers; that is often the real reason to shard early.
- **The question behind the question:** "How would you shard this?" is really "what are the
  access patterns, what will be hot, and what happens when you are wrong?" Answer those three
  and the hashing algorithm is a detail.

## 16. Practical tips, debugging and common interview mistakes

- **Saying "consistent hashing" as the whole answer.** Say what is hashed, into how many
  partitions, how partitions map to nodes, how you rebalance, and what happens to hot keys.
- **Hashing the key with a non-stable hash** (language built-ins, `hashCode` of mutable
  objects): different clients disagree on placement. Use a specified hash (Murmur3, xxHash, CRC).
- **Monotonic leading keys** (timestamps, auto-increment) in range-partitioned stores: all
  writes on one partition. Prefix with an entity id or a bucket.
- **Unbounded partitions** (all messages of a channel, all events of a device): add a time bucket
  to the partition key.
- **Ignoring the biggest tenant/key**: compute the largest partition and the top key's QPS
  explicitly ($p_1 \times$ total QPS).
- **"Just add a global secondary index"** without saying it is asynchronous (stale reads) or
  transactional (write amplification, latency).
- **Debugging a hot shard:** look at per-shard QPS and size first, then top-k keys on that shard
  (section 8), then whether the skew is one key (salt/cache it) or one range (split it).
- **p99 doubled after adding shards?** Look for scatter-gather queries whose fan-out grew with the
  shard count (section 9), and for rebalancing traffic competing with foreground I/O.
- **Duplicate IDs in production?** Check for two processes sharing a worker id, and for clock
  steps (NTP logs, VM migrations) on the generators.
- **Data missing after a migration?** Check writes during the copy window (copy-then-switch),
  blind backfill races, and deletes during the copy (section 11).

## 17. Interview check

Answer each one out loud in under two minutes, then open the answer.

1. [Senior] What is the difference between partitioning and replication, and why do real systems use both?
   <details><summary>Answer</summary>

   Partitioning splits the data so each node stores and writes 1/P of it: it scales storage and
   write throughput. Replication copies each partition to R nodes: it scales reads and gives
   availability, but every replica still stores and applies everything. Systems combine them:
   P partitions, each replicated R times, with nodes hosting many partitions (some as leader).

   **Follow-up:** One server hosting 30 partition replicas dies. What does recovery look like,
   and why does placement matter? — Its 30 replicas are rebuilt from the survivors. If each
   partition's replicas are scattered over many nodes, the rebuild runs in parallel and finishes
   fast; the price is that more combinations of three simultaneous failures lose some partition
   (the copysets trade-off), so placement is a choice between recovery speed and loss
   probability.

   </details>

2. [Senior] Range vs hash partitioning: what do you gain and lose with each?
   <details><summary>Answer</summary>

   Range: efficient range scans and ordered iteration, natural splitting; but skewed or
   monotonic keys create hot spots (100% of new timestamp writes on one range in section 2).
   Hash: even spread of keys regardless of key distribution; but range queries on the key
   fan out to all partitions. A compound key (hash-spread prefix + ordered suffix) gets both
   for the common query.

   **Follow-up:** Your table is range-partitioned by timestamp and every write hits the last
   range. Fix it without losing time-range scans? — Prefix a small bucket: key = (hash(id) mod
   B, timestamp). Writes spread over B ranges and a time-range scan becomes B parallel range
   scans merged; if queries are per entity, (entity_id, timestamp) is better still.

   </details>

3. [Senior] Derive the fraction of keys that move under `hash mod N` when N becomes N+1.
   <details><summary>Answer</summary>

   A key stays only if $h \bmod N = h \bmod (N+1) = r$. Then $h - r$ is divisible by $N$ and by
   $N+1$, which have no common factor, so by $N(N+1)$. Of $N(N+1)$ consecutive values exactly $N$
   stay (one per $r$). So $P(\text{stay}) = 1/(N+1)$ and $P(\text{move}) = N/(N+1)$: 90.9% at 10 → 11
   (measured 91.1%). Ideal is $1/(N+1)$, all to the new node.

   **Follow-up:** And with consistent hashing, which keys move, and to where? — About $1/(N+1)$
   of them, all to the new node; with $v$ vnodes per node they come from many existing nodes in
   small slices instead of from one successor.

   </details>

4. [Senior] Explain consistent hashing and why virtual nodes are needed.
   <details><summary>Answer</summary>

   Nodes and keys hash onto a circle; a key belongs to the next node token clockwise. A joining
   node takes only the arcs before its tokens (~1/(N+1) of keys). With one token per node arcs are
   very uneven (std/mean ≈ 0.9 at N = 10, max/mean ~2.8), so each node gets v tokens:
   std/mean ≈ $\sqrt{(N-1)/(Nv+1)} \approx 1/\sqrt{v}$. Vnodes also spread a failed node's load
   over many successors and allow weighting by capacity.

   **Follow-up:** A 10-node ring uses 16 vnodes per node. A machine with twice the capacity
   joins with 32 tokens. Which nodes give up keys, and how much data moves? — Only the owners of
   the arcs the 32 new tokens land in give anything up, each the slice just before a new token;
   nothing moves between old nodes. The chance that a given node donates nothing is about
   $(1 - 1/10)^{32}$ = 3%, so nearly all 10 donate, but very unevenly (in 20 rings built
   with `HashRing`: 9.7 donors on average, the largest giving ~4.7% of the keyspace, the
   smallest ~0.2%). The new node ends up owning $32/192 = 2/12$ = 16.7% in expectation,
   so ~1.7 TB of a 10 TB dataset moves; with only 32 random tokens its actual share is
   Beta(32, 160), std/mean ≈ 16% (its share was between 11% and 23% in the 20 rings). Compare
   mod-N: ~91% of keys would move.

   </details>

5. [Staff] Why does a node's share of the ring have relative std $\approx 1/\sqrt{v}$?
   <details><summary>Answer</summary>

   A node's share is the sum of $v$ random arcs, and long and short arcs cancel. Exactly: with
   $Nv$ uniform random tokens the share is Beta($v$, $(N-1)v$), with variance
   $\frac{N-1}{N^2(Nv+1)}$. Divide the std by the mean $1/N$: $\sqrt{(N-1)/(Nv+1)}$. The check
   fits a log-log slope of −0.50. 100x more tokens for 10x better balance.

   **Follow-up:** Tokens don't have to be random. Does $1/\sqrt{v}$ still bind? — No: it is the
   price of *random* placement. Deliberately placed tokens (Cassandra's allocator, or equal-size
   fixed partitions assigned by a balancer) get near-perfect balance with few tokens, at the
   cost of a component that computes placement.

   </details>

6. [Senior] How does rendezvous hashing work and when would you prefer it to a ring?
   <details><summary>Answer</summary>

   Score every node with hash(node, key) and pick the max. Removing a node moves only its keys;
   adding one moves only the keys it now wins: exactly minimal, perfectly balanced without vnodes,
   weighted by $w/-\ln u$, and the top-r scores give a replica set. Cost O(N) per lookup, so
   prefer it for small N (tens of nodes), weighted pools, or hierarchically (racks then nodes).

   **Follow-up:** Rendezvous over 10,000 nodes is too slow per lookup. Fix? — Make it
   hierarchical: score ~100 groups (racks or cells), then the ~100 nodes in the winning group,
   about 200 hashes instead of 10,000. Each level keeps minimal disruption, and a failure moves
   only the keys of that node or group.

   </details>

7. [Senior] What is jump consistent hash's limitation, and where does it fit?
   <details><summary>Answer</summary>

   It maps keys to buckets 0..n-1 with no memory, O(ln n) time and exactly minimal movement, but
   you can only add or remove the **last** bucket. So use it to map keys to numbered logical
   shards that are themselves replicated and never disappear, not to physical servers that fail
   arbitrarily.

   **Follow-up:** Your physical servers fail all the time. How can jump hash still be used? —
   Map key → logical shard number with jump, and keep a separate table shard → replica set of
   servers. Servers are replaced in the table without changing the bucket count; jump's minimal
   movement is only exercised when you deliberately grow the shard count.

   </details>

8. [Staff] Why did Google's Maglev load balancer not use a ring?
   <details><summary>Answer</summary>

   It must choose a backend per packet at line rate: Maglev's lookup is one array read
   (`table[hash % M]`) and each backend gets M/N slots, rounded down or up, so balance is near
   perfect. It accepts slightly more than minimal disruption on backend changes (0.24% extra slots in our
   run with M = 65,537), mitigated by connection tracking, with M much larger than N.

   **Follow-up:** How do established TCP connections survive a backend change if the table
   remaps their hash? — Each Maglev machine keeps a connection-tracking table that pins existing
   flows to their backend; only new flows use the new lookup table. If a flow also moves to a
   different Maglev machine (an ECMP change) at the same time, that machine has no entry and the
   remapped table decides, so connections survive nearly always, not always.

   </details>

9. [Principal] The partition count P is a one-way door. How do you choose it, and what does a wrong choice cost five years later?
   <details><summary>Answer</summary>

   Frame the asymmetry. Too many partitions costs a little, linearly, now: per-partition
   metadata, replication streams and open files. Too few costs a resharding program later,
   because P caps the cluster size and partition size grows with data. Worked example (assume
   10 TB today, +60%/year, so $1.6^5 \approx 10.5\times$ = ~105 TB in five years, ~1 TB per
   node = ~105 nodes): P = 256 gives 410 GB partitions, P/N ≈ 2.4 (nodes hold 2 or 3, so the
   fullest carries 1.23× the mean) and 68 min per move at 100 MB/s; P = 4,096 gives 26 GB
   partitions, ~39 per node (max/mean ≈ 1.03) and ~4 min moves, for ~410 partitions per node on
   today's 10 nodes, an overhead you can measure and afford. Getting it wrong means a resharding
   migration (section 11): ~29 h of pure copy for 105 TB at a throttled 1 GB/s, but dual
   writes, verification, per-range cutover and rollback make it a one-to-two-quarter program
   for a small team, while growth keeps hurting. So: size P for the largest cluster you can
   imagine × ~10, prefer a power of two or many divisors (Notion's 480), or choose dynamic
   splitting and pay for its control plane.

   **Follow-up:** Leadership asks you to turn this into a two-way door before launch. What do
   you build, and what does it cost? — Make P a power of two and route by the hash's **top**
   $\log_2 P$ bits, not `hash mod P`. For P = 4 these are two bits: 00, 01, 10 or 11 names the
   partition. In code, partition = `hash >> (64 - k)` with $k = \log_2 P$, which shifts away all but
   the top $k$ of the 64 bits. So each partition is a contiguous range of hash space. Then you can
   **split in place**: a partition splits into two children by one more prefix bit (each child is a
   contiguous half of the parent's range), both stay on the same node (a metadata change when
   storage is ordered by hash), then one moves like any partition; 256 → 1,024 is two rounds of
   local splits, not a rehash of every key. With `hash mod P` the children of partition $i$ would
   be $i$ and $i + P$ (the next *low* bit), interleaved across the parent's hash order, so every
   split would be a full scan and rewrite of the parent. Add a versioned routing map with epochs
   so clients learn splits through MOVED replies, and run splits continuously on canaries so
   the path is never cold. The cost is router and map complexity plus a split test suite; the
   payoff is that resharding becomes an operation, not a program (what dynamic splitting in
   DynamoDB and CockroachDB gives you natively).

   </details>

10. [Staff] Design the rebalancing algorithm for fixed partitions when a node joins.
    <details><summary>Answer</summary>

    Targets: floor(P/N) each, with the P mod N extras given to the nodes currently holding the
    most (they then give away the least). Pool the orphans and each node's excess over its target;
    fill under-target nodes from the pool. That is minimal: `rebalance()` moves 51 of 256 (19.9%)
    for 4 → 5 nodes, and the check matches a brute force over all target choices in 240 changes.
    Then copy, catch up, fence, flip the epoch, delete.

    **Follow-up:** While a partition is being copied to the new node, it keeps taking writes.
    How do you not lose them? — Copy a snapshot and stream the changes after it (or dual-write
    with versioned backfill), catch up, fence the old owner by bumping the epoch, drain the tail
    and flip the map; after the flip the old owner rejects or forwards writes.

    </details>

11. [Staff] How do clients find the right node, and what prevents two nodes from both serving a partition?
    <details><summary>Answer</summary>

    Options: any node forwards, a routing tier (VTGate, mongos), or a smart client with a cached
    map (Redis Cluster). The map comes from a coordination service or gossip and is versioned.
    Owners check ownership on every request and answer MOVED with the new owner; stale clients
    fix themselves (50 redirects for 50 moved partitions, 0 wrong answers). Two owners are
    prevented by leases/epochs: the old owner stops before the new one starts, and storage
    rejects stale epochs (fencing).

    **Follow-up:** A client with a stale map writes to the old owner right after the flip. What
    must happen? — The old owner checks ownership and epoch on every request and answers MOVED
    (or forwards); the storage layer rejects writes carrying an older epoch. It must never
    accept the write and hope to reconcile later.

    </details>

12. [Staff] A key gets 8% of all traffic. You have 64 shards. What happens and what do you do?
    <details><summary>Answer</summary>

    Mean shard load is 1/64 = 1.6%, so that shard runs at ≥ 5x the mean, whatever the hash. More
    shards don't help. Find it (top-k sketch), then change the key: read-heavy → cache it locally
    or replicate it to r shards; write-heavy → salt into s sub-keys and merge on read (for a
    counter, sum); or change the design (pull instead of push for celebrities).

    **Follow-up:** The hot key is a celebrity's like counter at 200k writes/s and a shard takes
    10k/s. Design it. — Salt into at least 20 sub-counters (use 32) on different shards and sum
    them on read, caching the sum for a second; or combine writes: each app server buffers
    increments and flushes one delta per key every 100 ms, so 500 servers send 5,000 writes/s.
    Either way the count is approximate for about a second, which a like counter tolerates.

    </details>

13. [Staff] What does salting cost, quantitatively?
    <details><summary>Answer</summary>

    Reads of a salted key fan out to s sub-keys. In our simulation, salting the top 8 keys 16 ways
    (α = 1.1) cut max/mean from 2.79 to 1.25, but raised the average shard reads per logical read
    to 6.06, because those keys are a big share of traffic. Use the smallest s that fixes the
    write hot spot and salt only write-hot keys.

    **Follow-up:** The hot set shifts every few minutes. Is static salting enough? — No: you
    need detection per window, salting with hysteresis (salt fast, unsalt slowly) and a
    versioned hot list that routers and readers share, and readers must handle a key in both
    forms during the transition (read both and merge).

    </details>

14. [Senior] How do you detect hot keys at millions of requests per second?
    <details><summary>Answer</summary>

    Sample, or use a top-k sketch such as Space-Saving: k counters; a new key evicts the minimum
    and inherits its count + 1. Every key with count > n/k is guaranteed to be kept and estimates
    over-count by at most n/k. Run it per node per window and publish the hot list to routers and
    caches.

    **Follow-up:** Space-Saving reports key X at 50,000 with error up to 10,000. Can you bill on
    that? — No: it is an over-estimate with error up to n/k, fine for detection. Use it to pick
    the heavy hitters, then count those keys exactly (a second pass or exact counters once
    flagged).

    </details>

15. [Senior] Local vs global secondary index: compare write cost, read cost and consistency.
    <details><summary>Answer</summary>

    Local: a write touches 1 partition, consistent; a query hits all P (scatter-gather). Global:
    a query hits 1 index partition; a write touches the row's partition plus the index partition
    of each changed term (3.80 partitions per insert in our run), either in a distributed
    transaction or asynchronously, which gives stale reads (282 of 600 queries missed a recent
    write with 40 pending updates).

    **Follow-up:** Your global index is asynchronous; a user creates a listing and searches for
    it at once. Fix? — Give the index read-your-writes: merge the user's own recent writes from
    the primary into the results, or wait until the index has applied the write's position (a
    token), or update the index synchronously only for the author's own view.

    </details>

16. [Staff] Why does scatter-gather latency get worse with more shards? Give the number.
    <details><summary>Answer</summary>

    The query waits for the slowest shard. If each is slow with probability q, the query is slow
    with probability $1 - (1-q)^n$: q = 1%, n = 100 gives 63%. Our simulation: p50 6 ms at 64
    shards but 80 ms at 100. Fixes: hedged/tied requests, partial results with deadlines, lower
    fan-out (co-partition by the queried attribute or a global index).

    **Follow-up:** Hedging fixes the tail. What does it cost, and when does it backfire? — Extra
    load (about 5% when hedging at p95) and wasted work unless losers are cancelled (tied
    requests). It backfires when the slowness comes from overload, because hedges add load to an
    overloaded cluster; cap it with a hedge budget and turn it off under saturation.

    </details>

17. [Staff] How would you enforce a unique email across a user table sharded by user_id?
    <details><summary>Answer</summary>

    A second table `email -> user_id` partitioned by email (a global unique index). Insert the
    email row first as a reservation (conditional put); then create the user; release the
    reservation on failure. Or write both in a distributed transaction if the store supports it.
    Without this, two shards can accept the same email concurrently.

    **Follow-up:** The reservation succeeded, then user creation failed and the process crashed.
    The email is stuck. Now what? — Make the reservation a state machine (pending, with owner
    and created_at) and run a sweeper that releases pending reservations older than a timeout
    with no user row; make user creation idempotent so a retry completes instead of colliding.

    </details>

18. [Staff] You must move from 4 to 16 shards with no downtime. Walk through it.
    <details><summary>Answer</summary>

    Set up targets; snapshot at log position L and copy, then stream the change log from L (or
    dual-write + versioned backfill); verify with checksums and shadow reads; move reads; fence
    writes for seconds, drain, flip the epoch; keep reverse replication for rollback; throttle the
    copy; go range by range or tenant by tenant. Copy-then-switch lost 513 of 5,000 rows in our
    simulation; blind backfill corrupted 14–25; the correct methods 0.

    **Follow-up:** Halfway through, the new shards' p99 doubles and you must stop. How do you
    roll back? — If only reads moved, send reads back and pause the copy. If writes moved,
    reverse replication has kept the old shards current, so bump the epoch back and flip the
    map. That is why reads move first, reverse replication runs, and the source is deleted last.

    </details>

19. [Staff] Why is a blind backfill during dual writes unsafe, and what fixes it?
    <details><summary>Answer</summary>

    The copier reads row k (v1), the app dual-writes v2, then the copier writes v1 over v2 on the
    target. Fix: the backfill writes only if its row is newer: `ON CONFLICT DO NOTHING` works
    only when every dual write is a full-row upsert; otherwise compare a monotonic row version or
    the source LSN (not `updated_at`: clock skew and same-millisecond writes). Handle deletes with
    tombstones so the backfill cannot resurrect them.

    **Follow-up:** How do you prove the copy lost nothing before you cut over? — Compare
    per-range checksums of source and target taken at the same log position (Vitess `VDiff`
    does this with replication paused at a consistent point), run shadow reads that query both
    and log every mismatch, and explain every non-zero diff before moving writes.

    </details>

20. [Senior] Design a Snowflake ID: bits, capacity, failure modes.
    <details><summary>Answer</summary>

    1 sign | 41 ms since a custom epoch (69.7 years) | 10 worker (1,024) | 12 sequence (4,096/ms,
    ~4.1M/s per worker). Overflow: wait for the next ms. Clock back: wait if small, refuse if
    large (our negative control produced 150 duplicates after a 5 ms step without handling).
    Worker ids from config or leases. IDs are k-sorted, not totally ordered across workers.

    **Follow-up:** You run 1,500 containers that come and go hourly. Where do worker ids come
    from? — 10 bits give only 1,024, so lease ids from a coordination service (etcd, ZooKeeper)
    with a TTL, reuse an id only after its lease expired plus the maximum clock step you
    tolerate, or re-split the bits (e.g. 12 worker bits, 10 sequence bits).

    </details>

21. [Staff] UUIDv4 vs UUIDv7 as a primary key: what changes in the database?
    <details><summary>Answer</summary>

    UUIDv4 is random: each insert hits a random leaf, leaves end ~ln 2 = 69% full, and once the
    index exceeds RAM nearly every insert is a page miss (0.97 miss rate vs 0.02 for UUIDv7 in
    `./run partitioning/ids`). UUIDv7 puts 48 bits of ms first, so inserts append on the right: full pages, few
    misses. Both are 128 bits; v7 leaks creation time.

    **Follow-up:** You are stuck with UUIDv4 keys on a 2 TB table. Cheapest mitigation? — Where
    the primary key is the clustered index (InnoDB), add a k-sorted surrogate key (bigint or
    UUIDv7) for clustering and keep the UUIDv4 as a unique secondary column; in PostgreSQL the
    heap is not clustered but the UUID index still takes random inserts, so make sure that index
    fits in memory or index a v7 column instead.

    </details>

22. [Senior] How likely are collisions with random 64-bit IDs at a billion rows?
    <details><summary>Answer</summary>

    $1 - e^{-n^2/2^{65}}$ with $n = 10^9$: about 2.7%. Not negligible, so random 64-bit IDs need a
    uniqueness check; 122 random bits give $9.4 \times 10^{-14}$ even at $10^{12}$.

    **Follow-up:** How many random bits for a one-in-a-billion chance of any collision among
    $10^{12}$ IDs? — $p \approx n^2/2^{b+1}$, so $2^{b+1} = 10^{24}/10^{-9} = 10^{33}$ and
    $b \approx 109$ bits; UUIDv4's 122 random bits are enough, 64 are far from it.

    </details>

23. [Staff] Your p99 doubled the day after you added shards. What do you check?
    <details><summary>Answer</summary>

    (1) Rebalancing traffic competing with foreground I/O (throttle it); (2) scatter-gather
    queries whose fan-out grew with shard count; (3) cold caches on nodes that received
    partitions; (4) clients with stale maps paying redirects; (5) a hot partition that landed on
    a weaker node. Look at per-shard latency and per-query fan-out before the aggregate.

    **Follow-up:** Per-shard latency is unchanged; only the end-to-end p99 got worse. Where do
    you look? — At fan-out: queries now touch more shards and wait for the slowest. Check
    partition pruning in the query plans, then co-partition, add a global index, or hedge.

    </details>

24. [Principal] A SaaS has 50,000 tenants; the top 10 are 40% of data. How do you shard?
    <details><summary>Answer</summary>

    Tenant id as the partition key (queries are tenant-scoped), many logical shards with a
    directory, whales placed on dedicated shards and, if one outgrows a shard, a sub-key inside
    it (project/channel). Cells for blast radius; a per-tenant move tool from day one; per-tenant
    rate limits so one whale cannot starve a shard. State what becomes hard: cross-tenant analytics
    (go to a warehouse via CDC).

    **Follow-up:** One whale outgrows even a dedicated shard. Now what? — Sub-partition the
    whale by a secondary key inside it (workspace, then project or channel) across its own set
    of shards. That requires its queries to be scoped by the sub-key; the rest scatter only
    across the whale's shards, not the fleet.

    </details>

25. [Principal] Your team proposes sharding a 2 TB Postgres now "to be ready". Respond.
    <details><summary>Answer</summary>

    Ask which limit is near: 2 TB and moderate writes fit one modern primary with replicas.
    Sharding now buys cross-shard joins, transactions and operational toil for no current gain.
    Instead: pick and document the future partition key, keep queries scoped by it, use IDs that
    don't require a central sequence, and build the migration tooling when a limit is ~12–18 months
    away (with a measured growth curve).

    **Follow-up:** A year later growth is 3× the forecast and the limit is 6 months away. What
    changes? — Buy time and shard in parallel: scale up, add replicas, archive cold data and
    split heavy tables out vertically first (Figma's first step), while the horizontal sharding
    program starts with the largest, most self-contained table. The pre-chosen partition key and
    scoped queries are what make the 6 months enough.

    </details>


## 18. Exercises

1. **Break the ring's boundary.** In `HashRing::lookup_hash` (`hashing.hpp`) change `upper_bound`
   to `lower_bound`. Predict which check fails before you run `./run partitioning/partition_check`.
   <details><summary>Observed</summary>

   Exactly one line fails, "ring: bisect lookup == brute-force linear scan (incl. wrap-around,
   exact tokens)" (420 probes): the 20 probes that sit exactly on a token now go to that token's
   node instead of the next one. Every other line passes, because a random 64-bit key hash
   practically never equals a token; the boundary convention only matters when two clients (or
   a client and the server) must agree, and then it matters on every exact hit.

   </details>
2. **Break minimal rebalancing.** In `targets` (`rebalance.hpp`) sort by `held.get(node)` ascending
   instead of descending: delete the minus sign (this gives the extra partitions to the emptiest
   nodes). Which check fails and by how many moves? Explain why the result is still balanced but no
   longer minimal.
   <details><summary>Observed</summary>

   Only "fixed partitions: balanced and moves == brute-force minimum" fails (240 membership
   changes, 12,302 partition moves, NOT all minimal): 158 more than the minimal 12,144. Every
   node still ends within one partition of the mean, but the P mod N extra slots now go to the
   emptiest nodes, so the fullest nodes must each give away one more partition than necessary.

   </details>
3. **Break Snowflake.** In `Snowflake::next_id` (`ids.hpp`) delete the line `if (sequence == 0) ...`.
   Predict the failing check and the number of duplicates in the 1M-ID run (hint: 6,000 calls per
   ms vs a 4,096 sequence space).
   <details><summary>Observed</summary>

   Only "Snowflake: 1M IDs strictly increasing (so unique) through overflow + 2 clock steps"
   fails, with **316,059 duplicate IDs** (and only the 2 waits caused by the clock steps): each
   millisecond issues 6,000 IDs, the sequence wraps after 4,096, so ~1,904 IDs per ms repeat,
   over ~166 ms. The other Snowflake and ID lines still pass.

   </details>
4. **Bounded-load consistent hashing.** Implement Mirrokni, Thorup and Zadimoghaddam's
   "consistent hashing with bounded loads": a key walks clockwise past nodes already at
   $\lceil (1+\varepsilon) \cdot \text{mean} \rceil$. Measure max/mean and keys moved on resize for
   ε = 0.25 and 1 vnode; add a check that no node holds more than the cap. (The cap is rounded up,
   so max/mean can exceed 1 + ε by up to 1/mean.)
   Success criteria (reference: nodes `n0` ... `n9`, then `n10` joins; keys `key0` ... `key9999`
   placed in that order; tokens `h64(node + "#vn0")`): max/mean exactly 1.25 at ε = 0.25 (plain
   ring with 1 vnode: 2.98); keys moved on the resize 21.9% at ε = 0.25 and 3.8% at ε = 1, against
   9.1% ideal: the cap buys balance with extra movement, because overflow chains shift when one
   node joins.
5. **Weighted ring.** Give nodes vnodes proportional to capacity (1:2:4) and add a check that the
   exact `ownership()` shares are within 10% of 1/7, 2/7, 4/7 at 400 tokens per unit weight.
   Compare with weighted rendezvous at equal memory.
   Success criteria (reference: nodes `A`, `B`, `C` with the tokens of `HashRing::add`): relative
   errors −5.1%, +1.3%, +0.6% at 400 tokens per unit weight and +2.5%, +1.2%, −1.2% at 1,600. The
   lightest node's error fits the prediction of section 4, std/mean = $\sqrt{\frac{b}{a(a+b+1)}}$ with
   $a = 400$ own tokens and $b = 2400$ others: $\sqrt{2400/(400 \cdot 2801)}$ = 4.6%, which is why a
   5% tolerance would be flaky. Weighted rendezvous gives exact proportional expected shares
   with O(1) memory per node.
6. **Replica preference lists.** Add `HashRing::preference_list(key, r)` returning the first r
   **distinct physical** nodes clockwise. Check that every list has r distinct nodes and that
   removing one node changes at most one entry of each affected list.
   Success criteria (reference: nodes `n0` ... `n9` × 100 vnodes, r = 3, keys `k0` ... `k4999`,
   remove `n3`): 29.4% of lists change (expected r/N = 30%), every changed list contained `n3`, and
   no list changes by more than one entry.
7. **Hedged requests.** In `scatter_gather` (`secondary_index.hpp`), send a duplicate request to a
   second replica when a shard has not answered by its p95, and take the first answer. Measure
   p50, p99 and the extra load at fan-out 100, and add a check.
   Success criteria (reference: the single-shard p95 is 3.685 ms; 4,000 trials, seed 100, both
   tries drawn from the same generator): without hedging p50/p99 = 80.1/148.9 ms; hedged
   5.5/55.8 ms with 5.0% extra requests. The p99 stays high because a shard is slow on both tries
   with probability $10^{-4}$, and 100 shards make that 1%: explain why a second hedge (or tied
   requests) is what moves the p99.
8. **Load-based range splitting.** Extend `RangePartitioner` to split on **QPS** over a window
   (DynamoDB's split for consumption, CockroachDB's load-based splitting) instead of size. Feed it a
   Zipf workload over sorted keys and show the hottest range's share falling, until a single hot
   key, which no split can divide.
   Success criteria: with Zipf α = 1.0 over 10,000 keys whose sort order is their popularity
   rank, the hottest range's share falls from 100% to within 5% of the top key's own share,
   $1/H(10{,}000, 1)$ = 10.2%, and that range holds exactly one key; add a check that no
   range above the QPS threshold holds more than one key.
9. **Automatic hot-key salting.** Run `SpaceSaving` per window of 10,000 requests; salt keys whose
   estimated share exceeds 2/S, un-salt them when they cool down, and plot max/mean and read
   amplification over a workload whose hot set shifts every 50,000 requests.
   Success criteria (reference: static salting of the known top 8 keys 16 ways in check section
   3 takes max/mean from 2.80 to 1.26 at 6.09 shard reads per read): the dynamic version gets
   max/mean ≤ 1.3 within one window after each shift, with average read amplification no worse
   than 6.1, and un-salts every key that leaves the hot set within two windows.
10. **Deletes during a migration.** Add deletes to `Workload` (`resharding.hpp`). Show that
    `double_write_versioned` now resurrects deleted rows (the backfill re-inserts them), then fix
    it with versioned tombstones and add a check.
    Success criteria: with 10% of writes being deletes, the unfixed version leaves resurrected
    rows (more than 0 in total over check section 6's five seeds); the tombstone version has 0
    wrong rows in all five (the same bar as the existing "versioned backfill" line).
11. **Design: shard a multi-tenant SaaS.** 50,000 workspaces, the top 0.1% hold 30% of data, 20%
    yearly growth, an EU data-residency requirement. Choose the partition key, the logical shard
    count, the directory, whale placement and the migration plan from the current single
    Postgres. One page, using the templates in [`../principal/`](../principal/).

    Success criteria (reference answer for comparison: assume 20 TB today, 1 TB per database
    host and a 100 MB/s copy rate):
    - Partition key justified by the access patterns (every hot query scoped by it) and the
      cross-tenant queries named with where they go instead (warehouse via CDC).
    - Logical shard count with arithmetic. Reference: $1.2^5 \approx 2.5\times$ gives ~50 TB in
      five years; the 50 whales (0.1%) hold 30% = 15 TB then, ~300 GB each; the other 35 TB over
      1,024 logical shards is ~34 GB per shard, a ~6 min move at 100 MB/s, on ~35 hosts.
    - Whale placement and the blast radius of one shard or cell failing. Reference: whales on
      dedicated hosts (2–3 per 1 TB host, ~20 hosts); one of ~35 shared hosts down affects ~3%
      of the other workspaces (~1,400), and you state their share of revenue.
    - EU residency enforced by the directory, with what happens when an EU tenant's shard fails
      (failover only to EU replicas, never out of region).
    - Migration plan with verification (checksums, shadow reads) and a rollback path (reverse
      replication) at every step.
12. **Design: an ID service for payments.** 64-bit IDs, 3 regions, 200k IDs/s peak, IDs must be
    k-sorted and must never repeat, even through a region failover. Choose the layout, worker-id
    leasing, clock-step policy and capacity math; compare with UUIDv7. Then check your answer
    against [`../interviews/04-unique-id-generator.md`](../interviews/04-unique-id-generator.md).

    Success criteria:
    - Bit layout sums to 63 usable bits and shows the arithmetic. Reference: 41 bits of ms =
      69.7 years; 12 sequence bits = 4,096 IDs per ms = ~4.1M/s per worker, so 200k/s is ~5% of
      one worker and the worker count is set by availability (≥ 2 per region, 6+ of 1,024 ids
      with 10 worker bits, e.g. 2 region bits + 8 worker bits).
    - Worker-id leasing survives a region failover with no id reuse (lease TTL plus the maximum
      tolerated clock step before reuse; reference: a 10 s TTL + 1 s max step = 11 s before an
      id may be reissued).
    - Clock-step policy states the threshold between "wait" and "refuse" and what callers see.
    - Names the trade-off against UUIDv7 (64 vs 128 bits, coordination vs none).
    - Scores >= 3 on each signal of [`../principal/templates/interview_scorecard.md`](../principal/templates/interview_scorecard.md).

## 19. Resources

- Karger et al., *Consistent Hashing and Random Trees: Distributed Caching Protocols for
  Relieving Hot Spots on the World Wide Web*, STOC 1997.
- Thaler & Ravishankar, *Using Name-Based Mappings to Increase Hit Rates*, IEEE/ACM Transactions
  on Networking, 1998 (rendezvous hashing).
- DeCandia et al., *Dynamo: Amazon's Highly Available Key-value Store*, SOSP 2007.
- Chang et al., *Bigtable: A Distributed Storage System for Structured Data*, OSDI 2006.
- Corbett et al., *Spanner: Google's Globally-Distributed Database*, OSDI 2012.
- Lamping & Veach, *A Fast, Minimal Memory, Consistent Hash Algorithm*, 2014,
  [arXiv:1406.2294](https://arxiv.org/abs/1406.2294).
- Eisenbud et al., *Maglev: A Fast and Reliable Software Network Load Balancer*, NSDI 2016,
  [usenix.org](https://www.usenix.org/conference/nsdi16/technical-sessions/presentation/eisenbud).
- Mirrokni, Thorup & Zadimoghaddam, *Consistent Hashing with Bounded Loads*, SODA 2018,
  [arXiv:1608.01350](https://arxiv.org/abs/1608.01350).
- Elhemali et al., *Amazon DynamoDB: A Scalable, Predictably Performant, and Fully Managed
  NoSQL Database Service*, USENIX ATC 2022,
  [usenix.org](https://www.usenix.org/conference/atc22/presentation/elhemali).
- Dean & Barroso, *The Tail at Scale*, Communications of the ACM, 2013.
- Metwally, Agrawal & El Abbadi, *Efficient Computation of Frequent and Top-k Elements in Data
  Streams*, ICDT 2005 (Space-Saving).
- Davis, Peabody & Leach, *RFC 9562: Universally Unique IDentifiers (UUIDs)*, IETF, 2024,
  [rfc-editor.org](https://www.rfc-editor.org/rfc/rfc9562).
- Kleppmann, *Designing Data-Intensive Applications*, O'Reilly 2017, chapter 6 (Partitioning).
- Engineering blogs cited in section 14, plus Flickr "Ticket Servers: Distributed Unique Primary
  Keys on the Cheap" (2010) and Stripe "Online migrations at scale" (2017).
- Vitess documentation (vitess.io): keyspaces, vindexes, VReplication, Reshard, VDiff.
- Redis Cluster specification (redis.io): hash slots, `MOVED` and `ASK` redirects.
