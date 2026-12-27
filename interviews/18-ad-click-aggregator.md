# Design an ad click aggregator

> **Asked at:** ad platforms and anything ad-funded (Google, Meta, Amazon Ads, Microsoft Ads, TikTok, Pinterest, Uber Ads), analytics companies, streaming-infrastructure teams · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`stream_processing`](../stream_processing/) (event time, watermarks, checkpoints, exactly-once sinks), [`probabilistic`](../probabilistic/) (HyperLogLog, Count-Min, heavy hitters), [`messaging`](../messaging/) (Kafka partitions, idempotent producer, transactions), [`partitioning`](../partitioning/) (hot keys), [`reliability`](../reliability/) (backpressure, rate limits), [`api_design`](../api_design/) (signed tokens)
> **Prerequisite reading:** [`stream_processing/stream.hpp`](../stream_processing/stream.hpp) (watermarks, lateness), [`stream_processing/checkpoint.hpp`](../stream_processing/checkpoint.hpp) (aligned barriers, sinks), [`probabilistic/hll.hpp`](../probabilistic/hll.hpp) and [`probabilistic/cms.hpp`](../probabilistic/cms.hpp), [`messaging/transactions.hpp`](../messaging/transactions.hpp)

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

Advertisers pay per click, so every count is an invoice line. You must count tens of billions of
events a day, show them within seconds, and still be able to defend each daily total to the cent.
The interview is about **exactly-once counting under failures, late data, hot keys and fraud**,
and about knowing which numbers may be approximate and which may not.

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants |
|---|---|---|
| 0–5 | Clarify: clicks only or impressions too, freshness, billing vs dashboard accuracy, query shapes | You separate billing truth from real-time views |
| 5–10 | Estimates: events/s, bytes/s, dedup state, aggregate rows | You find that impressions size the system and clicks size the risk |
| 10–15 | Click redirect API, metrics query API, event schema | A tracker that never blocks the user |
| 15–25 | High-level design: tracker → log → stream job → OLAP; raw → batch → billing | Kappa for freshness, batch for truth |
| 25–45 | Deep dives: exactly-once, watermarks, hot ads, dedup and fraud, serving and sketches | Numbers and trade-offs |
| 45–60 | Failures, scaling, cost, evolution | Recovery time, reconciliation, cost levers |

## 1. Clarify the problem

| Question | Why it matters |
|---|---|
| Clicks only, or impressions too? | Impressions are ~50x clicks and set the pipeline's size; CTR needs both |
| How fresh must dashboards be? | Seconds → stream processing; hours → batch is enough |
| Are the real-time numbers the billed numbers? | Usually not: billing closes after fraud filtering (T+1); dashboards are "estimated" until then |
| What is a duplicate? | Same click retried by the browser or pipeline, vs. the same user clicking twice (a policy) |
| Which queries? | Per-ad time series, group-by dimensions, top-N ads, unique users |
| Budgets? | If spend must stop at a daily budget, the aggregator feeds back to ad serving |

**Functional:** record every click (and impression) with a redirect that never fails the user;
per-ad counts per minute, rolled up to hour and day, with dimensions (country, device,
placement); top-N ads per window; unique users per ad per day; deduplication and invalid-traffic
filtering; billing-grade daily totals per advertiser and campaign.

**Non-functional:**

| Property | Target |
|---|---|
| Click redirect latency | p99 < 50 ms added; never blocked by downstream |
| Dashboard freshness | 99% of minutes visible within 30 s after the minute ends |
| Correctness | Billing totals exact (no loss, no double count) after T+1 close; streaming within 0.1% of billing per advertiser-day |
| Durability | No accepted click lost (it is revenue); "accepted" = acknowledged by Kafka (`acks=all`); spooled clicks are pending until then, on a zone-replicated volume (section 5) |
| Availability | Click intake 99.99%; dashboards 99.9% |
| Query latency | p99 < 500 ms for a 30-day per-ad series |

**Reading the targets:** p99 < 50 ms means that 99 of every 100 clicks take less than 50 ms. In 30
days, 99.99% availability allows about 4.3 minutes of failure and 99.9% about 43 minutes.

**Out of scope:** the ad auction and targeting, conversion attribution (a related join problem),
the fraud model itself, invoicing.

## 2. Back-of-the-envelope estimates

**Assumptions.** 1 billion clicks/day; 50 billion impressions/day (2% CTR); 10 M active ads; 1 M
advertisers; peak = 2x average (diurnal); bot floods up to 10x clicks at the edge; click event 400
bytes, impression event 200 bytes; average CPC \$0.50.

| Quantity | Computation | Result |
|---|---|---|
| Clicks/s | 1,000,000,000 / 86,400 s = 11,574/s; x 2 | **11.6k avg, 23.1k peak** (116k in a flood) |
| Impressions/s | 50,000,000,000 / 86,400 = 578,704/s; x 2 | **579k avg, 1.16 M peak** |
| Ingest bytes/s | 578,704 x 200 bytes + 11,574 x 400 bytes = 115.7 + 4.6 MB/s | **120 MB/s avg, 241 MB/s peak** (≈ 1.9 Gb/s) |
| Raw per day | 120.3 MB/s x 86,400 s | **10.4 TB/day** raw, ~2.1 TB in Parquet (~5x) |
| Kafka, 3-day retention | 120.3 MB/s x 259,200 s = 31.2 TB; x 3 replicas | **93.5 TB**, ~31 TB on disk with ~3x compression |
| Click archive (billing evidence) | 400 GB/day raw → ~80 GB/day Parquet x 365 | **29 TB/year** |
| Exact click dedup state, 24 h | 1 billion ids x ~50 bytes (key + RocksDB overhead) | **50 GB** |
| Exact impression dedup, 1 h | 578,704 x 3,600 = 2.08 billion ids x 50 bytes | **104 GB per hour of window** |
| Minute aggregates | ~5 M ads active per minute x 1,440 = 7.2 billion rows/day x ~30 bytes | **216 GB/day** |
| Daily aggregates | 10 M ads x ~10 dimension combos | 100 M rows/day |
| Stream compute | 1.18 M events/s peak / ~25k events/s per vCPU (parse + keyed state update; assumption) = 47 vCPU; x 2 for catch-up | **~96 vCPU** |
| Dashboard queries | 1 M advertisers x 20/day = 20 M/day / 86,400 = 231/s; x 3 | **~700 QPS peak** |
| Money | 1 billion x \$0.50 | **\$500 M/day**: a 0.1% error is \$500k/day |

**So what.**
1. **Impressions size the pipeline** (98% of events, 96% of bytes); **clicks size the risk**
   (they are billed). Design both paths, but spend correctness effort on clicks.
2. **Exact dedup of clicks is cheap** (50 GB of keyed state for a full day); for impressions it
   would be 104 GB *per hour of window*. Use a different dedup strategy per event type.
3. **Aggregation shrinks the data ~7x per minute and 500x per day** (50 billion events → 7.2 billion
   minute rows → 100 M day rows). Serve every query from rollups, never from raw events.
4. **The query side is small** (~700 QPS): a columnar OLAP store with pre-aggregation is enough.
5. **\$500 M/day billed** means streaming is for freshness and a batch over raw logs is the
   billing truth; the two are reconciled every day.

## 3. API design

**Click redirect** (public, the ad's click URL). The ad server signs each impression so clicks
cannot be forged or replayed indefinitely:

```http
GET /c?t=eyJpbXAiOiJpbXBfOGYyIiwiYWQiOjQ0MTEsInRzIjoxNzYzNDY5MTI4fQ.Hk3v...&r=https%3A%2F%2Fshop.example%2Fsale
→ 302 Found
  Location: https://shop.example/sale?click_id=clk_5b1e...
```

The token is `base64url(payload).HMAC-SHA256(payload)` (the signing pattern of
[`api_design/webhooks.hpp`](../api_design/webhooks.hpp)), payload = impression id, ad id, campaign,
user hash, impression time. The tracker validates the signature and age (< 24 h), derives
`click_id = hash(impression_id)` so the same impression clicked twice is one billable click, and
appends the event to the log **before** redirecting. If the token is invalid it still redirects
(the user must reach the site) but records the click as invalid.

**Metrics query** (advertiser API, OAuth, per-advertiser ACL and rate limits):

```http
GET /v1/ads/4411/metrics?start=2026-11-18T10:00:00Z&end=2026-11-18T11:00:00Z&granularity=minute&group_by=country&page_token=...
```

```json
{
  "ad_id": 4411,
  "granularity": "minute",
  "rows": [
    {"ts": "2026-11-18T10:00:00Z", "country": "US", "impressions": 51230, "clicks": 1032,
     "invalid_clicks": 14, "spend_micros": 509000000, "status": "estimated"}
  ],
  "next_page_token": "c2VjdGlvbj0xMDow..."
}
```

`status` is `estimated` until the daily billing close marks the day `final`. Also
`GET /v1/top_ads?window=5m&country=US&limit=100` and
`GET /v1/campaigns/{id}/uniques?date=2026-11-18` (approximate, with the standard error in the
response: `{"uniques": 1820331, "relative_std_error": 0.0081}`). A standard error is not a bound:
about 2 of 3 answers are within 0.81% of the true number, and about 95% within twice that, here
±29,500.

**Event schema** (protobuf on the log):

```protobuf
message ClickEvent {
  string click_id = 1;          // hash(impression_id): the dedup key
  string impression_id = 2;
  int64 ad_id = 3;  int64 campaign_id = 4;  int64 advertiser_id = 5;  int64 publisher_id = 6;
  bytes user_hash = 7;          // salted; never raw identifiers
  string country = 8;  string device = 9;
  int64 event_time_ms = 10;     // tracker receive time: server clock, not the device
  bool signature_valid = 11;
}
```

## 4. Data model and storage choice

| Store | Contents | Key / partitioning | Why this store |
|---|---|---|---|
| Kafka `clicks-raw` | Click events | key `click_id`, 64 partitions, `acks=all`, idempotent producer | Replayable source for the stream job and the archive |
| Kafka `impressions-raw` | Impression events | key `impression_id`, 256 partitions | 232 MB/s peak / ~1 MB/s per partition budget with headroom ([`messaging/sizing.hpp`](../messaging/sizing.hpp)) |
| Kafka `ad-agg-minute` | Window results | key `ad_id`, transactional producer | Exactly-once hand-off to several consumers (OLAP, pacing, monitoring) |
| Object storage (Parquet) | Raw events, hourly partitions | `dt=/hr=/` | Cheap, immutable billing evidence; batch input |
| OLAP (Pinot/Druid/ClickHouse) | `ad_minute`, `ad_hour_dims`, `ad_day_dims`, `ad_day_uniques` | partition by `ad_id`, time-sorted segments | Columnar scans + pre-aggregation at ~700 QPS |
| Relational billing DB | `billable_daily(advertiser_id, campaign_id, date, clicks, spend_micros, run_id, finalized_at)` | PK `(advertiser_id, campaign_id, date)` | Transactions, audit, invoicing joins |
| Stream state (RocksDB) | Dedup set, window accumulators | keyed by `click_id`, `ad_id` | Local state with checkpoints |

```sql
-- OLAP minute table: one row per (ad, minute); upserts keyed by the primary key
CREATE TABLE ad_minute (
  ad_id BIGINT, minute_start TIMESTAMP,
  impressions BIGINT, clicks BIGINT, invalid_clicks BIGINT, spend_micros BIGINT,
  pipeline_version INT,                 -- which job version produced it (for restatements)
  PRIMARY KEY (ad_id, minute_start)
);                                      -- retention 7 days; hour table 90 days; day table 3 years
```

| Access pattern | Served by | Rate |
|---|---|---|
| Per-ad series, last hour, by minute | `ad_minute` | most dashboard loads |
| Per-campaign series, 30 days, by day with country | `ad_day_dims` | ~700 QPS peak total |
| Top 100 ads, last 5 min | precomputed `top_ads` topic → cache | seconds-fresh |
| Unique users per campaign-day | `ad_day_uniques` (HLL bytes, merged at query) | low |
| Billing totals | billing DB | daily close, invoices |
| Raw replays, audits | Parquet | rare |

## 5. High-level design

```mermaid
flowchart LR
    U["Browser or app"] --> EDGE["Edge LB<br/>bot rate limits"]
    EDGE --> TRK["Click tracker<br/>verify token, 302"]
    ADS["Ad servers"] --> IMPK["Kafka impressions-raw"]
    TRK --> CLKK["Kafka clicks-raw"]
    REF["Ads and campaigns DB"] -->|"CDC"| JOB
    CLKK --> JOB["Stream job<br/>dedup, fraud rules,<br/>1-min event-time windows"]
    IMPK --> JOB
    JOB -->|"transactional writes"| AGG["Kafka ad-agg-minute"]
    AGG --> OLAP[("OLAP store<br/>minute, hour, day rollups")]
    AGG --> PACE["Budget pacing"]
    PACE --> ADS
    OLAP --> QS["Query service"]
    QS --> DASH["Advertiser dashboards and API"]
    CLKK --> LAKE[("Object storage<br/>Parquet, hourly")]
    IMPK --> LAKE
    LAKE --> BATCH["Daily batch<br/>exact dedup, ML invalid traffic"]
    BATCH --> BILL[("Billing DB")]
    BATCH --> RECON["Reconciler<br/>stream vs batch"]
    OLAP --> RECON
    RECON -->|"restatements"| OLAP
```

- **Click tracker:** stateless, validates the token, writes to Kafka with `acks=all` and an
  idempotent producer, then redirects. If Kafka is unreachable **or slow** it appends to a local
  durable spool and redirects anyway; a sidecar drains the spool. The 50 ms budget forces the
  "slow" case: acks=all waits on the slowest in-sync follower
  ([`15-distributed-message-queue.md`](15-distributed-message-queue.md) section 6.2), so the
  tracker gives the produce a ~20 ms deadline and spools on timeout. The timed-out produce may
  still land, so the same click can arrive twice (log + spool): harmless, because both carry the
  same `click_id` and the stream dedupes on it. The user is never blocked by the pipeline.
- **The spool is a durability hole unless you design it.** A spooled click has been redirected (the
  user is gone) but sits on one tracker's disk; if that host dies before the sidecar drains it, the
  click is lost. Quantify it. Steady state: if ~0.1% of produces miss the 20 ms deadline, ~12
  clicks/s spool and drain within ~5 s, so 12 × 5 = ~60 clicks are exposed fleet-wide at any moment
  and a host loss costs about one click. (Little's law: number waiting = arrivals per second ×
  seconds each one waits.) During a 30-minute Kafka outage: 11.6k/s × 1,800 s ≈ 21M clicks (≈ \$10M
  of billings) are spooled; on an assumed 50-host fleet one host holds ~420k clicks ≈ \$210k, and
  losing it breaks the "no accepted click lost" promise outright. Two fixes, used together: (1)
  **define "accepted" as the Kafka ack**; a spooled click is *pending*, counted by its own SLI, and
  the billing contract says so; (2) **make the spool survive the host**: write it to a
  network-attached volume replicated within the zone (instance store dies with the VM), or, for the
  outage case, produce to a standby Kafka cluster in another region before falling back to disk.
- **Stream job** (Flink-like): dedup by `click_id`, real-time invalid-traffic rules, enrichment from
  a CDC-fed broadcast of ads → campaign → advertiser, keyed 1-minute tumbling windows in event time,
  checkpointed every 10 s, writing results through a transactional sink.
- **OLAP store** ingests the aggregate topic with upserts on `(ad_id, minute_start)` and builds hour
  and day rollups.
- **Batch path** recomputes each day from raw Parquet with exact dedup over the whole day and the
  offline invalid-traffic model; its totals are billed. The **reconciler** compares them with the
  streaming totals and restates the OLAP tables.
- **Budget pacing** consumes spend per campaign within seconds and tells ad servers to slow or stop
  delivery as budgets run out.

**Critical path: one click, from redirect to dashboard.**

```mermaid
sequenceDiagram
    participant B as Browser
    participant T as Click tracker
    participant K as Kafka clicks-raw
    participant J as Stream job
    participant A as Kafka ad-agg-minute
    participant O as OLAP store
    B->>T: GET /c with signed token
    T->>T: verify HMAC and age, click_id = hash of impression id
    T->>K: append, acks all, idempotent producer
    K-->>T: ack
    T-->>B: 302 to landing page
    K->>J: click at event time 10:00:41
    J->>J: dedup set miss, rules pass, add to window 10:00 for ad 4411
    Note over J: watermark passes 10:01:00 at about 10:01:10
    J->>A: window result, inside transaction for checkpoint n
    J->>J: checkpoint n completes, barriers aligned
    J->>A: commit transaction n
    A->>O: read_committed consumer upserts ad 4411 minute 10:00
    Note over B,O: visible about 15 to 25 s after the minute ends
```

## 6. Deep dives

### 6.1 Exactly-once counting, and where the billing truth lives

Duplicates and losses enter at every hop: browser retries, producer retries, consumer crashes and
replays, sink re-writes. [`stream_processing/checkpoint.hpp`](../stream_processing/checkpoint.hpp)
measures the end-to-end effect: with aligned barriers and a transactional or idempotent sink,
**0%** of runs produce wrong counts after random crashes; without alignment **90%** (one crash);
aligned but appending directly to the sink **95%**. In
[`messaging/transactions.hpp`](../messaging/transactions.hpp), 300 messages with crashes produce
387 records (87 duplicates) without transactions, exactly 300 with them.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Counters in Redis from the tracker (`INCR`) | Increment per click | Simple, instant | No replay, retries double count, lost on failover, no event time | Prototypes |
| At-least-once stream + dedup at query | Append everything, `COUNT(DISTINCT click_id)` | Simple pipeline | Queries scan raw events; cost grows with data | Small scale |
| **Checkpointed stream + transactional sink** | Aligned barriers; outputs committed with the checkpoint; consumers `read_committed` | Exactly-once results, replayable | Output latency = checkpoint interval; one hung transaction blocks the LSO | **Real-time path** |
| Checkpointed stream + idempotent upsert sink | Upsert `(ad_id, minute)` = count | Lower latency than commit-on-checkpoint | Only for deterministic outputs; every sink must support upsert | One sink only |
| **Batch over raw logs** | Daily recompute from Parquet | Exact, auditable, can apply slow fraud models | Hours late | **Billing truth** |

**Choice:** both. The streaming path (checkpoint every 10 s, transactional Kafka sink, OLAP
upserts) gives exactly-once *state and output* with ~10 s of commit latency, inside the 30 s
freshness budget. The batch path bills. This is Lambda-shaped but with one codebase where possible
(the same aggregation logic in a batch-mode run of the stream job): Kappa for freshness, a batch
recompute for money. The reconciler alerts if an advertiser-day differs by more than 0.1% and
restates the OLAP rows with the batch result (`pipeline_version` records which won).

**Ingest:** the idempotent producer (PID + sequence, [`messaging/log_broker.hpp`](../messaging/log_broker.hpp))
removes network-retry duplicates between tracker and Kafka; dedup on `click_id` removes browser
and spool-replay duplicates; checkpoints remove replay duplicates inside the job.

### 6.2 Event time, watermarks and late clicks

Bill by when the click happened, not when it was processed: a 10-minute pipeline stall must not
move clicks into the next hour or the next day's invoice.

**Which clock?** Use the **tracker's receive time** as event time for clicks: the HTTP request
*is* the click, so the timestamp is server-side, trustworthy and close to processing time.
Device clocks are untrusted (skewed or forged). Lateness then comes only from the pipeline: spool
drains, partition lag, consumer restarts. Impressions are stamped by ad servers the same way.

| Option | Completeness | Latency | Cost | When |
|---|---|---|---|---|
| Processing-time windows | Wrong under any lag (the module's negative control) | Lowest | Low | Never for billing |
| Event time, watermark $D$ small, drop late | High, loses the tail | ≈ $D$ | Low | Non-billing metrics |
| **Event time, $D$ = 10 s, allowed lateness 15 min, upserts; later events to a side output** | Complete except rare stragglers | ~10 s for the on-time result | State held 15 min longer | **Our choice** |
| Huge $D$ (hours) | Complete | Hours | State for hours | Batch is cheaper |

[`stream_processing/stream.hpp`](../stream_processing/stream.hpp) shows the knee: with a mobile-like
delay profile, 95.79% of events make the on-time result at $D = 0$, 98.07% at 0.5 s, 99.42% at
8 s and 100% only at 16 s; latency is almost exactly $D$. With server-side timestamps the
distribution is tighter, so $D$ = 10 s captures nearly all events. A late click within 15 minutes
triggers a **late firing** that upserts the corrected minute row; after that it goes to the side
output and is counted by the batch path, never dropped from billing.

**Freshness budget:** window end + $D$ (10 s) + time to the next checkpoint commit (≤ 10 s, mean 5
s) + OLAP ingest (~2–5 s) ≈ **12–25 s, typically ~18 s**, inside the 30 s SLO. (The mean is 5 s
because the window can end at any moment between two checkpoints.)

**Idle partitions stall everything:** a watermark is the minimum over inputs, so one empty
partition (a quiet region at night) freezes every window. Configure idleness timeouts and alert
when the watermark lags wall-clock by more than 60 s.

### 6.3 Hot ads and skew

Keying windows by `ad_id` sends every event of one ad to one subtask. A Super Bowl ad with 5% of
peak impressions is 0.05 x 1.16 M = **58k events/s** on one subtask whose capacity is ~25k/s:
its backlog grows by 33k events/s, backpressure slows the whole job, and every dashboard goes stale.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Key by `ad_id` | One subtask per ad | Simple, exact | Hot ad = hot subtask | Uniform traffic only |
| **Two-phase (local-global) aggregation** | Pre-aggregate per ad in each upstream subtask for ~1 s, then send partial counts by `ad_id` | Hot ad sends ~1 record/s per upstream subtask instead of 58k | Small extra latency; counts must be mergeable | **Default for counts** |
| Salted keys | Key `(ad_id, salt in 0..7)`, then merge the 8 partials | Spreads a known hot key: 58k/8 = 7.3k/s each | Two stages; choose salts per key | Known hot ads (detected by heavy hitters) |
| Bigger machines | Scale up the subtask | No code change | Bounded; doesn't fix 10x | Stopgap |

**Choice:** two-phase aggregation everywhere (counts and sums merge by addition; HLLs by register
max), plus automatic salting for keys that a Space-Saving heavy-hitter sketch
([`probabilistic/heavy_hitters.hpp`](../probabilistic/heavy_hitters.hpp)) flags above 10k/s. Mergeable
partial aggregates are what make skew a non-event; see the hot-key mitigations in
[`partitioning`](../partitioning/).

### 6.4 Dedup and invalid traffic

Two different problems: **duplicates** (the same click delivered twice) and **invalid clicks**
(distinct clicks you should not bill: bots, click farms, accidental double clicks).

| Dedup option | Memory for clicks, 24 h | Error | Verdict |
|---|---|---|---|
| **Exact keyed state** (RocksDB, TTL 24 h, keyed by `click_id`) | 1 billion x 50 bytes = **50 GB** across the job | None | **Clicks** |
| Bloom filter, 0.1% FPR | Each halving of the FPR costs 1.44 bits per item, and 0.1% is about 10 halvings: $1.44 \log_2(1/0.001) \approx 14.4$ bits/item x 1 billion = **1.8 GB** | 0.1% of *new* clicks wrongly dropped once the filter holds 24 h: 1 M clicks, \$500k/day under-billed | Not for money |
| Batch-only dedup | None in the stream | Dashboards overcount until T+1 | Not alone |
| No per-id dedup for impressions | 0 (vs 104 GB per hour of window) | Relies on server-generated events, idempotent producers and checkpoints | **Impressions** |

The Bloom arithmetic is from [`probabilistic/bloom.hpp`](../probabilistic/bloom.hpp): for clicks the
50 GB of exact state is cheaper than 0.1% of revenue. A sketch's error is acceptable only when it
does not land on an invoice.

**Invalid traffic** in two tiers. Real time: rules on rates per user hash, IP prefix and device
(more than N clicks on one ad per minute, impossible click-after-impression times, data-center
IPs, invalid signatures), using Count-Min sketches ([`probabilistic/cms.hpp`](../probabilistic/cms.hpp))
for per-IP/per-device rates without a counter per key: CMS never underestimates, so a rule on it
can only over-flag, which is then confirmed exactly for the few keys flagged. Offline: the batch job
runs heavier models over the full day (sessions, cross-advertiser patterns) and its verdict is
what billing uses. Invalid clicks are counted (`invalid_clicks`) and shown, never silently deleted:
advertisers audit them.

### 6.5 Serving: rollups, top-N and unique users

| Query | Exact or sketch | How |
|---|---|---|
| Clicks, impressions, spend per ad per minute/hour/day | **Exact** | Rollup tables; billing-grade |
| Top 100 ads per 5 minutes | **Exact** | Counts already exist: each subtask keeps a local top-100 of its window results, a final operator merges $100 \times$ parallelism candidates. Nothing is missed: each ad lives on one subtask, so an ad in the global top 100 is in the top 100 of its own subtask |
| Top publisher x ad pairs, top IPs (fraud) | Sketch | Space-Saving / CMS + heap: the key space is too large for exact counters |
| Unique users per ad-day, campaign over any range | **Sketch** | HyperLogLog per ad-day, merged by register max at query time |

**Unique users, sized** ([`probabilistic/hll.hpp`](../probabilistic/hll.hpp)): precision $p = 14$
gives $2^{14} = 16{,}384$ registers of 6 bits, 12 KB dense, and a standard error of
$1.04/\sqrt{16384} = 0.0081$, or 0.81%. The square root is there because the estimate averages all
the registers: averaging $m$ values divides the error by $\sqrt{m}$, so four times the memory halves
it. Per ad-day: 10 M x 12 KB = **120 GB/day** dense, far less with sparse mode for small ads (most
ads reach few users). Per ad-*minute* would be 7.2 billion x 12 KB ≈ 86 TB/day: impossible, so
uniques are only offered at hour and day grain. HLLs merge losslessly (max is idempotent), so a
campaign's 30-day uniques are a merge of 30 x ads sketches, not a scan of raw events; an exact
distinct count over 30 days would scan ~30 billion click rows. Exact uniques for contracts (reach
guarantees) come from the batch job.

**OLAP choice:** Pinot/Druid-style stores ingest from Kafka with upserts, keep time-partitioned
columnar segments sorted by `ad_id`, and pre-aggregate; a 30-day per-ad query reads 30 day-rows
per dimension value: milliseconds.

## 7. Scaling and evolution

| Scale | What breaks | Fix |
|---|---|---|
| **10x impressions** (12 M/s peak, 2.4 GB/s) | Kafka cross-AZ traffic and broker count; stream job size | Pre-aggregate impressions at ad servers (count per ad per second) and ship only counts plus a sampled raw stream; zstd; fetch-from-follower to keep consumer reads in-zone |
| 10x clicks | Dedup state 500 GB | Still fine as keyed RocksDB state over more subtasks |
| New dimension requested retroactively | Rollups don't have it | Backfill from Parquet in batch; that is why raw is kept |
| Multi-region | Region loss; cross-region bandwidth | Track clicks in the nearest region; aggregate regionally; ship minute aggregates (not raw) to a global OLAP; batch billing from replicated Parquet |
| 100x | Single global job and OLAP cluster | Cells per advertiser shard; per-region jobs; global merge of mergeable aggregates |

Regional aggregation works because counts and HLLs merge: the global view is a merge of regional
partials, so no raw event crosses an ocean in the real-time path.

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Kafka unavailable to tracker | Producer errors | Spool to a zone-replicated volume (or a standby cluster), drain later; redirect anyway | None for users; counts late |
| Tracker host dies with a non-empty spool | Pending-clicks SLI, host health | Replicated spool volume re-attached to a new host and drained; with instance-store spools the clicks are lost (~1 in steady state, ~420k during a Kafka outage) | Revenue loss if the spool was not replicated |
| Stream job crash | Checkpoint age, restart count | Restore last checkpoint, rewind offsets, replay | Dashboards stale for minutes; no double count |
| Job down 30 min | Lag alert | Catch-up: backlog = 590k/s x 1,800 s = 1.06 billion events; drain at 2.4 M − 0.59 M = 1.81 M/s → **~10 min** | Freshness SLO missed ~40 min |
| Idle partition stalls watermark | Watermark lag vs wall clock | Idleness timeout | Windows fire late |
| Hung Kafka transaction | LSO stuck | Transaction timeout aborts; job restarts | Aggregates delayed |
| Hot ad | Subtask backpressure | Two-phase aggregation, salting | None if mitigated |
| Bot flood (10x clicks) | Edge rate, invalid-signature ratio | Edge rate limits per IP/prefix ([`reliability/rate_limiters.hpp`](../reliability/rate_limiters.hpp)); invalid flagged, not billed | Advertisers not charged |
| Stream/batch disagree > 0.1% | Reconciler | Batch wins; restate; investigate the job | Dashboard numbers revised |
| Bad job deploy double counts | Reconciler, canary job on a shadow topic | Roll back, replay from offsets with a new `pipeline_version` | Revised numbers |

The recovery arithmetic is the formula in [`stream_processing`](../stream_processing/):
$T \approx T_{\text{detect}} + T_{\text{restart}} + \text{state}/\text{bandwidth} + \lambda (I/2 + T_{\text{down}})/(C - \lambda)$.
Here $\lambda$ = 0.59 M events/s arrive, $C$ = 2.4 M events/s is what the job can process and $I$ =
10 s is the time between checkpoints. After 30 minutes down the last term is
$0.59 \times (5 + 1{,}800) / (2.4 - 0.59) \approx 590$ s, the ~10 minutes in the table. Provisioning
2x peak is what turns a 30-minute outage into a 10-minute catch-up.

## 9. Security, privacy and abuse

- **Forged and replayed clicks:** HMAC-signed impression tokens with expiry; one billable click per
  impression; rotate signing keys with overlap.
- **Click fraud economics:** competitors exhaust budgets and publishers inflate revenue. Real-time
  rules + offline models + refunds of invalid clicks; publisher-level anomaly detection.
- **Privacy:** store salted user hashes, truncated IPs; aggregate before exposing; minimum
  thresholds on group-by results (for example, show a cell only if it counts at least 50 users) so
  small cells can't identify a person; consent signals honored at the ad server. Raw logs have short
  retention except what billing evidence requires.
- **Deletion requests:** aggregates contain no personal data; raw Parquet is rewritten or the
  user's hash key is crypto-shredded.
- **Tenant isolation:** query service enforces advertiser ACLs on every query; no cross-advertiser leaks.

## 10. Observability and SLOs

| SLI | SLO | Alert |
|---|---|---|
| Tracker availability and added latency | 99.99%, p99 < 50 ms | Burn-rate alerts (error rate ÷ allowed error rate) |
| Freshness: minute visible in OLAP after minute end | 99% < 30 s | Watermark lag > 60 s, consumer lag |
| Checkpoint success and duration | 100% success, < 5 s | 3 consecutive failures |
| Stream vs batch difference per advertiser-day | < 0.1% | Any advertiser above |
| Pending (spooled, not yet Kafka-acked) clicks: count, oldest age, and clicks lost with a host | < 1,000 pending, oldest < 60 s; 0 lost | Any loss; pending > 100k (Kafka incident) |
| Invalid-click rate | Baseline per publisher | Sudden change (attack or model bug) |
| Late events to side output | < 0.01% | Above (upstream lag or clock problem) |

Dashboards: events/s in and out per stage, end-to-end latency percentiles, watermark vs wall
clock, state size, top hot keys, reconciliation deltas.

## 11. Cost

Approximate on-demand list prices; use for ratios. Machines are counted for an average month (730 h)
and traffic for 30 days (2,592,000 s); the 1.4% difference does not matter here.

| Item | Arithmetic | Monthly |
|---|---|---|
| Kafka brokers | ~31 TB compressed on disk / 2.4 TB usable per broker = 13 → 15 x ~\$0.80/h x 730 | ~\$8.8k |
| Cross-AZ traffic (compressed bytes) | ~40 MB/s compressed avg; produce 2/3 x 40 + replication 2 x 40 + two consumer groups (stream job, lake sink) 2 x 2/3 x 40 ≈ 160 MB/s x 2,592,000 s ≈ 415 TB x ~\$0.02/GB | **~\$8.3k** |
| Stream job | 96 vCPU = 24 x 4-vCPU at ~\$0.20/h x 730 | ~\$3.5k |
| Object storage | impressions 2.1 TB/day x 90 d + clicks 29 TB/yr x 3 yr ≈ 270 TB x ~\$0.023/GB | ~\$6.2k |
| Daily batch | ~200 vCPU x 2 h x 30 x ~\$0.05/vCPU-h | ~\$0.6k |
| OLAP | ~8 TB of rollups x 2 replicas on 12 nodes x ~\$1.5/h x 730 | ~\$13k |
| **Total** | | **~\$40k/month** |

That is about 0.0003% of \$15 B/month of billings. The surprise line is **cross-AZ traffic**,
about as big as the brokers themselves; note that it is billed on the compressed bytes the
producers send (~3x smaller than the 120 MB/s raw event rate), and that replication is only half
of it: producers write to leaders in other zones and every consumer group reads them again.
Levers: rack-aware consumers that fetch from in-zone followers (removes the ~53 MB/s consumer
share, ≈ \$2.8k), pre-aggregating impressions at the ad servers (10x fewer bytes), zstd, and
tiering Parquet older than 30 days to infrequent-access storage.

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | Count clicks per ad per minute | Separates real-time estimates from billing totals; defines duplicates vs invalid clicks | Frames the counts as invoices: which numbers may be approximate, the reconciliation contract, restatement policy |
| Data & storage | A DB table of counts | Kafka + stream job + OLAP rollups + raw Parquet | Per-event-type dedup strategy from state math; sketches only where they never reach an invoice |
| Scaling | Add partitions and workers | Two-phase aggregation for hot ads; partition math | Regional aggregation of mergeable partials; pre-aggregating impressions to cut bytes 10x |
| Failure handling | Retries | Checkpoints, transactional sink, watermarks, allowed lateness | Recovery-time arithmetic sets provisioning (2x peak); stream/batch reconciliation with versioned restatements |
| Cost / operability | Count servers | Monthly bill | Finds cross-AZ traffic (~20% of the bill, every hop on compressed bytes); error cost (\$500k/day per 0.1%) vs infra cost (\$40k/month) |
| Evolution | Add metrics | Add dimensions | Raw retention as the enabler of retroactive dimensions and fraud re-scoring; one codebase for stream and batch |

**Principal-only insights.**
1. **Server-side timestamps shrink the late-data problem.** The click request *is* the event;
   stamping it at the tracker removes device skew and makes a 10 s watermark nearly complete.
2. **Dedup strategy follows state arithmetic.** 50 GB of exact state for a day of clicks is
   cheaper than a 0.1% Bloom error on revenue; for impressions, 104 GB per hour of window says
   "don't dedupe per id; prevent duplicates structurally".
3. **Exactly-once is three mechanisms plus a backstop:** idempotent producer, checkpointed state
   with a transactional sink, and dedup by business id; then a batch recompute that bills.
4. **Mergeable aggregates are the architecture.** Counts, sums and HLLs merge, so skew, regions
   and time rollups are all the same operation.
5. **Restatements are a product feature.** Advertisers see numbers change; version the pipeline,
   publish `estimated` vs `final`, and explain invalid-click deductions.

## 13. Common mistakes and red flags

- Counting in Redis or a database from the click handler (no replay, double counts on retries).
- Blocking the user's redirect on the pipeline.
- Processing-time windows; trusting device clocks.
- "Kafka exactly-once" without saying how the sink commits.
- Bloom filters or HLLs on billed numbers.
- No raw event retention (no way to recompute, audit or add a dimension).
- Keying by `ad_id` with no answer for a viral ad.
- Deleting invalid clicks instead of counting and reporting them.

## 14. Follow-up questions

1. How do you guarantee an advertiser is never billed twice for one click?
   <details><summary>Answer</summary>

   `click_id = hash(impression_id)` makes duplicates share a key; exact dedup state on it in the
   stream; idempotent producer and checkpointed state with a transactional sink stop replays; the
   billed number comes from a batch that dedupes over the whole day. Any stream/batch difference
   triggers a restatement, and the batch wins.

   </details>
2. A mobile app buffers clicks and sends them hours later. How are they counted?
   <details><summary>Answer</summary>

   If the redirect goes through our tracker, the click is stamped at the tracker and is not late.
   For SDK-reported events, decide a policy: event time is server receive time (simple, fair), or
   device time accepted within a bound. Events beyond the 15-minute allowed lateness go to the side
   output and the batch counts them in their correct day before billing closes.

   </details>
3. Streaming and batch disagree by 0.3% for one advertiser. What do you do?
   <details><summary>Answer</summary>

   Batch wins for billing; restate the OLAP rows with the batch version. Then diagnose: late events
   beyond lateness (side-output volume), a dedup TTL shorter than retries, invalid-traffic verdicts
   that differ between tiers, or a job bug. A per-cause breakdown in the reconciler makes this a
   query, not an investigation.

   </details>
4. One ad gets 50,000 events per second. What breaks and how do you fix it?
   <details><summary>Answer</summary>

   The subtask owning it saturates (~25k/s), backpressure slows the job and everyone's freshness.
   Two-phase aggregation sends per-second partial counts instead of events; salting splits a
   detected hot key across 8 subtasks; heavy-hitter sketches detect it automatically.

   </details>
5. Unique users per campaign over an arbitrary date range?
   <details><summary>Answer</summary>

   HLL per ad per day (p = 14, 12 KB dense, 0.81% standard error), merged by register-wise max over
   the ads and days asked. Merge is lossless and idempotent, so any range costs a few thousand
   sketch merges. Exact reach for contracts comes from the batch job.

   </details>
6. The stream job is down for 30 minutes. What happens?
   <details><summary>Answer</summary>

   Clicks keep landing in Kafka (3-day retention), so nothing is lost. On restart the job restores
   its last checkpoint and replays: 1.06 billion events of backlog drained at 1.81 M/s of spare
   capacity takes about 10 minutes. Dashboards are stale for ~40 minutes; budget pacing must fail
   safe (slow delivery) while blind.

   </details>
7. Why not compute everything in the nightly batch?
   <details><summary>Answer</summary>

   Budget pacing and advertiser dashboards need minutes, and fraud attacks must be stopped while
   happening. Batch alone would overspend budgets for hours. Stream for decisions, batch for money.

   </details>
8. The product wants a new dimension (city) for the last 90 days.
   <details><summary>Answer</summary>

   Rollups don't have it, so backfill from raw Parquet with the batch version of the aggregation and
   add it to the stream job going forward. This is why raw events are retained and why stream and
   batch share aggregation code.

   </details>
9. How does budget pacing use this pipeline without overspending?
   <details><summary>Answer</summary>

   Spend per campaign streams to a pacing service within seconds; ad servers throttle delivery as
   spend approaches the budget. The pipeline is a few seconds behind, so pacing reserves headroom
   (stop at, say, 98%) and the platform absorbs or caps small overdelivery as a business policy.

   </details>
10. How do you handle a user's deletion request?
    <details><summary>Answer</summary>

    Aggregates contain no personal data and stay. Raw events keyed by a salted user hash are
    rewritten in the next compaction of affected Parquet partitions, or the per-user salt is
    deleted (crypto-shredding) so the hash can no longer be linked to the person.

    </details>

### Variants to practice

1. **Advertisers can also buy on CPM, so impressions (50 B/day) become billed events, counted only when viewable.**

   <details><summary>What changes</summary>

   Impressions were the events where approximation was allowed: no per-id dedup (6.4), and section
   7's main lever pre-aggregates them at the ad servers. Both flip, because a duplicate impression
   is now money. Exact keyed dedup costs 104 GB of state per hour of window, so keep it over a short
   window (producer and beacon retries arrive within minutes) and make the daily batch the exact
   dedup over all 50 billion ids. Viewability needs a client beacon (the industry standard is 50% of
   pixels on screen for 1 s), so billing becomes a stream-stream join of the served impression with
   an untrusted, late, forgeable client event on `impression_id`, the shape of Google's Photon, with
   join state held for the beacon's allowed lateness ([`stream_processing`](../stream_processing/)).
   The pipeline you sized as "large but approximate" (1.16 M events/s peak) now carries the
   correctness requirements you designed for 23k clicks/s.

   </details>

2. **Billing moves to cost per acquisition: advertisers pay per purchase attributed to a click within the previous 7 days.**

   <details><summary>What changes</summary>

   Attribution, out of scope in section 1, becomes the billing path: a keyed join of conversions
   (server-to-server postbacks carrying the `click_id` the redirect appended) against clicks, with
   last-click selection. Join state for 7 days of clicks is $7 \times 10^9$ clicks × ~100 bytes ≈
   700 GB of RocksDB state, 14x the 50 GB of today's dedup, and the day can no longer close at T+1,
   so billing closes by conversion date or restates up to T+7. The trust model flips too: the
   advertiser now reports the billed event and gains by under-reporting it, so conversions are
   deduplicated on the advertiser's order id and audited against pixel-side signals. Invalid-click
   filtering keeps its role, because a bot click that later "converts" is attribution fraud
   ([`stream_processing`](../stream_processing/), [`api_design`](../api_design/)).

   </details>

3. **Advertisers require that the numbers on the dashboard are the numbers they pay: no T+1 restatements.**

   <details><summary>What changes</summary>

   The design's core split, streaming for freshness and batch for billing with versioned
   restatements (6.1), is now forbidden. The streaming path becomes the billing truth: late events
   after the 15-minute allowed lateness may no longer go to a side output that only the batch sees,
   so day rows accept upserts until a published close, and dashboards show minutes as `open` until
   then. The offline invalid-traffic model can no longer rewrite yesterday; its findings become
   append-only credit notes on the next invoice, the reversing-journal discipline of the
   [`payment system`](17-payment-system.md). The batch job and reconciler survive as an auditor: a
   stream/batch difference above 0.1% is now an incident against an issued number, not a silent
   restatement, so canary jobs and checkpoint correctness carry the money
   ([`stream_processing`](../stream_processing/)).

   </details>

4. **EU users' raw events may never leave the EU, but a US advertiser still wants one global dashboard and one invoice.**

   <details><summary>What changes</summary>

   Section 7 already aggregates regionally, but it bills from replicated raw Parquet in one place;
   that flips to a billing batch per jurisdiction whose totals (counts and spend, which merge by
   addition) are the only thing that crosses. Dedup must be homed: a click routed to a US tracker
   for an impression served in the EU is deduplicated in the impression's region, so the signed
   token carries its home region and the tracker forwards the event there. Uniques are the trap:
   HLLs merge by register max across regions, but sketches built from user hashes leak whether a
   given user is in the set (Desfontaines et al., PETS 2019), so treat cross-border sketches as
   personal data or ship only thresholded counts ([`probabilistic`](../probabilistic/),
   [`security`](../security/)). The global OLAP holds aggregates only, with the minimum-cell
   thresholds of section 9 applied before export.

   </details>

## 15. Real-world references

- **Google Photon:** Ananthanarayanan et al., *Photon: Fault-tolerant and Scalable Joining of
  Continuous Data Streams*, SIGMOD 2013: joins search queries with ad clicks in real time across
  data centers, with exactly-once semantics via a Paxos-replicated registry of event ids.
- **Google Mesa:** Gupta et al., *Mesa: Geo-Replicated, Near Real-Time, Scalable Data Warehousing*,
  VLDB 2014: the store for Google's advertising metrics, with atomic versioned batch updates.
- **Google MillWheel and Dataflow:** Akidau et al., *MillWheel*, VLDB 2013, and *The Dataflow
  Model*, VLDB 2015: event time, watermarks, triggers and exactly-once state.
- **Druid:** Yang et al., *Druid: A Real-time Analytical Data Store*, SIGMOD 2014, built at
  Metamarkets for ad-tech analytics.
- **Pinot:** Im et al., *Pinot: Realtime OLAP for 530 Million Users*, SIGMOD 2018 (LinkedIn).
- **Uber:** *Real-Time Exactly-Once Ad Event Processing with Apache Flink, Kafka, and Pinot*, Uber
  engineering blog, 2021: Flink checkpoints with Kafka transactions, dedup by record id, Pinot
  upserts for ad events.
- **Segment:** *Delivering billions of messages exactly once*, Segment blog, 2017: dedup by message
  id in RocksDB on top of at-least-once Kafka.
- **Flink:** Carbone et al., *Lightweight Asynchronous Snapshots for Distributed Dataflows*, 2015
  (aligned barriers, the mechanism of [`stream_processing/checkpoint.hpp`](../stream_processing/checkpoint.hpp)).
- **HyperLogLog++:** Heule, Nunkesser and Hall, *HyperLogLog in Practice*, EDBT 2013 (Google).
- **Invalid traffic:** major ad platforms document that clicks they classify as invalid are filtered
  and not charged (for example Google Ads' help pages on invalid traffic).

Related designs: [`16-metrics-monitoring.md`](16-metrics-monitoring.md) (rollups and sketches),
[`15-distributed-message-queue.md`](15-distributed-message-queue.md) (the log underneath),
[`08-typeahead.md`](08-typeahead.md) (streaming top-K), [`17-payment-system.md`](17-payment-system.md)
(reconciliation as the backstop).
