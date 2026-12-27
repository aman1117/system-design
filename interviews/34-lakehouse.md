# Design a lakehouse / analytics data platform (Delta/Iceberg + query engine)

> **Asked at:** Databricks, Snowflake, Google (BigQuery), AWS, Microsoft (Fabric/Synapse), Netflix, Uber, Airbnb, Stripe, any company with a central data platform team · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`stream_processing`](../stream_processing/) (lakehouse transaction log, MapReduce/shuffle, joins and skew, exactly-once sinks), [`storage_engines`](../storage_engines/) (column stores, encodings, compaction, tombstones), [`blob_storage`](../blob_storage/) (object storage, consistency, conditional writes, tiers), [`partitioning`](../partitioning/) (partition keys, hot keys, bucketing), [`security`](../security/) (row-level security, credential scoping, crypto-shredding, privacy), [`messaging`](../messaging/) (Kafka, CDC), [`reliability`](../reliability/) (admission control)
> **Prerequisite reading:** section 6 of [`stream_processing/README.md`](../stream_processing/README.md) with [`stream_processing/lakehouse.hpp`](../stream_processing/lakehouse.hpp) (a Delta-style log with put-if-absent, conflict detection, checkpoints, time travel, OPTIMIZE, Z-order, and an Iceberg-style pointer table); sections 2–5 of the same README (MapReduce, Spark, joins and skew); section 11 of [`storage_engines/README.md`](../storage_engines/README.md) (column stores); section 11 of [`blob_storage/README.md`](../blob_storage/README.md) (consistency and conditional writes).

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

You will design the company's analytics platform: every product event, every OLTP table and
every partner file lands in one place, in open columnar files on object storage, queryable by
SQL engines, notebooks and ML jobs, governed by one set of policies. A directory of Parquet
files is not a database: concurrent writers corrupt it, readers see half-finished jobs, and
listing millions of objects is slow. The interview is about the **transaction log** that turns
files into tables, the **layout** that decides how many bytes a query reads, the **query
engine** that reads them, and the boring things that dominate year two: small files, metadata
growth, deletes for privacy, and governance that every engine must obey.

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants to see |
|---|---|---|
| 0–5 | Clarify: sources, freshness tiers, query mix, engines, governance, deletion obligations | Freshness and GDPR raised before "use Spark" |
| 5–12 | Estimates: bytes/day, files/day, metadata size, commits/s, bytes scanned, vCPUs | Small files and metadata are found by arithmetic |
| 12–17 | Interfaces: SQL, catalog commit API, ingestion contracts; table schemas and partition specs | Commit = compare-and-swap; layout chosen per access pattern |
| 17–27 | High-level design: CDC + streaming + batch → tables on object storage ↔ catalog ↔ engines | Storage and compute separated; catalog as control plane |
| 27–42 | Deep dives: table format and OCC, layout and compaction, query engine, CDC upserts, governance and deletes | Options tables, math, reasoned choices |
| 42–45 | Failures, cost, SLOs, evolution | \$ per TB scanned, the cost levers, what not to build |

## 1. Clarify the problem

| Question | Why it matters |
|---|---|
| Which sources: events, OLTP databases, files? | Three ingestion paths with different correctness problems (dedup, upserts, contracts) |
| How fresh: seconds, minutes, daily? | Minutes → streaming commits into tables; seconds → a real-time OLAP store beside the lake |
| Query mix: dashboards, ad hoc, ETL, ML training? | Latency targets and workload isolation; ML wants huge sequential reads |
| One engine or many? | Many engines → open format and a neutral catalog; governance cannot live inside one engine |
| Row/column security, PII? | Enforcement point and credential model |
| Deletion obligations (GDPR, CCPA), retention? | Physical deletion in immutable files and time travel retention |
| Who owns tables: a central team or domains? | Catalog design, data contracts, chargeback |

**Functional requirements:** ingest events (streaming), OLTP changes (CDC) and batch files;
store them as ACID tables with schemas, schema evolution and time travel; serve SQL for
dashboards and ad hoc analysis, batch ETL, and ML training reads; maintain tables (compaction,
snapshot expiry, clustering); enforce row and column policies, audit access, record lineage;
delete a user's data on request.

| Non-functional | Target | Why |
|---|---|---|
| Freshness | Streaming tables p95 < 5 min; CDC mirrors < 15 min; daily batch by 06:00 UTC | Operational analytics without a second stack |
| Interactive latency | Dashboard queries p95 < 5 s; ad hoc p50 < 30 s | Analysts iterate |
| Correctness | ACID per table; readers never see partial commits; exactly-once ingest | Numbers people get paid on |
| Durability | Object storage (11 nines design target); 7-day time travel | Rollback of bad jobs |
| Availability | Query 99.9%; ingest 99.95% with 7 days of Kafka buffer | Late is acceptable, lost is not |
| Governance | Policies enforced on every engine path; every table read audited | Compliance |
| Deletion | User data invisible < 24 h; physically purged < 30 days | GDPR erasure |

**Out of scope:** BI tool internals, the ML training system, real-time per-event serving
([18-ad-click-aggregator.md](18-ad-click-aggregator.md) and
[16-metrics-monitoring.md](16-metrics-monitoring.md) cover seconds-fresh aggregates).

## 2. Back-of-the-envelope estimates

**Assumptions.** 50 B product events/day at ~500 B of JSON each; Parquet with zstd compresses
~6x. CDC from 300 OLTP databases (20,000 tables, ~400 TB current state in Parquet, peak 200k
row changes/s). ~1 TB/day of partner files. Raw events kept 2 years. 3,000 analysts and 2,000
dashboards: 400k dashboard queries, 90k ad hoc queries and 10k ETL jobs a day, scanning on
average 0.5 GB, 10 GB and 50 GB after pruning. A vectorized engine processes ~50 MB/s of
compressed Parquet per vCPU all-in (decode, filter, join, aggregate; an assumption).

| Quantity | Computation | Result |
|---|---|---|
| Events/s | 5 × 10¹⁰ / 86,400 = 578,700/s; × 2 at peak | **579k avg, 1.16 M peak** |
| Raw ingest | 5 × 10¹⁰ × 500 B = 25 TB/day ÷ 86,400 | **289 MB/s avg**, ~580 MB/s peak |
| Parquet per day | 25 TB / 6 | **~4.2 TB/day** |
| Events, 2 years | 4.2 TB × 730 | **~3.1 PB** |
| Whole lake | 3.1 PB + 0.4 PB CDC mirrors + ~0.5 PB derived | **~4 PB** |
| Files/day, streaming | 100 writer tasks × 1,440 one-minute commits | **144,000 files of ~29 MB** |
| Files/day, compacted to 1 GB | 4.2 TB / 1 GB | **4,200** (34x fewer) |
| Files over 2 years | 4,200 × 730 vs 144,000 × 730 | **3.1 M** vs 105 M |
| Table metadata | 3.1 M files × ~1 KB (path, partition, min/max/nulls for ~30 columns) | **~3 GB** per snapshot of the event tables |
| Commits | 20,000 CDC tables every 5 min (67/s) + ~50 streaming tables every minute | **~70 commits/s** on the catalog, ≤ 1/s per table |
| Bytes scanned | 400k × 0.5 GB + 90k × 10 GB + 10k × 50 GB = 0.2 + 0.9 + 0.5 PB | **1.6 PB/day** |
| Query compute | 1.6 × 10¹⁵ B ÷ 5 × 10⁷ B/s = 3.2 × 10⁷ vCPU-s ÷ 86,400 | **~370 vCPU avg**, ~1,100 at business-hours peak (3x) |
| GET requests | 1.6 PB ÷ ~8 MB per ranged read | **~2 × 10⁸/day** (~2,300/s) |
| Compaction | 4.2 TB/day ÷ 50 MB/s per vCPU | **~23 vCPU-hours/day** |

The Delta Lake paper measured what object stores charge in latency: each read has 5–10 ms of
base latency and then streams at roughly 50–100 MB/s, so a read must be several hundred KB to
reach half of peak throughput (half the time is waiting when size = latency × bandwidth = 10 ms ×
50 MB/s = 500 KB), and LIST returns at most 1,000 keys per call in tens to hundreds
of milliseconds. A one-day scan of the uncompacted event tables opens 144,000 files with ~5 ranged GETs
each (footer plus 4 columns): 720,000 requests, ~7 s of first-byte latency even at 1,000-way
parallelism and ~\$0.29 per scan at \$0.0004 per 1,000 GETs; compacted, 21,000 requests and
0.2 s.

**So what?**

1. **Storage is the biggest line and grows forever** (~4 PB, ~\$84k/month at list price):
   retention and lifecycle tiering are first-order design decisions, not clean-up.
2. **Streaming creates 34x more files than you want.** Compaction is mandatory and cheap
   (~23 vCPU-hours/day); skipping it multiplies request costs and planning time ~30x.
3. **Metadata is big data.** Gigabytes of per-file statistics per snapshot: planning must prune
   by partition summaries and never LIST the bucket.
4. **Commits are scarce per table.** Object-store write latency limits a table to roughly
   several commits per second (Delta paper, section 3.4): micro-batch, never commit per event;
   the catalog must handle ~70/s overall.
5. **Compute is elastic and peaky** (370 vCPU average, 3x at peak, ETL at night): separating
   storage from compute and isolating workloads is where the savings are.

## 3. API design

The platform's interfaces are SQL, a catalog API that engines commit through, and ingestion
contracts.

**SQL** (any engine; the table format makes these portable):

```sql
-- Time travel: reproduce last Tuesday's dashboard or an ML training set
SELECT count(*) FROM lake.product.events FOR VERSION AS OF 8812 WHERE customer_id = 4411;
SELECT count(*) FROM lake.product.events FOR TIMESTAMP AS OF TIMESTAMP '2026-11-17 00:00:00';

-- CDC upsert into a current-state mirror (merge-on-read: writes deletion vectors, not files)
MERGE INTO lake.oltp.orders t
USING (SELECT * FROM lake.bronze.orders_changes WHERE batch_id = 912377) s
ON t.order_id = s.order_id
WHEN MATCHED AND s.op = 'd' THEN DELETE
WHEN MATCHED THEN UPDATE SET *
WHEN NOT MATCHED AND s.op <> 'd' THEN INSERT *;

-- Erasure: batched daily from the privacy queue
DELETE FROM lake.product.events
WHERE user_sk IN (SELECT user_sk FROM lake.privacy.erasure_queue WHERE batch = '2026-11-18');
```

**Catalog commit** (Iceberg REST-catalog style): the writer has already written data files and
manifests; the commit is a compare-and-swap of the table's current snapshot.

```http
POST /v1/lake/namespaces/product/tables/events
Authorization: Bearer <workload identity of the events-ingest job>
```

```json
{
  "requirements": [
    {"type": "assert-table-uuid", "uuid": "0f6c2a8e-..."},
    {"type": "assert-ref-snapshot-id", "ref": "main", "snapshot-id": 8812}
  ],
  "updates": [
    {"action": "add-snapshot", "snapshot": {
      "snapshot-id": 8813, "parent-snapshot-id": 8812, "sequence-number": 9120,
      "manifest-list": "s3://lake/product/events/metadata/snap-8813-1-a91c.avro",
      "summary": {"operation": "append", "added-data-files": "100",
                  "ingest.job": "events-ingest", "ingest.kafka-offsets": "events:0-63@412873"}}},
    {"action": "set-snapshot-ref", "ref-name": "main", "type": "branch", "snapshot-id": 8813}
  ]
}
```

`200` returns the new metadata location; `409 Conflict` means `main` moved, so the writer
reloads, re-validates and retries (section 6.1). Reads go through the same catalog:
`GET .../tables/events` returns the metadata location, the caller's row filters and column
masks, and short-lived storage credentials scoped to the table's prefix (section 6.5).

**Ingestion contract** (checked at the door; a breaking change fails the producer's CI, not the
dashboard):

```yaml
table: product.events
owner: team-growth-data
schema: {event_id: string!, event_ts: timestamp!, user_sk: long!, customer_id: long,
         event_type: string!, device: string, country: string, props: map<string,string>}
pii: {user_sk: pseudonymous_id}
freshness_slo: 5m
evolution: additive-only    # new optional columns OK; renames and type changes need a new version
```

## 4. Data model and storage choice

```sql
CREATE TABLE lake.product.events (
  event_id    STRING,          -- producer-assigned, for dedup
  event_ts    TIMESTAMP,
  user_sk     BIGINT,          -- pseudonymous surrogate key; never email or name
  customer_id BIGINT,
  event_type  STRING,
  device      STRING,
  country     STRING,
  props       MAP<STRING, STRING>)
USING iceberg
PARTITIONED BY (days(event_ts))                       -- hidden partitioning
TBLPROPERTIES ('write.target-file-size-bytes' = '1073741824', 'format-version' = '2');

CREATE TABLE lake.identity.users (                    -- the only place PII lives
  user_sk BIGINT, email STRING, name STRING, phone STRING, region STRING, created_at TIMESTAMP)
USING iceberg PARTITIONED BY (bucket(64, user_sk));
```

**How the files become a table.** An Iceberg table is a tree: the catalog points at a
`metadata.json` (schemas, partition specs, snapshots); each snapshot points at a manifest list
(one row per manifest with partition value ranges); each manifest lists data files with
partition values and per-column lower/upper bounds, null counts and row counts; data files are
Parquet. A Delta table is a directory `_delta_log/` of zero-padded JSON commits (`add`,
`remove`, `metaData`, `protocol`, `txn`, `commitInfo` actions) with a Parquet checkpoint every
10 commits; the toy in [`stream_processing/lakehouse.hpp`](../stream_processing/lakehouse.hpp)
prints one:

```json
{"add": {"dataChange": true, "partitionValues": {"day": "d0"}, "path": "sales/day=d0/part-00001.parquet",
         "stats": {"maxValues": {"id": 2, "x": 900, "y": 7}, "minValues": {"id": 1, "x": 5, "y": 3}, "numRecords": 2}}}
{"commitInfo": {"isBlindAppend": true, "isolationLevel": "write_serializable", "operation": "WRITE", "readVersion": 0}}
```

| Store | What | Key / partition | Why |
|---|---|---|---|
| Object storage | Parquet data files, delete files/deletion vectors, manifests or logs | Table prefix, partition path or hashed prefix | Cheap, durable, scales with bytes; immutable objects are safe to cache |
| Catalog service (strongly consistent DB behind it) | Table → current metadata pointer; namespaces, grants, row filters, column masks, tags | `(catalog, namespace, table)` | The one place a commit is atomic and a policy is decided |
| Kafka | Events and CDC changes, 7-day retention | Topic per source, partition by key | Replayable buffer between producers and table commits |
| Lineage and audit store | Job/query → tables and columns read and written; who read what | Time | Impact analysis, deletion propagation, compliance |
| Engine local NVMe | Cached column chunks and manifests | Object key + byte range | Immutable files need no invalidation |

| Access pattern | Rate | Served by | Cost |
|---|---|---|---|
| Dashboard query | 400k/day, peaky | Gold aggregates or events pruned by day + customer | ~0.5 GB scanned |
| Ad hoc query | 90k/day | Silver tables, events | ~10 GB |
| ETL job | 10k/day | Batch engine, MERGE/INSERT OVERWRITE | ~50 GB |
| Streaming append | 1.16 M events/s peak | Stream writers, 1-minute commits | Append-only, no conflicts |
| CDC upsert | 200k changes/s peak | MERGE every 5 min, merge-on-read | Key column scan + small writes |
| Time travel | Rare | Old snapshot's metadata | Metadata reads only |
| Erasure | ~10k users/month | Identity delete + daily deletion vectors (silver and bronze change logs) + rolling 21-day purge (bronze change logs age out at 21 days) | Section 6.5 |

## 5. High-level design

```mermaid
flowchart LR
    OLTP["OLTP databases"] --> CDC["CDC connectors<br/>binlog and WAL readers"]
    CDC --> K["Kafka<br/>7-day retention"]
    APP["Apps and services"] --> K
    PART["Partner files"] --> LAND[("Landing bucket")]
    K --> SW["Stream writers<br/>1-minute commits<br/>offsets in the commit"]
    LAND --> BL["Batch loaders<br/>contract checks"]
    SW --> OBJ[("Object storage<br/>Parquet, deletes,<br/>manifests")]
    BL --> OBJ
    SW --> CAT["Catalog<br/>commit CAS, schemas,<br/>policies, credentials"]
    BL --> CAT
    MAINT["Table maintenance<br/>compaction, Z-order,<br/>expiry, purge"] --> CAT
    MAINT --> OBJ
    ETL["Batch engine<br/>ETL, MERGE, ML prep"] --> CAT
    ETL --> OBJ
    INT["Interactive engine<br/>coordinator and workers"] --> CAT
    INT --> OBJ
    INT --> NV["Local NVMe cache<br/>column chunks"]
    BI["BI and notebooks"] --> INT
    ML["ML training"] --> ETL
    GOV["Governance<br/>lineage, audit, tags"] --> CAT
```

**Ingestion.** Product events go to Kafka; stream writers (Flink or Spark Structured Streaming)
append to bronze tables with one commit per minute per table, storing the Kafka offsets in the
commit itself so a restarted writer resumes exactly where the table says. CDC connectors read
database logs into Kafka keyed by primary key; a job merges each 5-minute batch into silver
"current state" mirrors. Partner files land in a bucket, are validated against their contract
and loaded with an atomic partition overwrite.

**Tables.** Data and metadata live in object storage; only the catalog holds mutable state
(one pointer per table). Bronze is raw and append-only, silver is cleaned, deduplicated and
current-state, gold holds aggregates for dashboards. Maintenance services compact and cluster
closed partitions, expire snapshots, remove orphan files and run the privacy purge.

**Query.** Engines load table metadata and policies from the catalog, receive short-lived
credentials for the table's prefix, plan by pruning manifests and files with statistics, and
read only the needed column chunks. Interactive SQL and ETL run on separate clusters that scale
independently of storage.

```mermaid
sequenceDiagram
    participant S as Stream writer
    participant C as Compaction job
    participant O as Object storage
    participant K as Catalog
    S->>K: load events, main = 8812
    C->>K: load events, main = 8812, plan rewrite of day 2026-11-17
    S->>O: write 100 Parquet files and a manifest for 2026-11-18
    C->>O: write 12 compacted 1 GB files, Z-ordered
    S->>K: commit append, require main = 8812
    K-->>S: ok, main = 8813
    C->>K: commit replace 1,400 files, require main = 8812
    K-->>C: 409, main is 8813
    C->>K: reload 8813, validate: it only appended to 2026-11-18
    Note over C,K: none of the 1,400 replaced files was removed or rewritten, so re-apply without rewriting data
    C->>K: commit replace on 8813, require main = 8813
    K-->>C: ok, main = 8814
```

```mermaid
sequenceDiagram
    participant U as Analyst
    participant Q as Coordinator
    participant K as Catalog
    participant W as Workers
    participant O as Object storage
    U->>Q: SELECT event_type, count by type, day 2026-11-17, customer 4411
    Q->>K: load events for analyst
    K-->>Q: metadata at snapshot 8814, row filter region EU, mask props, 15-min credentials
    Q->>O: manifest list, keep manifests whose day range covers 2026-11-17
    Q->>O: 2 manifests, prune 3,000 files by customer_id bounds to 3
    Q->>W: 3 splits, filter, credentials
    W->>O: ranged GETs for 4 column chunks per file, or local cache hit
    W-->>Q: partial aggregates
    Q-->>U: 12 rows in 0.9 s, read at snapshot 8814
```

## 6. Deep dives

### 6.1 The table format: a transaction log with optimistic concurrency on object storage

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Hive-style directories + metastore | A table is the files under `table/date=.../`; readers LIST | Any engine, nothing to run | No atomic multi-file commit: readers see partial jobs, a crashed job corrupts the table; LIST is slow | Legacy only |
| Warehouse-managed metadata | A closed service owns which files form each table | Fast, transactional, mature | One engine; other engines read through it; lock-in | Single-engine SQL shops |
| **Delta log** | `_delta_log/N.json` created with put-if-absent; Parquet checkpoint every 10 commits; actions add/remove/txn | No server needed; simple; app-level `txn` ids for exactly-once | Commit rate bounded by object-store write latency; S3 needed a coordinator until it gained conditional writes | Spark-centric platforms |
| **Iceberg tree + catalog** | metadata.json → snapshots → manifest lists → manifests with per-file stats; commit = CAS of the catalog pointer | O(1) remote calls to plan; hidden partitioning and partition evolution; multi-engine; the catalog doubles as the governance point | Needs a catalog service; manifests need maintenance | Multi-engine platforms |
| Hudi timeline | Timeline of instants; merge-on-read log files; record-level index | Fast keyed upserts | More moving parts | Upsert-heavy CDC |

**The protocol** (Armbrust et al., section 3.2, implemented in
[`stream_processing/lakehouse.hpp`](../stream_processing/lakehouse.hpp)): (1) read the latest
version r from the last checkpoint plus newer log records; (2) read the data you need at version
r; (3) write new data files under unique names, invisible because nothing references them;
(4) atomically create log record r + 1 (put-if-absent) or swap the catalog pointer (CAS); if
someone else won, read their commit and check for conflicts; (5) optionally checkpoint. The
commit is step 4 alone, and a crash anywhere else leaves only unreferenced files.

**Conflict detection is what makes it serializable.** After losing a race the writer checks the
winner's actions against its own read and write sets: the toy implements Delta's rules
(`ConcurrentAppend`: the winner added files in a partition this transaction read;
`ConcurrentDeleteRead`: the winner removed a file this transaction read;
`ConcurrentDeleteDelete`; `ConcurrentTransaction` for the same streaming app id). Blind appends
never conflict with each other, which is why many streaming writers can share a table. In the
toy's run of 6 writers × 6 mixed operations, every final table equals a serial replay of the
committed operations, and two writers updating the same partition end with one commit and one
`ConcurrentAppend` that re-executes on the new version.

**The atomic primitive matters.** On S3, which for years had neither put-if-absent nor atomic
rename, Databricks ran a separate lightweight commit service (paper, section 3.2.2); S3 added
conditional writes in 2024. Without CAS the toy's pointer table loses commits: with
compare-and-swap **30 of 30** concurrent appends survive (62 retries), with a plain PUT only
**10 of 30** survive and nobody gets an error.

**Commit rate.** Each commit costs one object-store write of tens to hundreds of milliseconds,
so a single table sustains "several transactions per second" (paper, section 3.4). Writers must
batch: one commit per minute per streaming job, one per 5 minutes per CDC table. Platforms
needing more per table move the head of the log into a low-latency database (the paper's
suggestion) or a catalog that commits on the table's behalf.

**Choice: Iceberg tables behind a REST catalog** that implements CAS on a strongly consistent
database, vends credentials and evaluates policies; Delta would work the same way for a
Spark-only shop, and its log is the clearest mental model (the toy is Delta-style). Time travel
is metadata: any retained snapshot is readable (`FOR VERSION AS OF`), so retention is a
deliberate policy: 7 days of snapshots by default, named tags for longer reproducibility only on
tables without personal data (section 6.5).

### 6.2 Layout: partitioning vs clustering, data skipping and compaction

Bytes scanned is the cost model of the whole platform. Three mechanisms cut it: **partition
pruning** (skip whole partitions using manifest-list ranges), **data skipping** (skip files whose
min/max cannot match) and **column pruning** (Parquet reads only referenced columns, about 3% of
bytes for 3 of 100 columns, [`storage_engines`](../storage_engines/) section 11).

Min/max statistics only skip if values are clustered. For one day of the events table (the
largest event table, ~3 of the 4.2 TB/day: 3,000 files of 1 GB), a predicate on one column reads:

| Layout | `customer_id = X` | `event_type = 'purchase'` | Both |
|---|---|---|---|
| Arrival order | ~3,000 files (every file spans every customer) | ~3,000 | ~3,000 |
| Sorted by `customer_id` | 1–2 | ~3,000 | 1–2 |
| Z-order on (`customer_id`, `event_type`) | ~80–115 | ~80–115 (rare type) | ~3 |
| `bucket(64, customer_id)` partitions | ~47 | ~3,000 | ~47 |

Z-order interleaves the bits of the columns (in binary y = 5 is 101 and x = 3 is 011; taken in turn they
give 100111 = 39) and sorts by the result, so each file covers a compact box in both
dimensions. With $d$ columns a one-column predicate then crosses at best $N^{1 - 1/d}$ of $N$ files, here
$\sqrt{3{,}000} \approx 55$: picture the files as a 55 × 55 square, where fixing one column selects one
row. Real files end after 1 GB and not at the border of a box, so they overlap: with 3,000 equal files
a simulation reads 78 files for one column and 114 for the other, and 3 for both together. All
this needs a column with many different values. If `event_type` has only 16 equally common values, one
type fills 1/16 of all rows, so it takes at least 3,000 / 16 ≈ 190 files (196 in the simulation), and
the order is then finer for the customer (31). The toy measures the same shape on 200 files with a 32-wide range
predicate ([`stream_processing/lakehouse.hpp`](../stream_processing/lakehouse.hpp)
`skipping_table`): random layout reads 99.9% of files for either column; sorted by x reads 3.6%
for x but 99.8% for y; Z-order reads 16.8% and 12.3%. **Sorting is best for one column and
useless for others; Z-order is good for both and best for neither.**

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| **Partition by day** (`days(event_ts)`) | One partition per day; manifests carry day ranges | Prunes most queries; natural retention and purge unit | Coarse | Every time-series table |
| Partition by day and hour | 24x partitions | Finer pruning | 24x files and manifests; small files | Very high-volume tables queried by hour |
| Partition by high-cardinality key | One partition per customer | Perfect pruning for that key | Millions of tiny partitions; metadata explosion | Never |
| `bucket(N, key)` | Hash buckets | Bounded partitions; co-located joins on the key | Equality only | Big tables joined on a key |
| Sort within partition | Files hold disjoint key ranges | Best single-column skipping | Other columns get nothing | One dominant predicate |
| **Z-order / Hilbert clustering** | Interleave bits of 2–4 columns | Balanced multi-column skipping | Rewrite cost; weaker per column | Several common predicates |
| Incremental clustering | Engine re-clusters as data arrives, no fixed partition columns | No up-front partition decision | Engine-specific | Evolving query patterns |

**Choice:** partition by day only; Z-order by (`customer_id`, `event_type`) inside each day,
applied by compaction; Parquet bloom filters on `event_id` and `session_id` for point lookups
the clustering cannot serve. Iceberg's hidden partitioning means queries filter on `event_ts`,
never on a derived `date` column, and a later move from daily to hourly partitions applies to new
data without rewriting old files (partition evolution).

**Compaction is part of the write path, not a cron.** Streaming writes ~29 MB files every
minute; an hourly job rewrites the previous closed hour (after the late-data window) into 1 GB
Z-ordered files, committed with `dataChange = false` in Delta terms so streaming readers skip it.
In the toy, a full scan after 60 streaming commits opens 480 files without compaction and 3 with
OPTIMIZE every 10 commits. Compacting only closed partitions also keeps the retry in the
sequence diagram cheap: compaction and appends touch different days, so validation passes and no
data is rewritten. Late events (up to 3 days) land in
old partitions as small files, so a nightly pass re-compacts any partition with more than ~20 files
under 128 MB. The Delta paper reports OPTIMIZE targeting 1 GB files by default.

### 6.3 The query engine: coordinator, workers, joins, spill and caching

**Planning.** The coordinator parses and authorizes the query (with the catalog's policies
injected as predicates and masks), loads the snapshot's manifest list, prunes manifests by
partition ranges and files by column bounds, and turns surviving files into splits (one per
~128–512 MB of row groups). Cost-based optimization uses table and column statistics from the
metadata: row counts and distinct-value sketches decide join order and strategy. Iceberg's design
goal is O(1) remote calls to plan rather than O(partitions); at 3 GB of metadata per snapshot, a
query that cannot prune by partition summaries spends seconds reading manifests, which is why the
coordinator caches them per snapshot (immutable, so never invalidated).

**Execution.** Workers run vectorized operators over column batches (scan → filter → partial
aggregate → exchange). Two engine shapes:

- **Pipelined MPP** (Presto/Trino-style): stages stream data to each other in memory; low
  latency; a worker failure fails the query. Right for 5–60 s interactive queries.
- **Stage-by-stage with materialized shuffles** (Spark-style, [`stream_processing`](../stream_processing/)
  sections 2–4): shuffle output written to disk, failed tasks re-run from lineage. Right for
  hour-long ETL where restarting from zero is unacceptable.

**Joins.** Network cost of joining a small side $S$ with a large side $L$ on $W$ workers:
broadcast ≈ $S \cdot W$, shuffle ≈ $S + L$.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| **Broadcast hash join** | Ship the small side to every worker | Large side never moves | $S \cdot W$ network; hash table in every worker's memory | Small dimension tables |
| **Shuffle hash join** | Hash-partition both sides by key | Scales to large-large | $S + L$ network; skew creates stragglers | Large-large with enough memory |
| Sort-merge join | Shuffle and sort both sides | Spills gracefully | Sort cost | Huge inputs, memory-bound |
| Co-located (bucketed) join | Both tables pre-bucketed on the key | No shuffle | Layouts must match | Repeated joins on one key |

Example on $W = 200$ workers with the filtered fact side $L = 2$ TB: a 400 MB `customers`
dimension broadcasts 80 GB and builds a ~1 GB hash table per worker, versus shuffling ~2 TB:
broadcast wins 25x. A 40 GB dimension would broadcast 8 TB and need a 40+ GB hash table per
worker: shuffle. The two move the same amount when $S \cdot W = S + L$, so at $S = L/(W-1)$, here
10 GB. Spark's static broadcast threshold defaults to just 10 MB, and size estimates
after filters are often wrong in both directions, so adaptive execution, which re-plans at runtime
from actual shuffle sizes, is the safer mechanism.

**Skew.** If one customer owns 30% of the rows, the shuffle partition holding that key gets 30%
of the data, ~60x the average of 200 partitions: one straggler sets the query time. Fixes: split
skewed partitions at runtime and replicate the matching other side, salt the hot key, or
broadcast the hot key's matching rows ([`stream_processing`](../stream_processing/) section 5,
[`partitioning`](../partitioning/) section 8).

**Spill.** Hash aggregations and joins that exceed a worker's memory budget write sorted runs to
local NVMe and merge them, the external sort of an LSM compaction
([`storage_engines`](../storage_engines/)); per-query memory limits plus spill turn an
out-of-memory crash into a slower query.

**Runtime filters.** A dimension filter (`country = 'DE'`) yields the set of matching keys on the
build side; the engine pushes a min/max range and a bloom filter of those keys into the fact scan,
skipping files by bounds and rows by bloom before they reach the join.

**Caching, safe because files are immutable:** (1) manifests and footers per snapshot; (2) column
chunks on local NVMe keyed by object key and byte range (the Delta paper's transparent SSD cache);
(3) **results keyed by (normalized SQL, snapshot id of every table read, policy version)**. A
result cache keyed by snapshot ids can never serve stale data: a new commit changes the key.
Dashboards refreshed every 5 minutes on tables that commit hourly hit it 11 times out of 12.

**Workload isolation:** separate clusters for dashboards, ad hoc and ETL, each autoscaled;
admission control with per-team queues and concurrency limits; a per-query scan limit (reject
or require approval above, say, 50 TB) so one `SELECT *` without a date filter cannot take the
cluster.

### 6.4 Ingestion: streaming, CDC upserts and batch

**Streaming appends, exactly once.** The stream writer buffers a minute of events, writes
Parquet files, and commits them **together with the source offsets**: Delta's `txn` action
(`appId`, `version`) or offsets in the Iceberg snapshot summary. On restart it reads the last
committed offsets from the table, not from Kafka's consumer group, and replays from there; a
replayed batch whose version is already committed is skipped. The toy's `stream_sink` shows the
negative control: a job that re-runs 40% of its epochs after simulated crashes ends with 75 rows
for 60 input rows without the `txn` check and exactly 60 with it
([`stream_processing`](../stream_processing/) section 6.3, and section 12 for checkpoints).
Producer retries create duplicate events upstream, so silver deduplicates on `event_id` within a
3-day window.

**CDC upserts: copy-on-write vs merge-on-read.** Take `orders`: 2 TB in 2,000 files of 1 GB,
5,000 updates/s, merged every 5 minutes = 1.5 M changed keys per batch. Even if 90% of updates
hit recent orders, the 10% tail (150k random keys) touches essentially every file: the chance that
all 150,000 keys miss one given file is $(1 - 1/2{,}000)^{150{,}000} \approx e^{-75}$, practically zero.

| Option | How it works | Write cost per 5-min batch | Read cost | When |
|---|---|---|---|---|
| Copy-on-write | Rewrite every file containing a changed row | ~2 TB rewritten: ~6.7 GB/s continuously, and 576 TB/day of superseded files kept until snapshot expiry | None extra | Rare, localized updates |
| **Merge-on-read with deletion vectors** | Read only the key column to locate rows (~16 GB for 2 B rows × 8 B), write changed rows (~1.5 GB) and a bitmap of deleted positions per touched file | ~17 GB read, ~1.5 GB written | Readers skip masked rows; cost grows until compaction | Default for CDC |
| Equality deletes | Write "delete where order_id = X" without locating rows | Smallest writes | Every reader joins against them until compaction | Very high update rates, short-lived |
| Record-level index (Hudi-style) | Key → file index makes position deletes direct | Small | Small | Upsert-heavy tables, extra index to maintain |
| Keep state elsewhere | OLTP replica or KV store serves current state; lake gets periodic snapshots | Snapshot cost | Fresh only per snapshot | When minute-level CDC mirrors are not needed |

**Choice: append the raw change log to bronze (cheap, replayable; kept 21 days because it holds
every historical version of personal rows, section 6.5), then MERGE every 5
minutes into silver with merge-on-read deletion vectors, and compact hourly** to fold deletes
back into files (Iceberg format v2 introduced row-level delete files, v3 deletion vectors).
Columnar storage is what makes this work: locating rows reads one 8-byte column, not 2 TB.
Equality deletes are avoided except as a short-lived buffer because they push a join onto every
reader.

**Batch files.** Validate against the contract in the landing zone, write to a staging location,
and replace the target partition in one commit (`INSERT OVERWRITE` semantics), idempotent by the
source file manifest's hash. A bad file is rolled back by restoring the previous snapshot.

### 6.5 Governance, time travel and GDPR deletes

**Enforcing row and column security in an open format.** The files are Parquet in a bucket; any
process with bucket credentials can read every row.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Bucket/prefix IAM only | Grant per table path | Simple, engine-agnostic | All-or-nothing per table; no rows, no columns | Coarse isolation between domains |
| Views with filters | `CREATE VIEW ... WHERE region = current_region()` | Familiar | Bypassed by reading files directly | Inside a single trusted engine |
| **Catalog policies + credential vending** | Catalog returns row filters and masks to trusted engines and vends short-lived credentials scoped to the table prefix; nobody else gets bucket access | One policy for every engine; audit at the catalog | Only trusted engines may receive credentials | Default |
| Column encryption (Parquet modular encryption) | Sensitive columns encrypted with separate keys | Protects even from storage admins | Key management; no min/max on encrypted columns | Highly sensitive columns |

**Choice:** catalog-enforced policies with credential vending; human users never hold bucket
credentials; row filters (`region = user_region()`), column masks (`props['email'] → hash`) and
tags (`pii`) live in the catalog and are evaluated by the engine the catalog trusts. The negative
control in [`security`](../security/) (`rls.hpp`: a query layer without the tenant filter leaks) is
exactly the bypass that direct bucket access would create. **Lineage** is captured from every
job's and query's plan (tables and columns read and written), so a `pii` tag propagates to derived
tables and the erasure job knows every table that contains `user_sk`.

**GDPR erasure in immutable files.** 10,000 erasure requests per month. Because events are
Z-ordered by `customer_id` and `event_type`, one user's events scatter across many files of each
day they were active, so a monthly batch touches nearly every file of the 3.1 PB events table.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Rewrite per request | `DELETE` with copy-on-write for each user | Simple | Each request rewrites a large part of the table | Small tables |
| **Batched deletes with deletion vectors + periodic purge** | Daily `DELETE` writes bitmaps (rows invisible at once); rolling rewrite of files with deleted rows; then expire snapshots | Cheap daily; bounded purge | Physical deletion only after rewrite + expiry | Fact tables |
| **PII in a separate identity table** | Events carry a surrogate `user_sk`; names, emails and phones only in `identity.users` | Erasure of direct identifiers is one row, in seconds | Pseudonymous data may still be personal data: legal must agree what remains | Design-time, always |
| Crypto-shredding | Encrypt per-user fields with per-user keys; delete the key ([`security`](../security/) section 12) | Erases copies everywhere, including backups | Encrypted columns cannot be filtered or compressed; keys for 10^8–10^9 users | Free-text PII, backups |

**Choice: all three bold rows.** Delete the identity row immediately; add `user_sk` to the
erasure queue, applied daily with deletion vectors to every personal table, bronze change logs
included (invisible within 24 h); rewrite each day's
partition every 21 days on a rolling schedule (1/21 of the table per day); expire snapshots 7
days after a rewrite, so deleted bytes are physically gone within 21 + 7 = 28 days, inside the
30-day promise. The arithmetic says rewrite compute is not the problem: rewriting 3.1 PB every 21
days is ~4.4 PB a month, ~24,500 vCPU-hours at 50 MB/s per vCPU, ~\$1,200. **Where the
rewritten bytes live is.** The rolling purge reads every partition, so if partitions older than
90 days sat in infrequent access (2.7 of 3.1 PB), it would retrieve 4.4 × 2.7/3.1 ≈ **3.85 PB a
month at \$10/TB ≈ \$38k** in retrieval fees, more than the ~\$23k/month the tier saves
(2.7 PB × \$8.5/TB), and each rewrite resets object age, so age-based lifecycle rules would never
fire anyway. So **purge-eligible tables stay in Standard**; infrequent access is for data outside
erasure scope (anonymized history, see below, and tables without personal data). The
alternative, re-clustering cold partitions by `hash(user_sk)` bucket so a purge rewrites only the
buckets holding erased users, helps only with far more buckets than erasures per pass: ~7,000
users per 21-day pass, if active that day, all miss a given one of the day's 4,200 one-GB bucket files
with probability $(1 - 1/4{,}200)^{7{,}000} \approx e^{-1.67} \approx 0.19$, so a pass hits 81% of the
files: a weaker lever here.
**Storage of superseded files** is the other cost: 1/21 of the table is rewritten per day and the old
copy waits 7 days, so at any moment 7/21 of the table (~1 PB) waits
for expiry, ~\$21.7k/month in Standard, which is why the retention window after purge rewrites
is the lever. And **time travel is in tension with
erasure:** a snapshot kept for 90 days, or a tag pinned for ML reproducibility, keeps deleted
users' rows alive. Retention is therefore a legal decision; tags for long reproducibility go on
tables without personal data, or are re-created after each purge.

**What the erasure job must cover (from lineage, not from memory).** Every table tagged with
`user_sk` or `pii`, discovered through lineage: `identity.users` (row delete); silver events and
CDC mirrors (deletion vectors + rolling purge); **bronze CDC change logs**, which append every
historical version of a customer row "forever" and so escape a purge that only targets silver:
include them in the daily deletion-vector `DELETE` (so erased rows are invisible there within
24 h too, and a replay of bronze into silver cannot resurrect them), and give them a 21-day
retention (they exist to replay recent merges into silver, which holds current state) so with
7-day expiry they are physically gone in 28 days;
Kafka topics (7-day retention, so they age out); gold tables at user grain and ML feature
tables (purge, or rebuild from purged silver); exports and query-result caches (TTL); and
backups (crypto-shredding of per-user keys where restores are possible). The job fails closed:
a new table carrying `user_sk` without an erasure policy blocks its producer's deployment.
**Anonymize old history** (drop `user_sk` and coarsen IP and device after 90 days, if legal
agrees it is no longer personal data) to take 2.7 PB out of erasure scope, so it can move to
infrequent access and leave the purge loop.

## 7. Scaling and evolution

| Growth | What breaks | Fix |
|---|---|---|
| 10x events (500 billion/day) | ~30 GB of metadata per snapshot; planning time; 1.4 M streaming files/day | Keep day partitions with more, larger files; rewrite manifests so they align with partitions; distributed planning for huge scans |
| 10x queries | Coordinators, cluster contention | More clusters per workload; snapshot-keyed result cache; gold aggregates and materialized views maintained incrementally |
| 10x CDC tables | ~700 commits/s on the catalog | Scale the catalog's database by namespace; group commits per source database |
| Seconds-level freshness demanded | Commit rate and small files | A real-time OLAP store fed from Kafka for the last hours; the lake keeps history (Variant 1) |
| Multi-region, residency | EU data must stay in the EU | Regional buckets and catalogs; federated queries push aggregation into each region; only aggregates cross |
| New engines (vector search, ML frameworks) | Governance bypass | They must read through catalog credentials and policies, or get only policy-free gold tables |

Iceberg v1–v3 metadata stores absolute file paths, so copying a table to another bucket or region
means rewriting its metadata (the spec's in-development v4 adds relative paths); plan replication
as a metadata-aware copy, not `aws s3 sync`.

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Writer crashes mid-job | Orphaned files (unreferenced) | Nothing to roll back; orphan cleanup deletes unreferenced files older than 3 days (never younger: they may belong to an in-flight commit) | None |
| Commit conflicts storm | Conflict rate per table | Batch commits; compaction only on closed partitions; separate maintenance windows for MERGE-heavy tables | Delayed freshness |
| Catalog outage | Health checks, commit errors | Writers stop committing and Kafka buffers 7 days; readers use cached metadata pointers for a bounded time | Stale reads, no data loss |
| Object store throttling (503 Slow Down) | Error rate per prefix | Spread hot prefixes (S3 documents at least 3,500 writes and 5,500 reads/s per partitioned prefix); fewer, larger files | Slower queries |
| Small-file explosion | Files < 64 MB per partition | Compaction backlog alert; auto-compaction | Slow planning, request costs |
| Bad data committed | Contract checks, anomaly checks on row counts | Roll back to the previous snapshot (time travel), fix, re-run | Minutes of wrong data |
| Snapshot expiry removes files a long query reads | Query errors "file not found" | Expire only snapshots older than the longest allowed query/job; pin running jobs' snapshots | Failed query |
| Skewed join OOM | Task memory, spill metrics | Adaptive skew splitting, spill, per-query memory limits | Slower query |
| Runaway query | Bytes scanned, CPU | Scan limits, queues, kill | One user's query |
| Engine version cannot read new feature (deletion vectors, new types) | Read errors | Protocol/format version gates per table; upgrade engines before enabling features | Prevented |

## 9. Security, privacy and abuse

- **One enforcement point:** the catalog decides who sees which rows and columns and vends
  scoped, 15-minute credentials; humans never get raw bucket access; every table load is audited
  with principal, snapshot and policy version.
- **Encryption:** server-side encryption with per-domain KMS keys; envelope encryption lets you
  rotate keys without rewriting petabytes ([`security`](../security/) section 12); Parquet column
  encryption for the few columns even platform admins must not read.
- **PII by design:** identifiers only in identity tables; pseudonymous keys elsewhere; tags
  propagate through lineage; dashboards on gold tables without personal data.
- **Exfiltration:** large exports, `SELECT *` on sensitive tables and unusual cross-region reads
  alert; egress is restricted to approved destinations; result downloads are size-capped.
- **Deletion and retention** as in 6.5, including logs and backups.

## 10. Observability and SLOs

| SLI | SLO / alert |
|---|---|
| Freshness per table = now − max committed event time | Streaming p95 < 5 min; CDC < 15 min; page at 3x |
| Dashboard query latency p95; ad hoc p50 | 5 s; 30 s |
| Commit success and conflict rate per table | Conflicts < 1% of commits |
| Files < 64 MB per partition; compaction backlog | Alert when a closed partition stays uncompacted > 2 h |
| Metadata size and planning time per table | Planning p95 < 1 s |
| Snapshots retained; orphan bytes | Within policy |
| Erasure: request → invisible → purged | 24 h / 30 days |
| Bytes scanned and \$ per team, per query; top offenders | Weekly chargeback report |

## 11. Cost

Approximate list prices: object storage \$21/TB-month (standard, large volumes), \$12.5/TB-month
infrequent access plus \$10/TB retrieved, \$0.0004 per 1,000 GETs; compute ~\$0.05 per vCPU-hour.

| Component | Arithmetic | \$/month |
|---|---|---|
| Storage, events (purge-eligible, so Standard: section 6.5) | 3.1 PB × \$21/TB | ~65,100 |
| Storage, CDC mirrors + derived | (0.4 + 0.5) PB × \$21/TB | ~18,900 |
| Interactive compute | ~255 vCPU average consumed (1.1 PB/day of dashboard + ad hoc scans ÷ 50 MB/s), provisioned at ~450 average (1.75x: warm minimum per isolated cluster, autoscaling lag behind the 3x business-hours peak, 70% target at peak) × \$0.05 × 730 | ~16,400 |
| ETL compute | ~116 vCPU consumed (0.5 PB/day), ~200 provisioned (1.7x: skew, retries, nightly window) × \$0.05 × 730 | ~7,300 |
| Streaming, CDC merges, compaction, maintenance | ~300 vCPU × \$0.05 × 730 | ~11,000 |
| Kafka and CDC connectors | Estimate | ~12,000 |
| Object-store requests | ~2 × 10⁸ GETs/day × \$0.0004/1,000 × 30 + PUTs | ~2,500 |
| Catalog, governance, lineage services | Estimate | ~4,000 |
| Erasure purge | Rewrite compute ~\$1,200 + ~1.03 PB of superseded files awaiting expiry × \$21/TB ≈ \$21.6k (section 6.5) | ~23,000 |
| **Total** | | **~\$160,000** |

**Per TB scanned:** 1.6 PB/day × 30 = 48,000 TB/month; query compute alone is
(16,400 + 7,300) ÷ 48,000 ≈ \$0.50 per TB, and the whole platform ~\$3.30 per TB
scanned. For comparison, BigQuery's on-demand list price is \$6.25 per TiB scanned (2023 onward),
which is \$5.68 per TB (a TiB is 10% bigger).

**Levers, in order:** (1) take history out of erasure scope, then tier it: anonymizing events
older than 90 days (if legal agrees) lets 2.7 PB move to infrequent access, saving 2.7 PB ×
\$8.5/TB ≈ \$23k/month, but only for partitions access logs show are cold, or retrieval fees eat
the saving; tiering purge-eligible data instead *costs* ~\$15k/month net (\$38k of purge retrieval
against \$23k saved); (2) the post-purge expiry window (7 → 1 day cuts superseded storage from
~\$21.6k to ~\$3k, at the cost of time travel on those tables); (3) layout and compaction (without
compaction, request costs grow ~30x and scans slow);
(4) gold aggregates and the snapshot-keyed result cache for dashboards; (5) autoscaling and spot
capacity for ETL; (6) chargeback, because teams that see their \$ per query fix their queries.
**The line that is not on this table:** a platform team of ~8 engineers costs more per month than
the infrastructure, so build-vs-buy is decided by people and capabilities, not by \$ per TB.

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | "Parquet on S3 + Spark" | Freshness tiers, ACID tables, query mix, workload isolation | Governance, erasure and retention as requirements that shape the schema; engines as replaceable |
| Data & storage | Partition by date | Transaction log, OCC, compaction, Z-order with skipping math | Metadata as big data; layout as the cost model; PII separated at design time |
| Scaling | Bigger cluster | Separate clusters per workload, broadcast vs shuffle, skew | Commit-rate ceilings per table; catalog as a scaled service; regional catalogs for residency |
| Failure handling | Retries | Conflict retry, rollback by time travel, orphan cleanup | Snapshot retention vs long queries vs erasure as one policy; protocol gates for engine compatibility |
| Cost / operability | Absent | Storage and compute estimates | \$ per TB scanned, chargeback, tiering by access logs, people cost in build-vs-buy |
| Evolution | Absent | Schema evolution | Partition evolution without rewrites; format and catalog choices that let new engines in without a governance bypass |

**Principal-only insights**

- **The catalog is the control plane; choose it before the engine.** It holds the only mutable
  state (one pointer per table), serializes commits, decides policies and vends credentials.
  Engines come and go; a catalog migration is a multi-year project.
- **Open files are not open governance.** The moment any engine reads the bucket directly, row
  and column policies are suggestions. Credential vending through the catalog is what makes a
  multi-engine lakehouse governable.
- **Layout is the cost model.** Partition coarsely (day), cluster finely (Z-order on the 2–3
  predicates that matter), compact continuously; most "the lake is slow" incidents are small
  files, unclustered tables or unpruned scans, not engine bugs.
- **Deletion is a schema and retention decision, not a DELETE statement.** Keep identifiers out of
  fact tables, batch erasures with deletion vectors, budget the superseded-file storage, and make
  time-travel retention a legal decision.
- **What not to build:** under roughly 100 TB with one SQL engine and no ML on the same data, a
  managed warehouse is cheaper in people and faster to govern. A lakehouse pays when several
  engines (SQL, Spark, streaming, ML) must share petabytes in open formats, or storage cost at PB
  scale dominates.
- **Org:** the platform team owns formats, catalog, maintenance and policies; domain teams own
  their tables, contracts and freshness SLOs, with chargeback making scan costs visible.

## 13. Common mistakes and red flags

- "Store Parquet in S3 and query it with Spark" with no transaction log: partial reads, corrupt
  tables after failed jobs, LIST-based planning.
- Partitioning by a high-cardinality column (user, customer) and drowning in tiny partitions.
- No compaction plan for streaming writes; no snapshot expiry or orphan cleanup.
- Assuming min/max skipping works without clustering.
- Copy-on-write MERGE for high-churn CDC tables.
- Row-level security implemented in views while users hold bucket credentials.
- Time-travel retention of 90 days and a 30-day erasure promise.
- Lifecycle-tiering purge-eligible partitions to infrequent access: the rolling purge then pays
  ~\$38k/month of retrieval to save ~\$23k, and rewrites reset object age anyway.
- Purging silver but keeping bronze CDC change logs (every past version of a customer row) forever.
- One shared cluster for dashboards, ad hoc and ETL.
- Exactly-once claimed without storing source offsets in the table commit.

## 14. Follow-up questions

1. **S3 historically had no atomic rename or put-if-absent. How can a commit be atomic?**
   <details><summary>Answer</summary>

   Make one small object the root of each version and create it atomically. Delta creates
   `_delta_log/N.json` with put-if-absent where the store supports it (GCS, Azure), atomic rename
   on HDFS-like systems, and on S3 Databricks ran a lightweight commit service until S3 added
   conditional writes in 2024. Iceberg swaps a pointer in a catalog with compare-and-swap. Data
   files are written first and are invisible until the commit references them.

   </details>

2. **Two jobs commit to the same table at the same moment. What happens?**
   <details><summary>Answer</summary>

   One wins version r + 1. The loser reads the winner's actions and checks them against its own
   read and write sets: if the winner only appended to partitions the loser did not read, the
   loser re-commits as r + 2 without rewriting data; if the winner removed a file the loser read
   or rewrote, the loser fails and re-runs on the new snapshot. Blind appends never conflict.

   </details>

3. **Why not partition the events table by `user_id`?**
   <details><summary>Answer</summary>

   Hundreds of millions of partitions, each with tiny files: metadata explodes, planning slows
   and object-store requests multiply. Partition by day; use `bucket(N, user_id)` if joins on
   user need co-location, or cluster by user inside the day so min/max statistics skip files.

   </details>

4. **Dashboards got slow the week a new streaming job went live. Why?**
   <details><summary>Answer</summary>

   Small files: one-minute commits by many tasks create hundreds of thousands of ~30 MB files;
   each costs metadata entries, GETs with 5–10 ms first-byte latency, and footer reads, and the
   files are unclustered, so min/max skipping fails. Compact closed hours into 1 GB clustered
   files and alert on files under 64 MB per partition.

   </details>

5. **Broadcast or shuffle: a 2 TB filtered fact table joins a 3 GB dimension on 200 workers.**
   <details><summary>Answer</summary>

   Broadcast moves 3 GB × 200 = 600 GB versus ~2 TB for a shuffle, so the network favors
   broadcast, but each worker must hold a ~6–9 GB hash table. If worker memory allows it,
   broadcast; otherwise shuffle, or apply a runtime filter first: if the dimension is filtered to
   a few hundred MB at runtime, adaptive execution switches to broadcast.

   </details>

6. **How do you get exactly-once from Kafka into a table?**
   <details><summary>Answer</summary>

   Write the batch's files, then commit them in the same atomic commit as the Kafka offsets they
   cover (Delta `txn` appId/version, or the snapshot summary in Iceberg). On restart, read the
   last committed offsets from the table and resume there; a batch whose version is already
   committed is skipped. Upstream duplicates (producer retries) are removed by `event_id` dedup in
   silver.

   </details>

7. **Spark and Trino return different counts for the same table. What could cause it?**
   <details><summary>Answer</summary>

   Different snapshots (one cached an older metadata pointer); one engine version ignores or
   mis-applies delete files or deletion vectors; different policy injection (one path bypasses a
   row filter); timestamp time-zone semantics; case or type coercion differences. Compare both at
   an explicit snapshot id with policies disabled in a test environment.

   </details>

8. **A data scientist wants to train on "the table as of the last 6 months of runs." How?**
   <details><summary>Answer</summary>

   Tag the snapshot used by each training run (Iceberg tags/branches) and record snapshot ids in
   the experiment tracker; the Delta paper describes MLflow recording table versions read. Keep
   long-lived tags only on tables without personal data, or re-tag after each erasure purge,
   because a pinned snapshot keeps deleted users' rows.

   </details>

9. **How do you change partitioning from daily to hourly on a 3 PB table?**
   <details><summary>Answer</summary>

   With Iceberg partition evolution: add a new partition spec; new files are written hourly,
   old files keep the daily spec, and the planner prunes each file by its own spec, because
   queries filter on `event_ts`, not on a partition column. Optionally rewrite recent hot days in
   the background. No downtime, no full rewrite.

   </details>

10. **Snapshot expiry ran and a 3-hour ETL job failed with "file not found." Fix it.**
    <details><summary>Answer</summary>

    Expiry removed files still referenced by the snapshot the job was reading. Expire only
    snapshots older than the longest allowed job (plus margin), pin running jobs' snapshots, and
    make orphan cleanup wait days, not minutes, because it can also delete files of uncommitted
    writes.

    </details>

11. **Where do row-level security policies get enforced when people use notebooks?**
    <details><summary>Answer</summary>

    In a trusted engine that receives policies and short-lived, table-scoped credentials from
    the catalog. Notebook users never hold bucket credentials; if a notebook runtime cannot be
    trusted to apply filters, it only gets tables or views that are already filtered.

    </details>

### Variants to practice

1. **Product teams want operational dashboards that are fresh within 5 seconds, at 1,000 queries per second.**

   <details><summary>What changes</summary>

   The lakehouse's freshness is bounded by commit cadence (a table sustains only several commits
   per second, and one-minute commits already create 144,000 files a day), and 1,000 QPS of
   sub-second queries would need every query to hit hot, pre-aggregated data. The decision that
   flips is "one storage layer for everything": add a real-time OLAP store or stream-maintained
   aggregates fed directly from Kafka for the last hours or days, and keep the lakehouse as the
   history and the source for rebuilds, reconciled daily (the hot/cold split of
   [18-ad-click-aggregator.md](18-ad-click-aggregator.md)). The new bottleneck is keeping two
   definitions of each metric consistent; the windowing and watermark machinery is in
   [`stream_processing`](../stream_processing/).

   </details>

2. **EU users' data must never leave the EU, but global analysts need worldwide totals.**

   <details><summary>What changes</summary>

   One bucket and one catalog no longer works: residency makes region the first partition key of
   the whole platform, above any table partition. The decision that flips is where queries run:
   regional buckets and catalogs hold raw data, the query engine pushes aggregation into each
   region (a federated plan whose cross-region exchange carries only aggregates), and policies
   forbid raw-row exchange. Join planning changes: a broadcast of an EU dimension to US workers is
   now illegal, so the optimizer must know residency tags. Lineage must prove that derived global
   tables contain only aggregates ([`security`](../security/) privacy section,
   [`partitioning`](../partitioning/) on tenant and region sharding).

   </details>

3. **ML training reads 2 PB per epoch from these tables with random shuffling, on thousands of GPUs.**

   <details><summary>What changes</summary>

   Interactive SQL reads little and selectively; training reads everything, repeatedly, and wants
   randomness. The bottleneck moves to object-store request rate and throughput per prefix (S3
   documents per-prefix request limits), and to row-level random access, which Parquet does not
   provide. The decision that flips is the file layout for this consumer: write a training copy
   with large files and row groups shuffled at write time (so sequential reads are already random),
   spread across many prefixes, with a local NVMe cache tier in the training cluster; keep the
   snapshot id with the model for reproducibility ([`blob_storage`](../blob_storage/) on
   throughput and caching in front of objects).

   </details>

4. **A feature-store table of 50 TB receives 100,000 key updates per second and must be queryable within 1 minute.**

   <details><summary>What changes</summary>

   The CDC math of 6.4 at 20x the update rate with a 5x tighter cadence: copy-on-write is
   impossible, and even merge-on-read must locate 6 M keys per minute across all files and fold
   deletion vectors back constantly, while one commit per minute leaves no room for conflicting
   compaction. The decision that flips is "the table is the serving store": put the current state
   in a log-structured key-value store designed for random updates (the LSM of
   [`storage_engines`](../storage_engines/)), and have the lakehouse ingest its change log for
   history and analytics. If it must stay a table, use a record-level index (key → file) and a
   single writer per table that batches merges and compactions in one commit stream.

   </details>

## 15. Real-world references

- **Armbrust et al., *Delta Lake: High-Performance ACID Table Storage over Cloud Object Stores*
  (VLDB 2020, Databricks):** the log of JSON commits with Parquet checkpoints every 10 commits,
  put-if-absent or a commit service on S3, serializable writes, several commits per second per
  table, time travel, OPTIMIZE to ~1 GB files, Z-ordering, an SSD cache, and the observation that
  around half of Databricks' 2014–2016 support escalations were data corruption, consistency or
  performance problems with cloud-storage table layouts. Built as a toy in
  [`stream_processing/lakehouse.hpp`](../stream_processing/lakehouse.hpp).
- **Armbrust, Ghodsi, Xin and Zaharia, *Lakehouse: A New Generation of Open Platforms that Unify
  Data Warehousing and Advanced Analytics* (CIDR 2021):** the argument for warehouses' features on
  open files.
- **Apache Iceberg table specification:** snapshots, manifest lists and manifests with column
  bounds, catalog-pointer commits with optimistic concurrency, sequence numbers, row-level deletes
  (v2) and deletion vectors (v3), hidden partitioning and partition evolution. Iceberg was created
  at Netflix and is an Apache project.
- **Uber Engineering, *Hudi: Uber Engineering's Incremental Processing Framework on Apache Hadoop*
  (2017):** upserts and incremental pulls on a data lake.
- **Melnik et al., *Dremel: Interactive Analysis of Web-Scale Datasets* (VLDB 2010)** and *Dremel:
  A Decade of Interactive SQL Analysis at Web Scale* (VLDB 2020): nested columnar storage (which
  inspired Parquet) and disaggregated storage and compute at Google.
- **Dageville et al., *The Snowflake Elastic Data Warehouse* (SIGMOD 2016):** separation of
  storage and compute, immutable table files in object storage with min/max metadata used for
  pruning.
- **Edara and Pasumansky, *Big Metadata: When Metadata is Big Data* (VLDB 2021):** BigQuery
  managing table metadata with the same columnar machinery as data.
- **The engines of section 6.3:** Sethi et al., *Presto: SQL on Everything* (ICDE 2019);
  Armbrust et al., *Spark SQL* (SIGMOD 2015) and *Structured Streaming* (SIGMOD 2018); Behm et
  al., *Photon: A Fast Query Engine for Lakehouse Systems* (SIGMOD 2022, Databricks).
- **AWS:** S3 strong read-after-write consistency (December 2020) and conditional writes (2024),
  the primitives under every commit protocol in section 6.1 ([`blob_storage`](../blob_storage/)
  section 11).

Related designs: [18-ad-click-aggregator.md](18-ad-click-aggregator.md) (streaming vs batch truth),
[16-metrics-monitoring.md](16-metrics-monitoring.md) (time-series storage), [15-distributed-message-queue.md](15-distributed-message-queue.md)
(the log feeding ingestion), [33-vector-search-rag.md](33-vector-search-rag.md) (another derived,
rebuildable index over the same source data).
