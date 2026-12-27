# Design a metrics and monitoring system (Prometheus/Datadog)

> **Asked at:** Datadog, Google, Meta, Uber, Netflix, Microsoft, Amazon, Grafana Labs, infra/observability teams · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`observability`](../observability/), [`storage_engines`](../storage_engines/), [`stream_processing`](../stream_processing/), [`partitioning`](../partitioning/), [`replication`](../replication/), [`messaging`](../messaging/), [`reliability`](../reliability/), [`blob_storage`](../blob_storage/)
> **Prerequisite reading:** [`observability`](../observability/) sections 3–7 and 11–12, [`storage_engines`](../storage_engines/) sections 6–7, [`stream_processing`](../stream_processing/) sections 7–9.

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

A metrics system looks like "store numbers with timestamps". The hard parts are elsewhere: one
careless label multiplies your series count by 1,000; percentiles cannot be averaged; recent data
must answer in milliseconds while a year of data must be cheap; and the alerting path must keep
working while the infrastructure it watches is on fire. You built the mechanisms: Gorilla
compression in [`observability/gorilla.hpp`](../observability/gorilla.hpp), mergeable quantile
sketches in [`observability/sketches.hpp`](../observability/sketches.hpp), counters with reset
detection and the cardinality ladder in [`observability/metrics.hpp`](../observability/metrics.hpp),
burn-rate alerting in [`observability/slo.hpp`](../observability/slo.hpp), the LSM shape in
[`storage_engines/lsm.hpp`](../storage_engines/lsm.hpp), and the ring in
[`partitioning/hashing.hpp`](../partitioning/hashing.hpp).

---

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants |
|---|---|---|
| 0–5 | Clarify: who sends what, resolution, retention, query and alert latency, tenancy | Separating ingest, query and alerting requirements |
| 5–10 | Estimates: active series, samples/s, bytes, RAM for the head, object storage | Cardinality as the driving number |
| 10–15 | Ingest and query APIs; series data model | Labels, series identity, histograms |
| 15–25 | Agents, distributors, ingesters, object storage, queriers, ruler, alertmanager | A write path, a read path and an alert path |
| 25–45 | Deep dives: collection, sharding, storage, cardinality, query/alerting | Gorilla, blocks, downsampling, mergeable sketches, meta-monitoring |
| 45–60 | Scale, failures, cost, build vs buy | Independence of the monitoring system, TCO |

---

## 1. Clarify the problem

| Question | Why it matters |
|---|---|
| Infrastructure + service metrics, or also business events and per-request data? | Per-request, high-cardinality data belongs in events/traces ([`observability`](../observability/) section 8) |
| Resolution and retention? | 10 s for 15 days, rollups for 13 months is typical; drives storage |
| Pull or push? Short-lived jobs, serverless? | Pull cannot scrape a 2-second job |
| Query latency for dashboards vs alerts? | Alerts need freshness (< 1 min) more than speed |
| Multi-tenant (teams or customers)? | Limits, isolation, chargeback |
| Global view across regions? | Query federation vs central ingest |

**Functional:**

1. Ingest counters, gauges and histograms with labels, from pull (scrape) and push (agent, OTLP).
2. Query with a PromQL-like language: rates, aggregations by label, quantiles, joins on labels.
3. Dashboards over ranges from 5 minutes to 13 months.
4. Recording rules (pre-aggregation) and alert rules; routing, grouping, silencing, paging.
5. Per-tenant limits and usage reporting.

**Non-functional:**

| Property | Target |
|---|---|
| Ingest freshness | Sample queryable within 30 s of collection (p99) |
| Alert evaluation | Every rule evaluated every 30–60 s; alerting path 99.99% available, independent of the monitored infrastructure; since the shared write path is only 99.9%, alert inputs need a reserved ingest class plus agent-side evaluation (6.5) |
| Query latency | p99 < 1 s for 1-hour dashboards; < 10 s for 30-day ranges |
| Durability | Losing a few seconds of samples on a crash is acceptable; losing blocks is not |
| Retention | Raw 10 s for 15 days; 5-minute rollups 13 months; 1-hour rollups 5 years |

**Reading the targets:** p99 < 1 s means that 99 of every 100 queries take less than 1 s. In 30
days, 99.99% availability allows about 4.3 minutes of failure and 99.9% about 43 minutes.

**Out of scope:** logs and traces storage (link: events in [`observability`](../observability/)
section 8, tracing in section 9), anomaly-detection ML.

---

## 2. Back-of-the-envelope estimates

**Assumptions:** 50,000 hosts and 400,000 containers; an average of 250 active series per
container and 2,000 per host (node, runtime, histogram buckets); default scrape interval 10 s;
churn from deploys replaces 20% of series per day.

**Active series:** $400{,}000 \times 250 + 50{,}000 \times 2{,}000 = 10^8 + 10^8 = 200\text{M}$.
Plan for **200M active series**.

**Samples/s:** $200\text{M} / 10\ \text{s} = 20\text{M}$ samples/s steady (scrapes are spread, so
peak ≈ 1.2x = 24M/s).

**Ingest bandwidth:** remote-write batches with snappy compression, assume ~20 B per sample on the
wire (labels are resent per series per batch): $20\text{M} \times 20\ \text{B} = 400$ MB/s.

**Compressed storage:** Gorilla averaged 1.37 B/sample on Facebook's mix; the module measured from
3 bits (constants) to 56 bits (one-decimal gauges) per sample
([`observability`](../observability/) section 7). Assume **2 B/sample**:

- Per day: $20\text{M} \times 2\ \text{B} \times 86{,}400 = 3.46$ TB/day.
- Raw 15 days: $3.46 \times 15 = 52$ TB.
- 5-minute rollups store (min, max, sum, count) per window: 4 values per 30 raw samples, so
  $30/4 = 7.5$ times fewer bytes if each stored value still costs 2 B: $3.46 / 7.5 = 0.46$ TB/day,
  $\times 395$ days = 182 TB.
- Without rollups, 13 months raw would be $3.46 \times 395 = 1{,}367$ TB: rollups cut long-term storage 7.5x and, more importantly, the samples a 30-day query must decode.
- 1-hour rollups for 5 years: 4 values per 360 raw samples, 90x fewer bytes: $3.46 / 90 = 0.038$ TB/day, $\times 1{,}826$ days ≈ **70 TB**.
- Total in object storage: $52 + 182 + 70 \approx$ **~300 TB**.

**RAM for the in-memory head:** the module's working assumption is ~4 KiB per active series (2 h of
chunks + labels + index). 4 KiB is 4,096 bytes, so $200\text{M} \times 4\ \text{KiB} = 819$ GB per
replica; round it to 800 GB. With replication factor 3: **2.4 TB of RAM**. Series churn adds: 20%
per day creates 40M new series daily, each alive in the head for at least its 2-hour block.

**Ingesters:** assume 1M samples/s per ingester on average: $20\text{M} \times 3 / 1\text{M} = 60$
ingesters. The hottest of the 60 carries about 1.15x the mean (6.2) and the peak is 1.2x the
average, so load-test that one ingester survives
$1\text{M} \times 1.15 \times 1.2 \approx 1.4\text{M}$ samples/s. RAM per ingester
$2.4\ \text{TB} / 60 = 40$ GB, so 128 GB machines leave room for queries and churn spikes.

**Queries:** 300,000 alert and recording rules every 30 s = 10,000 evaluations/s; 3,000 open
dashboards × 15 panels / 30 s refresh = 1,500 queries/s. A panel over 1,000 series × 1 hour at 10 s
decodes $1{,}000 \times 360 = 360{,}000$ samples; 1,500/s × 360,000 = **540M samples/s** decoded if
nothing is cached.

**So what:**

1. **Series count, not bytes, sizes the system**: 2.4 TB of RAM vs 52 TB of raw disk. Cardinality
   control is the first-class design concern.
2. **Reads cost more than writes**: 540M decoded samples/s vs 20M ingested. You need result caching,
   query splitting, recording rules and rollups.
3. Storage is cheap once it is in object storage: ~300 TB total, of which 5 years of 1-hour
   rollups are only 70 TB.

---

## 3. API design

**Ingest** (Prometheus remote-write compatible, protobuf + snappy over HTTP; OTLP accepted too):

```protobuf
// POST /api/v1/push   headers: X-Scope-OrgID: team-payments, Content-Encoding: snappy
message WriteRequest { repeated TimeSeries timeseries = 1; }
message TimeSeries {
  repeated Label labels = 1;          // sorted; __name__ is the metric name
  repeated Sample samples = 2;        // (timestamp_ms int64, value double)
  repeated Histogram histograms = 3;  // exponential-bucket histograms, mergeable
}
message Label { string name = 1; string value = 2; }
```

Responses: `200`; `400` for a sample too far out of order or a per-metric series limit exceeded
(not retryable: the agent drops and counts); `429` for tenant ingestion rate (retry with backoff
and jitter, [`reliability/resilience.hpp`](../reliability/resilience.hpp)); `5xx` retry. Pushes are
idempotent: a duplicate `(series, timestamp, value)` is ignored.

**Query** (Prometheus HTTP API shape):

```json
GET /api/v1/query_range?query=histogram_quantile(0.99, sum by (le, route) (rate(http_request_duration_seconds_bucket{service="checkout"}[5m])))&start=1763460000&end=1763463600&step=30

{"status": "success",
 "data": {"resultType": "matrix",
          "result": [{"metric": {"route": "/pay"},
                      "values": [[1763460000, "0.182"], [1763460030, "0.190"]]}]},
 "stats": {"seriesFetched": 1240, "samplesDecoded": 446400}}
```

**Rules:** `PUT /api/v1/rules/{namespace}` with YAML rule groups (recording and alerting, with
`for:` durations). **Alert notifications** to receivers as JSON webhooks carrying a stable
`fingerprint` per alert so receivers dedupe.

Limits per tenant (enforced at the distributor and query frontend): samples/s, active series,
series per metric, labels per series, label value length, query series fetched, samples decoded,
query range.

---

## 4. Data model and storage choice

**Series identity:** metric name + sorted label set, e.g.
`http_requests_total{service="checkout", route="/pay", status="500", pod="checkout-7f9c"}`.
`series_id = hash64(tenant, sorted labels)`. Two series can get the same 64-bit id: $n$ ids form
about $n^2/2$ pairs, and each pair is equal with chance $1/2^{64}$. That is a chance of 0.1% for
200M live series, but 40M new series a day make 15 billion ids a year, with about 6 equal pairs. So
when two hashes match, compare the labels too. A sample is `(timestamp_ms int64, value float64)`; a
native histogram sample holds bucket counts in exponential buckets so histograms from many pods
merge exactly ([`observability`](../observability/) section 5).

**Storage layout (the Prometheus TSDB / Gorilla shape):**

| Layer | Content | Where |
|---|---|---|
| WAL | Every sample appended before acknowledgement | Ingester local SSD |
| Head | One open Gorilla chunk per series (~120 samples), inverted index | Ingester RAM |
| Block (2 h) | Chunks file + index (postings: label pair → sorted series ids; series → chunk refs) + `meta.json` | Uploaded to object storage |
| Compacted blocks | 2 h → 12 h → 24 h, replicas deduplicated | Object storage |
| Rollups | 5-min and 1-h (min, max, sum, count) blocks | Object storage |

It is an LSM-tree in disguise: WAL + memtable (head) + immutable sorted runs (blocks) + compaction
([`storage_engines`](../storage_engines/) section 6), with retention by dropping whole blocks
instead of tombstones.

**Why not a general-purpose database:** a wide-column store (OpenTSDB on HBase was the classic)
stores each point with per-cell overhead and cannot compress consecutive XORs as Gorilla does;
a row-oriented SQL store cannot keep up with 20M inserts/s on modest hardware. A columnar
analytics store (ClickHouse-style) is a strong option for high-cardinality *events*, not for
200M long-lived series with 10-second points.

**Partitioning:** ingesters by `hash(series_id)` on a ring with RF 3 (deep dive 6.2); blocks by
tenant and time; queries fan out to every ingester holding the time range plus the store gateways
that cover older blocks.

| Access pattern | Path | Served from |
|---|---|---|
| Write sample | Agent → distributor → 3 ingesters | WAL + head |
| Last 2 h (alerts, live dashboards) | Querier → all ingesters (scatter-gather) | RAM |
| 2 h – 15 days | Querier → store gateways | Raw blocks, cached index |
| > 15 days | Querier → store gateways | Rollup blocks |
| Label values (UI autocomplete) | Postings | Ingesters + block index |
| Repeated dashboard ranges | Query frontend | Results cache keyed by query + aligned step |

---

## 5. High-level design

```mermaid
flowchart LR
    Agent["Agent per host<br/>scrape, relabel, limits"] -->|"remote write"| Dist["Distributors<br/>auth, limits, hash series"]
    Dist -->|"RF 3, quorum 2"| Ing["Ingesters<br/>WAL, Gorilla head, index"]
    Ing -->|"2 h blocks"| Obj["Object storage<br/>blocks and rollups"]
    Comp["Compactor<br/>merge, dedupe, downsample"] --> Obj
    SG["Store gateways<br/>block index cache"] --> Obj
    Graf["Dashboards"] --> QF["Query frontend<br/>split, cache, limits"]
    QF --> Q["Queriers"]
    Q --> Ing
    Q --> SG
    Ruler["Ruler<br/>recording + alert rules"] --> Q
    Ruler -->|"firing alerts"| AM["Alertmanager cluster<br/>dedupe, group, route"]
    Agent -.->|"critical rules evaluated locally"| AM
    AM --> Pager["Pager, chat, tickets"]
    Meta["Meta-monitoring<br/>separate small stack"] -.->|"watches"| Dist
    Meta -.-> Ruler
    Meta -.->|"dead man's switch"| Pager
```

- **Agents** scrape local targets (pull, so targets stay simple and "target down" is a signal),
  accept pushes from short-lived jobs, relabel and drop labels, enforce per-target sample limits,
  then remote-write with a local disk buffer for network blips.
- **Distributors** (stateless) authenticate the tenant, apply rate and series limits, hash each
  series and send it to its 3 ingesters, succeeding at 2 acks. Series that alert rules read go to
  a reserved distributor and ingester pool (6.5), so a bulk-ingest overload cannot blind alerting.
- **Ingesters** append to a WAL, add samples to Gorilla chunks in RAM, index labels, and cut a
  2-hour block to object storage. On restart they replay the WAL.
- **Compactor** merges blocks, removes the 3x replica duplication, and writes rollups.
- **Query frontend** splits a 30-day query into daily pieces, aligns steps, caches results, and
  enforces query limits; **queriers** fan out to ingesters (recent) and store gateways (old) and
  merge.
- **Ruler** evaluates rules on a schedule; **Alertmanager** (3 replicas gossiping silences and
  notification state) dedupes, groups and routes.
- **Meta-monitoring** is a separate small stack in another failure domain, plus a dead man's switch
  (an always-firing alert whose *absence* pages).

**Write path:**

```mermaid
sequenceDiagram
    participant A as Agent
    participant D as Distributor
    participant I1 as Ingester 1
    participant I2 as Ingester 2
    participant I3 as Ingester 3
    A->>D: push 5,000 series, tenant payments
    D->>D: auth, rate limit, series limit, hash each series
    D->>I1: samples for its series
    D->>I2: samples for its series
    D->>I3: samples for its series
    I1->>I1: WAL append, Gorilla chunk append
    I1-->>D: ok
    I2-->>D: ok
    D-->>A: 200 after 2 of 3 per series
    Note over I3: slow, catches up or loses a few samples
```

**Alert path:**

```mermaid
sequenceDiagram
    participant R as Ruler
    participant Q as Querier
    participant AM as Alertmanager
    participant P as Pager
    R->>Q: every 30 s, error budget burn over 1 h and 5 m
    Q-->>R: burn 16x and 15x, both above 14.4
    R->>R: pending until the for duration passes
    R->>AM: alert firing, fingerprint f1
    AM->>AM: group by service, wait 30 s for siblings
    AM->>P: one page for checkout, 3 alerts grouped
    R->>AM: re-send every minute while firing
    Note over AM: resolved after the condition clears
```

**Burn rate** is the error rate divided by the error rate that the SLO allows. At a burn rate of 1
the budget of 30 days (720 hours) lasts exactly 30 days. At 14.4, one hour uses $14.4/720 = 0.02$,
or 2%, of the whole budget, which is worth waking someone up.

---

## 6. Deep dives

### 6.1 Collection: pull, push or agents

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Central pull | Central servers scrape every target | Target health is free ("up" metric); targets stay dumb | Central servers must reach every target; scale by functional sharding | Single cluster, ~millions of series |
| Direct push | Each process pushes to the backend | Works behind NAT, for short jobs | Backend sees no "missing" signal; any process can flood it | SaaS agents, serverless |
| Agent per host: local pull + remote write | Agent scrapes neighbours, pushes batches | Scales horizontally; local relabel, limits, buffering | One more component on every host | Large fleets |
| Pre-aggregating pipeline | Agents or a stream job aggregate before storage | Cuts series by dropping labels like `pod` | Loses per-instance detail | High-churn container labels |

**Choice:** agents with local pull and remote write. Per-target limits at the agent are the first
cardinality guard; a local disk buffer covers a 10-minute backend outage
($5{,}000\ \text{series} \times 0.1\ \text{samples/s} \times 600\ \text{s} \times 20\ \text{B} = 6$ MB
per host). Optional pre-aggregation drops `pod` for fleet-wide metrics, turning hundreds of series
per deployment into one ([`stream_processing`](../stream_processing/) windowed aggregation).

### 6.2 Sharding and replicating the write path

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Shard by metric name | All series of a metric on one node | Queries on one metric hit one node | A hot metric (100M series) melts one node | Never at scale |
| Shard by tenant | One tenant per shard set | Isolation | Big tenants exceed a node; uneven | Small tenants, as an outer layer |
| Shard by full series hash, RF 3 quorum | Ring of ingesters; each series to 3 | Even load; survives one ingester or AZ | Every query fans out to all ingesters; 3x RAM | Cortex/Mimir-style |
| Log first (Kafka), then ingesters consume | Distributors write to partitions; ingesters replay | Ingest decoupled from storage; replay after crashes; RF in the log | A Kafka cluster to run; extra latency | Very large or bursty ingest |

**Numbers.** With 256 tokens per ingester, the hottest of 60 ingesters carries about 1.15x the mean
load. (The 1.10x in [`partitioning`](../partitioning/) section 4 is for 10 nodes; the largest of
more random shares is larger.) So size ingesters so the *hottest* stays under its tested capacity.
Replication makes the ring cost 3x RAM (2.4 TB); in exchange, losing one AZ loses nothing. Shuffle
sharding per tenant (each tenant's series land on a subset of, say, 12 ingesters) bounds the blast
radius of one tenant's cardinality explosion: with 60 ingesters and shards of 12 the chance two
tenants share their exact shard is $1/\binom{60}{12} \approx 7 \times 10^{-13}$
([`reliability/shuffle_sharding.hpp`](../reliability/shuffle_sharding.hpp)). Partly shared shards are
normal: two tenants share $12 \times 12/60 = 2.4$ ingesters on average. If one tenant kills its 12
ingesters, a neighbour loses only the series that have 2 of their 3 replicas on shared ones. Each
replica is on one with chance 12/60 = 0.2, so that is $3 \times 0.2^2 \times 0.8 + 0.2^3 = 0.10$,
about 10% of its series. Shuffle sharding also fixes the **read** side of hashing by series: without
it every query for the last 2 h fans out to all 60 ingesters. If each is slow 1% of the time,
independently of the others, all 60 are fast with chance
$0.99 \times 0.99 \times \cdots = 0.99^{60} = 0.55$, so 45% of queries wait for a straggler; a
tenant's shard of 12 makes it $1 - 0.99^{12} = 0.11$, or 11%, and hedging the slowest replica (any 2
of 3 hold each series) removes most of the rest ([`estimation`](../estimation/) section 9).

**Choice:** series-hash ring with RF 3, zone-aware (one replica per AZ), quorum 2, shuffle sharding
per tenant. Move to a log in front of ingesters when ingest bursts or ingester restarts (WAL replay
of 40 GB) become the dominant incident cause.

### 6.3 Storage: compression, blocks, compaction, downsampling

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Points in a wide-column store | One cell per point | Uses an existing database | Per-point overhead; no XOR compression | Small scale |
| In-memory Gorilla only | Delta-of-delta + XOR chunks in RAM | Millisecond queries | RAM-limited retention | Last hours |
| Head + immutable blocks on local disk | WAL, RAM head, 2-h blocks, compaction | Simple, fast | Retention limited by local disk; per-node | Single Prometheus |
| Head + blocks in object storage | Same, blocks uploaded; store gateways read them | Cheap, unlimited retention, stateless readers | Object-store latency; needs index caches | Large scale |

**Why the chunks are small:** scrape times 0, 10, 20, 30 have gaps 10, 10, 10, and these gaps change
by 0 and 0, which costs one bit each (delta-of-delta). The XOR of two equal values is 0, also one
bit.

**Numbers** ([`observability`](../observability/) section 7): timestamps cost 1.89 bits/point with
3% jitter; constants 3.11 bits; counters 23.2; integer gauges 5.7; one-decimal gauges 56 (0.1 has no
finite binary form: 10 contains the factor 5, so 1/10 never ends in binary, just as 1/3 never ends
in decimal). So the 2 B/sample assumption depends on the metric mix, and "emit integers" is a cost
lever you can publish. Rollups cut 13-month storage from 1,367 TB to 182 TB and make a 30-day query
decode $30 \times 288 = 8{,}640$ points per series instead of 259,200.

**Choice:** WAL + Gorilla head in ingesters, 2-hour blocks to object storage, compaction to 24-hour
blocks with replica dedupe, rollups at 5 min and 1 h. Store gateways keep block index headers in
memory/SSD so a query opens only the chunks it needs.

### 6.4 Cardinality: the failure mode that takes the system down

One deploy adds `user_id` to a histogram: 14 series per label set times 1,000,000 users. The
[`observability`](../observability/) cardinality ladder shows service × instance × endpoint ×
status already at 3.36M series for one histogram, and a 1,000-value label multiplying beyond
billions.

| Control | Where | Effect |
|---|---|---|
| Per-target sample limit | Agent | A bad scrape is dropped, not ingested |
| Per-tenant active-series and per-metric series limits | Distributor | The tenant gets 400s; others are unaffected |
| Label rules (deny `user_id`, `request_id`, raw URLs) | Agent relabel + lint in CI | Prevented before deploy |
| Top-k series per metric and label | Ingester (Space-Saving, [`partitioning/hotkeys.hpp`](../partitioning/hotkeys.hpp)) | Finds the culprit label in minutes |
| Series budgets with chargeback | Usage reports | Teams own their cost |
| Move per-entity questions to events/traces | Product guidance | High cardinality where it is cheap |

**Choice:** all of them. The limits make the failure local (one tenant degraded) instead of global
(ingesters out of memory, every alert dark). Head RAM is ~4 KiB per series, so 1M accidental series
costs 4 GB × 3 replicas within minutes; limits must act on *active series*, not samples/s.

### 6.5 Querying percentiles and keeping alerting alive

| Option for latency percentiles | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Client-side summaries (p99 per pod) | Each process computes quantiles | Exact per process | **Cannot be aggregated**: averaging p99s is wrong | Single-instance debugging |
| Fixed-bucket histograms | Counters per `le` bucket; sum across pods; interpolate | Mergeable, cheap | Error depends on bucket layout | Default |
| Exponential/native histograms or DDSketch | Log-spaced buckets | Mergeable with bounded relative error | More series or a new sample type | Latency SLOs |

The module's negative control shows the average of per-host p99s far from the true fleet p99 when
one host is degraded ([`observability/sketches.hpp`](../observability/sketches.hpp),
`average_of_quantiles()`); DDSketch keeps relative error ≤ α under merge. With α = 1%, a true 100 ms
is reported as 99 to 101 ms, because every bucket is the same percentage wide.

**Alerting reliability:**

- **Evaluate rules close to the data**, shard the ruler by rule group, and give it a query path
  that does not share limits with dashboards (a dashboard storm must not delay pages).
- **Alert on SLO burn rates** with multiwindow pairs (14.4x over 1 h and 5 min; 6x over 6 h and
  30 min: [`observability/slo.hpp`](../observability/slo.hpp)) instead of hundreds of threshold alerts.
- **Independence:** the monitoring stack must not depend on what it monitors. In the November 2020
  us-east-1 Kinesis event, AWS reported that CloudWatch was affected and that updating the Service
  Health Dashboard was delayed because its tooling depended on an impacted service. Run
  meta-monitoring in another region with a dead man's switch.
- **Missing data is a signal:** `absent()` alerts on critical series; agents report `up`.

**The alert path cannot be more available than the write path it reads.** Evaluated centrally, a
page depends in series on ingest (99.9% SLO), rule evaluation (~99.99%) and Alertmanager plus the
pager (~99.99%): $0.999 \times 0.9999 \times 0.9999 \approx 0.9988$, or 99.88%, about 10.5 hours of
blind time a year against the 53 minutes that 99.99% allows. Two fixes, used together:

| Option | How it works | Availability composition | Cost |
|---|---|---|---|
| **Reserved ingest class** | Series referenced by alert and SLO recording rules (assume ~2%: 4M series, 400k samples/s) go through their own distributors and a dedicated, shuffle-sharded ingester pool with its own limits; bulk tenants never share it | Reserved ingest 99.995% × HA rulers 99.999% × Alertmanager with two pager providers 99.998%: $0.99995 \times 0.99999 \times 0.99998 \approx 0.99992$, or 99.992% | ~6 extra ingesters (\~\$4,400/month): RAM is $4\text{M} \times 4\ \text{KiB} \times 3 \approx 49$ GB |
| **Agent-side evaluation** | Each cluster's agent evaluates a few critical rules (host/cluster down, SLO burn) on its local samples and sends alerts straight to Alertmanager; the central ruler evaluates the same rules, and Alertmanager dedupes the identical fingerprints | Two evaluators in parallel: $1 - 0.001 \times 0.001 = 0.999999$, or 99.9999%, if independent, so what remains in series is Alertmanager + pager (99.998% with two providers): ~99.998% overall | Agent CPU; rules must be self-contained per cluster (no cross-cluster joins) |

Parallel paths only help for failures they don't share: a network partition between the cluster
and Alertmanager takes both down, which is why the dead man's switch lives out of band.

**Choice:** native/exponential histograms for latency, recording rules for every SLO, sharded rulers
with reserved query capacity **and a reserved ingest class for alert inputs**, agent-side
evaluation for the handful of "is it down" rules, Alertmanager replicated, meta-monitoring out of
band.

---

## 7. Scaling and evolution

| Scale | What breaks | Fix |
|---|---|---|
| 10x series (2B) | 24 TB RAM; queries over all ingesters slow | Pre-aggregate at agents; more shuffle sharding; ingesters by tenant group; per-query series caps |
| 10x queries | Querier CPU, store-gateway I/O | Results cache, query sharding by series hash, more recording rules |
| Many regions | Cross-region ingest is slow and costly | **Ingest and store per region**; global queries fan out to regions (Monarch-style hierarchy) and merge; alerts evaluated in-region |
| Retention beyond 5 years (compliance) | Rollup sets keep growing (~14 TB per extra year of 1-hour rollups) | Lifecycle old rollups to archive storage; keep SLO counters, not every series |
| High-cardinality demand | Teams want per-customer metrics | Wide events in a columnar store ([`observability/events.hpp`](../observability/events.hpp)) |

---

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Ingester crash | Ring health | Other 2 replicas serve; WAL replay on restart | None (RF 3) |
| AZ loss | Zone-aware ring | One replica per zone remains ×2 | None for queries; write quorum still met |
| Cardinality explosion | Active-series growth rate | Per-tenant limits reject; top-k finds the label | Offending tenant loses new series |
| Distributor overload | Queue depth, 429 rate | Autoscale; agents buffer to disk with jittered retry | Delayed data |
| Object storage slow | Upload lag, gateway latency | Ingesters keep more head; retry uploads | Old ranges slow |
| Compactor stuck | Uncompacted block count | Alert; queries still work, slower | Slower long queries |
| Query of death | Samples decoded per query | Per-query limits, cancellation, frontend queue fairness | That query fails |
| Ruler falls behind | Evaluation lag metric | Shard more; reserved capacity | Late alerts (page on it) |
| Monitoring stack down | Dead man's switch from meta-monitoring | Page via independent path | Blind until fixed |
| Clock skew on hosts | Out-of-order rejects | Agents timestamp at scrape; accept a bounded out-of-order window | Dropped samples |

---

## 9. Security, privacy and abuse

- Tenant isolation: tenant id from mTLS or token at the distributor, never from a client header in
  untrusted networks; queries scoped to the tenant; per-tenant encryption keys for blocks.
- Labels leak data: forbid PII (emails, user ids, IPs) in label values through relabel rules and CI
  linting; metrics are retained for years and widely readable.
- Abuse: limits on series, samples/s, query cost, rule count; quotas protect shared ingesters.
- Alert routing changes are sensitive (silencing a page is an attack path): audit log and review.

---

## 10. Observability and SLOs

The monitoring system needs its own SLOs, measured by the meta-monitoring stack:

| SLI | SLO |
|---|---|
| Write success (2xx) for in-limit tenants | 99.9% |
| Write success for the reserved alert-input class | 99.995% |
| Alert path end to end (synthetic alert fired → page received) | 99.99% |
| Ingest-to-queryable delay | p99 < 30 s |
| Rule evaluation lag | p99 < 60 s, 99.99% of evaluations on time |
| Query latency, 1-hour dashboards | p99 < 1 s |
| Notification delivery after firing | p99 < 60 s |

Dashboards: active series per tenant and growth rate, samples/s, rejects by reason, head RAM per
ingester, WAL replay time, block upload lag, compaction backlog, query samples decoded, cache hit
ratio, ruler lag, Alertmanager notifications and failures.

---

## 11. Cost

Assumed list prices: memory-optimised 16 vCPU / 128 GB instance about \$1.00/hour; compute
16 vCPU / 32 GB about \$0.70/hour; object storage \$0.023/GB-month; cross-AZ \$0.02/GB.

| Item | Arithmetic | Monthly |
|---|---|---|
| Ingesters | 60 × \$1.00 × 730 | \$43,800 |
| Reserved alert-input ingesters (6.5) | 6 × \$1.00 × 730 | \$4,400 |
| Distributors | 20 × \$0.70 × 730 | \$10,200 |
| Queriers, store gateways, frontends, rulers | 50 × \$1.00 × 730 | \$36,500 |
| Object storage | (52 + 182 + 70) TB ≈ 304,000 GB × \$0.023 | \$7,000 |
| Cross-AZ ingest replication | 2 remote replicas × 400 MB/s (note below) | \$42,000 |
| **Total** | | **≈ \$144,000** |

Cross-AZ note: each 400 MB/s of ingest goes to 3 zone-aware ingesters, 2 in other zones: 800
MB/s; $800\ \text{MB/s} \times 2{,}628{,}000\ \text{s} = 2{,}102{,}400$ GB × \$0.02 = \$42,000.

**Per series:** \$144,000 / 200M = **\$0.0007 per active series-month**. At the observability
module's assumed hosted price of \$0.05 per series-month, the same 200M series would list at
\$10M/month, so even large negotiated discounts leave a gap; but add the team: 8 engineers at an
assumed \$300k/year fully loaded is \$200,000/month, more than the infrastructure.

**Levers:** cut series (drop `pod` on fleet metrics: often 10x on high-churn services), compress the
write path (protobuf with label interning on remote write cuts the 20 B/sample), replicate 2x in
the head and rely on the WAL plus object storage for durability, cache query results, and emit
integers.

---

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope and requirements | Store and graph metrics, alerts | Separates ingest, query and alerting SLOs; pull vs push | Draws the boundary between metrics, events and traces, and which questions belong where |
| Data and storage | Time-series DB, compression | Gorilla head, blocks, compaction, rollups, inverted index | Object-storage architecture, query cost model (samples decoded), integer-emission guidance |
| Scaling | Shard by metric | Series-hash ring, RF 3, shuffle sharding | Regional ingest with global query federation; limits as the scaling mechanism |
| Failure handling | Replicas | WAL replay, quorum writes, query limits | Monitoring independent of the monitored; dead man's switch; alert path SLO stricter than dashboards |
| Cost and operability | Machine count | \$ per series, rollups | TCO with people; build vs buy; chargeback that changes team behaviour |
| Evolution | Add features | Native histograms, recording rules | Migration from per-cluster Prometheus to central without losing alerts (dual-evaluate, compare, cut over) |

**Principal-only insights:**

- **Cardinality is governance, not tuning.** The system is sized by active series; the only durable
  control is per-team budgets with chargeback and CI linting, which is an organisational design.
- **The alert path is a different product from dashboards.** It needs fewer queries, a stricter SLO,
  reserved capacity, and independence from the infrastructure it watches.
- **Accept loss where it is cheap.** A few lost samples during an ingester crash are fine (RF and
  WAL make it rare); a stalled ruler is not. Spend reliability budget accordingly.
- **Build vs buy is a TCO question dominated by people** at this scale: infrastructure is about
  \$144k/month, the team \$200k, a vendor list price far more. Re-run the math as volumes grow.
- **Metrics answer "is it broken?", events answer "for whom?".** Pushing per-customer questions into
  labels is the root cause of most cardinality incidents.

---

## 13. Common mistakes and red flags

- Sharding by metric name; ignoring hot metrics.
- Averaging per-host percentiles, or storing summaries you cannot aggregate.
- No cardinality limits; `user_id` or raw URLs as labels.
- Storing all data at full resolution forever; querying 13 months of 10-second data.
- Using a general-purpose relational database for 20M points/s.
- Alerting that depends on the same region and services it monitors.
- Hundreds of threshold alerts instead of SLO burn-rate alerts.
- Forgetting counter resets (naive `last - first`, see `increase()` in
  [`observability/metrics.hpp`](../observability/metrics.hpp)).

---

## 14. Follow-up questions

1. **Why can't you average p99s across hosts?**

   <details><summary>Answer</summary>

   A quantile is not linear: the fleet p99 depends on the full distribution of each host weighted by
   its traffic. One degraded host with 5% of traffic can push the fleet p99 far above the mean of
   per-host p99s, or vice versa. Example: 19 hosts always answer in 10 ms and one always in 1,000
   ms. The mean of the 20 p99s is 59.5 ms, but 5% of all requests take 1,000 ms, so the fleet p99 is
   1,000 ms. Store mergeable histograms (fixed or exponential buckets, DDSketch), sum the buckets,
   then compute the quantile.

   </details>

2. **A team added `customer_id` to a histogram. What happens and how do you stop it next time?**

   <details><summary>Answer</summary>

   Series multiply by the number of customers times buckets; head RAM grows ~4 KiB per series per
   replica within minutes. The distributor's per-tenant active-series limit rejects new series for
   that tenant only. Next time: relabel deny-lists at the agent, CI linting of metric definitions,
   per-metric series limits, and guidance to send per-customer data as events.

   </details>

3. **Pull or push?**

   <details><summary>Answer</summary>

   Pull gives target health for free and keeps targets simple; push suits short-lived jobs and
   networks the server cannot reach. At scale use agents: local pull, then push batches to the
   backend, with limits and a disk buffer at the agent.

   </details>

4. **How does a counter reset affect `rate()`?**

   <details><summary>Answer</summary>

   A process restart resets the counter to 0. `rate`/`increase` detect a decrease and treat the new
   value as an increase from zero, so the computed increase is correct. Naive `last - first`
   produces a negative or too-small number.

   </details>

5. **How do you make 30-day dashboards fast?**

   <details><summary>Answer</summary>

   Rollups (5-minute min/max/sum/count) so the query decodes 8,640 points per series instead of
   259,200; the query frontend splits by day and caches immutable past days; recording rules
   pre-aggregate the panel's expression; per-query limits stop accidental full-fleet queries.

   </details>

6. **How do you handle late or out-of-order samples?**

   <details><summary>Answer</summary>

   Accept samples within a bounded out-of-order window into the head (a separate out-of-order chunk
   merged at block cut), reject older ones with a counted 400. Agents timestamp at scrape, so skew
   on the target does not matter. Rollups computed by the compactor run after the window closes,
   like a watermark ([`stream_processing`](../stream_processing/) section 9).

   </details>

7. **How do you deploy a new ingester version without losing data?**

   <details><summary>Answer</summary>

   One zone at a time (zone-aware replication keeps 2 replicas), each ingester flushing its head or
   relying on WAL replay on restart, with readiness gated on replay completion. Watch write success
   and ingest delay per zone before proceeding.

   </details>

8. **How do you build a global view across 10 regions?**

   <details><summary>Answer</summary>

   Keep ingest, storage and alerting regional so a region alerts even when cut off. Global queries
   go to a federation layer that pushes aggregation down to each region and merges partial results
   (sum of sums, merged histograms), as Monarch does with its zone hierarchy. Pre-compute global
   recording rules for the few global SLOs.

   </details>

9. **The monitoring system itself is down. How do you find out?**

   <details><summary>Answer</summary>

   A meta-monitoring stack in another failure domain scrapes the main system's health, and a dead
   man's switch alert fires continuously through the main pipeline into an external service that
   pages when the heartbeat stops. Without it, silence looks like health.

   </details>

### Variants to practice

1. **Metrics become billable: customers are charged per ingested data point and SLA credits are computed from them, so an acknowledged sample may never be lost.**

   <details><summary>What changes</summary>

   Section 1 accepted losing seconds of samples on a crash, and the write path acks at 2 of 3
   ingesters while the third "catches up or loses a few samples"; that contract is now wrong. The
   decision that flips is the "log first" row of 6.2: distributors append to a replicated log
   (acks=all, min ISR 2) and ack only then, and ingesters become consumers rebuilt by replaying the
   log from the offset of their last uploaded block ([`messaging`](../messaging/)). The log adds its
   end-to-end latency to ingest-to-queryable and another ~2 × 400 MB/s of cross-AZ replication
   (about \$42,000/month, the arithmetic of section 11), while ingester RF can drop toward 2 because
   it now buys query availability, not durability. Billing counts come from the log, deduplicated on
   (series, timestamp), never from what three ingesters happen to hold.

   </details>

2. **50 million IoT devices each push 20 metrics once a minute, and most devices are online only a few hours a day.**

   <details><summary>What changes</summary>

   That is 1 billion series in total, but the duty cycle decides the load: at an assumed ~4 hours
   online per day only $10^9 \times 4/24 \approx 167\text{M}$ series are live at once, pushing
   $167\text{M}/60 \approx 2.8\text{M}$ samples/s, a seventh of today's 20M/s. The load is all
   identity, no volume, and its driver is **churn**: every device's series appear and go quiet every
   day, so ~1B series are created per day versus today's 40M (25x), and each stays in the head for
   its online hours plus ~2–3 h until the next block cut drops it. The head therefore holds roughly
   $10^9 \times 6.5/24 \approx 270\text{M}$ series, ~1.1 TB per replica at ~4 KiB (3.3 TB at RF 3),
   more than today's 800 GB for a seventh of the samples. A device that is online for 4 h touches a
   2-hour block if it came online in the 4 + 2 = 6 h before the block ends, so every block indexes
   $10^9 \times 6/24$ = 250M series. Each holds at most 120 samples × 2 B = 240 B of data, so
   per-series overhead is ~17x the data. The decision that flips is "device" as a label in series
   identity: pre-aggregate fleet series by (model, firmware, region) in a stream job for dashboards
   and alerts ([`stream_processing`](../stream_processing/)), and write per-device samples to a
   columnar store sorted by (metric, device_id, time), where a device lookup is a range scan and an
   offline device costs nothing ([`storage_engines`](../storage_engines/)). The cardinality limits
   of 6.4 (which must count series *created* per hour, not just active) then protect the aggregate
   path instead of rejecting the fleet.

   </details>

3. **Alerts for a CDN edge or a trading desk must page within 10 s of the condition starting.**

   <details><summary>What changes</summary>

   The baseline spends the budget several times over. A 10 s scrape interval alone adds 0 to 10 s.
   The 30 s ingest-to-queryable p99, a 30 s rule interval, the `for:` duration and Alertmanager's 30
   s group wait can each take more than 10 s. The decision that flips is evaluating rules by
   querying storage: tee samples at the distributor into a streaming evaluator that keeps each
   rule's window state incrementally and fires as samples arrive, so alerting no longer waits for
   queryability ([`stream_processing`](../stream_processing/)). Scrape only the alerted series at
   1–2 s (all 200M series at 1 s would be 200M samples/s, 10x today's ingest) and shrink group wait
   on that route. The multiwindow burn-rate pair of 6.5 cannot react in 10 s through its 5-minute
   window, so fast threshold rules page and burn-rate alerts keep guarding the budget, and the
   streaming path's own lag becomes an SLI watched by meta-monitoring
   ([`observability`](../observability/)).

   </details>

4. **Leadership wants quarterly SLO reports with exact error budgets and p99.9 latency per service, kept for 5 years.**

   <details><summary>What changes</summary>

   The 5-minute and 1-hour rollups of section 2 keep (min, max, sum, count), from which no quantile
   can be recovered, and averaging 5-minute p99.9s is the mistake of follow-up 1. The decision that
   flips is what a rollup stores: for latency histograms the compactor must keep each window's
   bucket-count increases, which merge exactly (native exponential histograms or DDSketch,
   [`observability`](../observability/) section 5), and error budgets come from good and total
   counters summed over the quarter, never from averaged ratios. A rollup point grows from 4 values
   to the number of populated buckets (tens to a few hundred), so restrict exact rollups to the SLO
   series named by recording rules or the 182 TB rollup estimate grows by 10x or more. A quarterly
   report then merges $90 \times 24 = 2{,}160$ hourly histograms per series, and because past
   quarters are immutable it is computed once and stored.

   </details>

---

## 15. Real-world references

- **Facebook Gorilla:** Pelkonen et al., "Gorilla: A Fast, Scalable, In-Memory Time Series Database",
  VLDB 2015. Delta-of-delta timestamps and XOR value compression, about 1.37 bytes per point on
  average, recent data kept in memory in front of a slower long-term store
  ([`observability/gorilla.hpp`](../observability/gorilla.hpp)).
- **Google Monarch:** Adams et al., "Monarch: Google's Planet-Scale In-Memory Time Series Database",
  VLDB 2020: regional zones, in-memory storage, push-based collection, hierarchical query
  evaluation across zones; successor to Borgmon.
- **Prometheus:** started at SoundCloud in 2012, joined the CNCF in 2016. Fabian Reinartz, "Writing
  a Time Series Database from Scratch" (2017) describes the Prometheus 2.0 TSDB: WAL, head, 2-hour
  blocks, postings index, compaction.
- **Thanos** (Improbable, 2018) and **Cortex** (Weaveworks, later CNCF), and **Grafana Mimir**
  (2022): Prometheus-compatible long-term storage in object storage, distributors/ingesters,
  compaction with deduplication and downsampling.
- **Uber M3:** "M3: Uber's Open Source, Large-scale Metrics Platform for Prometheus", Uber
  Engineering, 2018: M3DB, streaming aggregation before storage.
- **Netflix Atlas:** "Introducing Atlas: Netflix's Primary Telemetry Platform", Netflix Tech Blog,
  2014: dimensional in-memory time series.
- **DDSketch:** Masson, Rim and Lee, "DDSketch: A Fast and Fully-Mergeable Quantile Sketch with
  Relative-Error Guarantees", VLDB 2019 (Datadog).
- **Google SRE Workbook,** "Alerting on SLOs" (2018): multiwindow, multi-burn-rate alerts.
- **AWS Kinesis event, us-east-1, November 25, 2020** (AWS post-event summary): adding capacity to the
  Kinesis front-end fleet pushed servers past an operating-system thread limit; dependent services
  including CloudWatch were affected, and status communication was delayed by a dependency on an
  affected service ([`observability`](../observability/) case study).
