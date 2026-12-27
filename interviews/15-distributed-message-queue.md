# Design a distributed message queue (Kafka)

> **Asked at:** LinkedIn, Confluent, Uber, Netflix, Amazon, Microsoft, Stripe, Databricks, data-platform teams · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`messaging`](../messaging/), [`replication`](../replication/), [`storage_engines`](../storage_engines/), [`consensus`](../consensus/), [`partitioning`](../partitioning/), [`reliability`](../reliability/), [`blob_storage`](../blob_storage/)
> **Prerequisite reading:** [`messaging`](../messaging/) sections 3–13 and 16, [`consensus`](../consensus/) sections 5–8, [`storage_engines`](../storage_engines/) sections 2–3.

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

Two traps: designing "a queue" with per-message state and discovering at minute 30 that it cannot
do 3 GB/s, replay or seven days of retention; or reciting Kafka configs without knowing why
`acks=all` alone is not enough. You built the pieces: the replicated partitioned log in
[`messaging/log_broker.hpp`](../messaging/log_broker.hpp), consumer groups in
[`messaging/consumer_group.hpp`](../messaging/consumer_group.hpp), transactions in
[`messaging/transactions.hpp`](../messaging/transactions.hpp), an SQS-like queue in
[`messaging/work_queue.hpp`](../messaging/work_queue.hpp), sizing in
[`messaging/sizing.hpp`](../messaging/sizing.hpp), and Raft in [`consensus/raft.hpp`](../consensus/raft.hpp).

---

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants |
|---|---|---|
| 0–5 | Clarify: queue vs log, ordering, guarantees, retention, fan-out | The log abstraction chosen for the right reasons |
| 5–10 | Estimates: bytes/s, retention bytes, brokers by disk vs network, partitions | Storage dominates, which motivates tiered storage |
| 10–15 | Produce/fetch/commit APIs, on-disk format | Batching, offsets, idempotent-producer fields |
| 15–25 | Leaders, followers, controller quorum, coordinators | A clean data-plane / control-plane split |
| 25–45 | Deep dives: storage, ISR replication, exactly-once, consumer groups, control plane | HW, leader epochs, transactions, rebalancing |
| 45–60 | Scale, multi-region, failures, cost | Cross-AZ bill and blast radius |

---

## 1. Clarify the problem

| Question | Why it matters |
|---|---|
| Replay and many independent readers, or delete-on-ack? | Replay → a **log**; per-message ack and no replay → a **queue** ([`messaging`](../messaging/) section 2) |
| Ordering? | Global order caps throughput at one partition; per-key order scales |
| Delivery guarantee? | At-least-once by default; "exactly-once" = idempotence + transactions |
| Throughput, record size, retention, fan-out? | Retention × throughput × RF sets the disk bill; fan-out multiplies egress |
| Latency? Multi-region? | Batching trades ms for throughput; mirroring and offset translation |

**Functional:** topics with N partitions; keyed or keyless batched produce; per-partition total
order with same key → same partition; pull consumers in groups (one member per partition per
group) with committed offsets; retention by time/size and log compaction; replay from offset or
timestamp; idempotent producer and transactions; queue-style consumption (per-message ack,
retry, DLQ) for work topics.

**Non-functional:**

| Property | Target |
|---|---|
| Durability | No acknowledged record lost on loss of one broker or one AZ |
| Availability | 99.99% produce availability per region |
| Latency | p99 produce ack < 20 ms (acks=all, in-region); p99 end-to-end < 100 ms for caught-up consumers |
| Throughput | 1 GB/s average, 3 GB/s peak ingress (compressed) |
| Retention / fan-out | 7 days default; 3 consumer groups per byte on average |

**Reading the targets:** p99 < 20 ms means that 99 of every 100 requests take less than 20 ms.
99.99% availability allows 0.01% of failure, about 4.3 minutes in 30 days.

**Out of scope:** stream-processing semantics ([`stream_processing`](../stream_processing/)),
schema registry internals, cross-partition ordering.

---

## 2. Back-of-the-envelope estimates

**Assumptions:** 1 KB average record after compression; 1 GB/s average, peak 3x (user activity
plus batch-job bursts); RF = 3 across 3 AZs; 3 consumer groups; 7-day retention; broker with a
25 Gb/s NIC and 12 TB local disk filled to 70%.

**Records:** $1\ \text{GB/s} / 1\ \text{KB} = 10^6$/s average, $3 \times 10^6$/s peak.

**Storage**

- Per day: $1\ \text{GB/s} \times 86{,}400\ \text{s} = 86.4$ TB; 7 days: 604.8 TB; $\times 3 = 1.81$ PB.
- All local: $1{,}814\ \text{TB} / (12 \times 0.7 = 8.4\ \text{TB}) = 216$ brokers.

**Network (peak)**

- In: produce 3 GB/s + replication 6 GB/s (two followers) = 9 GB/s.
- Out: replication 6 GB/s + consumers $3 \times 3 = 9$ GB/s + tiered-storage uploads 3 GB/s (each
  closed segment is uploaded once, by its leader) = 18 GB/s.
- Per broker at 50% of 25 Gb/s: $25/8 \times 0.5 = 1.56$ GB/s. Out: $18/1.56 = 11.5$ brokers; in: $9/1.56 = 5.8$.

**So what #1:** disk needs **216** brokers, network **12**. Keep 24 hours locally and move closed
segments to object storage (**tiered storage**, KIP-405; [`messaging`](../messaging/) section 16):

- Local: $86.4 \times 3 = 259$ TB → $259 / 8.4 = 31$ brokers.
- Remote: 604.8 TB stored **once** (the object store replicates internally).
- Plan **36 brokers, 12 per AZ** (an AZ down leaves 24, still 2x the network need). Peak disk writes: $3 \times 3 = 9$ GB/s cluster-wide, $9 / 36 = 250$ MB/s per broker, sequential.

**Partitions.** One partition feeds one member per group. At 5 MB/s per consumer partition (it
writes to a database), peak needs $3\ \text{GB/s} / 5\ \text{MB/s} = 600$ partitions; across ~2,000
topics with growth headroom, ~24,000 partitions, 72,000 replicas: **2,000 replicas and ~667
leaderships per broker**.

**Page cache:** caught-up consumers read the last seconds (assume they are at most 30 s behind), and
every replica (leader and both followers) writes those seconds through its own page cache. Rate ×
time is the data that must stay there: $3\ \text{GB/s} \times 3 \times 30\ \text{s} = 270$ GB
cluster-wide, **~7.5 GB per broker** of hot tail (it must stay resident, so size broker RAM for it
plus headroom). **So what #2:** a consumer replaying yesterday must not evict that tail; serve it
from object storage.

**Cross-AZ (average):** replication $2 \times 1 = 2$ GB/s. Leaders are spread evenly over the 3 AZs,
so 1 produce in 3 stays in its AZ and $1 - 1/3 = 2/3$ of them cross: 0.67 GB/s. Consumers cross as
often: $3 \times 2/3 = 2$ GB/s unless they fetch from a same-AZ follower. **So what #3:** ~4.7 GB/s
crosses AZs, which costs more than the brokers (section 11).

---

## 3. API design

Binary protocol over long-lived TCP connections, pipelined requests, batches as the unit.

```protobuf
message ProduceRequest {
  int32 acks = 1;                 // 0, 1, or -1 = all in-sync replicas
  int32 timeout_ms = 2;
  string transactional_id = 3;    // optional
  repeated TopicPartitionBatch batches = 4;
}
message RecordBatch {              // unit of storage, replication and compression
  int64 producer_id = 1; int32 producer_epoch = 2; int32 base_sequence = 3;
  int32 codec = 4;                 // none, lz4, zstd
  bool transactional = 5;
  repeated Record records = 6;     // key, value, headers, timestamp and offset deltas
}
message FetchRequest {
  int32 max_wait_ms = 1; int32 min_bytes = 2;    // long poll
  int32 isolation = 3;                           // read_uncommitted or read_committed
  repeated PartitionFetch partitions = 4;        // topic, partition, fetch_offset, max_bytes
  string rack_id = 5;                            // fetch from a same-AZ follower
}
```

Groups: `JoinGroup`, `SyncGroup`, `Heartbeat`, `OffsetCommit(group, generation, member,
[(topic, partition, offset)])`, `OffsetFetch`. Admin: `CreateTopics(name, partitions, rf)`.
REST gateway for clients that cannot hold connections:

```json
POST /v1/topics/orders/records
{"records": [{"key": "order-881", "value": {"status": "PAID"}}], "acks": "all"}
200 OK
{"offsets": [{"partition": 7, "offset": 1834221}]}
```

- **Idempotency:** `(producer_id, epoch, partition, sequence)` lets the leader drop retried
  duplicates ([`messaging`](../messaging/) section 10); consumers dedupe by `(partition, offset)`
  or a business key.
- **Errors:** retriable (`NOT_LEADER_OR_FOLLOWER` → refresh metadata, `NOT_ENOUGH_REPLICAS`,
  `REQUEST_TIMED_OUT`) vs fatal (`INVALID_PRODUCER_EPOCH` = zombie fenced, `RECORD_TOO_LARGE`,
  authorization failures).
- **Quotas:** bytes/s per client id, enforced by delaying responses (throttle time in the reply):
  a noisy tenant is slowed, not disconnected.

---

## 4. Data model and storage choice

Per partition, a directory of segments named by base offset:

| File | Content | Purpose |
|---|---|---|
| `00000000000001834000.log` | Record batches in order | Data; rolled at 1 GiB or by time |
| `.index` | Sparse relative offset → byte position, ~one per 4 KB | Binary search, short scan |
| `.timeindex` | timestamp → offset | Seek by time; time retention |
| `leader-epoch-checkpoint` | (epoch, start offset) pairs | Correct truncation after failover |
| `.snapshot` | producer id → recent sequences | Idempotence survives restarts |

`PartitionLog` in [`messaging/log_broker.hpp`](../messaging/log_broker.hpp) implements segments,
offset index, retention, compaction and the leader-epoch cache.

**Why a log, not a B-tree or LSM:** records are immutable and read in order; the only lookup is
"seek to offset", which a sparse index on a sorted file answers with one binary search; retention
deletes whole files (no tombstones, no compaction). It is the simplest database of
[`storage_engines`](../storage_engines/) section 3, running at the disk's sequential bandwidth.

**Metadata** (topics, replicas, leader, leader epoch, ISR, configs, ACLs) is a Raft-replicated log
on 3–5 controllers (KRaft) that every broker replays into a cache. **Committed offsets** are
records in an internal compacted topic keyed by `(group, topic, partition)`.

| Access pattern | Path | Cost |
|---|---|---|
| Produce batch | Leader appends, followers fetch | Sequential write; acks=all waits for ISR |
| Tail read | Fetch at log end | Page cache, zero-copy `sendfile` |
| Replay from offset / time | (time)index → local or remote segment | Sequential read, isolated from tail |
| Latest value per key | Compacted topic | Background cleaner |
| Commit offset | Append to offsets topic | Tiny, compacted |

---

## 5. High-level design

```mermaid
flowchart LR
    P["Producers<br/>batch, compress, idempotent"] -->|"produce to leader"| L["Partition leader<br/>append to segment"]
    L -->|"follower fetch"| F1["Follower, AZ 2"]
    L -->|"follower fetch"| F2["Follower, AZ 3"]
    L --> PC["Page cache<br/>recent segments"]
    L -->|"closed segments"| OS["Object storage<br/>tiered segments"]
    C["Consumer group"] -->|"fetch, same AZ"| F1
    C -->|"commit offsets"| GC["Group coordinator<br/>offsets topic"]
    P -.->|"begin / commit txn"| TC["Transaction coordinator"]
    TC -->|"commit markers"| L
    CQ["Controller quorum, Raft<br/>metadata log"] -->|"leaders, ISR, epochs"| L
    CQ --> F1
    Q["Queue layer<br/>per-message ack, DLQ"] -->|"consumes"| L
```

- **Producers** batch per partition (`linger` a few ms, up to ~1 MB), compress, pick the partition
  with `murmur2(key) mod partitions` (bit-exact in `partition_for()`), send to the leader.
- **Leader** assigns offsets and acknowledges when the high watermark passes the batch.
  **Followers** pull like consumers; their fetch offsets tell the leader how far they replicated.
- **Controller quorum** owns leadership and ISR; every leadership change bumps the leader epoch.
- **Coordinators** (group, transaction) are brokers chosen by hashing the group or transactional id
  onto partitions of internal topics.
- **Tiered storage** uploads closed segments; reads below the local start offset go remote.
- **Queue layer** adds SQS-like semantics for work topics (deep dive 6.4).

**Critical path: produce with acks=all, then consume**

```mermaid
sequenceDiagram
    participant P as Producer
    participant L as Leader, AZ 1
    participant F1 as Follower, AZ 2
    participant F2 as Follower, AZ 3
    participant C as Consumer, AZ 2
    P->>L: Produce batch, pid 7, seq 40-49, acks all
    L->>L: seq follows 39, append offsets 1000-1009
    F1->>L: Fetch from 1000
    F2->>L: Fetch from 1000
    L-->>F1: batch 1000-1009
    L-->>F2: batch 1000-1009
    F1->>L: Fetch from 1010, proves replication
    F2->>L: Fetch from 1010
    L->>L: all ISR at 1010, HW = 1010
    L-->>P: ack, base offset 1000
    C->>F1: Fetch from 1000, rack AZ 2
    F1-->>C: records below HW 1010
    C->>C: process, then commit 1010
```

Consumers never see records above the HW, so they never act on a record a failover could truncate.

---

## 6. Deep dives

### 6.1 The storage path

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Per-message store (DB rows) | Insert, mark, delete | Per-message ack, priority | Random I/O, index churn, no cheap replay | Low-volume task queues |
| Local append-only segments | Append batches; sparse index; delete files | Sequential I/O, page cache, zero-copy, free replay | Retention on local disk; moves copy data | Kafka |
| Separate storage tier | Stateless brokers; segments on a storage quorum (BookKeeper) | Fast rebalancing, independent scaling | Two systems | Pulsar |
| Tiered: local hot + object store | Closed segments uploaded, local copy dropped after hours | Retention at object-store prices | Slower cold reads; upload pipeline | Long retention |
| Object-storage native | Stateless agents PUT batches; a metadata service orders them | No broker disks, no inter-AZ replication | Produce latency of a PUT (hundreds of ms) | Cost-dominated logs |

**Why it is fast:** batching amortises per-request cost ([`messaging`](../messaging/) section 15:
throughput rises with batch size and linger until the NIC saturates); the OS page cache serves the
tail; `sendfile` moves bytes from file to socket without user-space copies (lost with in-process
TLS, which costs CPU); and there is **no fsync per write by default**: durability comes from
replicas in other AZs, leaving a residual risk of a correlated power loss before the OS flushes
([`storage_engines`](../storage_engines/) section 2). Raft-based designs fsync before acking and pay
latency for it.

**Choice:** local segments for 24 hours plus tiered storage: 36 brokers instead of 216, and
catch-up reads served remotely so the tail stays in page cache.

### 6.2 Replication: ISR, acks, high watermark, leader epochs

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| ISR leader-follower | Wait for all *in-sync* replicas; drop laggards from the ISR | RF copies tolerate RF−1 losses; stragglers do not stall writes | Safe only with min ISR and clean elections | Kafka |
| Raft per partition | Commit on fsynced majority | Formal safety, no external controller | 2f+1 copies for f failures (the f+1 that are left are still a majority); many Raft groups | Redpanda |
| Quorum to storage nodes | Write to E, wait for Q acks | Storage scales separately | Separate system | Pulsar |

**Rules** ([`messaging`](../messaging/) section 9, `ReplicatedPartition`): a follower is in the ISR
if it caught up within `replica.lag.time.max.ms`; **HW** = min log end across the ISR and consumers
read below it; **acks=all** replies when the HW passes the batch; **`min.insync.replicas=2`**
refuses writes when the ISR shrinks below 2; **unclean election** off; **leader epochs** (KIP-101)
make a restarted follower truncate where its epoch history diverges, not at its stale HW.

**Numbers** (module simulation): acks=0 loses 1,264 acknowledged writes per 100,000, acks=1 570,
**acks=all 0**; unclean election brings losses back (767 with min ISR 1, 231 with min ISR 2). Min
ISR 2 refuses 5.2% of produce attempts while the ISR is short vs 0.7% with 1: the price of surviving
a lost disk.

**Choice:** RF 3 across AZs, acks=all, min ISR 2, unclean election off. One broker or AZ can be
lost with no acknowledged loss and no produce outage; losing two AZs stops produce, by design.

**The tail-latency cost of ISR.** acks=all waits for *every* ISR member, not a majority, so produce
latency tracks the slowest in-sync follower. A follower that is slow but not stopped (a GC pause,
a degraded disk) stays in the ISR until it falls `replica.lag.time.max.ms` behind (30 s by default
since Kafka 2.5), and for those seconds every acks=all produce to its partitions pays its delay:
the p99 SLO burns while nothing is "down". A majority quorum (Raft, Redpanda) commits on the
fastest 2 of 3 and hides one slow replica, the hedging argument of [`reliability`](../reliability/)
section 11 applied to replication. With ISR, alert on per-follower fetch latency and keep the lag
threshold as low as false ISR shrinks allow.

### 6.3 Delivery semantics and exactly-once

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| At-most-once | Commit, then process | No duplicates | Loss on crash | Droppable metrics |
| At-least-once | Process, then commit | No loss | Duplicates after crash/rebalance | Default |
| + idempotent sink | Dedupe key written in the same DB transaction as the effect | Exactly-once *effects* anywhere | Sink must support it | DB writers |
| Idempotent producer | Leader dedupes `(pid, epoch, seq)` per partition | No duplicates from retries | Per session and partition | Always on |
| Transactions | Atomic multi-partition writes + offset commit; `read_committed` | Exactly-once read-process-write in the log | Marker latency, coordinator | Stream processors |

**Mechanics.** Each batch carries a per-partition sequence; the leader keeps the last few batches'
sequences per producer (hence at most 5 in-flight requests with idempotence) and drops duplicates
(`simulate_retries()`). Transactions add a coordinator that logs `PREPARE_COMMIT`, then writes
commit markers into every touched partition; the **last stable offset** holds `read_committed`
consumers before the first open transaction. A restarted producer with the same
`transactional_id` bumps the epoch and fences its zombie (`zombie_scenario()`). For side effects
outside the log, use an outbox to produce and an inbox to consume
([`messaging/outbox.hpp`](../messaging/outbox.hpp)).

**Choice:** idempotence everywhere; at-least-once plus idempotent sinks as the default contract;
transactions for topic-to-topic pipelines.

### 6.4 Consumer groups, rebalancing and queue semantics

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Eager rebalance | Everyone revokes everything, then reassign | Simple | Stop-the-world per change | Small groups |
| Cooperative sticky | Revoke only moved partitions | Minimal disruption | Two rounds | Client default |
| Broker-driven (KIP-848) | Coordinator assigns; members reconcile incrementally | No group-wide barrier | Newer | Large groups |
| Static membership | Member id survives restarts | No rebalance on rolling restart | Slower failure detection | Stateful consumers |
| Per-message leases | Records leased with a visibility timeout; ack or redeliver; DLQ after N | No head-of-line blocking; parallelism beyond partitions | No order; per-message state | Jobs, emails |

**Partition count is the parallelism ceiling** and changing it remaps keys
(`murmur2(key) mod n`), breaking per-key order: size for 2–3 years (`partitions_needed()` in
[`messaging/sizing.hpp`](../messaging/sizing.hpp)).

**Poison messages** block an ordered partition forever. After N in-place retries, publish to retry
topics with delay tiers (1 min, 10 min, 1 h), then a DLQ, commit, move on
([`messaging`](../messaging/) section 13, Uber case study). If the key's order matters, park the
key: later records of it follow the same path.

**Queue semantics on a log:** a layer consumes partitions, leases individual records with a
visibility timeout, and tracks acked ranges above the committed offset, which advances to the
lowest unacked record: `OffsetTracker.ack()` in
[`messaging/work_queue.hpp`](../messaging/work_queue.hpp) (the leases and DLQ are its `WorkQueue`;
[`messaging`](../messaging/) section 13). `simulate_parallel_partition()` there shows the cost of
getting it wrong: committing the highest finished offset instead loses records after a crash, and
the replay after a crash is bounded by the fetch window. Kafka's own version is share groups
(KIP-932).

**Choice:** cooperative or KIP-848 assignment, static membership for stateful consumers, retry
topics and DLQ by default, the queue layer only for topics declared as work queues.

### 6.5 Control plane: metadata, failover, elasticity

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| ZooKeeper + controller broker | Controller keeps state in ZooKeeper | Battle-tested | Two systems; failover reloads all metadata; partition ceiling | Legacy |
| KRaft metadata log | Controllers replicate a Raft log; brokers replay it | One system; hot standby; far more partitions | Quorum to operate | Kafka 3.x+ |
| Raft per partition | Each partition is a Raft group | No data-path controller | Many groups and heartbeats | Redpanda |

**Failover.** A dead broker leads ~667 partitions: the controller elects ISR leaders and appends
667 metadata records in one batch; clients refresh on `NOT_LEADER_OR_FOLLOWER`. Produce to those
partitions waits for detection (session timeout, seconds) plus election, so producers'
`delivery.timeout.ms` must exceed that.

**Elasticity.** A new broker is idle until partitions move, and a move copies local data: 259 TB
/ 36 = 7.2 TB per broker, so moving a third of one broker's replicas copies ~2.4 TB. Tiered storage
limits that to the hot set; a balancer (LinkedIn's Cruise Control is the open-source example)
moves replicas under a bandwidth throttle to even out disk, network and leadership.

**Choice:** KRaft with 3 controllers, one per AZ (5 to survive a loss during maintenance), tiered
storage, a throttled automatic balancer.

---

## 7. Scaling and evolution

| Scale | What breaks | Fix |
|---|---|---|
| 10x throughput | 360 brokers, 240k partitions in one failure domain | **Several clusters** by domain or tenant, a directory mapping topic → cluster |
| 10x retention | 6 PB remote | Object storage handles it; lifecycle to colder tiers |
| 10x consumer groups | Egress 10x | Fetch-from-follower; a fan-out tier that republishes |
| Multi-region | Cross-region acks add 70+ ms | Regional clusters, async mirroring (MirrorMaker 2, cluster linking); offsets differ per cluster, so translate offsets or seek by timestamp on failover; RPO = mirror lag |
| 100x cost | Inter-AZ replication | Object-storage-native topics for latency-tolerant logs |

---

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Broker crash | Controller session timeout | Elect ISR leaders; clients refresh metadata | Seconds of produce retries |
| AZ loss | Many brokers gone | ISR of 2 remains, min ISR met | Retries, no loss |
| Slow follower | Lag > `replica.lag.time.max.ms` | Dropped from ISR, HW not held back | None; alert on under-replication |
| ISR below min | `NOT_ENOUGH_REPLICAS` | Producers retry; page | Produce errors (correct) |
| Leader disk lost | Restarts empty | Epoch-based truncation, refetch | None with min ISR 2 |
| Consumer lag | Lag in seconds | Scale to partition count; fix sink | Delayed processing |
| Insurmountable backlog | Lag grows faster than drain | Newest first or skip to now for perishable data | Old work dropped by policy |
| Poison message | Same offset failing | Retry topics, DLQ | One record delayed |
| Rebalance storm | Frequent generations | Static membership, cooperative protocol | Pauses |
| Controller quorum lost | No metadata progress | Restore majority; data plane keeps current leaders | No leader changes |

---

## 9. Security, privacy and abuse

- mTLS or SASL/OAuth per client; ACLs per topic and group (produce, consume, alter).
- Encryption in transit (gives up zero-copy, budget CPU) and at rest, per-tenant keys.
- Privacy: retention is the deletion mechanism; for "delete this user" use compacted topics with
  tombstones by user key, or per-user encryption keys. Seven days of immutable personal data belong
  in the retention inventory.
- Abuse: byte quotas, max record and batch size, partition limits per tenant, rate limits on admin
  operations (topic-creation storms).

---

## 10. Observability and SLOs

| SLI | SLO |
|---|---|
| Successful acks=all produce / attempts | 99.99% / 30 days |
| p99 produce latency (client-measured) | < 20 ms |
| Under-replicated partitions | 0 sustained > 5 min |
| End-to-end latency, caught-up consumers | p99 < 100 ms |
| Consumer lag in seconds per critical group | < 60 s (owned by the consumer team) |

Dashboards: bytes in/out per broker and tenant; produce latency split into queue, local, remote
(waiting for followers) and response; ISR shrink/expand rate; offline partitions; disk reads per
broker (page cache misses); tiered upload lag; rebalance rate; DLQ inflow. Page on offline
partitions and produce burn rate (error rate ÷ the error rate the SLO allows); alert on lag in
seconds, not records.

---

## 11. Cost

Assumed list prices: broker with 25 Gb/s and ~12 TB NVMe about \$2.70/hour; cross-AZ transfer
\$0.02/GB (\$0.01 each direction); object storage \$0.023/GB-month; 2,628,000 s per month.

| Item | Arithmetic | Monthly |
|---|---|---|
| Brokers, tiered (36) | 36 × \$2.70 × 730 | \$71,000 |
| Object storage | 604,800 GB × \$0.023 | \$13,900 |
| Cross-AZ replication | 2 GB/s × 2,628,000 = 5,256,000 GB × \$0.02 | \$105,100 |
| Cross-AZ produce | 0.67 GB/s × 2,628,000 = 1,760,000 GB × \$0.02 | \$35,200 |
| Cross-AZ consume without fetch-from-follower | 2 GB/s, same as replication | \$105,100 |
| **Total, rack-aware consumers** | 71,000 + 13,900 + 105,100 + 35,200 | **≈ \$225,000** |
| All-local disks (216 brokers) | 216 × \$2.70 × 730 = \$425,700 + \$140,300 transfer | **≈ \$566,000** |

**So what:** with tiering, **network transfer is 62% of the bill**, brokers 32%. Levers:
fetch-from-follower (\$105k); zstd at the producer (shrinks every byte line); producers writing to
leaders in their own AZ where ordering allows; object-storage-native topics for latency-tolerant
logs (no inter-AZ replication); then commitments on brokers.

---

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope and requirements | Topics, partitions, groups | Queue vs log, per-key order, precise delivery semantics | Separates the log product from the work-queue product and decides whether one system serves both |
| Data and storage | Append-only log, offsets | Segments, sparse index, page cache, compaction | Tiered storage from the estimate (216 → 36 brokers); cold reads isolated from the tail |
| Scaling | Add partitions and brokers | Partition count fixed for years; balancer | Cluster-per-domain federation; failure domain sized by metadata and blast radius |
| Failure handling | RF 3 | ISR, acks=all, min ISR, HW, leader epochs | Lost disks, correlated power loss without fsync, controller loss, delivery timeout vs election time |
| Cost and operability | Broker count | Disk vs network sizing | Cross-AZ transfer as the dominant line; fetch-from-follower; object-native topics |
| Evolution | New features | KRaft migration, cooperative rebalancing | Zero-downtime cluster moves with offset translation; a 3-year partition plan |

**Principal-only insights:**

- **Disk and network are different bills.** Tiered storage fixes disk (216 → 36 brokers) and does
  nothing for \$140k/month of inter-AZ replication and produce traffic; that is the economic case
  for object-storage-native designs, which trade produce latency for no replication traffic.
- **"Exactly-once" is a contract with the sink.** Transactions give it inside the log; at the first
  database or email it is idempotency keys again. Write the contract down for every consuming team.
- **Partition count is a three-year decision**: it caps parallelism and changing it breaks per-key
  order. Make topic creation a reviewed operation with a sizing calculator.
- **A queue on a log is two products** (per-message acks and delays vs order and replay). Offer
  queue semantics as a layer with its own SLOs rather than bending the log.
- **Consumer lag is the real SLO, owned by consumers.** Give them lag in seconds and a backlog policy
  before their first incident (AWS "insurmountable backlog").

---

## 13. Common mistakes and red flags

- Per-message ack state for every topic (kills throughput and replay).
- Global ordering "because order matters" without asking per what.
- `acks=all` without min ISR 2, or unclean election "for availability".
- End-to-end exactly-once claimed with no idempotent sink.
- Push delivery without backpressure.
- "Add partitions later" for an ordered keyed topic.
- Sizing by throughput only, forgetting retention × RF and cross-AZ cost.
- A poison message blocking a partition forever; the queue used as a random-lookup database.

---

## 14. Follow-up questions

1. **Why can't a consumer read past the high watermark?**

   <details><summary>Answer</summary>

   Records above the HW are not yet on every ISR member. If the leader fails, the new leader may
   lack them and they are truncated; a consumer that read them acted on records that no longer
   exist. Reading below the HW means every consumed record survives a single failover.

   </details>

2. **acks=all is set. How can you still lose data?**

   <details><summary>Answer</summary>

   With min ISR 1, the ISR can shrink to the leader alone and its disk can die. Unclean election
   can elect a replica missing acknowledged records. A correlated power loss of all ISR members
   before the OS flushes loses data, since acks do not wait for fsync. Fix: min ISR 2, unclean
   election off, replicas in separate AZs.

   </details>

3. **What does the idempotent producer not cover?**

   <details><summary>Answer</summary>

   It dedupes retries within one producer session per partition. It does not cover an application
   restart without a stable `transactional_id` (new producer id), or duplicates the application
   creates itself (processing an input twice). Those need transactions or idempotent consumers.

   </details>

4. **How do you implement delayed messages?**

   <details><summary>Answer</summary>

   Delay tiers as topics (1 min, 10 min, 1 h): a tier consumer pauses until the head record is due,
   then republishes to the target. Within a tier, append order is due order because every record has
   the same delay. Arbitrary per-message delays need a timer service, the
   [`job scheduler`](19-job-scheduler.md) design.

   </details>

5. **A group's lag keeps growing. What do you do?**

   <details><summary>Answer</summary>

   Look at lag in seconds per partition. All partitions: consumers too slow; scale to the
   partition count, batch sink writes, fix the sink. One partition: hot key or poison message.
   If lag grows faster than maximum drain, apply a backlog policy (newest first for perishable
   data, or skip to now).

   </details>

6. **How do you move a topic to a new cluster without downtime?**

   <details><summary>Answer</summary>

   Mirror it, move consumers first (translate offsets by timestamp or mirrored offset maps, and
   tolerate duplicates), then producers, then stop mirroring. Per-key order holds if all producers
   of a key move together.

   </details>

7. **Why not use a database table as a queue?**

   <details><summary>Answer</summary>

   Fine at low volume (`SELECT ... FOR UPDATE SKIP LOCKED`), and transactional with your data. At
   high volume every message is an insert, update and delete with index churn and vacuum, replay is
   not cheap, and each consumer group multiplies work. A log turns that into sequential appends.

   </details>

8. **Compacted topics: what can go wrong?**

   <details><summary>Answer</summary>

   Compaction keeps the latest record per key only in closed segments, and tombstones are kept for
   a configured time. A consumer offline longer than that misses deletes and keeps stale state.
   Keyless records cannot be compacted; very many keys make the cleaner expensive.

   </details>

9. **How many partitions for a new 100 MB/s topic?**

   <details><summary>Answer</summary>

   Let $T$ be the 100 MB/s of the topic, $p$ the 10 MB/s that producers can write into one partition
   and $c$ the 5 MB/s that one consumer can read from it. There must be enough partitions for both
   sides: $\max(T/p, T/c) = \max(10, 20) = 20$; plan 3x growth: 60. Check per-broker replica counts,
   and partition by the key whose order matters.

   </details>

10. **Pull or push to consumers?**

    <details><summary>Answer</summary>

    Pull: consumers set their own pace (natural backpressure), batch by asking for many bytes, and
    rewind freely. Long polling (`max_wait_ms`, `min_bytes`) removes the latency cost of polling.
    Push suits low-latency fan-out to many light clients, but needs per-consumer flow control.

    </details>

### Variants to practice

1. **A regulator requires that no acknowledged record is lost even if a whole region is lost (RPO = 0 per region, not per AZ).**

   <details><summary>What changes</summary>

   Async mirroring (section 7, RPO = mirror lag) no longer qualifies: the ack must wait for a copy
   in a second region, so the 20 ms produce p99 becomes the inter-region RTT plus the local path,
   and you renegotiate the SLO instead of pretending. With ISR, acks=all waits for *every* in-sync
   replica, so one replica per region means every ack waits for the farthest region; a majority
   quorum per partition (section 6.2) acks on the nearest other region and hides the slowest. The
   controller quorum must span three regions as well, because two regions cannot keep a majority
   after losing one ([`consensus`](../consensus/) section 10). Per-partition throughput is now
   bounded by in-flight batches per RTT: with idempotence, at most 5 batches of 1 MB can leave
   before the first answer comes back 70 ms later, and 5 MB / 70 ms ≈ 70 MB/s. So producers raise
   linger and batch size, and inter-region transfer replaces the cross-AZ lines of section 11
   ([`replication`](../replication/)).

   </details>

2. **Instead of 2,000 topics you need 5 million logical streams, one per IoT device at about 200 B/s each, with per-device replay.**

   <details><summary>What changes</summary>

   The total is unchanged ($5 \times 10^6 \times 200$ B/s = 1 GB/s), but a partition per device
   means 15 million replicas, ~417,000 per broker across 36, each with its own segment files,
   indexes and fetch-session state, and a KRaft metadata log every broker must replay. Batches also
   collapse: at 200 B/s a partition never fills a batch, so per-request overhead dominates. The
   decision that flips is that a logical stream is no longer a physical partition: multiplex devices
   into the ~600 partitions of section 2 by `murmur2(device_id)`, which keeps per-device order
   ([`partitioning`](../partitioning/)). Per-device replay then scans a partition shared by ~8,300
   devices, reading ~8,300x the bytes it needs, so add a (device, time) → offset index or write a
   keyed copy to an LSM store, the way BookKeeper interleaves many ledgers into one entry log behind
   a RocksDB index ([`storage_engines`](../storage_engines/)).

   </details>

3. **The main consumer of a 50,000 records/s topic makes a 50 ms remote call per record and must keep per-customer order.**

   <details><summary>What changes</summary>

   The sizing of section 2 assumed 5 MB/s (5,000 records/s) per consumer partition; a sequential
   consumer at 50 ms per record drains 20 records/s, so the topic would need 2,500 partitions and
   2,500 consumers, and a per-key order guarantee forbids simply leasing records out of order as the
   queue layer of 6.4 does. The parallelism unit flips from the partition to the key. By Little's
   law, the number in progress is the arrivals per second times the seconds each one takes:
   $50{,}000 \times 0.05 = 2{,}500$ records in flight. So each consumer dispatches records to a
   worker pool with at most one in flight per key and commits the lowest incomplete offset, exactly
   `OffsetTracker.ack()` and `simulate_parallel_partition()` in
   [`messaging/work_queue.hpp`](../messaging/work_queue.hpp) ([`messaging`](../messaging/) section 13,
   whose check also shows that committing the highest acked offset loses records). A crash replays
   the uncommitted window, so the sink must be idempotent, and one hot customer is still capped at
   20 records/s, which you surface as a per-key lag metric rather than hide.

   </details>

4. **The log becomes the system of record: infinite retention, new services bootstrap by replaying from offset 0, and users can demand erasure.**

   <details><summary>What changes</summary>

   Tiered storage moves from an optimisation to the primary store: one year is 31.5 PB stored once,
   about \$725,000/month at \$0.023/GB-month, three times the whole section 11 bill, so lifecycle
   rules to colder object tiers become part of the design ([`blob_storage`](../blob_storage/)). The
   new bottleneck is replay: reading 31.5 PB even at 10 GB/s takes about 36 days, so bootstrapping
   from offset 0 is not a plan; keep compacted snapshot topics (latest value per key) or periodic
   snapshots with their source offset, and replay only the suffix. Immutable segments cannot delete
   one user's records, so erasure becomes crypto-shredding: encrypt payloads with per-user data keys
   and destroy the key ([`security`](../security/)), with tombstones on compacted topics for keyed
   state. Cold reads go through a separate fetch path with parallel range GETs so they never touch
   the tail's page cache.

   </details>

---

## 15. Real-world references

- **Kafka at LinkedIn:** Kreps, Narkhede and Rao, "Kafka: a Distributed Messaging System for Log
  Processing", NetDB 2011 (pull consumers, partitioned logs, sendfile, batching); Wang et al.,
  "Building a Replicated Logging System with Apache Kafka", VLDB 2015 (ISR replication); Jay
  Kreps, "The Log: What every software engineer should know about real-time data's unifying
  abstraction", LinkedIn Engineering, 2013; "How LinkedIn customizes Apache Kafka for 7 trillion
  messages per day", LinkedIn Engineering, 2019.
- **KIPs:** KIP-98 (idempotence and transactions, Kafka 0.11, 2017), KIP-101 (leader-epoch
  truncation), KIP-392 (fetch from closest replica), KIP-405 (tiered storage), KIP-500 (replace
  ZooKeeper with a Raft metadata quorum; Kafka 4.0, 2025, has no ZooKeeper mode), KIP-848
  (new rebalance protocol), KIP-932 (share groups).
- **Apache Pulsar** (from Yahoo, open-sourced 2016): stateless brokers over Apache BookKeeper.
- **Redpanda:** Kafka-API compatible, Raft per partition, fsync before ack.
- **WarpStream** (2023): Kafka-compatible agents writing straight to object storage, removing
  inter-AZ replication at the cost of latency; acquired by Confluent in 2024.
- **Uber:** "Building Reliable Reprocessing and Dead Letter Queues with Apache Kafka", 2018.
- **Slack:** "Scaling Slack's Job Queue", 2017: Kafka in front of Redis queues after a backlog
  outage.
- **Segment:** "Delivering billions of messages exactly once", 2017: dedupe over at-least-once.
- **AWS Builders' Library:** "Avoiding insurmountable queue backlogs" (SQS-style visibility
  timeouts and DLQs are modelled in [`messaging/work_queue.hpp`](../messaging/work_queue.hpp)).
- **LinkedIn Cruise Control** (open-sourced 2017): automated Kafka rebalancing.
