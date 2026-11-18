# Real architectures, end to end

Every module in this repo teaches one mechanism and shows it in a few real systems: a lease in
[`caching`](../caching/), a quorum in [`replication`](../replication/), a token bucket in
[`reliability`](../reliability/). Real systems never use just one mechanism. This page takes 14
famous, publicly documented architectures and walks each one end to end: what it is, how big it
is, how the pieces fit, which alternatives the designers rejected and why, what broke, and how it
evolved.

For each system you get the same six parts: **Scale** (only publicly stated numbers, with the year),
**Architecture** (a diagram), **Key design decisions** (decision, rejected alternative, why, and the
module where you can run a toy version), **What went wrong / how it evolved**, **What to steal for
interviews** (mapped to the design docs in [`../interviews/`](../interviews/)) and **Sources**.
Where a source gives only an order of magnitude, so does this page. Diagrams are simplified to the
components the public sources describe; they are not complete production topologies.

> **Prerequisite:** the Part 2 data modules ([`storage_engines`](../storage_engines/) through
> [`consensus`](../consensus/)) and [`messaging`](../messaging/).
> **Companion pages:** [`README.md`](README.md) indexes every per-module case study;
> `postmortems.md` in this folder analyses famous outages.

## Contents

| # | System | The one-line essence |
|---|---|---|
| 1 | [Amazon Dynamo → DynamoDB](#1-amazon-dynamo--dynamodb-from-a-leaderless-paper-to-a-paxos-per-partition-service) | Predictable latency at any scale beats peak efficiency |
| 2 | [Google Spanner](#2-google-spanner-transactions-across-continents-by-bounding-clock-uncertainty) | Bound clock uncertainty, then wait it out |
| 3 | [Google Bigtable on GFS/Colossus](#3-google-bigtable-on-gfs-and-colossus-an-lsm-tree-over-a-replicated-file-system) | An LSM-tree over a replicated file system |
| 4 | [Meta Memcache and TAO](#4-meta-memcache-and-tao-a-cache-in-front-of-mysql-that-became-a-graph-store) | Caches need consistency protocols, not just TTLs |
| 5 | [LinkedIn Kafka](#5-linkedin-kafka-the-log-as-the-companys-data-backbone) | The log as the company's data backbone |
| 6 | [Amazon S3](#6-amazon-s3-durability-as-a-process-strong-consistency-as-an-upgrade) | Durability as a process; strong consistency as an upgrade |
| 7 | [Netflix streaming](#7-netflix-streaming-control-plane-in-the-cloud-bytes-inside-the-isp) | Control plane in the cloud, bytes inside the ISP |
| 8 | [Twitter home timeline](#8-twitter-home-timeline-2013-fan-out-on-write-except-for-celebrities) | Fan-out on write, except for celebrities |
| 9 | [Uber](#9-uber-geo-sharded-real-time-dispatch-on-boring-storage-with-hundreds-of-domains) | Geo-sharded real-time dispatch on boring storage |
| 10 | [Discord messages](#10-discord-messages-bounded-partitions-coalesced-reads-and-two-database-migrations) | Bounded partitions, coalesced reads, two migrations |
| 11 | [WhatsApp](#11-whatsapp-a-billion-users-on-erlang-freebsd-and-a-tiny-team) | A billion users on Erlang, FreeBSD and a tiny team |
| 12 | [Slack](#12-slack-a-stateful-real-time-tier-over-a-sharded-mysql-source-of-truth) | Stateful real-time tier over sharded MySQL |
| 13 | [Stripe](#13-stripe-correctness-first-apis-over-an-elastic-document-database-and-an-immutable-ledger) | Correctness-first APIs, elastic shards, immutable ledger |
| 14 | [Figma multiplayer](#14-figma-multiplayer-one-authoritative-process-per-document-postgres-scaled-in-place) | One authoritative process per document |
| — | [Patterns across architectures](#patterns-across-architectures) | What recurs, and the module that teaches it |

## Summary matrix

Read down a column to see the same problem solved 14 ways. "—" means the concept is not central
to the public description of that system (not that the system lacks it).

| System | Partitioning | Replication | Consensus | Caching | Messaging | Storage engine | Consistency |
|---|---|---|---|---|---|---|---|
| DynamoDB | Key hash; split by size and by throughput | 3 AZs, leader-based; log replicas | Multi-Paxos per partition | Constant-work partition-map cache | Streams (CDC) | B-tree + WAL | Strong or eventual per read |
| Spanner | Key ranges (directories) | Paxos across zones/regions | Paxos per group; 2PC across | — | — | B-tree-like files on Colossus | External consistency |
| Bigtable | Row ranges (tablets) | Delegated to GFS | Chubby for master and bootstrap | Block cache, Bloom filters | — | LSM | Atomic single-row ops |
| Memcache + TAO | Consistent hashing; shard id in object id | Async MySQL across regions | — | Leases; write-through tiers | Invalidations from binlog | MySQL | Eventual; read-after-write in tier |
| Kafka | Partitions by key hash | Leader + ISR | ZooKeeper → KRaft | OS page cache | It *is* messaging | Append-only segments | Per-partition order |
| S3 | Partitioned index; data over many drives | Erasure coding across AZs | Not public | Coherent metadata cache (witness) | — | ShardStore (LSM index) | Strong read-after-write |
| Netflix | Per service; content on OCAs | Active-active regions | — | EVCache; Open Connect | Keystone (Kafka) | Cassandra | Eventual across regions |
| Twitter | Timelines hashed over Redis | 3 copies per timeline | — | Timelines *are* the cache | Fan-out queues | Redis lists; MySQL | Eventual (fan-out lag) |
| Uber | Ringpop ring; geo cells; MySQL shards | Raft groups (Docstore) | Raft; SWIM for membership | CacheFront (Redis in query layer) | Kafka; Flux CDC | MySQL | Strict serializability per partition |
| Discord | (channel_id, time bucket) | RF 3 | — | Request coalescing | — | LSM (Cassandra → ScyllaDB) | Last-write-wins per column |
| WhatsApp | 2-32 partitions per service | Primary/secondary pairs | — | Write-back over offline store | Store-and-forward | Mnesia | Held until delivered; E2E encrypted |
| Slack | Channel hash ring; Vitess shards | MySQL replicas | Consul holds ring config | Stateful channel servers | WebSocket fan-out; job queue | MySQL | Persist, then fan out |
| Stripe | DocDB chunks on 2,000+ shards | MongoDB replica sets | Replica-set election | — | Oplog CDC to Kafka/S3 | MongoDB | Idempotent retries; immutable ledger |
| Figma | Process per document; Postgres shards | Postgres replicas; S3 checkpoints | Conditional-write lock | Doc in memory | WebSocket per doc | Journal + checkpoints; Postgres | Server-ordered LWW per property |

Patterns jump out: a **log** at the core, a **unit of isolation** smaller than the fleet, and caches
whose **consistency is designed**. See [Patterns across architectures](#patterns-across-architectures).

---

## 1. Amazon Dynamo → DynamoDB: from a leaderless paper to a Paxos-per-partition service

**Scale.** During the 66-hour Prime Day 2021, Amazon systems made trillions of API calls to
DynamoDB, peaking at **89.2 million requests per second**, with single-digit-millisecond latency
(USENIX ATC 2022 paper). Hundreds of thousands of customers. Availability SLA: 99.99% for regular
tables, 99.999% for global tables.

**Architecture.**

```mermaid
flowchart LR
    C["Client SDK"] --> RR["Request routers<br/>stateless: authn, authz, routing"]
    RR --> PMC["Partition-map cache<br/>on every router"]
    PMC -.->|async refresh on every hit| MDS["MemDS<br/>routing metadata"]
    RR --> GAC["Global admission control<br/>token buckets per table"]
    RR --> L["Leader replica<br/>partition P, AZ a"]
    L -->|WAL record| F1["Follower replica<br/>AZ b"]
    L -->|WAL record| F2["Follower replica<br/>AZ c"]
    L -.->|during repair| LR["Log replica<br/>WAL only, no B-tree"]
    L --> ARCH["WAL archived to S3<br/>backups, point-in-time restore"]
    AA["Auto-admin service<br/>control plane"] -.-> L
    AA -.-> MDS
```

A table is split into partitions by the hash of its partition key; each partition is a
**replication group** of three replicas in different Availability Zones. The leader accepts all
writes and strongly consistent reads; a write is acknowledged once a quorum has persisted the WAL
record. Storage replicas hold the WAL plus a B-tree of items.

**Key design decisions.**

1. **A multi-tenant managed service instead of Dynamo-per-team.** *Rejected:* the 2007 model,
   where each team ran its own Dynamo. *Why:* per the 2022 paper, Dynamo's operational burden
   pushed engineers toward managed services (S3, SimpleDB) even where Dynamo fitted better.
   Multi-tenancy then forces admission control and isolation. Module:
   [`architecture`](../architecture/) section 9.
2. **Leader-based Multi-Paxos per partition instead of leaderless sloppy quorums.** *Rejected:*
   Dynamo's vector-clock siblings that the application merges. *Why:* a leader gives strongly
   consistent reads and one order of writes. *Cost:* a new leader waits out the old leader's
   lease before serving. Compare [`replication/leaderless.py`](../replication/leaderless.py)
   (`merge_versions`) with [`consensus/raft.py`](../consensus/raft.py).
3. **Log replicas to restore quorum fast.** Rebuilding a failed storage replica means copying a
   B-tree (minutes); adding a **log replica** holding only recent WAL entries takes seconds.
   *Lesson:* separate "durable vote" from "full copy". Module:
   [`storage_engines`](../storage_engines/) (WAL vs [`btree.py`](../storage_engines/btree.py)).
4. **Admission control moved from per-partition to global.** Provisioned throughput was first
   divided equally among partitions, so splitting a hot partition *diluted* its share and
   customers were throttled while the table was under its limit. **Bursting** and **adaptive
   capacity** helped; **global admission control (GAC)** then replaced adaptive capacity: each router keeps
   a local token bucket refilled from a central GAC service every few seconds, and hot partitions
   are **split for consumption** at a key chosen from observed traffic. Modules:
   [`reliability/rate_limiters.py`](../reliability/rate_limiters.py) (`TokenBucket`),
   [`partitioning/hotkeys.py`](../partitioning/hotkeys.py), [`partitioning`](../partitioning/) section 14.
5. **Constant-work metadata caching.** Routers originally cached a table's routing data on first
   use, with a hit rate of about 99.75%. The catch: a cold fleet (new routers, restarts) sent
   *every* request to the metadata service, which therefore had to be sized for full DynamoDB
   traffic. The new partition-map cache issues an asynchronous refresh to MemDS on every hit, so
   MemDS sees constant load regardless of hit rate. *Rejected:* a cache that hides the work it
   would take to run without it. Modules: [`reliability/metastable.py`](../reliability/metastable.py)
   and the "cache as a modal dependency" case study in [`caching`](../caching/) section 13.
6. **Formal methods and continuous verification.** The replication protocol is specified in TLA+
   and model-checked when features change it; checksums guard log entries and S3 archives, and scrubbing
   verifies replicas against archived logs. Module:
   [`consensus/linearizability.py`](../consensus/linearizability.py).

**What went wrong / how it evolved.** Dynamo (SOSP 2007) ran the shopping cart as an
always-writeable leaderless store; DynamoDB (2012) kept the partitioned key-value shape but
reversed the consistency and tenancy decisions. Admission control went through three generations;
on-demand capacity and multi-item ACID transactions both arrived in 2018 (the latter described in
a 2023 USENIX ATC paper).

**What to steal for interviews.**

- In [`03-key-value-store`](../interviews/03-key-value-store.md), say why you would pick a leader
  per partition over Dynamo-style leaderless quorums (simpler semantics, strong reads) and what
  you pay (failover window).
- In [`02-rate-limiter`](../interviews/02-rate-limiter.md), GAC is the canonical distributed
  limiter: local buckets for latency, periodic refill from a central counter for accuracy.
- In [`25-distributed-cache`](../interviews/25-distributed-cache.md), the constant-work refresh is
  the principal-level answer to "what happens when the cache is cold?".

**Sources.** *Dynamo: Amazon's Highly Available Key-value Store*, DeCandia et al., SOSP 2007.
*Amazon DynamoDB: A Scalable, Predictably Performant, and Fully Managed NoSQL Database Service*,
Elhemali et al., USENIX ATC 2022
(<https://www.usenix.org/conference/atc22/presentation/elhemali>). *Distributed Transactions at
Scale in Amazon DynamoDB*, Idziorek et al., USENIX ATC 2023.

---

## 2. Google Spanner: transactions across continents by bounding clock uncertainty

**Scale.** The 2012 paper describes a system designed to scale to millions of machines across
hundreds of datacenters and trillions of rows; its first customer, F1 (the rewrite of Google's
advertising backend), used five replicas across the United States. Google Cloud reported in
early 2026 that Spanner handles over **6 billion queries per second at peak** and more than
**17 exabytes** of data, with five-nines availability.

**Architecture.**

```mermaid
flowchart TB
    CL["Client"] --> LP["Location proxy<br/>per zone"]
    LP --> LA["Spanserver: leader of Paxos group A<br/>lock table + transaction manager"]
    LP --> LB["Spanserver: leader of Paxos group B"]
    LA -->|Paxos| RA1["Replica of A<br/>zone 2"]
    LA -->|Paxos| RA2["Replica of A<br/>zone 3"]
    LB -->|Paxos| RB1["Replica of B<br/>zone 2"]
    LA <-->|2PC: coordinator and participant| LB
    TT["TrueTime<br/>GPS and atomic-clock time masters"] -.-> LA
    TT -.-> LB
    PD["Placement driver<br/>moves directories between groups"] -.-> LA
    LA --> COL["Colossus<br/>tablet files and logs"]
```

Data is split into **directories** (sets of rows sharing a key prefix), stored in tablets; each
spanserver serves 100 to 1,000 tablets. Each tablet is replicated by its own **Paxos group** with
long-lived leaders (leases default to 10 s). Transactions within one group use the leader's lock
table; transactions across groups run **two-phase commit with Paxos groups as participants**.

**Key design decisions.**

1. **TrueTime: expose clock uncertainty as an interval.** `TT.now()` returns `[earliest, latest]`;
   in 2012 the uncertainty ε was a sawtooth from about 1 to 7 ms, about 4 ms most of the time,
   kept small by GPS receivers and atomic clocks in every datacenter. *Alternatives:* a central
   timestamp oracle (one hop to one place for every transaction, globally) or pure logical
   clocks (cannot order transactions that never communicate). Module:
   [`replication/clocks.py`](../replication/clocks.py) (`SkewedClock`, `HLC`) shows what goes
   wrong without bounded skew.
2. **Commit wait.** The coordinator picks commit timestamp `s ≥ TT.now().latest` and does not
   release the commit until `TT.after(s)` is true, so any transaction that starts later in real
   time gets a larger timestamp: **external consistency**. Cost: about 2ε per commit (roughly
   8 ms at ε = 4 ms), usually overlapped with Paxos replication, which on cross-region groups
   costs tens of milliseconds anyway. Module: [`consensus/linearizability.py`](../consensus/linearizability.py).
3. **Two-phase commit over Paxos groups.** *Rejected:* "no cross-shard transactions"
   (Bigtable's answer). *Why:* the paper argues it is better for programmers to deal with
   performance problems from overusing transactions than to keep coding around their absence;
   running 2PC over Paxos-replicated participants mitigates 2PC's classic blocking problem
   because the coordinator's state survives a machine failure. Module:
   [`consensus/two_pc.py`](../consensus/two_pc.py) (`blocking_demo` shows the failure Paxos removes).
4. **Lock-free snapshot reads.** Read-only transactions pick a timestamp and read from any replica
   that is sufficiently up to date (its "safe time"), without locks. MVCC makes this possible.
   Module: [`databases/mvcc.py`](../databases/mvcc.py).
5. **Locality control in the schema.** `INTERLEAVE IN PARENT` keeps a customer's rows in one
   directory, so most transactions touch one Paxos group and avoid 2PC. Module:
   [`partitioning`](../partitioning/).

**What went wrong / how it evolved.** Spanner exists because Bigtable lacked cross-row
transactions and Megastore (Paxos-replicated, built on Bigtable) had poor write throughput. F1
replaced a manually sharded MySQL deployment for AdWords. The 2017 SIGMOD paper *Spanner: Becoming
a SQL System* describes the move to a full SQL engine; Cloud Spanner became public in 2017.
Open-source systems inspired by it (CockroachDB, YugabyteDB) use hybrid logical clocks instead of
atomic clocks, accepting larger uncertainty windows.

**What to steal for interviews.**

- In [`17-payment-system`](../interviews/17-payment-system.md) and
  [`26-hotel-reservation`](../interviews/26-hotel-reservation.md): "serializable cross-shard
  transactions, with keys designed so most transactions stay in one group" is a staff-level line.
- Quote the cost model: one cross-region Paxos round (tens of ms) plus commit wait (~2ε).
- In [`14-ticket-booking`](../interviews/14-ticket-booking.md), external consistency is why "seat
  sold" can never be observed before "seat reserved".

**Sources.** *Spanner: Google's Globally-Distributed Database*, Corbett et al., OSDI 2012
(<https://www.usenix.org/conference/osdi12/technical-sessions/presentation/corbett>). *Spanner:
Becoming a SQL System*, Bacon et al., SIGMOD 2017. *F1: A Distributed SQL Database That Scales*,
Shute et al., VLDB 2013. *Spanner in 2025*, Google Cloud blog, 2026.

---

## 3. Google Bigtable on GFS and Colossus: an LSM-tree over a replicated file system

**Scale.** GFS (2003): the largest clusters had over 1,000 storage nodes and over 300 TB of disk.
Bigtable (2006): petabytes across thousands of servers, used by more than sixty Google products
(web indexing, Google Earth, Google Finance, Analytics). Colossus (2021 blog): a single cluster
scales to exabytes and tens of thousands of machines; storing file metadata in Bigtable let it
scale over 100x beyond the largest GFS clusters.

**Architecture.**

```mermaid
flowchart LR
    APP["Client library"] --> CH["Chubby<br/>master lock, root tablet location"]
    APP --> MT["METADATA tablets<br/>row range to tablet server"]
    APP --> TS["Tablet server<br/>memtable + SSTables"]
    BM["Bigtable master<br/>assigns tablets, not on data path"] -.-> TS
    BM -.-> CH
    TS -->|commit log, SSTables| FS["GFS / Colossus client"]
    FS --> GM["GFS master or Colossus curators<br/>namespace and chunk map"]
    FS --> CS1["Chunkservers / D file servers<br/>replicated or erasure-coded chunks"]
    GM -.-> CS1
    CU["Colossus custodians<br/>rebalancing, reconstruction"] -.-> CS1
    GM --> MD["Colossus: metadata stored in Bigtable"]
```

**Key design decisions.**

1. **GFS: one master, metadata in memory, data never flows through it.** Clients ask the master
   where a chunk lives, cache the answer, and stream data directly to and from chunkservers;
   chunks are 64 MB and replicated three times; the master's namespace mutations go to a
   replicated operation log. *Why one master:* the paper says it vastly simplifies the design and
   allows global placement decisions. *Cost:* the master's memory and request rate cap the file count, which is exactly what
   Colossus later fixed. Module: [`blob_storage`](../blob_storage/) section 16 (GFS and Colossus).
2. **Bigtable stores data as an LSM-tree.** Writes go to a commit log and an in-memory memtable;
   full memtables become immutable SSTables; minor and major compactions merge them. One commit
   log per tablet server (not per tablet) keeps group commit effective, at the price of a more
   complex recovery that sorts the shared log by tablet. Module:
   [`storage_engines/lsm.py`](../storage_engines/lsm.py) (`LSMTree`, the WAL and compaction).
3. **Range partitioning by row key.** Tablets are contiguous row ranges of roughly 100-200 MB that
   split automatically. The row key *is* the physical layout: reversing hostnames
   (`com.cnn.www`) puts pages of one site together for scans. *Cost:* sequential keys
   (timestamps) create a hot tablet. Module:
   [`partitioning/rebalance.py`](../partitioning/rebalance.py) (`RangePartitioner`, `hot_spot_share`).
4. **Delegate coordination to Chubby.** Chubby (five replicas, Paxos) holds the master lock, the
   root of the three-level tablet location hierarchy, and tablet-server liveness. The Bigtable
   master assigns tablets but is not on the read/write path, so its failure does not stop
   traffic. Module: [`consensus/lock.py`](../consensus/lock.py) and the Chubby case study in
   [`consensus`](../consensus/) section 16.
5. **Bloom filters to make reads cheap.** A read may touch every SSTable of a tablet; a
   per-SSTable Bloom filter skips files that cannot contain the row/column. Modules:
   [`storage_engines/bloom.py`](../storage_engines/bloom.py),
   [`probabilistic/bloom.py`](../probabilistic/bloom.py).
6. **Single-row transactions only**, to keep tablets independent. Applications later built
   Megastore and Percolator on top, and Google eventually built Spanner (section 2).

**What went wrong / how it evolved.** In the 2009 ACM Queue interview *GFS: Evolution on
Fast-forward*, Sean Quinlan describes the single master becoming a bottleneck as file counts grew
and latency-sensitive applications arrived. Colossus replaced it with horizontally scalable
**curators** that keep metadata in Bigtable, "D" file servers that clients talk to directly, and
**custodians** for background durability work. Bigtable's data model lives on in HBase,
Cassandra (Dynamo's ring plus Bigtable's model) and Cloud Bigtable.

**What to steal for interviews.**

- In [`16-metrics-monitoring`](../interviews/16-metrics-monitoring.md), design the row key
  (`metric#tags#reversed_time_bucket`) explicitly and explain the hot-tablet risk of a pure
  timestamp prefix.
- In [`09-web-crawler`](../interviews/09-web-crawler.md) and
  [`22-search-engine`](../interviews/22-search-engine.md), the "webtable" keyed by reversed URL is
  the reference design.
- Whenever you draw a metadata service, say "control plane off the data path, like the GFS
  master", then say what happens when it is the bottleneck.

**Sources.** *The Google File System*, Ghemawat, Gobioff, Leung, SOSP 2003. *Bigtable: A
Distributed Storage System for Structured Data*, Chang et al., OSDI 2006. *GFS: Evolution on
Fast-forward*, McKusick and Quinlan, ACM Queue 2009. *A peek behind Colossus, Google's file
system*, Google Cloud blog, 2021
(<https://cloud.google.com/blog/products/storage-data-transfer/a-peek-behind-colossus-googles-file-system>).

---

## 4. Meta Memcache and TAO: a cache in front of MySQL that became a graph store

**Scale.** Memcache (NSDI 2013): over a billion requests per second, trillions of items, serving
over a billion users. TAO (USENIX ATC 2013): a billion reads and millions of writes per second on
thousands of machines and many petabytes, with a 96.4% read hit rate.

**Architecture.**

```mermaid
flowchart LR
    WEB["Web servers<br/>PHP"] --> MCR["mcrouter<br/>routing proxy"]
    MCR --> FC["Front-end cluster memcached<br/>consistent hashing"]
    MCR --> RP["Regional pool<br/>shared rarely-used keys"]
    MCR -.->|on timeout| GUT["Gutter pool<br/>about 1 percent of servers"]
    WEB --> TF["TAO follower tier"]
    TF --> TL["TAO leader tier<br/>one cache coordinator per shard"]
    TL --> DBM["MySQL shard<br/>master region"]
    DBM -->|async replication| DBR["MySQL replica<br/>other region"]
    DBM --> SQ["McSqueal<br/>tails the commit log"]
    SQ -->|batched deletes| MCR
```

**Key design decisions.**

1. **Look-aside, delete-on-write, plus leases.** Writers update MySQL and then *delete* the key;
   readers fill on a miss. A **lease** token issued on a miss makes a late, stale `set` fail, and
   issuing at most one token per key every 10 s turns a thundering herd into one fill plus short
   waits. *Rejected:* update-on-write, which races. Modules:
   [`caching/races.py`](../caching/races.py) (enumerates the stale-set interleavings) and
   [`caching/stampede.py`](../caching/stampede.py).
2. **Invalidate from the database's commit log, not from application code.** SQL statements carry
   the keys to invalidate; McSqueal tails the MySQL commit log and broadcasts batched deletes
   through mcrouter, so invalidations are reliable and replayable after a crash. Module:
   [`messaging/outbox.py`](../messaging/outbox.py) (`CdcRelay` is the same idea).
3. **A gutter pool instead of rehashing on failure.** When a memcached server stops answering,
   clients retry on a small gutter pool (about 1% of a cluster) with short TTLs. Rehashing would
   move hot keys onto healthy servers and could cascade. Module:
   [`caching/hot_keys.py`](../caching/hot_keys.py) and [`reliability`](../reliability/).
4. **One master region for writes, remote markers for read-your-writes.** Replica regions serve
   reads from local MySQL replicas; a user who just wrote gets a remote marker that sends their
   reads to the master region until replication catches up. Module:
   [`replication/leader_follower.py`](../replication/leader_follower.py) (`read_your_writes`).
5. **TAO: move the cache logic into the cache.** A fixed API of **objects** and **associations**
   (typed, time-ordered edges) lets the cache update lists on write instead of invalidating them.
   Each region has a **leader tier** (one cache coordinator per database shard, so concurrent
   writes are serialized and the database is protected from herds) and many **follower tiers**.
   The master leader returns a changeset after a write, giving read-after-write consistency
   within a tier. Each object id embeds its shard id, so shards move as units. Modules:
   [`caching`](../caching/) section 13 and [`partitioning/ids.py`](../partitioning/ids.py).

**What went wrong / how it evolved.** On 23 September 2010 a configuration value that clients
interpreted as invalid sent every client to the database to "fix" it, and database errors were in
turn read as invalid values: a feedback loop that took the site down for about 2.5 hours
([`caching`](../caching/) section 13). Later work added read-atomic transactions on top of TAO
(RAMP-TAO, VLDB 2021), moved MySQL to the MyRocks LSM engine, and built **Polaris**, which
measures cache consistency from the outside: Meta reported in 2022 that TAO went from six nines to
ten nines of cache writes consistent within five minutes.

**What to steal for interviews.**

- In [`25-distributed-cache`](../interviews/25-distributed-cache.md), name the three races (stale
  set, thundering herd, failure cascade) and the three fixes (leases, rate-limited tokens, gutter).
- In [`05-news-feed`](../interviews/05-news-feed.md) and [`27-instagram`](../interviews/27-instagram.md),
  "invalidate from the binlog" beats "the service deletes the key after writing".
- Principal signal: *measure* cache consistency (Polaris) instead of asserting it.

**Sources.** *Scaling Memcache at Facebook*, Nishtala et al., NSDI 2013. *TAO: Facebook's
Distributed Data Store for the Social Graph*, Bronson et al., USENIX ATC 2013
(<https://www.usenix.org/conference/atc13/technical-sessions/presentation/bronson>). *RAMP-TAO:
Layering Atomic Transactions on Facebook's Online TAO Data Store*, Cheng et al., VLDB 2021.
*Cache made consistent*, Meta Engineering blog, 2022.

---

## 5. LinkedIn Kafka: the log as the company's data backbone

**Scale.** LinkedIn (2019): over 100 Kafka clusters, more than 4,000 brokers, 100,000+ topics,
7 million partitions and over **7 trillion messages per day**. By 2025 LinkedIn reported
32 trillion records and 17 PB per day across 400,000 topics and 150 clusters.

**Architecture.**

```mermaid
flowchart LR
    APP["Web and app servers<br/>activity events, logs, metrics"] --> P["Producers<br/>partition by key hash"]
    DB["Databases<br/>change capture"] --> P
    P --> LD["Partition leader<br/>append-only segment files"]
    LD -->|replicate| ISR1["Follower in ISR"]
    LD -->|replicate| ISR2["Follower in ISR"]
    CTRL["Controller<br/>ZooKeeper, later KRaft"] -.-> LD
    LD --> SP["Stream processors<br/>Samza, later others"]
    LD --> HD["Hadoop / data lake loads"]
    LD --> IDX["Search and graph indexers"]
    LD --> MM["Mirroring to aggregate clusters<br/>in other datacenters"]
```

**Key design decisions.**

1. **A log, not a queue.** Messages are appended to a partitioned, ordered, retained log;
   consumers *pull* and track their own offsets, so the broker keeps no per-message delivery state
   and replay is free. *Rejected:* traditional message brokers with per-message acknowledgements,
   which the 2011 paper found a poor fit for log-processing volumes. Module:
   [`messaging/log_broker.py`](../messaging/log_broker.py) (`PartitionLog`, offsets).
2. **Sequential disk plus the OS page cache, not an in-process cache.** Appends and sequential
   reads are fast even on spinning disks; the page cache serves tail reads, and `sendfile`
   zero-copy sends file bytes straight to the socket. Module:
   [`storage_engines`](../storage_engines/) (sequential vs random I/O in `disk.py`).
3. **The partition is the unit of order, parallelism and ownership.** Order holds only within a
   partition; a consumer group assigns each partition to one consumer. Module:
   [`messaging/consumer_group.py`](../messaging/consumer_group.py) (`sticky_assign`,
   `per_key_order_ok`).
4. **Replication with in-sync replicas (added in 0.8, 2013).** The leader tracks which followers
   are caught up; with `acks=all` and `min.insync.replicas=2`, an acknowledged write survives one
   failure. Allowing an out-of-sync replica to become leader ("unclean" election) trades data loss
   for availability. Module: `ReplicatedPartition` and `loss_table` in
   [`messaging/log_broker.py`](../messaging/log_broker.py).
5. **Metadata consensus moved inside Kafka.** ZooKeeper held cluster metadata until KRaft
   (KIP-500), a Raft-based metadata quorum; Kafka 4.0 (2025) removed ZooKeeper entirely. Module:
   [`consensus/raft.py`](../consensus/raft.py).

**What went wrong / how it evolved.** Jay Kreps' 2013 essay *The Log* reframed Kafka from log
aggregation to the integration backbone: every database change and event as a stream that many
systems materialize. Idempotent producers and transactions (0.11, 2017) gave exactly-once *within
Kafka*. At LinkedIn's scale the single controller and partition-centric design became limits; in
2025 LinkedIn announced **Northguard** (sharded, Raft-backed metadata; segments as the unit of
replication) and **Xinfra**, a virtual pub/sub layer whose topics span Kafka and Northguard, so
topics migrate by dual-writing with no client changes.

**What to steal for interviews.**

- [`15-distributed-message-queue`](../interviews/15-distributed-message-queue.md) is literally
  this design: partitions, ISR, offsets, retention, consumer groups.
- In [`18-ad-click-aggregator`](../interviews/18-ad-click-aggregator.md) and
  [`07-notification-system`](../interviews/07-notification-system.md), put a replayable log
  between ingestion and processing so a bug fix can reprocess history.
- Principal signal: the Northguard story. Put a *virtualization layer* between clients and the
  physical system before you need to migrate.

**Sources.** *Kafka: a Distributed Messaging System for Log Processing*, Kreps, Narkhede, Rao,
NetDB 2011. *The Log: What every software engineer should know about real-time data's unifying
abstraction*, Jay Kreps, LinkedIn Engineering, 2013. *How LinkedIn customizes Apache Kafka for 7
trillion messages per day*, LinkedIn Engineering, 2019. *Introducing Northguard and Xinfra:
scalable log storage at LinkedIn*, LinkedIn Engineering, 2025. KIP-500, Apache Kafka.

---

## 6. Amazon S3: durability as a process, strong consistency as an upgrade

**Scale.** In 2023 S3 held over **280 trillion objects** and averaged over **100 million requests
per second**, on millions of hard drives (Andy Warfield, *Building and operating a pretty big
storage system called S3*). It is designed for eleven nines of annual object durability.

**Architecture.**

```mermaid
flowchart LR
    CL["Client"] --> FE["Front end<br/>DNS, load balancers, request routing"]
    FE --> IDX["Index / metadata subsystem<br/>key to object metadata"]
    IDX --> CACHE["Metadata cache"]
    W["Witness<br/>notified on every write"] -.->|read barrier| CACHE
    FE --> SN1["Storage node<br/>ShardStore"]
    FE --> SN2["Storage node<br/>ShardStore"]
    FE --> SN3["Storage node<br/>ShardStore"]
    SN1 --- EC["Erasure-coded shards<br/>spread over drives and AZs"]
    BG["Background fleets<br/>scrub, repair, rebalance heat"] -.-> SN2
```

**Key design decisions.**

1. **Separate the index from the bytes.** Object metadata lives in an index subsystem on the path
   of every GET, PUT, LIST and HEAD; object data lives on storage nodes. Each scales and fails
   independently. Module: [`blob_storage/object_store.py`](../blob_storage/object_store.py).
2. **Erasure coding, not triple replication.** Objects are split into data and parity shards on
   different drives and Availability Zones, so any subset large enough rebuilds the object at a
   fraction of 3x storage. Durability then depends on how fast repair runs relative to drive
   failures. Modules: [`blob_storage/reed_solomon.py`](../blob_storage/reed_solomon.py) and
   [`blob_storage/durability.py`](../blob_storage/durability.py) (`mttdl`, `nines`).
3. **Strong consistency added without losing availability (December 2020).** Eventual consistency
   came from the metadata cache: a write could flow through one part of the cache while a read hit
   another. S3 added a **witness** that is notified of every object change and acts as a read
   barrier: the cache serves a value only if the witness says it is not stale. *Rejected:* removing
   the cache. Modules: [`caching`](../caching/) and [`consensus/linearizability.py`](../consensus/linearizability.py).
4. **ShardStore: a new storage node, verified with lightweight formal methods.** ShardStore (Rust)
   uses an LSM-tree that maps shard ids to chunk pointers, with data stored in on-disk extents
   outside the tree (as in WiscKey) to cut write amplification. The team checks it against
   executable reference models with property-based tests and model checking, run continuously.
   Module:
   [`storage_engines/lsm.py`](../storage_engines/lsm.py).
5. **Aggregate many workloads so their bursts cancel.** Spreading each customer's data over very
   many drives turns one customer's burst into a little load on many spindles ("heat
   management"). Module: [`reliability/shuffle_sharding.py`](../reliability/shuffle_sharding.py).

**What went wrong / how it evolved.** On 28 February 2017 a mistyped command in a playbook removed
more servers than intended from the us-east-1 index and placement subsystems; restarting them took
hours, and many services that depended on S3 failed with it. AWS added safeguards so tools cannot
remove capacity below a floor, and accelerated partitioning the index into smaller cells (see
[`blob_storage`](../blob_storage/) section 16). Later additions: strong consistency (2020), S3
Express One Zone for single-AZ, low-latency access (2023), and conditional writes (2024).

**What to steal for interviews.**

- In [`11-file-sync`](../interviews/11-file-sync.md), [`10-video-streaming`](../interviews/10-video-streaming.md)
  and [`27-instagram`](../interviews/27-instagram.md), split "metadata DB" from "blob store" and
  show the erasure-coding storage math.
- When asked "how do you add strong consistency to a cached system?", the witness/read-barrier
  answer shows you know consistency is a property of the *cache protocol*.
- Principal signal: durability is a continuously running process (scrub, repair, audits), not a
  replication factor.

**Sources.** *Building and operating a pretty big storage system called S3*, Andy Warfield, All
Things Distributed, 2023. *Diving Deep on S3 Consistency*, Werner Vogels, All Things Distributed,
2021 (<https://www.allthingsdistributed.com/2021/04/s3-strong-consistency.html>). *Using
Lightweight Formal Methods to Validate a Key-Value Storage Node in Amazon S3*, Bornholt et al.,
SOSP 2021. *Summary of the Amazon S3 Service Disruption in the Northern Virginia (US-EAST-1)
Region*, AWS, 2017.

---

## 7. Netflix streaming: control plane in the cloud, bytes inside the ISP

**Scale.** More than 300 million paid memberships (end of 2024). The move of the streaming service
to AWS took seven years and was completed in January 2016. Open Connect partners with over a
thousand ISPs. EVCache served on the order of 30 million requests per second at peak (2016).

**Architecture.**

```mermaid
flowchart LR
    DEV["Device app"] --> ZUUL["Zuul edge gateway<br/>AWS, several regions"]
    ZUUL --> API["API layer"]
    API --> PB["Playback services<br/>auth, licensing, file selection"]
    API --> PERS["Personalization services"]
    PERS --> EVC["EVCache<br/>memcached, copy per AZ"]
    PERS --> CASS["Cassandra"]
    PB --> STEER["Steering service<br/>picks OCAs, returns URLs"]
    STEER --> CCS["Cache control service<br/>OCA health and file lists"]
    DEV -->|video bytes over HTTPS| OCA1["Open Connect Appliance<br/>embedded in ISP"]
    DEV -.->|fallback| OCA2["OCA at internet exchange"]
    OCA1 -.->|reports| CCS
    FILL["Off-peak fill<br/>from origin and peer OCAs"] -.-> OCA1
    ZUUL --> KS["Keystone<br/>Kafka event pipeline"]
```

**Key design decisions.**

1. **Separate control plane (AWS) from data plane (Open Connect).** Everything except serving video
   bytes runs in AWS; the bytes come from Netflix's own appliances inside ISP networks and at
   exchange points. The steering service hands the device URLs of the best OCAs given file
   availability, health and network. *Why:* video is the overwhelming share of bytes and demand
   is predictable, so content is **pushed** to OCAs during off-peak fill windows instead of pulled
   on a miss. Module: [`networking/cdn.py`](../networking/cdn.py) and the Open Connect case
   study in [`networking`](../networking/) section 17.
2. **Every call has a fallback.** Timeouts, circuit breakers and bulkheads (Hystrix, now in
   maintenance mode in favour of adaptive concurrency limits) with degraded responses, such as an
   unpersonalized row instead of an error. Module:
   [`reliability/resilience.py`](../reliability/resilience.py) (`CircuitBreaker`, `Bulkhead`).
3. **Test failure in production.** Chaos Monkey (2011) kills instances; Chaos Kong exercises the
   evacuation of a whole AWS region for active-active multi-region operation. Module:
   [`architecture/regions.py`](../architecture/regions.py).
4. **Replicated caches close to the caller.** EVCache keeps a copy in each AZ, so reads stay local,
   and replicates writes across regions asynchronously. Module: [`caching`](../caching/)
   section 13 (EVCache case study).

**What went wrong / how it evolved.** A major database corruption in August 2008 stopped DVD
shipments for three days and started the move to AWS, done as a cloud-native rebuild rather than a
lift-and-shift. The AWS Elastic Load Balancing outage in
us-east-1 on Christmas Eve 2012 disrupted streaming and pushed Netflix toward active-active
operation across regions. Zuul was rewritten from blocking to asynchronous, non-blocking I/O on
Netty (Zuul 2, 2016), which also enabled persistent push connections to devices.

**What to steal for interviews.**

- In [`10-video-streaming`](../interviews/10-video-streaming.md), draw the control plane
  (playback, steering) and data plane (CDN) separately and say "push popular content off-peak".
- In [`24-llm-serving-platform`](../interviews/24-llm-serving-platform.md), steal "every
  dependency has a fallback" and "rehearse a region evacuation".
- Principal signal: the CDN is a *business* decision (ISP partnerships) as much as a technical one.

**Sources.** *Completing the Netflix Cloud Migration*, Netflix, 2016. *Open Connect Overview*,
Netflix (<https://openconnect.netflix.com/Open-Connect-Overview.pdf>). *The Netflix Simian Army*,
Netflix Tech Blog, 2011. *Active-Active for Multi-Regional Resiliency*, Netflix Tech Blog, 2013.
*Caching for a Global Netflix*, Netflix Tech Blog, 2016. *Zuul 2: The
Netflix Journey to Asynchronous, Non-Blocking Systems*, Netflix Tech Blog, 2016.

---

## 8. Twitter home timeline (2013): fan-out on write, except for celebrities

**Scale (2013, Raffi Krikorian, *Timelines at Scale*).** 150 million active users, about 300,000
timeline reads per second against about 6,000 write requests per second, and 400 million tweets a
day (about 5,000 per second on average, over 12,000 during big events). Fan-out reached a million
followers in about 3.5 s at the median; for the largest accounts it could take up to five minutes.

**Architecture.**

```mermaid
flowchart LR
    W["Tweet via write API"] --> FO["Fan-out service"]
    FO --> SG["Social graph service<br/>Flock: followers"]
    FO -->|insert tweet id into each follower list| RC["Redis timeline cluster<br/>800 entries per user, 3 copies"]
    W --> TS["Tweet store<br/>MySQL"]
    W --> EB["Search index<br/>one shard per tweet"]
    R["Home timeline read"] --> TLS["Timeline service"]
    TLS --> RC
    TLS -->|hydrate ids| TP["Tweet and user services<br/>memcache"]
    TP --> TS
    TLS -.->|at read time| CEL["Merge in tweets from<br/>very high-follower accounts"]
```

**Key design decisions.**

1. **Precompute timelines on write.** Reads outnumber writes about 50:1, so a tweet is written into
   each follower's in-memory list at post time and a read is one lookup. *Rejected:* pull on read
   (merge every followee's tweets per request), which would make the 300k/s path the expensive
   one. Module: [`caching`](../caching/) and [`messaging`](../messaging/).
2. **Store ids, not tweets, and only for active users.** Each entry is a tweet id, author id and a
   few flag bits; a timeline holds at most 800 entries; only users active in roughly the last 30
   days are kept in RAM; others are rebuilt from disk on demand. Module:
   [`estimation`](../estimation/) (the RAM arithmetic decides the 800).
3. **Three copies of each timeline.** Machines fail daily at this scale; with three copies, the
   timeline service reads whichever copy answers first, and a failure does not trigger mass
   reconstruction. Module: [`replication`](../replication/).
4. **Time-sortable ids.** Snowflake ids are roughly ordered by time, so merging and paging are
   integer comparisons. Module: [`partitioning/ids.py`](../partitioning/ids.py) (`Snowflake`).
5. **Hybrid for celebrities.** Accounts with tens of millions of followers caused minutes of
   fan-out and visible races (replies arriving before the original). The talk describes the
   direction: stop fanning out the highest-follower accounts and merge their tweets in at read
   time. (Search is the inverse: write one shard, scatter-gather on read.)

**What went wrong / how it evolved.** The "Fail Whale" era of the Ruby on Rails monolith led to a
move to JVM services and the Finagle RPC stack (see [`principal`](../principal/) section 17 and
[`networking`](../networking/) section 17). The chronological timeline later became ranked: in
2023 Twitter published its recommendation pipeline, which ranks about 1,500 candidate tweets per
request; the resulting timeline averaged about half in-network and half out-of-network tweets.

**What to steal for interviews.**

- [`05-news-feed`](../interviews/05-news-feed.md): do the read/write ratio math out loud, choose
  fan-out on write, then volunteer the celebrity hybrid before you are asked.
- [`22-search-engine`](../interviews/22-search-engine.md): contrast it with the search index's
  write-once, read-everywhere design.
- [`04-unique-id-generator`](../interviews/04-unique-id-generator.md): explain why sortable ids
  make timeline merges cheap.

**Sources.** *Timelines at Scale*, Raffi Krikorian, Twitter (talk published on InfoQ, 2013);
summary *The Architecture Twitter Uses to Deal with 150M Active Users, 300K QPS, a
22 MB/S Firehose, and Send Tweets in Under 5 Seconds*, High Scalability, 2013. *Twitter's
Recommendation Algorithm*, Twitter Engineering blog, 2023.

---

## 9. Uber: geo-sharded real-time dispatch on boring storage, with hundreds of domains

**Scale.** In 2020 Uber classified about **2,200 critical microservices** into 70 domains. Docstore
(2021) served tens of millions of queries per second with 99.99%+ availability and stored tens of
petabytes. Its integrated cache served over 40 million reads per second (2024), and over 150
million by 2025.

**Architecture.**

```mermaid
flowchart LR
    RA["Rider and driver apps"] --> EDGE["Edge gateway"]
    EDGE --> DG["Domain gateways<br/>DOMA"]
    RA -->|location every few seconds| LOC["Location updates<br/>supply service"]
    LOC --> GEO["Geospatial index<br/>workers own geo cells"]
    DG --> DISP["Dispatch and matching<br/>ringpop hash ring"]
    DISP --> GEO
    DG --> WF["Cadence workflows<br/>durable multi-step processes"]
    DG --> QE["Docstore query engine<br/>with CacheFront Redis"]
    QE --> PART["Docstore partitions<br/>MySQL, Raft group of 3-5 nodes"]
    PART --> FLUX["Flux CDC<br/>tails binlog"]
    FLUX -.->|invalidate or fill| QE
```

**Key design decisions.**

1. **Application-level sharding of stateful services with ringpop.** Ringpop (2015) embeds SWIM
   gossip membership and a consistent hash ring in each service instance, so a request is
   forwarded to the instance that owns its key, such as a geographic cell. *Rejected:* stateless
   services that re-read real-time state from a database on every request. Modules:
   [`partitioning/hashing.py`](../partitioning/hashing.py) (`HashRing`) and
   [`search_geo/driver_index.py`](../search_geo/driver_index.py).
2. **Geographic cells as the shard key and the unit of the marketplace.** Supply and demand are
   indexed by cell, first with Google's S2 cells and later with H3, Uber's open-sourced hexagonal
   grid (2018), in which every neighbouring cell is the same distance away. Module:
   [`search_geo`](../search_geo/) section 16 (H3 case study).
3. **Build on MySQL rather than adopt a new database.** Schemaless (2014-2016) stored trips as
   append-only, versioned cells on sharded MySQL; Docstore added tables and per-partition strict
   serializability by replicating MySQL transactions with Raft in 3-5 node partitions. Modules:
   [`consensus/raft.py`](../consensus/raft.py); Uber's 2016 Postgres-to-MySQL move is a case
   study in [`databases`](../databases/) and [`storage_engines`](../storage_engines/).
4. **Put the cache inside the database's query layer.** CacheFront serves reads from Redis and
   keeps it fresh from the binlog through Flux (CDC); it deduplicates fills against invalidations
   by row timestamp, so a slow fill cannot overwrite a newer value. Module:
   [`caching/races.py`](../caching/races.py) (the race a version check removes).
5. **Domains, layers, gateways (DOMA) and durable workflows.** Services are grouped into domains
   behind one gateway each, in layers that restrict dependency direction; long multi-step
   processes run on Cadence (open-sourced 2017), which persists workflow state. Modules:
   [`architecture/service_graph.py`](../architecture/service_graph.py),
   [`architecture/saga.py`](../architecture/saga.py), [`architecture`](../architecture/) sections 7 and 16.

**What went wrong / how it evolved.** A Python monolith split into thousands of microservices,
tangled enough that DOMA was needed (2020). Trip storage moved from PostgreSQL to Schemaless
(2014), which evolved into Docstore. CacheFront's first version was consistent within seconds; a
2025 redesign has each write return the affected rows and commit timestamp so the query layer
invalidates immediately. Cadence's creators forked it as Temporal in 2019.

**What to steal for interviews.**

- [`12-ride-hailing`](../interviews/12-ride-hailing.md) and [`13-proximity-service`](../interviews/13-proximity-service.md):
  shard driver locations by cell, keep them in memory, accept that location data is ephemeral.
- [`19-job-scheduler`](../interviews/19-job-scheduler.md): "use a durable workflow engine" is a
  better answer than "a queue plus retries".
- Principal signal: the cache-in-the-database layer shows how to offer caching as a *platform*
  with one correct invalidation path instead of one per team.

**Sources.** *Scaling Uber's Real-time Market Platform*, Matt Ranney, QCon London 2015. Uber
Engineering blog: *Ringpop* (2015-2016); *Designing Schemaless, Uber
Engineering's Scalable Datastore Using MySQL* (2016); *Why Uber Engineering Switched from Postgres
to MySQL* (2016); *H3: Uber's Hexagonal Hierarchical Spatial Index* (2018); *Introducing
Domain-Oriented Microservice Architecture* (2020); *Evolving Schemaless into a Distributed SQL
Database* (2021); *How Uber Serves Over 40 Million Reads Per Second from Online Storage Using an
Integrated Cache* (2024) and its 150-million follow-up (2025).

---

## 10. Discord messages: bounded partitions, coalesced reads and two database migrations

**Scale.** MongoDB hit 100 million stored messages around November 2015. In 2017, 12 Cassandra
nodes stored billions of messages (over 120 million new messages a day). By early 2022 the cluster
had 177 nodes and trillions of messages; it moved to 72 ScyllaDB nodes in May 2022.

**Architecture.**

```mermaid
flowchart LR
    CL["Clients"] --> GW["Gateway<br/>Elixir, WebSocket sessions"]
    CL --> API["API monolith"]
    API -->|routing key = channel_id| DS1["Data service instance<br/>Rust, gRPC"]
    API -->|routing key = channel_id| DS2["Data service instance"]
    DS1 --> CO["Request coalescing<br/>one DB query per hot row"]
    CO --> SC["ScyllaDB cluster<br/>key: channel_id + bucket<br/>RF 3"]
    DS2 --> SC
    API -->|fan-out events| GW
```

**Key design decisions.**

1. **Partition key `(channel_id, bucket)` with Snowflake message ids.** All reads are "recent
   messages in a channel", so `channel_id` partitions and the time-sortable `message_id` clusters
   (descending). A bucket is a fixed time window (about 10 days in 2017), sized so the largest
   channels stay under about 100 MB per partition. Modules:
   [`partitioning`](../partitioning/) section 14 and [`partitioning/ids.py`](../partitioning/ids.py).
2. **Cassandra over MongoDB (described in 2017).** Data and indexes no longer fit in RAM; a write-heavy,
   linearly scalable LSM store with no single master fitted the workload. *Cost:* eventual
   consistency. Every write is an upsert with last-write-wins per column, so a concurrent edit
   and delete left rows with only the key and the text. Discord detects and deletes these on read.
   Module: [`replication/clocks.py`](../replication/clocks.py) (`lww_lost_writes`).
3. **Data services that coalesce reads.** Rust services with one gRPC endpoint per query and no
   business logic: if many users request the same row at once, only the first triggers a database
   query and the rest subscribe to its result. Consistent-hash routing by channel sends all
   requests for a channel to the same instance, which makes coalescing effective. Modules:
   [`caching/stampede.py`](../caching/stampede.py) and [`partitioning/hotkeys.py`](../partitioning/hotkeys.py).
4. **ScyllaDB plus a "super-disk" storage topology.** ScyllaDB (C++, a shard per core, no JVM
   garbage collection) on local SSDs, mirrored by RAID to a persistent network disk. Results:
   p99 historical reads went from 40-125 ms to 15 ms, inserts from 5-70 ms to 5 ms, nodes from
   177 to 72 (9 TB each, against about 4 TB before). Module: [`storage_engines`](../storage_engines/)
   section 14.
5. **A migration built from the team's own library.** Dual-write new data; backfill history with
   a Rust migrator that reads token ranges, checkpoints them in SQLite and writes up to 3.2
   million messages per second (estimate: nine days, against three months for the off-the-shelf
   Spark migrator); validate by sending a small share of reads to both databases and comparing
   results. Module: [`architecture/migration.py`](../architecture/migration.py) (`shadow_read`).

**What went wrong / how it evolved.** About six months after the 2017 launch, a public server
whose messages had been deleted left millions of tombstones in one partition; reading it caused
constant 10-second garbage-collection pauses. Fixes: tombstone lifetime cut from 10 to 2 days
(repairs ran nightly) and query code that skips empty buckets. At 177 nodes, hot partitions caused
cascading latency and on-call toil, prompting the 2022 migration. That migration then stuck at
99.9999% because the last token ranges held huge, never-compacted tombstone ranges; compacting
them finished the job.

**What to steal for interviews.**

- [`06-chat-system`](../interviews/06-chat-system.md): use this exact message schema and explain
  why buckets bound partition size.
- [`25-distributed-cache`](../interviews/25-distributed-cache.md): request coalescing plus
  key-affinity routing is a hot-key defence that needs no cache at all.
- Principal signal: deletes are writes in an LSM store; ask about delete patterns.

**Sources.** *How Discord Stores Billions of Messages*, Discord, 2017. *How Discord Stores
Trillions of Messages*, Discord, 2023 (<https://discord.com/blog/how-discord-stores-trillions-of-messages>).
*How Discord Scaled Elixir to 5,000,000 Concurrent Users*, Discord, 2017.

---

## 11. WhatsApp: a billion users on Erlang, FreeBSD and a tiny team

**Scale.** In January 2012 one FreeBSD server held over **2 million TCP connections**. In March 2014
(Rick Reed, Erlang Factory): 465 million monthly users, 19 billion messages in and 40 billion out
per day, 147 million concurrent connections, peaks of 342,000 messages in and 712,000 out per
second, on about 550 servers (about 150 chat servers at about 1 million phones each, about 250
multimedia servers), with a server team of about 10 Erlang engineers.

**Architecture.**

```mermaid
flowchart LR
    PH["Phones<br/>persistent connection"] --> CHAT["Chat servers<br/>Erlang, about 1M connections each"]
    CHAT --> OFF["Offline storage<br/>per-user mailboxes"]
    CHAT --> SVC["Partitioned services<br/>account, profile, push, group"]
    SVC --> MN["Mnesia<br/>fragmented tables, async replication"]
    PH --> MMS["Multimedia servers<br/>upload and download"]
    CHAT -->|wandist| DC2["Cluster in another datacenter"]
    PUSH["Push notifications"] -.-> PH
    SVC --> PUSH
```

**Key design decisions.**

1. **Erlang on tuned FreeBSD.** Lightweight processes and supervision suit millions of mostly idle,
   long-lived connections; the team patched BEAM and tuned FreeBSD for large network and RAM
   configurations. Module: [`networking/ws_fanout.py`](../networking/ws_fanout.py)
   (`servers_needed`).
2. **Store-and-forward, with the server as a transit point.** Messages for offline users wait in
   a mailbox until delivered; most are picked up quickly, so a write-back cache with a variable
   sync delay in front of offline storage absorbs load spikes. Module: [`caching`](../caching/).
3. **Partition everything, avoid coordination.** Services run as 2-32 partitions, usually as
   primary/secondary pairs; Mnesia tables are fragmented by hash so each record is read and
   written on one node, using `async_dirty` operations rather than transactions. Modules:
   [`partitioning`](../partitioning/) and [`replication`](../replication/).
4. **Decouple and watch the queues.** Asynchronous casts, calls only with timeouts, separate read
   and write queues to avoid head-of-line blocking; alert on Erlang message-queue backlog (usually
   at 500,000). Modules: [`reliability`](../reliability/) and [`observability`](../observability/).
5. **End-to-end encryption by default (completed April 2016).** The Signal Protocol encrypts
   messages, groups, media and calls, while client-server transport uses Noise Pipes. The server
   routes ciphertext it cannot read, which rules out server-side search and content features.
   Module: [`networking`](../networking/).

**What went wrong / how it evolved.** The 22 February 2014 outage began with a back-end router
glitch that caused a mass node disconnect and reconnect; the cluster entered a novel unstable state
that could not be stabilized, and the team did a full stop and restart for the first time in
years, then patched the overly coupled group-membership layer (`pg2`). This is a textbook
metastable failure: [`reliability/metastable.py`](../reliability/metastable.py). Facebook
acquired WhatsApp in 2014; WhatsApp passed 2 billion users in 2020, and multi-device support
(2021) gave each device its own identity keys, so senders encrypt once per device.

**What to steal for interviews.**

- [`06-chat-system`](../interviews/06-chat-system.md): connection servers, a session registry,
  per-user mailboxes and delivery acknowledgements, with the connection math (1M per box).
- [`07-notification-system`](../interviews/07-notification-system.md): push only for offline
  devices; online devices get the message over the open connection.
- Principal signal: a small team can run planet scale on boring, deeply understood technology.

**Sources.** *1 million is so 2011*, WhatsApp blog, 2012. *That's 'Billion' with a 'B': Scaling to
the Next Level at WhatsApp*, Rick Reed, Erlang Factory SF 2014 (slides in the author's GitHub
repository `reedr/reedr`). *WhatsApp Encryption Overview* (technical white paper), WhatsApp, 2016.
*How WhatsApp enables multi-device capability*, Meta Engineering, 2021.

---

## 12. Slack: a stateful real-time tier over a sharded MySQL source of truth

**Scale.** Vitess served 99% of Slack's MySQL traffic by late 2020: 2.3 million queries per second
at peak (2M reads, 300K writes), median 2 ms, p99 11 ms. Each channel server held about 16 million
channels at peak (2023). Slack's SLA is 99.99%, under an hour of downtime per year.

**Architecture.**

```mermaid
flowchart LR
    CL["Slack client"] -->|WebSocket| EDGE["Edge region<br/>Envoy + gateway servers"]
    CL -->|HTTP API: send message| WEB["Webapp backend"]
    WEB --> VT["Vitess<br/>sharded MySQL"]
    WEB --> AS["Admin servers<br/>stateless"]
    AS -->|hash of channel id| CS["Channel servers<br/>stateful, in-memory"]
    EDGE -->|subscribe to channels| CS
    CS -->|fan out| EDGE
    CHARM["CHARM<br/>hash-ring manager"] -.-> CS
    CON["Consul<br/>ring config"] -.-> CHARM
    EDGE --> PS["Presence servers"]
    WEB --> JQ["Job queue<br/>Kafka in front of Redis"]
```

**Key design decisions.**

1. **Persist through the webapp, fan out through a separate real-time tier.** A message is
   written via the API to MySQL, then pushed through admin servers to the channel server that owns
   the channel, which sends it to every gateway server with a subscribed user. The database stays
   the source of truth, so losing a channel server costs seconds of delay, not messages. Module:
   [`networking/ws_fanout.py`](../networking/ws_fanout.py) and the Slack case study in
   [`networking`](../networking/) section 17.
2. **Consistent hashing of channels onto channel servers.** CHARM replaces an unhealthy channel
   server in under 20 seconds, and only the channels on that host see delayed delivery. Module:
   [`partitioning/hashing.py`](../partitioning/hashing.py) (`HashRing`, `fraction_moved`).
3. **From workspace shards to Vitess.** Originally all of a workspace's data lived on one MySQL
   shard, which broke for the largest customers and hot shards. Vitess (adopted from 2017) moves
   sharding into a routing layer, so tables can be sharded by other keys and keyspaces split
   online. Module: [`partitioning/resharding.py`](../partitioning/resharding.py).
4. **Cells by Availability Zone.** Each service talks only to services in its own AZ, so an AZ
   with a partial failure can be **drained** by reweighting edge Envoy clusters (1% steps,
   within minutes) without user-visible errors. *Rejected:* fully cross-AZ meshes, where a sick AZ
   degrades everything. Module: [`architecture/cells.py`](../architecture/cells.py) and
   [`architecture`](../architecture/) section 10.
5. **A durable buffer in front of the job queue.** After the Redis-based job queue could not drain
   during an incident, Slack put Kafka in front of Redis so enqueues are durable and Redis
   receives a controlled rate. Module: [`messaging/work_queue.py`](../messaging/work_queue.py)
   and the case study in [`messaging`](../messaging/) section 18.

**What went wrong / how it evolved.** A network fault between Availability Zones on 30 June 2021
degraded Slack even though only one AZ was involved; that incident started the move to AZ cells,
completed for critical services over about 18 months. The 4 January 2021 outage (the first
working day after the holidays) involved AWS network capacity scaling too slowly for Slack's
traffic surge, then autoscaling that made things worse (see `postmortems.md` in this folder). The
Vitess migration took three years (2017-2020), including a single table that carried 20% of
query load.

**What to steal for interviews.**

- [`06-chat-system`](../interviews/06-chat-system.md): draw gateway servers (connections) and
  channel servers (fan-out) as separate tiers with a hash ring between them.
- [`07-notification-system`](../interviews/07-notification-system.md): persist first, then fan
  out; the fan-out tier is a cache of "who is listening".
- Principal signal: AZ drains as a routine operational lever, not a disaster-recovery plan.

**Sources.** *Scaling Datastores at Slack with Vitess*, Slack Engineering, 2020
(<https://slack.engineering/scaling-datastores-at-slack-with-vitess/>). *Real-time Messaging*,
Slack Engineering, 2023 (<https://slack.engineering/real-time-messaging/>). *Slack's Migration to a
Cellular Architecture*, Slack Engineering, 2023. *Scaling Slack's Job Queue*, Slack Engineering,
2020. *Slack's Outage on January 4th 2021*, Slack Engineering, 2021.

---

## 13. Stripe: correctness-first APIs over an elastic document database and an immutable ledger

**Scale.** In 2023 Stripe processed **1 trillion dollars** in total payment volume with 99.999%
uptime. DocDB, its database service built on MongoDB Community, serves over 5 million queries per
second over petabytes in 5,000+ collections on 2,000+ shards (2024). Ledger ingests about 5 billion
events per day.

**Architecture.**

```mermaid
flowchart LR
    M["Merchant client<br/>retries with backoff"] -->|Idempotency-Key, Stripe-Version| API["API servers"]
    API --> IK["Idempotency store<br/>first result per key"]
    API --> VER["Version layer<br/>transforms responses for older versions"]
    API --> SVC["Product services"]
    SVC --> PX["DocDB proxy<br/>routes by chunk"]
    PX --> SH["DocDB shards<br/>MongoDB replica sets"]
    PX -.-> CM["Chunk metadata service"]
    SH --> CDC["Oplog CDC<br/>Kafka and S3"]
    CDC --> DMP["Data Movement Platform<br/>split, merge, bin-pack shards"]
    SVC --> LED["Ledger<br/>immutable double-entry log"]
    LED --> DQ["Data quality checks<br/>clearing accounts net to zero"]
```

**Key design decisions.**

1. **Idempotency keys on every mutating request.** The client generates a key; the server stores
   the result of the first execution (status and body) and returns it for any retry with the same
   key; keys expire after at least 24 hours. Combined with exponential backoff and jitter, retries
   are safe on any network failure. *Rejected:* "just don't retry payments". Module:
   [`api_design/idempotency.py`](../api_design/idempotency.py) (`IdempotencyStore` vs the broken
   `CheckThenActStore`).
2. **Date-based API versions pinned per account.** An account is pinned to the version current at
   its first request; each backward-incompatible change is a small module that transforms a
   response back to the older shape. *Rejected:* big-bang `v1`/`v2` endpoints. Module:
   [`api_design/schema_evolution.py`](../api_design/schema_evolution.py) and [`api_design`](../api_design/)
   section 15.
3. **Online migrations in four phases.** Dual-write, switch reads (comparing old and new results),
   switch writes, delete the old path, with a bulk backfill in between. Module:
   [`architecture/migration.py`](../architecture/migration.py) and the Stripe case study in
   [`architecture`](../architecture/) section 16.
4. **A database service whose core feature is moving data.** DocDB's Data Movement Platform
   migrates chunks between shards with a bulk import, catch-up replication from the oplog (via
   Kafka and S3, not the source shard), a correctness check, and a short traffic switch. In 2023
   it bin-packed 1.5 PB from thousands of under-used databases, cutting the shard count by about
   three quarters. Module: [`partitioning/resharding.py`](../partitioning/resharding.py).
5. **An immutable double-entry ledger as the system of record for money movement.** Every balance
   is derived from immutable events; corrections are new events, never edits; data-quality checks
   flag money "stuck" in clearing accounts that should net to zero. Module:
   [`architecture/event_sourcing.py`](../architecture/event_sourcing.py).

**What went wrong / how it evolved.** Stripe scaled from a small number of large MongoDB shards
(tens of terabytes each) to thousands of smaller ones, which only worked once migrations were
online and invisible to product teams. Its public writing on rate limiters and load shedders (see
[`reliability`](../reliability/) section 16) and on idempotency are among the most widely cited
references for payment APIs.

**What to steal for interviews.**

- [`17-payment-system`](../interviews/17-payment-system.md): idempotency keys, a double-entry
  ledger, reconciliation, and "money is never updated in place".
- [`26-hotel-reservation`](../interviews/26-hotel-reservation.md): idempotent booking requests
  with the key stored in the same transaction as the reservation.
- Principal signal: API versioning and online migration are product features that let a platform
  evolve for a decade.

**Sources.** *Designing robust and predictable APIs with idempotency*, Brandur Leach, Stripe blog,
2017. *APIs as infrastructure: future-proofing Stripe with versioning*, Brandur Leach, Stripe blog,
2017. *Online migrations at scale*, Jacqueline Xu, Stripe blog, 2017. *Ledger: Stripe's system for
tracking and validating money movement*, Stripe, 2024. *How Stripe's document databases supported
99.999% uptime with zero-downtime data migrations*, Stripe, 2024. Stripe API reference,
*Idempotent requests*.

---

## 14. Figma multiplayer: one authoritative process per document, Postgres scaled in place

**Scale.** Figma's database traffic grew about 3x a year; the database stack grew almost 100x from
2020 to 2024, going from a single Postgres instance on AWS's largest instance type to a dozen
vertical partitions and then horizontally sharded tables. Multiplayer checkpoints each open file
every 30-60 s and journals changes about every 0.5 s.

**Architecture.**

```mermaid
flowchart LR
    ED["Editor in browser<br/>full document copy"] -->|WebSocket| MP["Multiplayer service<br/>one Rust process per open document"]
    MP -->|every 30-60 s| S3["Checkpoints in S3"]
    MP -->|about every 0.5 s| JR["Journal in DynamoDB<br/>sequence numbers"]
    MP -.->|conditional write| LOCK["Ownership lock<br/>lock UUID per file"]
    ED -->|HTTP| APP["Application servers"]
    APP --> DBP["DBProxy<br/>Go query router"]
    DBP --> TOPO["Topology service<br/>table to shard mapping"]
    DBP --> PGB["PgBouncer pools"]
    PGB --> PG["RDS Postgres<br/>vertical partitions, horizontal shards"]
```

**Key design decisions.**

1. **A central authoritative server, not OT and not peer-to-peer CRDTs.** Every edit flows through
   one server process per document; the server stores the last value received for each
   (object, property), which is a last-writer-wins register where the *server* defines the order,
   so no timestamps are needed. *Rejected:* operational transformation (more complex than the
   problem needed) and full CRDTs (overhead that a central server makes unnecessary). Module:
   [`replication/crdt.py`](../replication/crdt.py) (`LWWRegister`) and the Figma case study in
   [`replication`](../replication/) section 15.
2. **One process per document.** All editors of a file connect to the same process, so there is
   no cross-server coordination, and documents are processed in parallel, isolated from each other. Module:
   [`architecture/cells.py`](../architecture/cells.py) (blast radius).
3. **Checkpoint plus write-ahead journal.** The in-memory state is checkpointed to S3; a journal of
   sequence-numbered changes lets recovery replay everything after the last checkpoint. A DynamoDB
   ownership lock, which journal writes are conditional on, guarantees that only one process
   writes a file's journal: a fencing token in all but name. Modules:
   [`storage_engines/log_kv.py`](../storage_engines/log_kv.py) and
   [`consensus/lock.py`](../consensus/lock.py).
4. **Vertical partitioning before horizontal sharding.** First move groups of tables ("files",
   "organizations") to their own databases; shard horizontally only the tables that outgrow one
   instance (several TB, billions of rows, vacuum and IOPS limits). Module: the Figma case study
   in [`databases`](../databases/) section 13.
5. **Shard behind a proxy with a deliberately small SQL subset.** DBProxy parses and routes
   queries; **colos** (tables sharded on the same key) keep joins and transactions within a shard;
   **logical sharding** via views is rolled out and tested before the risky physical split.
   *Rejected:* moving to a NewSQL or NoSQL database on a tight timeline. Module:
   [`partitioning/secondary_index.py`](../partitioning/secondary_index.py) (why queries without
   the shard key fan out).

**What went wrong / how it evolved.** The original TypeScript multiplayer server could not keep up
with large documents; in 2018 Figma moved the performance-critical parts to Rust child processes,
one per document, with serialization over 10x faster. Checkpoint-only persistence risked losing up
to a minute of work in a crash, which led to the journal (2022). The first horizontally sharded
table took about nine months end to end.

**What to steal for interviews.**

- [`20-collaborative-editor`](../interviews/20-collaborative-editor.md): a server-ordered,
  per-property last-writer-wins design is simpler than OT and is a legitimate answer.
- [`06-chat-system`](../interviews/06-chat-system.md): "one process per room or document, routed
  by id" generalizes to chat rooms and game lobbies.
- Principal signal: scale the database you have (vertical split, then shard behind a proxy)
  before betting the company on a new one.

**Sources.** *How Figma's multiplayer technology works*, Evan Wallace, Figma blog, 2019
(<https://www.figma.com/blog/how-figmas-multiplayer-technology-works/>). *Rust in production at
Figma*, Figma blog, 2018. *Making multiplayer more reliable*, Figma blog, 2022. *The growing pains
of database architecture*, Figma blog, 2023. *How Figma's databases team lived to tell the scale*,
Figma blog, 2024.

---

## Patterns across architectures

Strip away the company names and the same six ideas carry most of the weight.

| Pattern | Where you saw it | Module that teaches it |
|---|---|---|
| **The log is the source of truth**; everything else is a materialized view | Kafka; DynamoDB WAL and log replicas; Spanner's Paxos logs; Bigtable commit log; McSqueal and Flux tailing binlogs; Stripe Ledger; Figma journal | [`messaging`](../messaging/), [`storage_engines`](../storage_engines/), [`architecture/event_sourcing.py`](../architecture/event_sourcing.py) |
| **Isolate by partition or cell**, so failures and load stay local | Paxos group per DynamoDB partition and Spanner tablet; Slack AZ cells; WhatsApp partitions; Figma process per document; Shopify pods | [`architecture/cells.py`](../architecture/cells.py), [`reliability/shuffle_sharding.py`](../reliability/shuffle_sharding.py), [`partitioning`](../partitioning/) |
| **Caches with an explicit consistency protocol** | Memcache leases and gutter; TAO leader tier and changesets; S3 witness; Uber CacheFront versioned fills; DynamoDB constant-work refresh; Discord coalescing | [`caching/races.py`](../caching/races.py), [`caching/stampede.py`](../caching/stampede.py) |
| **Control plane separate from data plane** | Netflix AWS vs Open Connect; GFS master and Colossus curators; Bigtable master off the data path; DynamoDB auto-admin; Slack CHARM | [`networking`](../networking/), [`blob_storage`](../blob_storage/), [`consensus`](../consensus/) |
| **Boring technology plus targeted innovation** | WhatsApp on Erlang/FreeBSD; Uber and Slack on MySQL; Figma on Postgres; Stripe on MongoDB. Invention only where it differentiates: TrueTime, Open Connect, ShardStore | [`principal`](../principal/) |
| **Migrations are a way of life** | Dynamo → DynamoDB; MongoDB → Cassandra → ScyllaDB; Kafka → Northguard; Postgres → MySQL; S3 eventual → strong; data centers → AWS | [`architecture/migration.py`](../architecture/migration.py), [`architecture`](../architecture/) section 12 |

**Three of these deserve a sentence more.** *The log:* when you draw a database in an interview,
say where its log goes, because shipping it is replication, replaying it is recovery, tailing it
is cache invalidation and keeping it is the audit trail. *Isolation:* no system on this page runs
one big consensus group or one big cache; the router that maps keys to small units (partition,
document, AZ, pod) is the most important component. Shopify learned this after sharding its
database in 2015: code that looped over every shard (`Sharding.with_each_shard`) made any one
shard's outage take that action down across the platform, and it answered with fully isolated
**pods**, each a set of shops on its own datastores behind a request router (Shopify Engineering,
*A Pods Architecture To Allow Shopify To Scale*, 2018; the pattern is cells,
[`architecture`](../architecture/) section 10). *Control plane versus data plane:*
always ask what happens to traffic if the control plane is down for ten minutes; the S3 2017
outage shows what happens when the answer is "it stops".

**Migrations follow one playbook:** dual-write or CDC, backfill, shadow-read and compare, cut over
behind a flag, keep a rollback path, delete the old path. Architectures that age well make the
*next* migration cheap: Xinfra's virtual topics, DocDB's Data Movement Platform, Figma's logical
sharding, Slack's Vitess.

**How to use this page in an interview.** Do not recite companies; use them as evidence for a
trade-off: "I'll put a leader per partition rather than a leaderless quorum, the DynamoDB lesson:
strong reads are simpler for clients, and we pay a short write outage on failover." One sentence,
one named precedent, one cost. That is what a principal answer sounds like.
