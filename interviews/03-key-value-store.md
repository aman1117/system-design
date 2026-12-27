# Design a distributed key-value store (Dynamo)

> **Asked at:** Amazon, Google, Meta, Microsoft, Uber, Databricks, infrastructure teams · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`partitioning`](../partitioning/), [`replication`](../replication/), [`storage_engines`](../storage_engines/), [`consensus`](../consensus/), [`reliability`](../reliability/), [`observability`](../observability/)
> **Prerequisite reading:** [`partitioning`](../partitioning/) sections 4–6, [`replication`](../replication/) sections 6–10, [`storage_engines`](../storage_engines/) sections 5–8.

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

Everyone draws the same ring. The interviewer is testing whether you know what a quorum actually
guarantees, where a write goes while a node is down, how deleted data comes back from the dead,
and what 100 storage nodes cost. You built every mechanism already: the Dynamo-style cluster in
[`replication/leaderless.hpp`](../replication/leaderless.hpp), placement in
[`partitioning/hashing.hpp`](../partitioning/hashing.hpp) and
[`partitioning/rebalance.hpp`](../partitioning/rebalance.hpp), Merkle repair in
[`replication/merkle.hpp`](../replication/merkle.hpp), the node engine in
[`storage_engines/lsm.hpp`](../storage_engines/lsm.hpp).

---

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants |
|---|---|---|
| 0–5 | Clarify value size, consistency, behaviour under partition, tenancy, regions | The CAP/PACELC choice made explicitly, early |
| 5–10 | Estimates: bytes, ops, nodes, SSD wear, cross-AZ bytes | Numbers that drive decisions |
| 10–15 | API with causal context; data model | Versioning designed in, not bolted on |
| 15–25 | Partitioning, replication, coordinator, engine, control plane | A coherent write and read path with N/R/W |
| 25–45 | Deep dives: placement, quorums, conflicts, repair, engine | Sloppy quorums, Merkle trees, tombstones, vnode math |
| 45–60 | 10x/100x, failures, cost, wrap-up | Operability, blast radius, the bill |

---

## 1. Clarify the problem

| Question | Why it changes the design |
|---|---|
| Key and value sizes? | 1 KB values suit an LSM-tree; 10 MB values belong in [`blob_storage`](../blob_storage/) behind a pointer |
| Must writes succeed while replicas are partitioned? | Yes: leaderless quorums plus conflict resolution. No: a leader per partition plus consensus |
| Read-your-writes, compare-and-set, transactions? | CAS needs consensus per key; multi-key transactions are a different product |
| How are concurrent writes resolved? | LWW drops writes; siblings push merging to clients; CRDTs constrain types |
| Range scans? | Hash placement allows scans only within a partition key |
| Multi-tenant? Multi-region? | Quotas and isolation; cross-region quorums cost 70+ ms per write |

**Functional:** `get`, `put`, `delete` with values up to 1 MB; per-request consistency `ONE`,
`QUORUM`, `ALL` (plus `ANY` for writes that must never fail: hinted copies count); optional
conditional put on opted-in tables; TTL; sorted query within one partition key; many tables
owned by many teams.

**Non-functional:**

| Property | Target |
|---|---|
| Availability | 99.99% of `QUORUM` writes per region (52.6 min/year); survive loss of one AZ |
| Latency | p99 get < 10 ms (99 of 100 are faster), p99 put < 20 ms in-region (state percentiles: Dynamo's SLA used p99.9) |
| Durability | Acknowledged `QUORUM` write survives any single node or AZ loss |
| Consistency | Eventual, with staleness measured (PBS); explicitly **not** linearizable |
| Scale | 100 TB logical now, 10x in three years |

**Out of scope:** multi-key transactions, secondary indexes ([`partitioning`](../partitioning/)
section 9), SQL, cross-region strong consistency.

---

## 2. Back-of-the-envelope estimates

**Assumptions:** about 100 client services; $10^{11}$ items; key 40 B, value 1 KB average;
800k reads/s and 200k writes/s average; peak = 2x average (a shared platform aggregates many
diurnal curves, so its peak ratio is lower than one consumer app's).

**Storage**

- Logical: $10^{11} \times 1.04\ \text{KB} \approx 100$ TB. Replicated N = 3: 300 TB.
- Leveled LSM space amplification (bytes on disk ÷ bytes of live data) about 1.1x
  ([`storage_engines`](../storage_engines/) section 10): 330 TB.
- Bloom filters at 10 bits/key: $10^{11} \times 3 \times 1.25\ \text{B} = 375$ GB, which must fit in RAM cluster-wide.
- Fill disks to 60% (compaction temporaries, AZ re-replication, growth): $330 / 0.6 = 550$ TB raw.
- Node: 32 vCPU, 256 GB RAM, 7.5 TB NVMe. $550 / 7.5 = 73.3$, rounded up to 74 nodes.

**Operations (peak)**

- Client: 1.6M reads/s + 400k writes/s.
- Replica writes: $400\text{k} \times 3 = 1.2\text{M}$/s. Replica reads at R = 2 (one data, one
  digest): $1.6\text{M} \times 2 = 3.2\text{M}$/s.
- Assume 100k replica ops/s per node at about 70% CPU (validate with a load test):
  $4.4\text{M} / 100\text{k} = 44$ nodes; with an AZ down two zones carry three shares of load, 1.5x
  each: 66 nodes.

Storage (74) dominates. Add about four months of growth (10x in 36 months is a factor
$10^{1/36} = 1.066$, ~6.6% per month; $1.066^4 \approx 1.29$): $74 \times 1.29 = 95.5$, rounded to
**96 nodes, 32 per AZ**: 46k ops/s per node at peak, 69k with an AZ down.

**SSD endurance** (most candidates never compute this). Drive writes per day is a daily total, so
use the **average** write rate (200k/s), not the peak:

- User bytes written per node: $200\text{k} \times 3 \times 1\ \text{KB} / 96 = 600\ \text{MB/s} / 96 = 6.25$ MB/s.
- With WAL (1x) and leveled compaction (assume ~10x): $6.25 \times 11 \approx 69$ MB/s (peak hours run at 2x that).
- $69\ \text{MB/s} \times 86{,}400\ \text{s}$ (one day) $\approx 5.9$ TB/day on 7.5 TB: **~0.8 drive
  writes per day**, a thin margin under the ~1 DWPD rating of many read-optimised drives. A
  write-heavier tenant mix, or compaction amplification nearer 20x, crosses the rating, so wear is a
  monitored budget, not a solved problem.

**Network**

- Write ingress at peak 400 MB/s, fan-out 1.2 GB/s. The coordinator is a replica in the client's AZ, so 2 of 3 copies cross AZs: 800 MB/s peak, **400 MB/s average** cross-AZ.
- Reads: 1.6 GB/s to clients at peak; the cross-AZ digest is ~64 B per read, about 100 MB/s.

**Rebuild time:** at the 60% fill target a dead node holds $7.5 \times 0.6 = 4.5$ TB, streamed
from many peers at
about 1 GB/s into the replacement: $4.5 \times 10^{12} / 10^{9} = 4{,}500$ s, about **75 minutes**
with those partitions at 2 of 3 replicas.

**Partitions:** $Q = 8{,}192$ fixed partitions: $100\ \text{TB} / 8{,}192 \approx 12$ GB per
partition replica (120 GB at 10x, then split). $8{,}192 \times 3 / 96 = 256$ partition replicas per
node, so a dead node's load spreads over all 95 survivors.

**So what:** the cluster is **storage-bound**, so disk fill, space amp and compression drive cost;
leveled compaction leaves **SSD wear a thin margin** (~0.8 of a 1-DWPD rating); **cross-AZ replication** is a real line item;
a **75-minute rebuild** means N = 3 across AZs, not N = 2.

---

## 3. API design

gRPC for internal clients (binary values, streaming queries); tenant identity from mTLS.

```protobuf
service KV {
  rpc Get(GetRequest) returns (GetResponse);
  rpc Put(PutRequest) returns (PutResponse);
  rpc Delete(DeleteRequest) returns (DeleteResponse);
  rpc Query(QueryRequest) returns (stream QueryResponse);  // one partition key, sort-key range
}
enum Consistency { ONE = 0; QUORUM = 1; ALL = 2; ANY = 3; }  // ANY: writes only, hints count toward W
message Key { bytes partition_key = 1; bytes sort_key = 2; }
message GetResponse {
  repeated Sibling values = 1;   // more than one only for unreconciled concurrent writes
  bytes context = 2;             // opaque causal context (merged version vector)
}
message Sibling { bytes value = 1; int64 write_time_ms = 2; bool tombstone = 3; }
message PutRequest {
  string table = 1; Key key = 2; bytes value = 3;
  bytes context = 4;             // from a previous Get: which versions this write supersedes
  Consistency consistency = 5; uint32 ttl_seconds = 6;
  bytes expected_version = 7;    // conditional put, CAS tables only
}
```

Debug gateway example:

```json
POST /v1/tables/carts/items:get
{"key": {"partition_key": "user:42"}, "consistency": "QUORUM"}
200 OK
{"values": [{"value": "eyJpdGVtcyI6WyJib29rIl19", "write_time_ms": 1763467200123}],
 "context": "a1b2c3"}
```

- **Opaque context.** Clients pass back what they read, so the version representation can change
  later (vector clock → dotted version vector → Paxos ballot) without breaking clients.
- **Idempotency.** A retried put with the same context yields the same merged version; blind
  overwrites are harmless under LWW. Increments are not idempotent: offer a CRDT counter type.
- **Pagination:** `Query` returns an encrypted `next_token` (last sort key, bound to table and key).
- **Errors:** `UNAVAILABLE` (fewer than W/R replied: retry with jittered backoff),
  `RESOURCE_EXHAUSTED` with `retry_after_ms` (tenant quota), `FAILED_PRECONDITION` (CAS mismatch:
  do not blindly retry), `INVALID_ARGUMENT` (value over 1 MB).
- **Rate limits:** per-tenant token buckets at the coordinator
  ([`reliability/rate_limiters.hpp`](../reliability/rate_limiters.hpp)).

---

## 4. Data model and storage choice

Logical model: `table -> partition_key -> sorted sort_key -> item`. The partition key is hashed
for placement; the sort key orders items so a `Query` is one sequential read on one replica set.

Physical record, one LSM instance **per partition replica** (a move ships its SSTables):

| Field | Type | Purpose |
|---|---|---|
| `internal_key` | `table_id + partition_key + sort_key` | Order inside the engine |
| `version` | dotted version vector, ≤ 10 entries | Detect concurrency ([`replication/clocks.hpp`](../replication/clocks.hpp)) |
| `write_time` | int64 hybrid logical clock | LWW, TTL, tombstone age |
| `flags` | tombstone, compressed | Deletes are writes |
| `expires_at` | int64 | TTL; expired cells dropped by compaction |
| `value` | bytes, or a value-log pointer if > 4 KB | Key-value separation |

**Metadata** (tables, quotas, the partition map `partition -> replicas` with a monotonically
increasing epoch) lives in a small Raft-replicated store ([`consensus/raft.hpp`](../consensus/raft.hpp)),
not in gossip. Clients cache the map and are corrected by `WRONG_EPOCH`, the `MOVED` pattern in
[`partitioning/rebalance.hpp`](../partitioning/rebalance.hpp).

**Why LSM:** every write lands on 3 nodes and the LSM turns random writes into sequential ones; 10
bits/key bloom filters (~1% false positives: $(1 - e^{-k/10})^k$ is 0.8% with $k = 7$ hashes) keep
point reads near one I/O ([`storage_engines/bloom.hpp`](../storage_engines/bloom.hpp)). A B+tree wins
only for read-dominated update-in-place workloads.

| Access pattern | Operation | Touches | Cost |
|---|---|---|---|
| Read item | `Get(pk, sk)` | R replicas of 1 partition | Bloom checks, ~1 disk read on cache miss |
| Write item | `Put` | N replicas, wait for W | WAL append + memtable insert |
| All items of a user | `Query(pk)` | 1 replica set | Sequential scan |
| Delete / expire | `Delete`, TTL | 1 replica set | Tombstone, purged after grace |
| Analytics scan | not online | all | Export SSTable snapshots to object storage |

---

## 5. High-level design

```mermaid
flowchart LR
    App["Client service<br/>SDK caches partition map"] -->|"get / put"| Coord["Coordinator<br/>replica in client's AZ"]
    Coord -->|"write to all N"| RA["Replica A, AZ 1"]
    Coord --> RB["Replica B, AZ 2"]
    Coord --> RC["Replica C, AZ 3"]
    RA --> Eng["Per-partition LSM<br/>WAL, memtable, SSTables"]
    Coord -.->|"replica down"| Hint["Hinted handoff<br/>on a healthy node"]
    Hint -.->|"replay later"| RC
    CP["Control plane, Raft<br/>tables, quotas, partition map"] -->|"map + epoch"| App
    CP -->|"assignments"| Coord
    FD["Gossip + phi accrual<br/>failure detector"] --- RB
    AE["Anti-entropy<br/>Merkle tree per partition"] --- RC
    RA --- Snap["Snapshot exporter"]
    Snap --> Obj["Object storage<br/>backups"]
```

- **Client SDK** hashes the key, finds the replica list in its cached map, sends to a replica in
  its own AZ. No routing tier saves a hop and a fleet; the cost is a smart client per language
  (offer a thin proxy for the rest).
- **Coordinator** (any replica of the key) fans out to N, waits for W acks or R replies, resolves
  versions, triggers read repair: `Cluster.put`/`Cluster.get` in
  [`replication/leaderless.hpp`](../replication/leaderless.hpp).
- **Hinted handoff** writes a down replica's copy to a healthy node with a hint, replayed later.
- **Failure detector:** gossip spreads heartbeats; phi accrual turns lateness into suspicion, which
  affects routing only. The authoritative map changes only through the control plane.
- **Anti-entropy** compares Merkle trees per partition and streams only differing ranges.

**Write path, one replica down:**

```mermaid
sequenceDiagram
    participant SDK as Client SDK
    participant A as Coordinator A
    participant B as Replica B
    participant C as Replica C, down
    participant D as Fallback D
    SDK->>A: Put cart:42 with context v1, QUORUM
    A->>A: merge v1, increment own entry, WAL + memtable
    A->>B: replicate value and version
    A->>C: replicate value and version
    B-->>A: ack
    Note over A,C: C silent for 20 ms
    A->>D: store with hint, owner C
    D-->>A: ack, hint persisted
    A-->>SDK: OK with new context, W=2 met by A and B
    Note over D,C: gossip later sees C healthy
    D->>C: hand off hinted write
    C-->>D: ack, D deletes hint
```

D's hinted copy does not count toward W here (Cassandra counts hints only at level `ANY`), so
W = 2 still means two **home** replicas. **Read path:** the coordinator reads locally, sends a
digest request to one more replica, and on mismatch fetches the full value; if one version
dominates it returns it and writes it back to the stale replica (read repair); if the versions are
concurrent it returns both as siblings for the client to merge.

---

## 6. Deep dives

### 6.1 Placement

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Ring, 1 token per node | Next token clockwise owns the key | Minimal movement on resize | std/mean load ≈ 0.9 at 10 nodes (std = typical distance from the mean) | Never |
| Ring with vnodes | $v$ random tokens per node | std/mean ≈ $1/\sqrt{v}$; failure spreads | Irregular ranges complicate repair and backup | Cassandra-style |
| Fixed equal partitions, Q ≫ nodes | Hash mod Q; control plane assigns | Exact balance; partition = unit of move, repair, backup, throttle | Q chosen up front; split by doubling | Dynamo after redesign, Riak |
| Range partitions with splits | Sorted ranges split when big or hot | Global scans; adapts to skew | Hot tail for monotonic keys; split coordinator | Bigtable, Spanner |

**Why more tokens help.** One random arc per node is very uneven: for $n$ nodes std/mean is
$\sqrt{(n-1)/(n+1)}$, 0.90 for 10. With $v$ tokens a node's load is a sum of $v$ random arcs: the sum
grows like $v$, its spread only like $\sqrt{v}$, so the unevenness shrinks like $1/\sqrt{v}$.

**Numbers** ([`partitioning`](../partitioning/) section 4): at 10 nodes, max/mean load is 1.42 with
16 tokens per node, 1.10 with 256, 1.05 with 1,024. Fixed partitions: $8{,}192 \times 3 = 24{,}576$
replicas over 96 nodes is exactly 256 each, max/mean 1.00, and a dead node's 256 partitions rebuild
in parallel from surviving replicas spread over all 95 other nodes.

**Choice:** fixed partitions, $Q = 8{,}192$, `hash64(partition_key) mod Q`, placed by rule (one
replica per AZ, one per rack). Q splits by doubling with no key moving to a third partition, because
$h \bmod 2Q$ is either $h \bmod Q$ or that plus $Q$ ($13 \bmod 4 = 1$ and $13 \bmod 8 = 5 = 1 + 4$),
so each partition divides in two; node adds use the minimal-move `rebalance()`.

**Hot keys** beat any placement. Detect with Space-Saving top-k per node
([`partitioning/hotkeys.hpp`](../partitioning/hotkeys.hpp)); serve read-hot keys from a 1-second
coordinator cache; write-hot keys need *client* salting (`key#0..7`, merge on read) because only
the client knows the merge semantics.

### 6.2 Replication and the consistency contract

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Leaderless quorums | Write N wait W; read N wait R | Always writable (sloppy); no failover; tunable | Not linearizable; needs conflict resolution and repair | Carts, sessions, feature stores |
| Leader per partition, async | Leader orders, followers lag | Simple | Failover loses acked writes ([`replication`](../replication/) section 3) | Rebuildable data |
| Leader per partition, Raft/Multi-Paxos | Commit on majority | Linearizable per key; CAS natural | Unwritable during elections; leader hotspot | Invariants, metadata |
| Chain replication | Head to tail, read at tail | Strong reads at high throughput | Stalls until an external master reconfigures | Object stores |

**What quorums guarantee.** N = 3, W = 2, R = 2 overlap in at least $R + W - N = 1$ replica (2 + 2
picks among 3 replicas must repeat one), so absent failures a read sees the latest *completed*
write: the [`replication`](../replication/) check measured 0 misses of 300 with (2, 2) and 74 with
(1, 1). It is still **not linearizable**, that is, it does not always look as if every operation
happened at one instant between its start and its end: a write that has reached only replica A is
seen by a reader of A and B, then missed by a *later* reader of B and C. Failed writes are not
rolled back, and sloppy quorums break the overlap.

**Staleness as a number.** PBS (`leaderless.pbs_consistency`, a simulation with random (exponential)
hops of 1 ms on average) estimates `ONE`/`ONE` reads as 75% fresh at commit, 97.4% after 2 ms, 99.4%
after 4 ms; heavy-tailed latency converges more slowly. Put that in the SLO and measure it with
probe keys.

**Choice:** leaderless by default (the requirement is "writable with an AZ down, no failover
pauses"), `QUORUM`/`QUORUM`. Tables that opt into CAS run **Paxos per key** for conditional writes
only (Cassandra documents four round trips for its lightweight transactions): about 4 ms in-region
for the few writes that need it, one round trip for the rest. All writes to a CAS table must go
through Paxos, or a plain write can slip between a CAS read and write.

### 6.3 Concurrent writes

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| LWW on timestamps | Highest timestamp wins | Simple, no siblings | Silently drops concurrent writes; skew drops *later* writes | Whole-object overwrite |
| Vector clocks + siblings | Incomparable versions both kept: [2, 0] and [1, 1] are each ahead in one place | Never loses a write | Clients merge; vectors grow | Dynamo's cart |
| Dotted version vectors | Version vector plus a dot per sibling | Bounded siblings with many clients | Complexity | Riak 2.0+ |
| CRDT values | Type-defined merge | Automatic convergence | Only counters, sets, maps, registers | Counters, sets |
| Consensus per key | One order | No conflicts | Latency, election unavailability | CAS tables |

**Numbers.** `lww_lost_writes` in [`replication/clocks.hpp`](../replication/clocks.hpp) counts writes
LWW discards as skew grows; the module's negative control shows LWW with skewed clocks losing
acknowledged writes. Dynamo truncated vector clocks past a threshold (the paper suggests 10),
accepting rare false conflicts.

**Choice: per table, chosen at creation.** Default LWW on **hybrid logical clocks** (causal on one
node, within skew of physical time; reject timestamps more than a bound ahead). `merge=siblings`
tables use dotted version vectors; `counter`/`set` tables use CRDTs from
[`replication/crdt.hpp`](../replication/crdt.hpp). The platform cannot know whether a lost concurrent
write is harmless; the data owner must decide.

### 6.4 Failures and repair

| Mechanism | Time scale | Fixes | Cost | Failure mode |
|---|---|---|---|---|
| Sloppy quorum + hinted handoff | Seconds–hours | Writes during short outages | Hint storage | Window expires (Cassandra default 3 h); replay storm |
| Read repair | Every read | Read keys | Extra writes | Useless for cold keys |
| Merkle anti-entropy | Hours–days | Everything else | Hash exchange + streaming | Coarse trees over-stream; must beat gc grace |
| Re-replication | 75 min/node | Lost disks | 4.5 TB streaming | Second failure during rebuild |

**Detection.** A fixed heartbeat timeout either flaps on GC pauses or is slow on real deaths. Phi
accrual asks how unlikely the current silence is: a chance of 1/10 scores 1, 1/100 scores 2, in
general $\varphi = -\log_{10} P(\text{a heartbeat this late})$, with $P$ from a normal curve fitted
to the node's recent gaps. So $\varphi = 8$ is a chance of 1 in $10^8$, if gaps really follow that
curve; real pauses are far more common, which is why false suspicions remain below. Suspicion only
reroutes; the control plane declares death and re-replicates after ~10 minutes, because rebuilding
4.5 TB for a node that reboots in 3 minutes wastes 75 minutes of network. Both detectors are built
and measured in
[`replication` section 14](../replication/README.md#14-failure-detection-and-membership-phi-accrual-and-swim)
([`replication/membership.hpp`](../replication/membership.hpp)): on a GC-paused link a fixed 1,100 ms
timeout raises 361 false suspicions an hour against 17.9 for phi at threshold 8, and SWIM keeps
detection load at 2 messages per member per period at any cluster size.

**Merkle sizing** ([`replication`](../replication/) section 8): 50,000 keys, depth 14: 1 differing
key costs 29 hashes (the root plus two children on each of 14 levels, $1 + 2 \times 14$) and 8 keys
shipped; at depth 10 with 3,000 differences it ships 93,926 keys, more than the naive 50,000: of the
1,024 leaves only $(1 - 1/1024)^{3000} = 0.05$ hold no difference, and both sides send the other
95%. Size leaves to a handful of keys and repair often.

**Tombstones.** If a replica missed a delete and the others purge the tombstone before repair
reaches it, repair copies the old value back: deleted data returns. Rule: **every partition's full
repair completes within the grace period** (Cassandra's `gc_grace_seconds` defaults to 10 days). A
7-day cycle over 8,192 partitions is $8{,}192 / 168 \approx 49$ partition repairs per hour. The
engine-level twin (drop tombstones only at the bottom level) is the negative control in
[`storage_engines/lsm.hpp`](../storage_engines/lsm.hpp) that resurrects 230 keys when broken.

**Choice:** all four, with budgets: 3 h hint window, 7-day repair cycle, 10-day grace, and hint
replay plus repair capped at a fixed share of disk and network so recovery cannot starve
production (the metastable recovery storm of [`reliability`](../reliability/) section 7).

### 6.5 The node engine

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| LSM, leveled | ≤ 1 run per level per key | Space amp ~1.1x, few probes per get | Write amp ~10–30x | Read-heavy |
| LSM, size-tiered | Merge similar-size runs | Low write amp | Space amp up to 2x; more runs per read | Write-heavy |
| B+tree | In-place pages | Predictable reads | Page write per small update | Read-mostly |
| Bitcask | Log + in-RAM hash of all keys | 1 I/O per get | All keys in RAM; no scans | Small key spaces |
| LSM + value log | Keys in LSM, values separate | Compaction rewrites only keys | Value-log GC; extra read | Values > few KB |

**Numbers.** [`storage_engines/compare.hpp`](../storage_engines/compare.hpp) measures write amp, I/Os
per get and space amp on one workload. Bitcask is out: $3 \times 10^{11} / 96 \approx 3.1$ billion
keys per node at 40–60 B of keydir each is 125–190 GB of the 256 GB RAM. The ~0.8 DWPD of
section 2 leaves little headroom under a 1-DWPD drive, which argues for tiered compaction or value
separation on write-heavy tables.

**Choice:** LSM per partition replica; leveled by default, tiered when writes exceed reads, value
log above 4 KB. Per-partition instances make moves a file copy and compaction throttleable per
tenant.

---

## 7. Scaling and evolution

| Scale | What breaks | Fix |
|---|---|---|
| 10x data (1 PB) | 120 GB partitions; slow moves and repairs; 960 nodes | Split to Q = 16,384 in place; stream whole SSTables |
| 10x nodes | Gossip state, full-mesh connections, one control plane | Gossip only liveness; map from the control plane; connect only to replica peers |
| 10x tenants | Noisy neighbours | Per-tenant token buckets, per-partition caps, dedicated cells for whales |
| 100x | One cluster's blast radius (bad config reaches all) | **Cells** of 100–200 nodes plus a table → cell directory ([`reliability`](../reliability/) section 14) |
| Multi-region | Cross-region quorums add 70+ ms | Independent regional clusters, async replication of writes with HLC/version, merge by table policy; RPO = replication lag |

Evolution: v1 leaderless + LWW; v2 dotted version vectors and CRDT types; v3 a consensus-backed
engine for CAS tables behind the same API, made possible by the opaque context.

---

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Node crash | Phi accrual in seconds | Route around; hints; rebuild after 10 min | None at `QUORUM` |
| AZ loss | Many suspicions + AZ health | 2 replicas remain; rate-limited catch-up on return | None at `QUORUM`; `ALL` fails |
| Partition isolates client with 1 replica | Timeouts | `QUORUM` fails fast (hints do not count toward W, section 5); tables that opt into `ANY` accept the write as hints on fallback nodes | `QUORUM` writes from that side fail until heal (retry elsewhere); `ANY` writes succeed but are invisible to reads until handoff |
| Silent disk corruption | Block CRC, scrubbing | Treat as missing; repair from peers | None |
| Clock jumps ahead | HLC drift vs peers | Cap future timestamps; alert | Without a cap, LWW lets the skewed node win |
| Tombstone purged before repair | Repair age per partition | Block purge if repair overdue | Resurrected deletes |
| Hot partition | Per-partition ops, top-k | Throttle tenant; cache; salt | Throttled tenant only |
| Compaction behind | Pending bytes, L0 files | Backpressure on writes | Higher write latency |
| Bad config | Canary cell errors | Cell-by-cell rollout, auto-rollback | One cell |

---

## 9. Security, privacy and abuse

- **mTLS** client↔node and node↔node; service identity maps to a tenant; per-table ACLs cached at
  coordinators.
- **Encryption at rest** per SSTable with per-tenant data keys wrapped by KMS: destroying a key
  crypto-shreds a tenant (or per-user keys for user-level erasure).
- **Deletion promises:** old values live until tombstone grace + compaction + backup expiry; promise
  that bound, not "immediately".
- **Abuse limits:** ops/s, bytes/s, storage, item size, and items per partition key (an unbounded
  partition is a hot spot and a repair denial of service). No online global scans.

---

## 10. Observability and SLOs

| SLI | SLO |
|---|---|
| Successful `QUORUM` writes, per table and region | 99.99% / 30 days |
| p99 `QUORUM` get / put (client- and coordinator-side) | < 10 ms / < 20 ms |
| Probe: `ONE` read 10 ms after write sees it | ≥ 99.9% |
| Oldest full repair per partition | < 7 days (hard limit 10) |

Dashboards: per-node latency histograms (merge DDSketches, never average percentiles: with 99 fast
nodes and one slow one the average p99 looks fine while 1 request in 100 always waits,
[`observability/sketches.hpp`](../observability/sketches.hpp)); hints pending and oldest hint;
read-repair rate (rising = some node is dropping writes); pending compaction and L0 files; disk fill
and SSD wear; top-k partitions; per-tenant throttles. Alerts: multi-window burn rate (errors now ÷
errors the SLO allows; 14.4x for 1 h spends $14.4/720 = 0.02$ of a 30-day budget, 6x for 6 h spends
$36/720 = 0.05$, [`observability/slo.hpp`](../observability/slo.hpp)), repair age > 8 days, disk fill >
75%.

---

## 11. Cost

Assumed list prices: storage-dense node (32 vCPU, 256 GB, 7.5 TB NVMe) about \$2.75/hour
on-demand; cross-AZ transfer \$0.01/GB each direction (\$0.02/GB); object storage \$0.023/GB-month.

| Item | Arithmetic | Monthly |
|---|---|---|
| Nodes | 96 × \$2.75 × 730 h | \$192,700 |
| Cross-AZ write replication | 400 MB/s × 2,628,000 s = 1,051,200 GB × \$0.02 | \$21,000 |
| Cross-AZ digest reads | 51 MB/s × 2,628,000 s = 134,000 GB × \$0.02 | \$2,700 |
| Backups (1 replica, incremental) | 100,000 GB × \$0.023 | \$2,300 |
| **On-demand total** | | **≈ \$219,000** |
| **3-year commitment** (assume 55% off compute) | 192,700 × 0.45 + 26,000 | **≈ \$113,000** |

Per unit: 1M ops/s × 2,628,000 s = $2.63 \times 10^{12}$ ops/month, so \$219,000 / 2.63M million
= **\$0.083 per million ops** on-demand (\$0.043 committed), or \$1.1–2.2 per logical GB-month.

Levers: commitments (compute is 88%); disk fill 60% → 70% cuts 96 nodes to about 82 but shrinks AZ
rebuild headroom (decide with the failure math); compression (storage drives node count); AZ-local
reads; TTLs and archiving cold tables.

---

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope and requirements | get/put, N/R/W, ring | Consistency contract per use case; says quorums are not linearizable | Asks which tenants need CAS and read-your-writes, and lets that decide whether leaderless is the right default |
| Data and storage | LSM, bloom filters | Leveled vs tiered, tombstones, gc grace | SSD drive-writes-per-day, value separation, per-partition engines |
| Scaling | vnodes, add nodes | Fixed partitions, doubling splits, hot keys | Cells and a directory; capacity planned around AZ loss and rebuild time |
| Failure handling | Replicas, hinted handoff | Phi accrual, read repair, Merkle schedule | Repair age as a paged SLO; rate-limited recovery; second failure during a 75-min rebuild |
| Cost and operability | Node count | Monthly bill, cross-AZ bytes | \$ per million ops and per GB-month; who signs off on fill factor vs durability |
| Evolution | Features | DVVs, CRDT types | Opaque context + replication-engine abstraction so a consensus engine ships without client changes |

**Principal-only insights:**

- **Dynamo is not DynamoDB.** Dynamo (2007) optimises for writes during partitions; the DynamoDB
  paper (2022) describes Multi-Paxos with a leader per partition, because general-purpose customers
  value predictability, read-your-writes and conditional writes more than writes during rare
  partitions. Say which world your requirements put you in.
- **Repair is the product.** The dangerous failure is not a crash; it is repair silently falling
  behind for 11 days and resurrecting deletes. Page on repair age.
- **Recovery traffic is the next outage.** When an AZ returns, hints, read repair and anti-entropy
  all hit the disks serving production. Without a recovery bandwidth budget a 30-minute AZ event
  becomes a multi-hour brownout.
- **The bill is storage-bound.** Nodes are bought for disk (74 for storage vs 44 for ops), so the
  levers are fill (60% → 70% saves ~14 of 96 nodes), compression, TTLs and commitments (~48% off
  the bill), not faster code; and fill trades directly against AZ-rebuild headroom.
- **Conflict policy is a product decision.** LWW silently drops concurrent writes, siblings push
  merging into every client, CRDTs constrain the data type; the platform cannot know which loss
  is harmless, so force the owner to choose at table creation and make it hard to change later.

---

## 13. Common mistakes and red flags

- "R + W > N, so it is strongly consistent."
- Wall-clock LWW with no mention of skew, then "no data loss".
- mod-N hashing, or a ring with one token per node.
- A "master" every request passes through in a leaderless design.
- No tombstones, no grace period, no resurrection.
- Gossip as the source of truth for ownership (two nodes both accept writes for a range).
- Hinted handoff with no window and no replay throttle.
- No numbers: node count, fill, rebuild time; no multi-tenancy limits.
- Synchronous cross-region quorums for an "always writable" store.

---

## 14. Follow-up questions

1. **Why is R + W > N not linearizable?**

   <details><summary>Answer</summary>

   Overlap guarantees a read sees the latest *completed* write, but linearizability also orders
   concurrent operations: a write on 1 of 3 replicas can be seen by one reader and missed by a later
   one. Failed writes are not rolled back, sloppy quorums break overlap, and skewed LWW discards
   acknowledged writes. Fix with synchronous read repair (ABD write-back) for single registers, or
   consensus per partition.

   </details>

2. **A node was down for 5 hours. What happens when it returns?**

   <details><summary>Answer</summary>

   Hints older than the 3-hour window were dropped, so handoff restores only recent writes. Read
   repair fixes read keys; schedule a priority Merkle repair of its partitions for the rest. Until
   it completes, the SDK should avoid `ONE` reads from a node marked "recovering", and repair
   streams are rate-limited so the node still serves foreground traffic.

   </details>

3. **How do you add 10 nodes without hurting latency?**

   <details><summary>Answer</summary>

   24,576 partition replicas over 106 nodes is ~232 each: every old node gives up ~24, every new
   node receives ~232 (~2,320 moves, ~28 TB at 12 GB each). Per partition: stream SSTables, catch
   up the tail with a short dual-write, flip the map epoch. One move per source node at a time,
   bandwidth-capped, placement rules respected.

   </details>

4. **How do you support compare-and-set?**

   <details><summary>Answer</summary>

   Consensus for conditional writes: Paxos among the key's replicas (four round trips in Cassandra's
   LWTs) or a Raft-led engine for CAS tables. Every write to such a table must go through
   consensus; mixing plain quorum writes breaks CAS.

   </details>

5. **How do you prevent deleted data from coming back?**

   <details><summary>Answer</summary>

   Tombstones may be purged only when (a) a completed repair proves every replica has them and
   (b) compaction has pushed them to the bottom level. Grace period 10 days, full repair every 7,
   alert on repair age, block purges when repair is overdue.

   </details>

6. **One key receives 200k reads/s. What now?**

   <details><summary>Answer</summary>

   Three replicas at ~100k ops/s cannot serve it at `QUORUM`. Detect with per-node top-k, serve it
   from a 1-second coordinator cache (staleness bounded by TTL) or let the table use `ONE` across
   replicas. For write-hot keys, the client salts into sub-keys. A [`distributed cache`](25-distributed-cache.md)
   in front is the general answer.

   </details>

7. **Pick N, R, W for a session store.**

   <details><summary>Answer</summary>

   Sessions are small, rebuildable and read on every request: N = 3 across AZs, W = 2 for AZ-loss
   durability, R = 1 for latency, accepting PBS staleness (99%+ within a few ms). For
   read-your-writes right after login, use R = 2 for the first read or pin to the write's
   coordinator for a few seconds.

   </details>

8. **Why fixed partitions instead of random vnode tokens?**

   <details><summary>Answer</summary>

   Random tokens give statistical balance ($1/\sqrt{v}$) and irregular ranges that make repair,
   backup and moves hard to reason about. Fixed equal partitions give exact balance and a unit for
   moves, Merkle trees, snapshots and throttling; Dynamo moved to them for these reasons. The cost
   is picking Q up front and splitting by doubling.

   </details>

9. **The read-repair rate tripled overnight. What do you check?**

   <details><summary>Answer</summary>

   Replicas are diverging, so something drops or delays writes: per-node write timeouts (a slow
   disk), failure-detector flapping, hints pending, clock drift under LWW, recent deploys. If no
   node stands out, look for a new tenant doing `ONE` writes with many concurrent writers.

   </details>

10. **How do you take backups?**

    <details><summary>Answer</summary>

    SSTables are immutable: snapshot = hard links + manifest, uploaded incrementally. A leaderless
    cluster has no single consistent cut; the guarantee is "every write acknowledged before T is in
    at least W replicas' snapshots". Restore all replicas then repair. For point-in-time recovery,
    archive WAL segments and replay to T.

    </details>

### Variants to practice

1. **Every table must offer linearizable reads and conditional writes (it now stores account
   balances), and losing write availability on the minority side of a partition is acceptable.**

   <details><summary>What changes</summary>

   Section 6.2's leaderless choice existed to stay writable through sloppy quorums; now each of the
   8,192 partitions becomes a Raft group with its three replicas in three AZs, and placement
   (section 6.1) is unchanged. Hinted handoff, siblings and read repair disappear because a write
   commits only on the leader plus one follower, while a leader election makes that partition
   unwritable for seconds after a failure, so the availability SLO is restated per partition. Reads
   go to the leader under a lease or ReadIndex ([`consensus`](../consensus/) section 9), which
   concentrates 1.6 M reads/s on 8,192 leaders (~85 per node) instead of spreading them over
   replicas, and 24,576 group members need heartbeats coalesced per node pair rather than one timer
   per group. CAS stops being the four-round-trip Paxos path of 6.2 and becomes an ordinary
   conditional write on the leader.

   </details>

2. **The store becomes an event-ingest store: 2 M writes/s (daily average) of 1 KB items with a 30-day TTL, read
   mostly as recent ranges of one partition key.**

   <details><summary>What changes</summary>

   Section 6.5's leveled default now wears out the disks: 2 M x 3 replicas x 1 KB over 96 nodes is
   62.5 MB/s of user writes per node, and with the WAL plus ~10x leveled compaction about 690 MB/s,
   ~60 TB/day on 7.5 TB drives, 8 drive writes per day (10x section 2's ~0.8). Switch to time-window compaction: SSTables
   are grouped by write-time window, compacted about once, and dropped whole when every item in them
   has expired, so expiry needs no per-item tombstones and no longer races repair (section 6.4;
   [`storage_engines`](../storage_engines/) section 7). Even at ~3x total write amplification that
   is ~190 MB/s, ~2.2 DWPD, so node count is now set by drive endurance (or by buying
   write-intensive drives), not by capacity or ops, and section 2 is redone around that constraint.
   Sort keys become time-ordered so a recent range is one sequential read.

   </details>

3. **Acknowledged writes must survive the loss of a whole region (RPO 0), while reads stay in-region.**

   <details><summary>What changes</summary>

   Section 7's independent regional clusters with async replication have RPO = replication lag, so a
   write is now acknowledged only by a local quorum plus at least one replica in another region.
   Every write pays the RTT to the nearest other region: the p99 put < 20 ms target survives only
   for regions within roughly 1,000 km of each other (light in fibre covers ~200 km per ms, so that
   is 10 ms there and back before detours and the disk write), and across oceans it becomes 70+ ms
   and the SLO is restated. With N = 3 in each of three regions, storage triples from 300 TB to 900
   TB and cross-region transfer becomes a cost line: 200 MB/s of average write ingress sent to two
   remote regions is ~1 PB a month. Local `QUORUM` reads can now miss a write acknowledged
   elsewhere, so state that cross-region reads are eventual, or route read-your-writes to the
   writer's region ([`replication`](../replication/) section 4).

   </details>

4. **Clients need ordered scans across partition keys, such as every key between `order:2026-11-01`
   and `order:2026-11-02` in the whole table.**

   <details><summary>What changes</summary>

   Hash placement (section 6.1) scatters adjacent keys over all 8,192 partitions, so such a scan is
   a full scatter-gather. The placement row that flips is range partitioning with splits (Bigtable,
   Spanner): partitions are contiguous key ranges that split when large or hot, and the control
   plane's map becomes a range map that changes over time instead of a fixed `hash mod Q`. The price
   is the hot tail: time-ordered keys like these send all 400,000 writes/s at peak to the last
   range, and splitting only moves the hot spot to the new last range
   ([`partitioning`](../partitioning/) section 2). Either salt the key with a small prefix and scan
   each salt in parallel, or keep hash placement for the table and maintain a separate
   range-partitioned index whose key leads with something non-monotonic.

   </details>

---

## 15. Real-world references

- **Amazon Dynamo:** DeCandia et al., "Dynamo: Amazon's Highly Available Key-value Store", SOSP
  2007. Consistent hashing with virtual nodes and later equal-sized partitions, (N, R, W) quorums
  with (3, 2, 2) common, vector clocks and client reconciliation for the shopping cart, sloppy
  quorums, hinted handoff, Merkle anti-entropy, gossip membership, p99.9 SLAs.
- **Amazon DynamoDB:** Elhemali et al., "Amazon DynamoDB: A Scalable, Predictably Performant, and
  Fully Managed NoSQL Database Service", USENIX ATC 2022. Multi-Paxos per partition with a leader,
  partition splits, adaptive capacity and global admission control.
- **Apache Cassandra:** Lakshman and Malik, "Cassandra: A Decentralized Structured Storage System",
  LADIS 2009 (built at Facebook for inbox search): Dynamo replication with a Bigtable data model;
  hinted handoff, repair, `gc_grace_seconds`, Paxos-based lightweight transactions.
- **Riak (Basho):** Bitcask backend ([`storage_engines/log_kv.hpp`](../storage_engines/log_kv.hpp)),
  CRDT data types, dotted version vectors (Preguiça et al., "Dotted Version Vectors: Logical Clocks
  for Optimistic Replication", 2010).
- **LinkedIn Voldemort:** Sumbaly et al., "Serving Large-scale Batch Computed Data with Project
  Voldemort", FAST 2012: Dynamo-style store with read-only stores built offline and swapped in.
- **Discord:** "How Discord Stores Billions of Messages" (2017, Cassandra keyed by
  `(channel_id, bucket)`) and "How Discord Stores Trillions of Messages" (2023, ScyllaDB plus a
  request-coalescing data service, after hot partitions, compaction and GC pain).
- **Google Bigtable:** Chang et al., OSDI 2006: the range-partitioned, single-server-per-tablet
  alternative and the memtable/SSTable origin.
- **WiscKey:** Lu et al., "WiscKey: Separating Keys from Values in SSD-conscious Storage", FAST 2016.
- **PBS:** Bailis et al., "Probabilistically Bounded Staleness for Practical Partial Quorums",
  VLDB 2012.
- **FoundationDB:** Zhou et al., "FoundationDB: A Distributed Unbundled Transactional Key Value
  Store", SIGMOD 2021: the answer when the requirement is transactions.
