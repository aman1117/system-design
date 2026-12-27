# Design a centralized logging platform (Splunk/ELK/Loki-scale)

> **Asked at:** Datadog, Splunk, Elastic, Grafana Labs, Google, Meta, Amazon, Microsoft, Uber, Cloudflare, infra/observability platform teams · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`observability`](../observability/), [`messaging`](../messaging/), [`search_geo`](../search_geo/), [`storage_engines`](../storage_engines/), [`blob_storage`](../blob_storage/), [`reliability`](../reliability/), [`security`](../security/), [`stream_processing`](../stream_processing/), [`architecture`](../architecture/)
> **Prerequisite reading:** [`observability`](../observability/) section 6 and section 8 with its [logging-platform subsection](../observability/README.md#the-logging-platform-agent-buffer-indexer-tiers) (built in [`observability/logs.hpp`](../observability/logs.hpp)), [`messaging`](../messaging/) sections 4, 8, 9 and 16, [`search_geo`](../search_geo/) sections 3 and 6, [`storage_engines`](../storage_engines/) sections 8 and 11, [`blob_storage`](../blob_storage/) section 13.

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

Logs look like the easy pillar: append text, grep it later. At 200 TB a day the hard parts are
elsewhere. An inverted index over every byte costs more than the bytes; every team is a tenant, and
one of them will triple its volume during the incident when everyone needs logs; logs carry things
that must never be stored (passwords, tokens, card numbers) and records that must never be deleted
(anything under legal hold); and the platform must stay up while the fleet it records is failing.
You built the mechanisms: a scrubber and both index designs (`scrub`, `FullTextIndex`, `LabelIndex`)
in [`observability/logs.hpp`](../observability/logs.hpp), unbiased dynamic sampling in
[`observability/events.hpp`](../observability/events.hpp), postings compression in
[`search_geo/inverted_index.hpp`](../search_geo/inverted_index.hpp), column layouts and Bloom filters in
[`storage_engines/columnar.hpp`](../storage_engines/columnar.hpp) and
[`storage_engines/bloom.hpp`](../storage_engines/bloom.hpp), the replicated log in
[`messaging/log_broker.hpp`](../messaging/log_broker.hpp), lifecycle tiers in
[`blob_storage/object_store.hpp`](../blob_storage/object_store.hpp), token buckets and shuffle sharding
in [`reliability/rate_limiters.hpp`](../reliability/rate_limiters.hpp) and
[`reliability/shuffle_sharding.hpp`](../reliability/shuffle_sharding.hpp), and crypto-shredding and
hash-chained audit logs in [`security/envelope.hpp`](../security/envelope.hpp) and
[`security/audit_log.hpp`](../security/audit_log.hpp).

---

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants |
|---|---|---|
| 0–5 | Clarify: volume, query shapes, freshness, retention classes, PII, legal hold, tenancy | You separate tailing, needle search and aggregation |
| 5–10 | Estimates: bytes/s, events/s, Kafka size, stored bytes per tier, scan rates | Index cost as the driving number |
| 10–15 | Ingest, query, retention and hold APIs; event, block and catalog model | Labels vs fields, blocks as the unit of everything |
| 15–25 | Agents, gateways, Kafka, ingesters, object storage, catalog, query path, alert path | Three paths, each with a failure story |
| 25–45 | Deep dives: backpressure, Kafka as the WAL and scrubbing, indexing cost per TB/day, query fan-out and tiers, noisy neighbours | Numbers, pruning before scanning, limits as architecture |
| 45–60 | Scale, failures, privacy, cost, build vs buy | Cross-AZ bytes, volume governance, platform independence |

---

## 1. Clarify the problem

| Question | Why it matters |
|---|---|
| Internal platform (teams are tenants) or SaaS (customers are tenants)? | Isolation strength, billing, abuse model |
| Volume, growth, peak-to-average? What happens to volume during incidents? | Error storms multiply volume exactly when logs matter |
| Which queries: tail one service, needle by `trace_id` across everything, aggregations, regex? | Picks the index strategy (6.3) |
| How fresh must a line be to be searchable? | Whether recent data is served from memory |
| Retention per class? Compliance, legal hold, GDPR erasure? | Tiers, WORM storage, deletion mechanics |
| Are logs used for alerting, billing or security detection? | Loss tolerance per class |
| Do logs contain personal data or secrets today? | Scrubbing as a pipeline stage, not a guideline |

**Functional.** (1) Collect from hosts, containers, serverless and apps (files, stdout, OTLP).
(2) Parse, normalise timestamps, enrich (service, owner, deploy version), scrub PII and secrets.
(3) Search with label filters, text and field predicates, live tail, aggregations. (4) Retention per
class, legal holds, delete requests, export to a SIEM. (5) Alerts on log patterns. (6) Per-tenant
quotas and cost reports.

**Non-functional.**

| Property | Target |
|---|---|
| Ingest lag (written → searchable) | p50 < 10 s, p99 < 60 s |
| Query latency | One service, 1 h: p95 < 2 s. Needle by id, all services, 24 h: p95 < 15 s. 30-day aggregations: async, < 5 min |
| Durability | No loss once the gateway acknowledges (audit class survives an AZ loss); before that, a bounded agent buffer |
| Availability | Ingest and query 99.9%, log-derived alerts 99.95%; no dependency on the systems it records |
| Retention | Standard 30 days, extended 1 year, audit 7 years (WORM), legal hold indefinite |
| Isolation | One tenant's flood or query must not move another tenant's lag or latency |

**Out of scope:** metrics ([`16-metrics-monitoring.md`](16-metrics-monitoring.md)), trace storage,
SIEM detection content, ML anomaly detection.

---

## 2. Back-of-the-envelope estimates

**Assumptions:** 100,000 hosts running ~1M containers in 3 regions; 2,000 services owned by 400
teams (tenants); 500-byte average event (JSON, ~15 fields); **200 TB/day raw**; peak-to-average 2.5x.

- **Events:** $200 \times 10^{12} / 500 = 4 \times 10^{11}$/day $\div 86{,}400$ = **4.6M/s** average, **11.6M/s** peak.
- **Bytes:** $200\ \text{TB} / 86{,}400 = 2.3$ GB/s average, **5.8 GB/s** peak. Per host 2 GB/day = 23 KB/s; noisy hosts 10x.
- **On the wire** (agent zstd batches, assume 5x): 463 MB/s average, **1.16 GB/s** peak.
- **Kafka, 24 h replay buffer:** $463\ \text{MB/s} \times 86{,}400 = 40$ TB/day $\times$ RF 3 = **120 TB**. Peak disk writes $1.16 \times 3 = 3.5$ GB/s; at ~120 MB/s sustained per broker (assumption with headroom for reads and re-replication) that is 29: **30 brokers**. Disk: 120 TB ÷ 30 = 4 TB per broker of retained data, so 4 TB disks would be **100% full** with no room for a surge day, a slow consumer or a re-replication; give each broker **8 TB** (50% full; ~6 TB, 67%, is the minimum), or keep 4 TB disks and run ~45 brokers. At ≤ 5 MB/s per partition, $1.16\ \text{GB/s} / 5\ \text{MB/s} = 232$: **256 partitions** ([`messaging`](../messaging/) section 16).
- **Stored** (columnar + zstd, assume 10x; Bloom filters add 6% of compressed, derived in 6.3): $20 + 1.2 =$ **21.2 TB/day**.
- **Retention mix** (75% standard 30 days, 23% extended 1 year, 2% audit 7 years): days 1–30 $21.2 \times 30 = 636$ TB; extended days 31–365 (365 − 30 = 335 days) $21.2 \times 0.23 \times 335 = 1{,}633$ TB; audit days 31–365 $21.2 \times 0.02 \times 335 = 142$ TB; audit years 2–7 $21.2 \times 0.02 \times 365 \times 6 = 929$ TB; **≈ 3.3 PB**. A full-text index at ~1.0x raw per copy with one replica needs $200 \times 1.0 \times 2 \times 30 = 12$ PB of SSD for the 30-day window alone (17 PB provisioned at 70% full).
- **Ingest CPU:** parse + scrub + enrich + encode (columns, dictionaries, Blooms) at ~20 MB/s raw per core (assumption; regex parsing dominates): $5.8\ \text{GB/s} / 20\ \text{MB/s} = 290$ cores, 414 at 70%: **26 ingesters** of 16 vCPU, i.e. **~2 vCPU per TB/day** ingested (416 ÷ 200), the figure 6.3 uses.
- **Queries:** ~50,000 interactive/day from 10,000 engineers, ~10/s in incidents. One service with 0.5% of volume over 1 h: $200\ \text{TB}/24 \times 0.005 = 42$ GB raw; at ~1 GB/s per core for decompression plus literal matching (assumption; zstd decompresses on the order of 1 GB/s per core) that is 42 core-seconds, **0.4 s on 100 cores**. A needle (one `trace_id`, all services, 24 h) with no index scans 200 TB: **100 s on 2,000 cores**.

**So what:**

1. **The index, not the data, picks the architecture:** 12 PB of SSD for full text vs ~640 TB of
   compressed blocks in object storage for the same 30 days (6.3).
2. **Scanning is cheap in dollars and slow for needles.** Service-scoped queries are sub-second; a
   fleet-wide needle needs pruning (time, labels, Bloom filters), not more cores.
3. **Kafka holds 120 TB and moves ~3.5 GB/s**; the cross-AZ bytes around it become the largest
   line item (section 11).
4. **Ingest must absorb 2.5x surges during incidents** with buffers and priorities; autoscaling
   reacts in minutes.

---

## 3. API design

**Ingest** (OTLP accepted; native JSON lines or protobuf, zstd):

```http
POST /v1/logs
Authorization: Bearer <workload token; the tenant is derived from it, never from a header>
X-Batch-Id: agent-7f3a:9182        # agent id + monotonic sequence: retries are idempotent

{"resource": {"service": "checkout", "env": "prod", "cluster": "use1-c3", "pod": "checkout-7f9c"},
 "records": [{"ts": "2026-11-18T14:02:11.482Z", "level": "ERROR",
              "body": "payment authorization timed out after 3000 ms",
              "attrs": {"route": "/v1/pay", "status": 504, "trace_id": "db5b5fab8f4d3e27dda1494c73cf256d"}}]}
```

`200 {"accepted": 412}` = durable in Kafka, delete from buffer; `207` per-record rejects (too
large, too old); `429` + `Retry-After` = tenant over rate, back off with jitter and keep buffering;
`413` split the batch; `503` retry another gateway. Gateways remember the last sequence per agent
for 10 minutes and acknowledge duplicates without producing them
([`api_design`](../api_design/) section 3).

**Query** (label selector, line filters, parsing, field predicates, optional aggregation):

```json
POST /v1/query
{"query": "{service=\"checkout\", env=\"prod\"} |= \"timed out\" | json | status >= 500",
 "start": "2026-11-18T08:00:00Z", "end": "2026-11-18T14:00:00Z", "limit": 1000, "direction": "backward"}

{"lines": [{"ts": "2026-11-18T13:59:58.120Z", "labels": {"pod": "checkout-7f9c"},
            "body": "payment authorization timed out after 3000 ms", "attrs": {"status": 504}}],
 "stats": {"blocksInRange": 960, "blocksPrunedByBloom": 701, "bytesScanned": 14200000000},
 "nextCursor": "eyJ0cyI6IjIwMjYtMTEtMThUMTM6NTk6NTguMTIwWiJ9"}
```

Queries estimated above 24 hours or 2 TB scanned become **search jobs**: `POST /v1/search-jobs`
returns `202` and an operation id to poll ([`api_design`](../api_design/) section 6).
`bytesScanned` is always reported because it is what the tenant pays for.

**Retention, holds, deletion** (audited admin APIs):

```json
PUT  /v1/tenants/payments/retention  {"standard_days": 30, "extended_days": 365, "audit_years": 7}
POST /v1/legal-holds    {"hold_id": "case-2026-114", "tenant": "payments", "selector": "{service=~\"checkout|ledger\"}",
                         "from": "2026-09-01T00:00:00Z", "to": "2026-11-18T00:00:00Z", "reason": "litigation"}
POST /v1/delete-requests {"tenant": "payments", "selector": "{service=\"crm\"}", "filter": "customer_ref = \"c_8d1e\""}
```

**Alert rules** are streaming rules evaluated at ingest (section 5), registered with
`PUT /v1/rules/{namespace}`: a selector, a match expression and the counter to emit.

---

## 4. Data model and storage choice

**Event:** `ts` (event time), `observed_ts` (agent time), `tenant`, stream labels, `level`, `body`,
`attrs` (typed map), `trace_id`, `span_id`, `sample_rate`, `scrubber_version`.

**Labels vs fields.** Labels identify a **stream**, `stream_id = hash64(tenant, sorted labels)`,
and are the only indexed values: `service`, `env`, `cluster`, `namespace`, `level`,
`retention_class`. High-cardinality values (`pod`, `trace_id`, `user`, `status`, `route`) are
**fields**, stored as columns. A `pod` label on 1M containers with 20% daily churn would create
200,000 new streams a day, each with its own tiny blocks: the cardinality lesson of
[`observability`](../observability/) section 6 applied to logs.

**Block** (the unit of storage, retention, caching and deletion): a columnar file per (tenant,
retention class, stream group, time range), ~1 GB raw / ~100 MB compressed after compaction.
`ts` delta-encoded; `level`, `service`, `pod`, `route`, `status` dictionary + run-length
([`storage_engines`](../storage_engines/) section 11); `trace_id` fixed 16-byte column; `body` in
64 KB zstd pages; frequent `attrs` keys promoted to typed columns, the rest in a JSON column; a
footer with min/max per page and a split-block Bloom filter of body tokens and ids.

**Catalog** (the only mutable metadata; sharded relational store, partition key `(tenant, day)`):

```sql
CREATE TABLE blocks (
  tenant TEXT, day DATE, block_id TEXT,          -- block_id = partition-startoffset-endoffset
  retention_class TEXT, stream_labels JSONB, min_ts BIGINT, max_ts BIGINT,
  raw_bytes BIGINT, stored_bytes BIGINT, tier TEXT, url TEXT, scrubber_version INT,
  delete_after DATE, hold_ids TEXT[],
  PRIMARY KEY ((tenant, day), block_id));
CREATE TABLE legal_holds (hold_id TEXT PRIMARY KEY, tenant TEXT, selector TEXT,
  from_ts BIGINT, to_ts BIGINT, created_by TEXT, released_at TIMESTAMP);
```

$200\ \text{TB/day} / 1\ \text{GB} = 200{,}000$ blocks/day, 73M rows a year: a modest sharded
database. **Retention drops whole blocks**, never rewrites them, which works because blocks never
mix tenants or retention classes (the same reason a time-series database drops whole blocks,
[`16-metrics-monitoring.md`](16-metrics-monitoring.md) section 4).

| Access pattern | Rate | Path |
|---|---|---|
| Append events | 4.6M/s avg | Agent → gateway → Kafka → ingester |
| Search last 2 min | most incident queries | Queriers → ingesters' open blocks in memory |
| Search 2 min – 30 days | ~50,000/day | Catalog prune → Bloom prune → column reads, SSD cache |
| Search 31–365 days | rare | Search jobs on the cold tier |
| Live tail | ~2,000 sessions | Ingesters push matching lines |
| Retention sweep, hold check | daily | Catalog by `delete_after`, joined with `legal_holds` |

**Why these stores:** Kafka is the durable, replayable buffer ([`messaging`](../messaging/) section
4); object storage gives 11-nines durability at \$0.023/GB-month or less with no capacity planning
([`blob_storage`](../blob_storage/) section 3); the catalog is small and transactional. A search
cluster that keeps data on its own disks couples compute to retention: keeping 30 days means paying
for 30 days of SSD-attached nodes.

---

## 5. High-level design

```mermaid
flowchart LR
    Apps["Apps<br/>stdout, files, OTLP"] --> Agent["Node agent<br/>tail, batch, dedupe,<br/>bounded disk buffer"]
    Agent -->|"zstd batches"| GW["Ingest gateways<br/>auth, tenant token buckets"]
    GW --> K["Kafka<br/>priority topics,<br/>24 h replay buffer"]
    K --> ING["Ingesters<br/>parse, scrub, enrich,<br/>columnar blocks"]
    ING -->|"log-derived counters"| MET["Metrics system"]
    MET --> AL["Alerting<br/>burn rates, routing"]
    ING -->|"block every 2 min"| OBJ["Object storage<br/>standard, then cold tiers"]
    ING -->|"block rows"| CAT["Catalog<br/>blocks, holds, retention"]
    COMP["Compactor<br/>merge, delete requests,<br/>tier moves"] --> OBJ
    COMP --> CAT
    UI["Search UI, API,<br/>search jobs"] --> QF["Query frontend<br/>split, fair queue,<br/>limits, results cache"]
    QF --> QR["Queriers<br/>stateless, SSD cache"]
    QR --> CAT
    QR --> OBJ
    QR -->|"last 2 min"| ING
    CP["Config pipeline<br/>parsers, scrub rules,<br/>staged per cell"] -.-> ING
    CP -.-> Agent
```

- **Agents** (Fluent Bit/Vector/OpenTelemetry Collector class) tail container output, attach
  resource labels, collapse repeated lines, batch, compress, retry and buffer within bounds (6.1).
- **Gateways** authenticate the workload, map it to a tenant, apply token buckets, dedupe batch ids
  and produce to Kafka. **Ingesters** (one consumer group) parse, scrub, enrich, run streaming
  rules, build blocks, serve the last ~2 minutes from memory, upload, insert catalog rows, then
  commit offsets (6.2). The **compactor** merges 2-minute blocks into ~1 GB blocks, applies delete
  requests and moves tiers. The **query frontend** splits by time, queues fairly per tenant, caps
  scans and caches immutable slices; **queriers** prune and scan (6.4). The **config pipeline** ships
  parser and scrubber rules cell by cell, because a bad regex is a fleet-wide CPU outage.

**Write path:**

```mermaid
sequenceDiagram
    participant AG as Agent
    participant GW as Gateway
    participant K as Kafka partition 117
    participant IN as Ingester
    participant S3 as Object storage
    participant C as Catalog
    AG->>GW: POST /v1/logs, batch seq 9182, tenant payments
    GW->>GW: token bucket for payments, allowed
    GW->>K: produce, acks all
    K-->>GW: offset 77120431
    GW-->>AG: 200 accepted, agent deletes batch from disk
    K->>IN: fetch from last block end offset
    IN->>IN: parse, scrub, enrich, streaming rules
    IN->>IN: append to open block, visible to queriers
    IN->>S3: PUT block 117-77100000-77160000
    IN->>C: insert block row, idempotent on block id
    IN->>K: commit offset 77160000
```

**Query path:**

```mermaid
sequenceDiagram
    participant U as Engineer
    participant QF as Query frontend
    participant C as Catalog
    participant QR as Queriers
    participant S3 as Object storage
    participant IN as Ingesters
    U->>QF: checkout, contains timed out, last 6 h, newest 1000
    QF->>QF: tenant queue, 24 slices of 15 min, newest first
    QF->>C: blocks for payments, service checkout, slice range
    C-->>QF: about 40 blocks per slice
    QF->>QR: slice tasks
    QR->>QR: Bloom probe per block, 70 percent skipped
    QR->>S3: ranged GETs, ts and body columns only
    QR->>IN: unflushed lines of the last 2 min
    QR-->>QF: matches per slice, sorted by time
    QF-->>U: 1000 lines after 3 slices, stop early
    Note over QF: slices older than 10 min are immutable and cached
```

**Alert path: alert on counters derived from logs, not on log queries.**

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Scheduled queries | Run a stored query every N minutes | Full query language | Cost grows with rules × range; minutes of delay; reads "0 errors" when ingest lags | Rare, complex conditions |
| **Streaming rules at ingest** | Ingesters match each parsed event against the tenant's rules and increment `log_matches_total{rule, service}` | Seconds of delay; no storage reads | Per-event predicates and counts only | **Default** |

The counters flow to the metrics system, which alerts with multiwindow burn rates
([`observability`](../observability/) section 12). 20,000 rules × 4.6M events/s cannot be a nested
loop: rules are indexed by stream labels and literal patterns compiled into one multi-pattern
automaton (Aho-Corasick) per tenant. Windows close on event time with a watermark: when all lines up to
that time have probably arrived
([`stream_processing`](../stream_processing/) section 9); when ingest lag exceeds a rule's window
the rule reports "data delayed", because absence of logs is not health.

---

## 6. Deep dives

### 6.1 Collection: agents, backpressure and the local disk buffer

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| In-process shipping | The logging library sends over the network | No agent | A slow backend blocks or bloats the app; per-language logic | Serverless |
| Sidecar per pod | A shipper next to each app | Per-app isolation | 1M sidecars of memory; upgrade pain | Strict per-tenant isolation on shared nodes |
| **Node agent** | One shipper per node tails all containers | One process per host; buffering and limits in one place | Shared fate on the node | **Default** |
| Syslog over UDP | Fire and forget | Trivial | Silent loss, no backpressure, no auth | Legacy network gear |

**The backpressure chain.** The application never blocks: it writes to stdout or a file that the
runtime rotates; libraries that ship directly use an asynchronous appender with a bounded ring
buffer that drops and counts. Behind that: (1) on `429`/`503` the agent retries with exponential
backoff, full jitter and `Retry-After` ([`reliability`](../reliability/) section 3); (2) batches
fill a bounded memory queue (64 MB), then a bounded compressed disk queue (2 GB); (3) when the disk
is full the agent drops `DEBUG`, then `INFO`, then `WARN`, keeping `ERROR` and audit to last, counts
every drop and later sends "dropped 18,442 lines, reason=buffer_full" so missing data is visible as
missing; (4) file-tail checkpoints (inode + offset) survive agent restarts.

**Buffer arithmetic.** 2 GB of 5x-compressed batches at 23 KB/s raw holds
$2 \times 10^9 \times 5 / 23{,}000 \approx 435{,}000$ s, about 5 days at average rate and about 12
hours for a host at 10x. A 1-hour backend outage loses nothing.

**Bounded, always.** Unbounded telemetry buffering turns a logging outage into an application
outage: in the AWS Kinesis event of November 2020, Lambda's local buffering of metrics it could not
deliver contributed to memory contention
([postmortem 12](../case_studies/postmortems.md#12-aws-kinesis-adding-capacity-crossed-a-thread-limit-2020-11-25)).
Cap memory, disk and CPU (cgroup, ~1% of a core on average).

**Recovery without a stampede.** After a 1-hour outage the fleet holds
$2.3\ \text{GB/s} \times 3{,}600 = 8.3$ TB of raw backlog. Flushed at full speed it hits the
gateways at many times peak and the shedding prolongs the outage (the metastable loop,
[`reliability`](../reliability/) section 7). Agents cap catch-up at 2x their normal rate: the extra
1x drains the one-hour backlog in about an hour (backlog ÷ extra speed), inside the 2.5x peak sizing.

**Choice:** node agents with bounded queues, priority dropping, counted loss, jittered retries,
capped catch-up, and redaction of obvious secrets before data leaves the host (6.2).

### 6.2 Ingestion: Kafka as the write-ahead log, parsing and PII scrubbing

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Direct to ingesters, RF 3 in memory (Loki-style) | Streams hashed to 3 ingesters with local WALs | No Kafka | Ingest coupled to storage health; no replay after a parser bug; 3x ingest CPU | Moderate scale |
| **Kafka, one hop** | Gateways produce; ingesters consume, upload blocks, commit offsets | Absorbs surges and slow storage; replay after bugs; extra consumers (SIEM export) for free | 120 TB of brokers; cross-AZ bytes | **Large scale** |
| Kafka, two hops | Raw topic → processors → processed topic → writers | Separate deploys for parsing and storage | Doubles Kafka bytes and cost | Separate owning teams |
| Object storage first | Agents upload batches; ingesters index from there | Cheapest durable buffer | Upload latency; small-object storms | Batch analytics, not search |

**Kafka is the ingesters' WAL.** An ingester builds a block from offsets $[a, b)$ of partition 117,
uploads it as `117-a-b`, inserts the catalog row (idempotent on `block_id`), and only then commits
$b$. A replacement resumes from the catalog's last $b$: at most 2 minutes of one partition are
re-processed, the same block id comes out, and an uploaded-but-uncatalogued object is an orphan for
garbage collection ([`blob_storage`](../blob_storage/) section 9). Exactly-once blocks from
at-least-once delivery ([`messaging`](../messaging/) section 8), with no second WAL.

**Topics by priority:** `logs-audit` (acks=all, min.insync.replicas=2, replicas across AZs, never
sampled), `logs-standard`, `logs-debug` (ingesters stop consuming it first when standard lag grows).
**Key** = `(tenant, stream)` so a stream's events compress together; streams above 5 MB/s are
salted over several partitions; each tenant is **shuffle-sharded** onto 8 of 256 partitions. There are
$\binom{256}{8}$ ways to choose 8 of 256 (just as $\binom{8}{2} = 28$ ways to choose 2 of 8 cards), which
makes a *total* overlap with a flooding tenant negligible, $1/\binom{256}{8} \approx 2.4 \times 10^{-15}$,
but a *partial* one common. To share nothing, all 8 picks of another tenant must avoid the flooded 8:
the first with chance 248/256, the next 247/255, and so on, together 0.773. So it shares at least one
partition with probability $1 - \binom{248}{8}/\binom{256}{8} \approx 0.227$, and **~90 of the other 399
tenants** have a lagging partition when one tenant floods
([`reliability/shuffle_sharding.hpp`](../reliability/shuffle_sharding.hpp)). Shuffle sharding bounds
the damage to 1/8 of a victim's partitions; **partition-lag-aware routing** removes it: when a
stream is assigned (its first batch, or when its partition's lag crosses the threshold), the
gateway picks its partition by **power of two choices** among the tenant's 8: sample 2 distinct
ones and take the less lagged (consumer lag in seconds, refreshed every few seconds; as in
[`networking`](../networking/) section 8, this avoids every gateway stampeding onto the single
least-lagged partition). A flooded partition loses every comparison, so a victim stops writing
to it within seconds and only
the records already queued there wait. Per-stream ordering is preserved by keeping a stream
pinned while its partition is healthy and moving it only at a block boundary.

**Order inside an ingester:** parse → normalise timestamps (clamp events dated more than 10 minutes
ahead to `observed_ts`) → **scrub** → enrich → streaming rules → route to retention class → encode.
Scrubbing precedes everything persisted beyond the 24-hour, encrypted, access-restricted Kafka
buffer, and precedes rules, so alert payloads never carry PII.

| Scrubbing layer | Mechanism | Catches | Misses |
|---|---|---|---|
| Source | Typed log fields with sensitivity tags; request bodies never logged | Known fields, by construction | Free text, stack traces |
| Agent | Secret patterns: cloud access keys, `eyJ` JWTs, `BEGIN PRIVATE KEY`, `password=` | Credentials before they leave the host | Novel formats |
| Ingester, fields | Per-tenant schema classes field as public, internal, personal or secret: personal → keyed-HMAC pseudonym, secret → dropped | Known fields with sensitive content | Personal data in `body` |
| Ingester, text | Email, phone, IP, card number (regex + Luhn), national-id detectors | Common identifiers | Names, addresses |
| Audit | Review a 0.01% sample; secret scanner over stored blocks | Detector misses, measured | |

Two numbers to know. A random 16-digit string passes the Luhn check with probability 1/10 (for any
first 15 digits, exactly one last digit fits), so a
card detector that ignores Luhn destroys every numeric id and one that trusts Luhn alone still flags
10% of them: scope it to fields and contexts. In [`observability/logs.hpp`](../observability/logs.hpp)
a naive `\b\d{16}\b` + email scrubber leaks 55,206 of 106,620 planted secrets and destroys all 15,068
Luhn-failing order ids; `scrub()` (tokens first, cards only if Luhn holds, IPs truncated) leaks 0 and
keeps them all. And every block records its `scrubber_version`, so a detector bug maps to an exact
list of blocks to rewrite.

**Parser and scrubber configuration is code.** One catastrophically backtracking pattern consumes
every ingester's CPU at once, as one WAF rule did to Cloudflare's edge in 2019
([postmortem 10](../case_studies/postmortems.md#10-cloudflare-one-waf-regex-exhausted-cpu-worldwide-2019-07-02)).
Use a linear-time regex engine (RE2-class), give each event a CPU budget (say 50 µs) after which it
is stored unparsed and flagged, test patterns for CPU in CI, and roll configuration out cell by
cell with automatic rollback ([`reliability`](../reliability/) section 13).

### 6.3 Indexing strategy: full text, labels only, or columns with skip indexes

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| **Full-text inverted index** (Lucene/Elasticsearch, Splunk-style) | Tokenise every line; postings per term per segment; source stored alongside | Any term over any range in ms to s; facets | Index ≈ data size per copy; heavy indexing CPU; SSD-attached nodes | Security search, small volumes |
| **Labels only + brute-force scan** (Loki-style) | Index stream labels; compressed chunks in object storage; select streams, then decompress and grep | Tiny index; cheapest ingest | A needle without a narrowing label scans everything | Tailing and debugging known services |
| **Columnar blocks + skip indexes** (ClickHouse/Scuba/Husky-style) | Columns per field, min/max per page, Bloom filters per block | Field predicates read 1–2 columns; Blooms prune needles; fast aggregations | More complex write path; Bloom false positives; weak free-text relevance | **Large-scale operational logs** |
| Hybrid | Columnar for all; full text for an opt-in slice | Pays for full text only where needed | Two engines | Security tenant |

**Cost per TB/day ingested, 30 days searchable.** Labelled assumptions, the same unit prices as
the logging bill of [`observability`](../observability/) section 8 (`monthly_storage_cost` in
[`observability/logs.hpp`](../observability/logs.hpp)): full-text index + compressed source ≈ 1.0x
raw per copy, **two copies** (primary + one replica), disks **70% full**, on SSD block storage at
**\$80/TB-month** (\$0.08/GB, [`principal/cost_model.hpp`](../principal/cost_model.hpp)); object
storage **\$23/TB-month** with no extra copies (durability is the store's job); compute
**\$35 per vCPU-month** (the canonical \$140/month 4-vCPU VM), added separately because the
storage prices exclude it; full-text indexing at ~5 MB/s raw per core (an assumption, ~4x the
cost of columnar encoding); every ingested byte is scanned 10 times in its life.

| Per TB/day | Full text | Labels + scan | Columnar + Blooms |
|---|---|---|---|
| Bytes kept | $2 \times 30 = 60$ TB SSD, 86 TB provisioned at 70% | $0.1 \times 30 = 3$ TB object | $0.106 \times 30 = 3.2$ TB object |
| Storage | 86 × \$80 = \$6,860 | 3 × \$23 = \$69 | 3.2 × \$23 = \$73 |
| Ingest compute | ~2 vCPU parse/scrub + ~8 vCPU indexing (29 MB/s peak ÷ 5 MB/s ÷ 0.7): \$350 | ~2 vCPU (section 2): \$70 | ~2 vCPU (section 2; dictionaries and Blooms are inside its 20 MB/s per core): \$70 |
| Query compute | index lookups | 10 TB scanned/day = 10,000 core-s/day: ~\$4 | less after pruning |
| **Total per month** | **≈ \$7,200** | **≈ \$145** | **≈ \$145** |
| At 200 TB/day | ≈ \$1.44M | ≈ \$29k | ≈ \$29k |

The surprise is the query line: 1 TB raw at 1 GB/s per core is 1,000 core-seconds, about one cent.
Scanning costs **latency**, not dollars: a 24-hour fleet-wide needle in 10 seconds by brute force
needs $200\ \text{TB} / 10\ \text{s} / 1\ \text{GB/s} = 20{,}000$ cores on standby. Full text pays
at write time for every byte, including the many bytes nobody reads; scanning pays per byte read.
Pruning buys back the latency. The 1.0x assumption is deliberately round: the toy `FullTextIndex` in
[`observability/logs.hpp`](../observability/logs.hpp) measures an index of 37% of raw plus source
compressed 5.4x, about 0.56x per copy, without the positions, doc values and field mappings of a real
engine. At 0.56x the storage line is \$3,830 per TB/day (observability's figure) and the column
~\$4,200 with indexing CPU, still ~29x the columnar design; at 1.0x it is ~50x.

**Sizing the Bloom filters.** A 1 GB-raw block holds ~2M events; assume ~5M distinct tokens (ids
make most tokens unique). At 1% false positives a classic Bloom filter needs
$-\ln 0.01 / (\ln 2)^2 = 9.6$ bits per element ([`storage_engines`](../storage_engines/) section 8):
$5 \times 10^6 \times 9.6 / 8 = 6$ MB, 6% of the 100 MB block. A **split-block** Bloom filter (the
Parquet layout) keeps all 8 bits of a token in one 32-byte block, so a probe is one small read. The
price: tokens fall into those blocks at random, some blocks get more than their share and fill up, and
the same 9.6 bits give **1.5%** false positives instead of 1% (10.5 bits would bring back 1%). We
accept 1.5%. The last 7 days of filters ($1.2\ \text{TB/day} \times 7 = 8.4$ TB) sit on querier SSDs.

**The needle, pruned.** One `trace_id`, all services, 24 h: 200,000 block filters probed, a handful
of true hits plus ~3,000 false positives (1.5%). With `trace_id` as a column each survivor reads 32 MB
(2M × 16 B): 96 GB. That read is **bandwidth-bound**: 96 GB in one second needs ~770 Gbps, so
6 querier nodes (~100 cores) with 25 Gbps NICs take 96 × 8 ÷ 150 ≈ **5–7 s** (object-store
throughput permitting); for ~1 s, keep the last day's `trace_id` columns (200,000 × 32 MB =
6.4 TB, ~110 GB per querier) on the ~60 queriers' NVMe and fan the needle out over all of them. A
free-text needle in `body` reads 3,000 blocks × 1 GB raw = 3 TB, **about 10 s on 300 cores**
(here CPU binds: its ~300 GB compressed cross ~19 nodes' 25 Gbps NICs in ~5 s), versus 100 s on
2,000 cores unpruned. Promote ids to columns.

**Why not the inverted index of [`search_geo`](../search_geo/)?** Postings compress well (section 3),
but logs are their worst case: most tokens are unique ids, so the term dictionary approaches the
data size, and segments merge continuously at 4.6M documents/s (section 6). Full text earns its cost
for many ad-hoc term queries over long ranges, which is the security team's workload, not on-call's.

**Choice:** columnar blocks with labels, page min/max and split-block Bloom filters for everyone;
promoted id columns; opt-in full text for the security tenant's 2% of volume
(4 TB/day × \$7,200 ≈ \$29,000/month, charged to that tenant).

### 6.4 Query engine: fan-out, tiers, retention and legal hold

**Planning.** The frontend splits the range into 15-minute slices; for each, the catalog returns
blocks matching tenant, labels and time; queriers probe Blooms, read only referenced columns with
ranged GETs, skip pages by min/max, and scan. **Newest-N** queries run slices newest first and stop
when N lines are found; **aggregations** merge partial aggregates per block (HyperLogLog for distinct
counts); **needles** run all slices in parallel; **live tail** streams from ingesters.

**Fan-out tail.** With 1,000 object reads per query, each slow 1% of the time and independently of the
others, all 1,000 are fast with probability $0.99^{1000} \approx 0.00004$, so practically
every query waits on a straggler: hedge any GET not back by its p95
([`estimation`](../estimation/) section 9). Slices older than 10 minutes are immutable, so results
are cached per (query, slice) and dashboards re-run only the newest slice.

| Tier | Age | Where | \$/GB-month | Query behaviour |
|---|---|---|---|---|
| Hot | 0–2 min | Ingester memory | n/a | Fan out to ingesters |
| Warm | 2 min – 30 days | Object storage standard + SSD cache (Blooms 7 days, recent columns) | 0.023 | Interactive |
| Cold | 31–365 days, extended and audit classes | Instant-retrieval archive class | 0.004 + \$0.03/GB read | Search jobs; Blooms kept warm so pruning is free |
| Archive | Years 2–7, audit | Deep-archive class with object lock | 0.00099 | Hours to restore, then a search job |

Retrieval fees change the planner: scanning 1 TB compressed from the cold tier costs \$30 in
retrieval alone, so cold queries are pruned and estimated before they run, and the estimate is shown.
Tier moves are lifecycle rules by age (`apply_lifecycle` in
[`blob_storage/object_store.hpp`](../blob_storage/object_store.hpp)).

**Retention, holds, deletion.**

- **Retention** is a daily sweep deleting blocks with `delete_after < today` and no hold.
- **Legal hold** is a catalog record (tenant, selector, time range). The sweep and the compactor
  skip any overlapping block, so holds win over retention and delete requests; creating and
  releasing holds is audited. For the audit class, object lock in compliance mode makes early
  deletion impossible even for administrators, and the stream is hash-chained so tampering is
  detectable ([`security/audit_log.hpp`](../security/audit_log.hpp), [`security`](../security/)
  section 16).
- **Targeted deletion** (an erasure that survived pseudonymisation) is a delete request applied when
  the compactor next rewrites the affected blocks, filtered at query time until then. It is
  expensive by design; scrubbing and short retention are the main privacy controls (section 9).

### 6.5 Multi-tenancy: noisy neighbours, quotas and sampling

A team ships a debug flag to production and goes from 1 TB/day to 30 TB/day: 15% more global
ingest from one tenant. Without limits, Kafka lag grows for everyone.

| Control | Where | Mechanism |
|---|---|---|
| Ingest rate (bytes/s, burst) | Gateways | Token bucket per tenant, local with periodic sync ([`reliability`](../reliability/) section 9) |
| Daily quota (GB/day) | Gateways | 80%: warn the owner; 100%: sample `INFO`/`DEBUG`; 150%: drop all but `ERROR` and audit |
| Partition isolation | Kafka | Shuffle sharding, 8 of 256 partitions (6.2) |
| Streams and labels | Ingesters | ≤ 100,000 active streams, ≤ 15 labels per tenant |
| Query concurrency and scan | Frontend | Round-robin fair queues across tenants; ≤ 10 TB scanned per query; ≤ 32 concurrent slices |
| Priority | Frontend | Alert and incident queries before dashboards before search jobs |
| Cost visibility | Usage reports | Bytes ingested, stored and scanned per tenant and service, with chargeback |

**Sampling that keeps counts honest.** Before dropping, reduce. (1) **Collapse repeats** at the
agent: a crash loop logging one stack trace 1,000 times a second becomes one event with
`repeat_count=1000`. (2) **Template-aware dynamic sampling** at the ingester: lines are clustered
into templates (Drain-style parsing replaces variable tokens) and each (service, template, level)
gets a rate; errors and rare templates keep rate 1, busy `INFO` templates get
$\text{count}/\text{target}$. Each kept event carries `sample_rate` and aggregations multiply it back:
the estimated count is the sum of the `sample_rate` of the kept events. It is unbiased, that is right on
average: a line kept 1 time in 20 is counted as 20. In
[`observability/events.hpp`](../observability/events.hpp) dynamic sampling at 5% volume kept 213 of 213
errors where uniform 1-in-20 kept 7 (213 ÷ 20 = 10.7 ± 3.2 expected, so 7 is ordinary bad luck;
[`observability`](../observability/) section 8). (3) **Never
sample** audit, billing or security-detection streams.

---

## 7. Scaling and evolution

| Scale | What breaks | Fix |
|---|---|---|
| 10x (2 PB/day) | 300 brokers; cross-AZ ~\$650k/month; catalog 2M rows/day | AZ-local Kafka for non-audit classes (section 11); 4 GB blocks; catalog sharded by tenant; log-to-counter conversion at agents for top templates |
| 10x queries | Querier fleet, object-store request rates per prefix | Results cache, Bloom SSD cache, hash-prefixed keys, per-tenant scan budgets |
| 100x | Parsing CPU dominates | Structured logging by default (no regex parsing); parse at the agent; pipeline cells per region and tenant group ([`architecture`](../architecture/) section 10) |
| Many regions | Shipping 40 TB/day compressed between regions ≈ \$24,000/month at \$0.02/GB; data residency | **Store in the region of origin**; federated query pushes filters and aggregation down and returns results only |
| Long retention | Cold queries slow and pay retrieval | Keep summaries (log-derived counters, daily template counts) long, raw lines short |

**Evolution:** v1 agents → Kafka → columnar blocks, label and time pruning, 30 days. v2 Bloom
filters, promoted columns, streaming rules, quotas with sampling. v3 tiers, legal hold, full-text
tenant, regional cells. Each step is additive; Kafka lets a new store run as a second consumer group.

---

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Gateways unreachable | Agent errors, canary lines missing | Disk buffers (hours to days), capped catch-up | Ingest lag, no loss |
| Incident surge 3x | Kafka lag, 429s | Stop consuming `debug` first; quotas sample `INFO` | Debug late or sampled; errors on time |
| Broker loss | Under-replicated partitions | ISR failover, acks=all ([`messaging`](../messaging/) section 9) | None |
| AZ loss | Broker and ingester health | Audit topic replicated across AZs; AZ-local topics lose only unconsumed records of hosts that also died | Seconds of logs from the dead AZ |
| Ingester crash | Group rebalance | Resume from the catalog's last offset | ~2 min of one partition briefly unsearchable |
| Object storage slow | PUT latency and errors | Hold blocks in memory, delay commits; Kafka keeps 24 h | Lag grows, no loss |
| Catalog down | Insert errors | Pause commits; queries use a replica | New data not searchable |
| Bad parser or regex rollout | CPU and unparsed ratio per config version | Per-event CPU budget; staged by cell; auto-rollback | One cell, briefly |
| Scrubber bug leaks PII | Audit sample, secret scanner | Rewrite blocks by `scrubber_version`; review read audit | Exposure to authorised readers |
| Query of death | Scan estimate, querier memory | Estimate first, caps, cancellation | That query fails with advice |
| Shared fate with monitored systems | Dependency review, game days | Ingest path uses nothing it records; meta-monitoring elsewhere | Logs available during outages |

---

## 9. Security, privacy and abuse

- **Read access.** Logs are among the most sensitive data you hold. Tenant from workload identity
  (mTLS or token), reads scoped by tenant and service with row-level policies in the query layer
  ([`security/rls.hpp`](../security/rls.hpp), [`security`](../security/) section 10), and every query
  written to the audit stream.
- **Encryption** per tenant with envelope encryption: a data key per block wrapped by a tenant key,
  so rotation rewraps keys, not petabytes, and destroying a tenant key crypto-shreds its data
  ([`security/envelope.hpp`](../security/envelope.hpp), [`security`](../security/) section 12).
- **Privacy by design.** Scrub at ingest; pseudonymise identifiers with a keyed HMAC whose key
  rotates monthly. Pseudonymised data is still personal data, so short default retention is the
  main erasure mechanism, and destroying an expired month's key makes its pseudonyms unlinkable
  ([`security`](../security/) section 17).
- **Logs are an injection surface.** Log content is attacker-controlled: Log4Shell (CVE-2021-44228,
  December 2021) turned a crafted string in a log message into remote code loading in Log4j 2.
  Parsers and viewers treat content as data: no lookups, no template evaluation, escape on display,
  linear-time regex only.
- **Abuse** by volume (quotas), cardinality (stream limits), queries (scan caps), and forged lines
  (structured encoding; never concatenate untrusted text into a line).
- **Retention is a liability:** every extra month is breach exposure and discovery scope. Default
  short, extend per class with a reason.

---

## 10. Observability and SLOs

| SLI | SLO | Measured by |
|---|---|---|
| Ingest lag, canary line written → returned by a query | p99 < 60 s per cell and AZ | A synthetic writer per cell logs a unique id every 10 s; a prober queries it |
| Completeness | 99.99% of acknowledged events searchable within 5 min | Agent batch sequences reconciled with stored counts per (agent, minute) |
| Query latency | 1 h single service p95 < 2 s; 24 h needle p95 < 15 s | Frontend histograms by query class |
| Log-derived alert delay | p99 < 30 s event → counter | Canary rule on the canary stream |
| Drops | Reported per tenant and reason | Agent and gateway counters |

Dashboards: Kafka lag in seconds per topic and tenant shard, ingester CPU and unparsed ratio per
config version, catalog insert latency, Bloom pruning ratio, bytes scanned per tenant, cache hit
ratios, top tenants by growth. These SLOs are watched from a separate meta-monitoring stack, not
from this platform.

---

## 11. Cost

Assumed list prices (approximate): object storage \$0.023/GB-month standard, \$0.004 instant-retrieval
archive, \$0.00099 deep archive; PUT \$0.005 and GET \$0.0004 per 1,000; 16 vCPU / 64 GB \$0.80/hour,
16 vCPU / 32 GB \$0.70/hour; storage-dense Kafka broker \$1,000/month; cross-AZ \$0.02/GB. These
match the unit prices of the [`observability`](../observability/) section 8 logging bill and the
[interview README's cost anchors](README.md): object storage and cross-AZ exactly; the 16-vCPU
instances are \$36.50 and \$32 per vCPU-month against the canonical \$35 (4x the \$140 4-vCPU VM),
within ~10%, so they are kept as quoted; SSD is not on this bill because the chosen design keeps no
SSD tier beyond querier caches (6.3 prices it at \$0.08/GB-month).

| Item | Arithmetic | Monthly |
|---|---|---|
| Object storage, days 1–30 | 636 TB × \$23 | \$14,600 |
| Extended class, days 31–365 | 1,633 TB × \$4 | \$6,500 |
| Audit class, days 31–365 (cold tier, object lock) | 142 TB × \$4 | \$600 |
| Audit archive, years 2–7 | 929 TB × \$0.99 | \$900 |
| Object requests | ~3.7M PUTs/day from 2-minute flushes, compaction, GETs | ~\$1,500 |
| Kafka brokers | 30 × \$1,000 (8 TB each, 50% full: section 2) | \$30,000 |
| Cross-AZ bytes | (2/3 + 2) × 463 MB/s × 2.63M s = 3.25 PB × \$0.02/GB | \$64,900 |
| Gateways | 20 × \$0.70 × 730 | \$10,200 |
| Ingesters | 26 × \$0.80 × 730 | \$15,200 |
| Compactors | 8 × \$0.80 × 730 | \$4,700 |
| Queriers, 60 nodes average, autoscaled | 60 × \$0.70 × 730 | \$30,700 |
| Catalog, frontends, rules, retention service | | \$8,000 |
| **Total** | | **≈ \$188,000** |

Cross-AZ assumes zone-aware gateways, partition leaders spread over 3 AZs (2/3 of produced bytes
cross a zone), two follower copies in other zones, and consumers fetching from a same-zone replica.

**Per unit:** 200 TB/day × 30.4 = 6.08M GB/month, so \$188,000 ÷ 6.08M ≈
**\$0.031 per GB ingested**. Hosted log products publish ingest prices from around \$0.10/GB and charge
separately for indexing and retention, so building wins on infrastructure at this volume; but a
10-person team at an assumed \$300k/year fully loaded is \$250,000/month, more than the
infrastructure. **Hidden cost:** agents at ~1% of a core on 100,000 hosts are 1,000 vCPU, about
\$35,000/month at \$35 per vCPU-month, in every service's budget.

**Levers, biggest first:**

1. **Cross-AZ bytes.** Run Kafka AZ-local for standard and debug classes (agents, gateways, brokers
   and ingesters of a zone stay in it). An AZ loss then loses only unconsumed records of hosts that
   died with the AZ, typically seconds. Keep cross-AZ replication for the 2% audit class: the line
   falls to ~\$1,300 and the total to **\~\$124,000, \$0.020/GB**.
2. **Volume.** Every 10% of bytes not logged saves ~10% of nearly every line: collapse repeats,
   sample busy `INFO` templates, `DEBUG` off by default with runtime toggles, bills per team.
3. **Retention classes.** Extended class from 23% to 10% of volume saves
   21.2 × 0.13 × 335 × \$4 ≈ \$3,700/month: small, because object storage is
   already cheap.
4. **Index only where it pays:** full text for everything would add ~\$1.4M/month (6.3).

---

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope and requirements | Collect, store, search with ELK | Separates tail, needle and aggregation; retention classes; freshness SLO | Decides which questions belong in logs vs metrics vs traces vs audit, each with its own loss tolerance |
| Data and storage | Daily Elasticsearch indices | Labels vs fields, columnar blocks in object storage, catalog, retention by dropping blocks | Index strategy from cost per TB/day and the measured query mix; full text sold as a tier |
| Scaling | Add nodes | Kafka buffer, shuffle-sharded partitions, Bloom pruning, fair query queues | Regional cells, storage in the region of origin, federated query, structured logging to remove parsing |
| Failure handling | Replicas | Bounded agent buffers, priority shedding, offsets committed after upload, staged parser rollout | No dependency on what it records; incident surges designed in; meta-monitoring |
| Cost and operability | Disk count | \$ per GB, tiers | Cross-AZ bytes as the top line; chargeback and quotas that change producer behaviour; TCO with people |
| Evolution | Bigger cluster | Blooms, tiers, legal hold | ELK migration by adding a consumer group, dual-run, per-tenant result diffing and cutover |

**Principal-only insights:**

- **Volume is a governance problem.** The producers are 2,000 services you do not control. The
  durable levers are per-team budgets with chargeback for bytes ingested and scanned, runtime log
  levels, and quotas that degrade by sampling. The cheapest byte is the one never logged.
- **The index is a bet on the read pattern.** Full text pays for every byte at write time; scanning
  pays per byte read. Measure the query mix first: most incident queries name one service and a
  short window, and needles use a handful of id fields that can be promoted to columns.
- **Durability per class, priced.** Cross-AZ replication of the 24-hour buffer costs nearly three
  times the whole storage bill (\$64,900 vs ~\$24,000 a month), and for most logs buys nothing: the
  hosts whose records were unconsumed die with the same AZ. Pay for it on audit and billing classes
  and say why.
- **Alert on counters derived from logs.** Scheduled log queries scale with rules × range and go
  silent exactly when ingest lags.
- **Kafka makes the migration cheap.** A new store is a new consumer group: dual-run, diff results per
  tenant, cut over one tenant at a time, keep the old cluster for full-text security search until its
  replacement exists. The agent fleet never changes.

---

## 13. Common mistakes and red flags

- One Elasticsearch cluster for all logs, with no index-size or SSD cost estimate.
- `pod`, `user_id` or `trace_id` as indexed labels.
- Agents that block the application or buffer without bounds.
- No answer to "storage is slow: who is dropped first, and is the drop visible?"
- PII scrubbing "later", in the UI, or unversioned.
- Retention as deletes inside files; no legal-hold mechanism.
- Alerting by running log queries every minute.
- No per-tenant ingest and query limits.
- Cost models without cross-AZ and inter-region transfer.
- A logging platform built on the services it observes.

---

## 14. Follow-up questions

1. **Why not put everything in Elasticsearch?**

   <details><summary>Answer</summary>

   The index costs about as much as the data, per copy, on SSD-attached nodes: ~12 PB of SSD for 30
   days at 200 TB/day (17 PB provisioned at 70% full), about \$1.4M/month with indexing CPU, against ~\$29k/month for columnar blocks with Bloom
   filters in object storage. Full text is excellent for many ad-hoc term queries over long ranges;
   offer it as a tier to the tenant that needs it (security), not for operational logs that are
   written once and rarely read.

   </details>

2. **The backend is unreachable for 2 hours. What does the agent do?**

   <details><summary>Answer</summary>

   Retries with jittered backoff, fills a bounded memory queue, spills to a bounded compressed disk
   queue (2 GB ≈ 5 days at average rate, ~12 hours at 10x), and only if that fills drops `DEBUG` then
   `INFO`, counting and later reporting every drop. The application never blocks. On recovery,
   catch-up is capped at 2x so 100,000 agents do not stampede the gateways.

   </details>

3. **A team's volume tripled overnight. What happens to everyone else?**

   <details><summary>Answer</summary>

   Almost nothing. Its token bucket caps its rate; its quota escalates from a warning to sampling
   busy `INFO` templates to dropping all but errors; its traffic sits on its 8 shuffle-sharded
   partitions, so most of the lag is its own; the usage report names the template. About 22.7% of other
   tenants (~90 of 399) share at least one of those partitions, so partition-lag-aware routing at
   the gateways (sample 2 of the 8, send to the less lagged) moves their batches off it within seconds; only records
   already queued on the shared partition wait.

   </details>

4. **Find every line for one `trace_id` in the last 24 hours, fast.**

   <details><summary>Answer</summary>

   Make `trace_id` a column with a split-block Bloom filter per block. Probe 200,000 filters (one small
   read each, SSD-cached for 7 days), keep the true hits plus ~3,000 false positives (1.5%), and read
   only
   the 32 MB `trace_id` column of each: ~96 GB. That is **bandwidth-bound**, not CPU-bound: in one
   second it would need ~770 Gbps, so on 6 querier nodes (~100 cores) with 25 Gbps NICs it takes
   ~5–7 s; for ~1 s, cache the last day's `trace_id` columns (200,000 × 32 MB = 6.4 TB) on the
   queriers' NVMe and fan the needle out over all ~60 of them. Unpruned it is a 200 TB scan.

   </details>

5. **A secret was logged in plain text for three days. What do you do?**

   <details><summary>Answer</summary>

   Rotate the secret first: assume compromise. Add the pattern to agent and ingester detectors, find
   affected blocks with the secret scanner, issue delete requests that the compactor applies by
   rewriting them, purge caches, check the query audit log for who read them, and fix the source with
   a typed secret field. Count the miss in the scrubber's audit metrics.

   </details>

6. **How does legal hold interact with retention and deletion?**

   <details><summary>Answer</summary>

   A hold is a catalog record (tenant, selector, time range); the retention sweep and the compactor
   skip any overlapping block, so holds win over retention and delete requests. Object lock enforces
   audit-class retention at the storage layer. Holds are audited, and because blocks are partitioned
   by tenant, class and time, a hold pins only what it names.

   </details>

7. **Alert within 30 s when "payment authorization timed out" exceeds 50 per minute.**

   <details><summary>Answer</summary>

   A streaming rule at the ingesters: after parsing and scrubbing, each event of the tenant is matched
   against its compiled patterns and increments `log_matches_total{rule}`; the metrics system alerts
   on the rate. Delay = ingest lag + one evaluation interval. If ingest lag exceeds the window, the
   rule reports "data delayed" instead of evaluating to zero.

   </details>

8. **How do you avoid losing or duplicating data between Kafka and object storage?**

   <details><summary>Answer</summary>

   Kafka is the WAL. A block covers offsets $[a, b)$ of one partition and is named by them; upload,
   insert the catalog row idempotently, then commit $b$. A successor resumes from the catalog's last
   $b$ and regenerates the same block id, so the catalog never holds a duplicate; orphaned uploads are
   garbage-collected.

   </details>

9. **A 90-day search is slow and expensive. What do you do?**

   <details><summary>Answer</summary>

   Run it as a search job with a pre-execution estimate of bytes and retrieval fees; prune by labels
   and Bloom filters, which stay warm even when blocks are cold. Better, answer long-range questions
   from data built for them (log-derived counters, daily template counts) and keep raw lines for the
   window where they are needed.

   </details>

10. **How would you migrate a company off a 300-node ELK cluster?**

    <details><summary>Answer</summary>

    Put Kafka in front of the existing pipeline, add the new store as a second consumer group, dual-run,
    diff result sets for a corpus of real queries per tenant, translate saved searches and turn alerts
    into streaming rules, then cut over tenant by tenant, high-volume and low-query tenants first. Keep
    ELK only for security full-text search until that tier exists.

    </details>

### Variants to practice

1. **The security team needs any-term full-text search over one year of authentication, network and
   audit logs (20 TB/day raw) in under 5 seconds.**

   <details><summary>What changes</summary>

   The indexing decision of 6.3 flips for this slice: ad-hoc rare terms over a year are where Bloom
   pruning fails (a year of this slice is 7.3M blocks to probe) and an inverted index earns its cost.
   At 1.0x raw per copy and two copies, a year is $20 \times 2 \times 365 = 14.6$ PB of index, about
   \$1.7M/month of SSD at the 6.3 rate (\$80/TB at 70% full); so tier the index itself: the last 30 days on SSD nodes
   (20 × \$7,200 ≈ \$144,000/month), older segments as snapshots on object storage
   opened and cached on demand ([`search_geo`](../search_geo/) sections 3 and 6). The new bottleneck is
   segment merging at ~460,000 events/s and dictionary bloat from unique ids: index ids as exact
   keywords without positions. The security tenant pays for it.

   </details>

2. **200 million mobile and browser clients must send their logs too.**

   <details><summary>What changes</summary>

   The agent of 6.1 becomes untrusted, intermittently connected and battery-bound, so trust flips:
   the edge authenticates the app (attestation where available), rate-limits per device and IP, and
   validates schema before Kafka ([`reliability`](../reliability/) section 9,
   [`security`](../security/) section 14). Sampling moves to the client: crashes and errors at rate 1,
   `INFO` sampled per session with `sample_rate` recorded, uploads batched on Wi-Fi or app start.
   Bytes are small ($2 \times 10^8 \times 5\ \text{KB} = 1$ TB/day); the bottleneck is request count
   (2,300 uploads/s at one per client per day, spiking after releases), served by a CDN-fronted ingest
   edge, and device ids must stay fields, never labels.

   </details>

3. **EU customers' logs must never leave the EU, and erasure requests must be honoured within 30
   days even for the 1-year class.**

   <details><summary>What changes</summary>

   Storing in the region of origin (section 7) becomes a hard rule, so the federated query layer may
   move only aggregates out of the EU, and the EU becomes its own cell with its own keys and operators
   ([`architecture`](../architecture/) section 11). Erasure flips from "short retention covers it" to
   an explicit mechanism for the extended class: tokenise customer identifiers at ingest through a
   vault (token ↔ identifier per customer), so erasure deletes one mapping and every stored token
   becomes meaningless, the crypto-shredding idea of [`security`](../security/) section 12 applied to
   identifiers. The extended class holds 1,633 TB, and erasing one customer by rewriting every block
   that mentions them could touch most of it; with tokens, erasure is one row deleted. Compactor
   delete requests remain for identifiers that escaped tokenisation, and the scrubber audit becomes a
   compliance control with its own SLO.

   </details>

4. **Logs become the system of record for usage billing: an acknowledged event may never be lost
   or sampled.**

   <details><summary>What changes</summary>

   Lever 1 of section 11 reverses for this class: billing events go to a cross-AZ topic with acks=all
   and min.insync.replicas=2 ([`messaging`](../messaging/) section 9), paying cross-AZ bytes on their
   volume: at 1% of ingest, $4.6\ \text{MB/s} \times (2/3 + 2) \times 2.63\text{M s} \approx 32$ TB a
   month, about \$650, cheap insurance for this class only. Agents may no longer drop by priority:
   when the buffer fills, the producer must block or fail its own request, a decision the billing
   team owns. Completeness becomes a reconciled number:
   producers stamp sequence numbers, ingest counts per (producer, minute), and a daily job proves no
   gaps before invoices are cut, the ledger-style reconciliation of
   [`17-payment-system.md`](17-payment-system.md). Sampling and repeat-collapsing are forbidden on
   this stream, and it is hash-chained like the audit class.

   </details>

---

## 15. Real-world references

- **Grafana Loki** (Grafana Labs, announced 2018), "like Prometheus, but for logs": indexes only
  stream labels, stores compressed chunks in object storage, and queries with LogQL by selecting
  streams and filtering lines. The labels-only point of 6.3.
- **Elasticsearch / ELK** (Elastic): Lucene inverted indexes in immutable segments, index lifecycle
  management across hot, warm, cold and frozen tiers, searchable snapshots served from object storage.
- **Splunk:** compressed raw journals plus time-series index files, with most fields extracted at
  search time ("schema on read").
- **Facebook Scuba:** Abraham et al., "Scuba: Diving into Data at Facebook", VLDB 2013: in-memory,
  columnar, sampled storage for interactive log and event analysis, sample rates kept per row.
- **Uber:** "Fast and Reliable Schema-Agnostic Log Analytics Platform", Uber Engineering, 2021:
  moving log analytics from Elasticsearch to ClickHouse for cost and schema flexibility.
- **Datadog Husky:** "Introducing Husky, Datadog's Third-Generation Event Store", 2022: a columnar
  event store on object storage with separate ingest, compaction and query services.
- **Kafka:** Kreps, Narkhede and Rao, "Kafka: a Distributed Messaging System for Log Processing",
  NetDB 2011 (LinkedIn): built for exactly this workload.
- **Drain:** He et al., "Drain: An Online Log Parsing Approach with Fixed Depth Tree", ICWS 2017:
  online template mining behind template-aware sampling (6.5).
- **Apache Parquet** split-block Bloom filters: the one-probe filter layout used in 6.3.
- **Log4Shell** (CVE-2021-44228, December 2021): log content as an attack vector.
- **AWS Kinesis event, 25 November 2020:** CloudWatch impaired through its Kinesis dependency;
  Lambda's buffering of undeliverable metrics contributed to memory contention
  ([postmortem 12](../case_studies/postmortems.md#12-aws-kinesis-adding-capacity-crossed-a-thread-limit-2020-11-25)).
- **Cloudflare, 2 July 2019:** one backtracking regex pushed globally exhausted CPU everywhere
  ([postmortem 10](../case_studies/postmortems.md#10-cloudflare-one-waf-regex-exhausted-cpu-worldwide-2019-07-02)).
