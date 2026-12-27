# Design a recommendation system (YouTube/TikTok/Netflix-style)

> **Asked at:** Google (YouTube), Meta (Reels, Feed, Explore), TikTok/ByteDance, Netflix, Amazon, Pinterest, Spotify, LinkedIn, Snap, X/Twitter · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`search_geo`](../search_geo/), [`caching`](../caching/), [`stream_processing`](../stream_processing/), [`messaging`](../messaging/), [`probabilistic`](../probabilistic/), [`observability`](../observability/), [`partitioning`](../partitioning/), [`reliability`](../reliability/), [`estimation`](../estimation/)
> **Prerequisite reading:** [`search_geo`](../search_geo/) section 8 (multi-stage ranking, two-tower retrieval, HNSW and IVF-PQ) and its ANN code; [`stream_processing`](../stream_processing/) sections 7–10 and 13 (event time, windows, watermarks, streaming joins); the Bloom filter of [`probabilistic`](../probabilistic/); [`observability` section 16](../observability/README.md#16-experiments-measuring-the-effect-of-a-change) (A/B statistics); the companion ML repo's [rag module](https://github.com/aman1117/ml/tree/main/rag) sections 6 and 8 (contrastive two-tower training with in-batch negatives, vector indexes) and [evals module](https://github.com/aman1117/ml/tree/main/evals) sections 6–7 and 15 (error bars, paired tests, offline vs online)

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

Every candidate draws "retrieval → ranking → re-ranking". What separates levels is everything
around the model: a funnel sized from a latency budget and a GPU bill, a feature store that gives
training exactly the values serving saw, impression logs that *are* tomorrow's training data, an
exploration budget that keeps the system from learning only about what it already shows, and an
evaluation story that survives the fact that the system changes its own data. The model is one
box; the interview is about the loop.

---

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants |
|---|---|---|
| 0–5 | Clarify: surface (short-video feed vs home page vs "up next"), objective, catalog size and churn, real-time needs | You ask what is being optimized before drawing boxes |
| 5–12 | Estimates: QPS, impressions and events/s, candidates per stage, GPU count, feature bytes per request | The funnel shape comes out of the numbers |
| 12–17 | API (feed, events with impression ids), data model (features, logs, embeddings) | Impression ids that tie served features to later labels |
| 17–25 | High-level design: serving funnel + event/training loop + index build | Two loops: online serving and offline learning |
| 25–40 | Deep dives: candidate generation, ranking funnel and latency, feature store and skew, labels and feedback loops, cold start | Trade-offs with arithmetic; training-serving consistency |
| 40–45 | Failures, A/B evaluation, cost, what not to build | Fallbacks, guardrails, the cost lever |

---

## 1. Clarify the problem

| Question | Why it matters |
|---|---|
| Which surface: a full-screen short-video feed, a home page of rows, or "up next"? | Short video gives one strong implicit label per item (watch, skip) and needs per-swipe freshness; a home page needs row construction |
| What is the objective? Watch time, sessions, retention, satisfaction surveys? | The ranker predicts several things; the *combination* is a product decision you must expose, not hide |
| Catalog size and churn? | 10⁴ titles (Netflix-like) can be scored exhaustively; 10⁸–10⁹ user-generated items need ANN retrieval and cold start for millions of new items a day |
| How fast must a user's actions change recommendations? | Next request (seconds) forces streaming features; next day allows batch |
| Policy constraints: minors, borderline content, regional rules, a non-personalized option? | Hard filters and re-ranking rules live outside the model |

**Functional requirements**

1. `GET` a page of recommended items for a user and surface, with infinite scroll.
2. Log impressions and engagement (watch progress, like, share, skip, "not interested").
3. New items become recommendable within ~15 minutes of upload; a user's actions influence the
   next page within seconds.
4. Never re-show recently seen items; honour blocks, "not interested", and policy filters.
5. Every model change ships behind an A/B test with guardrails.

**Non-functional requirements**

| Property | Target | Why |
|---|---|---|
| Latency | p99 < 200 ms server-side per page | The next swipe must already be there; clients prefetch one page |
| Availability | 99.95%, with degraded (non-personalized) fallback | An empty feed is worse than a generic one |
| Feature freshness | Real-time features < 10 s behind events; batch features < 24 h | Session interests decay in minutes |
| Training-serving consistency | Logged features at serving equal the training features for > 99.9% of rows | Skew silently destroys model quality |
| Label completeness | > 99% of impressions joined to their engagement within the label window | Missing labels look like negatives |

**Out of scope (say it):** video upload, transcoding and CDN ([`10-video-streaming.md`](10-video-streaming.md)),
model architecture research, the ads auction (ads are slots the re-ranker fills), search
([`22-search-engine.md`](22-search-engine.md)).

---

## 2. Back-of-the-envelope estimates

**Assumptions (state them, they are the knobs):** 500M DAU, 15 feed requests per user per day,
10 items per request, peak/average = 3, 1B items in the catalog of which 100M are *eligible*
(recent, passed policy, not deleted), 20M new uploads per day.

**Requests and events**

```math
\frac{500\text{M} \times 15}{86{,}400\ \text{s}} = \frac{7.5\times10^{9}}{86{,}400} \approx 86.8\text{k req/s avg};\quad \times 3 \approx 260\text{k req/s peak}
```

- Impressions: 7.5 × 10⁹ × 10 = **75B/day** = 868k/s average, **2.6M/s peak**.
- Engagement events (watch progress, completion, skip, like, share): about one per impression,
  so another 75B/day = 868k/s average, **2.6M/s peak**. Impression rows plus engagement events
  are **150B log records/day** = 1.74M/s average, **5.2M/s peak** (count impressions once: the
  5.2M/s already includes them).
- Log: 150B records × 150 B = 22.5 TB/day raw, ~4.5 TB/day in compressed columnar form,
  **~1.6 PB/year** (the 2 KB feature snapshots are separate, below).
- New items: 20M ÷ 86,400 = **231 uploads/s**, each needing an embedding and an index insert.

**The funnel (candidates scored per request):** ~5,000 retrieved → light ranker keeps 500 →
heavy ranker scores 500 → re-ranker picks 10 (plus 20 cached for the next page). Two units that
look alike: a **FLOP** is one addition or multiplication, an amount of work; **FLOP/s** is a
speed. Work per second ÷ speed of one machine = number of machines.

| Stage | Items/s at peak | Cost per item (assumed) | Compute at peak | Hardware |
|---|---|---|---|---|
| ANN retrieval | 520k queries/s (2 embeddings per request) | HNSW with `ef_search` ≥ 1,500 (k = 1,500): ~10⁵ distance computations, ~2 ms per query per core | ~1,040 cores | ~55 boxes of 32 cores at 60%, each holding the full index |
| Light ranker | 260k × 5,000 = 1.3 × 10⁹ | small MLP, 0.1 MFLOP | 1.3 × 10¹⁴ FLOP/s = 130 TFLOP/s | ~220 CPU boxes at 1 TFLOP/s effective, 60% target |
| Heavy ranker | 260k × 500 = 1.3 × 10⁸ | 0.2 GFLOP after sharing the user-side work | 2.6 × 10¹⁶ FLOP/s = 26 PFLOP/s | 130 GPUs at 200 TFLOP/s effective; **~220** at 60% target |

Why not exact search: over 100M 64-dimensional embeddings it is 10⁸ × 64 × 2 = 12.8 GFLOP per
query (one dot product of 64 numbers is 64 multiplications and 64 additions); × 520k queries/s =
6.7 PFLOP/s of batched matrix multiplication. At 200 TFLOP/s that is 33 GPUs running flat out, or
~56 at the same 60% target as the table, plus a
top-1,500 selection over 10⁸ scores per query (5 × 10¹³ scores/s to scan), which is where GPU
brute force actually struggles. At this size exact search is a real option (and it is the
recall ground truth), but it grows with corpus × QPS: at 10x both it is 100x, while HNSW's cost
per query grows roughly logarithmically with the corpus.

**ANN index size:** 100M × 64 dims × 4 B = 25.6 GB of vectors; HNSW with $M = 16$ keeps up to
$2M = 32$ neighbour ids (4 B each) per node at layer 0 = 12.8 GB; ~40 GB per replica. It fits in
one machine's RAM, so you replicate the whole index for throughput instead of sharding it.

**Feature bytes per request**

- User features: profile + last 500 interactions × ~32 B ≈ **20 KB** per request; 260k/s × 20 KB
  = **5.2 GB/s** from the online store. Store size: 500M × 20 KB = 10 TB, 20 TB with 2 replicas:
  SSD-backed key-value with a RAM cache, not pure RAM.
- Item features for the heavy ranker: 500 × ~1 KB = 500 KB per request, 260k/s × 500 KB =
  **130 GB/s** if fetched remotely. Item features are shared by all users and Zipf-distributed:
  an in-process cache of the top 1M items (1 GB per server) absorbs most lookups; the long tail
  comes from a 100 GB sharded item-feature cache ([`caching`](../caching/) section 11).

**Training data and the feature snapshot:** logging the ~2 KB feature snapshot for every
impression is 2.6M/s × 2 KB = **5.2 GB/s at peak** (1.74 GB/s average, 150 TB/day). Pushed
through Kafka into a streaming label join it becomes a major system of its own: the 10-minute join
window holds 2.6M/s × 600 s × 2 KB ≈ **3.1 TB of state** at peak (Little's law: what is inside =
arrival rate × time each one stays; 10 visitors a minute who stay 5 minutes means 50 in the shop).
With replication factor 3 across three zones each byte crosses a zone ~3.3 times: producer to
leader 2/3 of the time (the leader is in the producer's own zone one time in three), two follower
copies, and one consumer group, again 2/3. So 4.6 PB/month × 3.3 × \$0.02/GB ≈ **\$300k/month of
cross-AZ transfer**, on top of several times the broker fleet. So snapshots go to a **TTL'd
feature-log store keyed by `impression_id`** (section 6.4): each orchestrator writes them in its
own zone to object-storage files partitioned by hour and `user_id` bucket (no inter-zone charge),
TTL 3 days = 450 TB ≈ \$9k/month at \$0.02/GB-month; Kafka carries only the 150 B impression
row. Training keeps all positives (~10% of impressions, 7.5B) and 10% of negatives (6.75B):
14.25B rows × 2 KB = **28.5 TB/day**, 855 TB for 30 days of training history.

**So what**

1. **The funnel is a cost curve.** The heavy ranker costs 2,000x more per item than the light one
   (0.2 GFLOP vs 0.1 MFLOP) but sees only 10x fewer items, so it needs 200x the compute: its 500
   is the number that sets the GPU bill (section 11).
2. **Feature fetch, not model FLOPs, is the latency risk**: 130 GB/s of item features forces an
   in-process cache, and user features are one 20 KB read that must not miss its 10 ms budget.
3. **ANN vs exact is a cost and growth decision**: ~55 CPU boxes (\$27.5k/month) at ~95% recall
   against ~56 GPUs (\~\$102k/month, 3.7x more), both at 60% load and on the same
   3-year-commitment price basis (section 11), plus top-k selection that scales with corpus × QPS.
   The HNSW index fits in RAM: replicate, do not shard, until the corpus grows ~10x (variant 4).
4. **The log streams (5.2M records/s) are the system's training data**: impression logging is on
   the critical path of model quality, not an analytics afterthought, and its bulky part (the
   2 KB snapshots, 13x the 150 B rows) must bypass the streaming path.

---

## 3. API design

**Get a page**

```http
GET /v1/recs?surface=for_you&count=10&cursor=eyJzIjoicnNfNDQiLCJwIjoxfQ.sig
Authorization: Bearer <token>
X-Client-Context: {"device":"android","network":"wifi","tz":"Asia/Kolkata","app":"9.12.0"}
```

```json
200 OK
{
  "request_id": "rq_01JD4S8Q",
  "items": [
    { "item_id": "v_88213", "position": 0,
      "rec_token": "imp_7Kq2.v_88213.0.sig",
      "source": "two_tower", "media": { "manifest": "https://cdn.example.com/v/88213/m.mpd" } }
  ],
  "next_cursor": "eyJzIjoicnNfNDQiLCJwIjoyfQ.sig"
}
```

- `rec_token` is a signed **impression id** (request, item, position). Every later event carries
  it, so the label pipeline joins events to the exact features and model version that served the
  item. Without it you cannot attribute a like to an impression.
- The cursor references a **ranked session** (the 20 items already ranked for the next pages,
  TTL 10 min), so page 2 costs a cache read, not a full funnel run.

**Log events** (batched, at-least-once, idempotent by `event_id`):

```http
POST /v1/events
{ "events": [
  { "event_id": "e_5f1c", "rec_token": "imp_7Kq2.v_88213.0.sig", "type": "viewable_impression", "client_ts": 1795011100123 },
  { "event_id": "e_5f1d", "rec_token": "imp_7Kq2.v_88213.0.sig", "type": "watch", "watch_ms": 18400, "duration_ms": 21000, "client_ts": 1795011118600 },
  { "event_id": "e_5f1e", "rec_token": "imp_7Kq2.v_88213.0.sig", "type": "not_interested", "client_ts": 1795011119000 } ] }
```

A **served** impression (logged by the server) and a **viewable** impression (the client saw ≥
50% of the item for ≥ 1 s) are different events; train on viewable ones, or the model learns
that items at position 9 are hated when they were simply never seen.

**Internal RPCs** (gRPC, with deadlines): `Retrieve(user_ctx, quotas) → candidates[]`,
`Score(user_ctx, items[], model_version) → scores[]`,
`GetOnlineFeatures(entity_ids[], feature_view@version) → rows[]`. Rate limits: per-user on
`/v1/events` (bots inflate engagement) and per-client on `/v1/recs`; 429 with `Retry-After`.

---

## 4. Data model and storage choice

```text
items           (sharded SQL or wide-column)  item_id PK, creator_id, created_at, lang, duration_ms,
                                               status, policy_labels, region_rules
item_features   (KV, cache + store)            item_id -> {ctr_1h, ctr_1d, watch_ratio_7d, ... , v}
user_features   (SSD-backed KV)                user_id -> {profile, aggregates, last_500 [(item, action, ts)]}
realtime_feats  (in-memory KV, from streams)   user_id -> session vector, last 20 actions; item_id -> 5-min counters
embeddings      (ANN index, versioned)         index_v7: item_id -> 64-d float32, HNSW graph
co_visitation   (KV, batch + stream)           item_id -> top 100 [(item_id, score)]
seen_filter     (KV)                           user_id -> 2 rotating 15-day Bloom filters (current, previous), 0.5% FPR each, sized by activity tier
impressions     (Kafka -> lakehouse)           impression_id, request_id, user_id, item_id, position,
                                               source, model_version, experiment_ids, propensity, ts  (~150 B)
feature_log     (object storage, TTL 3 days)   impression_id -> feature_snapshot (~2 KB), files by (hour, user bucket)
events          (Kafka -> lakehouse)           event_id, impression_id, user_id, item_id, type, value, client_ts, server_ts
offline_features(lakehouse, as-of history)     (entity_id, feature_view, event_ts, value)  for point-in-time joins
training_examples (lakehouse, by date/hour)    impression_id, features, labels{watch, like, share, skip}, sample_weight
```

| Access pattern | Peak rate | Key | Store |
|---|---|---|---|
| User features + history | 260k/s | `user_id` | SSD-backed KV (Cassandra/ScyllaDB/Aerospike-class) + RAM cache, ~5 ms p99 |
| Item features | 1.3 × 10⁸ lookups/s | `item_id` | In-process L1 (top 1M items) → sharded item cache |
| ANN query | 520k/s | user embedding | Replicated in-memory HNSW |
| Seen check | 260k/s × 5,000 probes in memory | `user_id` | Both Bloom filters fetched once per request (6.2 KB average, 62 KB at p99) |
| Seen update | 260k/s × ~10 items × 8 bit positions | `user_id` | Server-side bit OR on the current filter (Redis `SETBIT`/`BF.MADD`-style), never a blob rewrite |
| Append impression rows | 2.6M/s × 150 B | `user_id` partition | Kafka |
| Append engagement events | 2.6M/s × 150 B | `user_id` partition | Kafka |
| Write feature snapshots | 2.6M/s × 2 KB = 5.2 GB/s | `(hour, user bucket)` files, `impression_id` inside | Object storage written from the orchestrator's own zone (no inter-zone charge), TTL 3 days |
| Training read | Hourly partitions | `(date, hour)` | Parquet/Iceberg-style lakehouse |

**Why these choices.** User features are 10 TB read once per request by key: a disk-backed KV
with p99 of a few ms is 10x cheaper than RAM. Item features are tiny (100 GB) and extremely hot:
RAM and in-process. Logs are partitioned by `user_id` so a user's impressions and events land in
the same partition, which makes the label join local and keeps a user's events ordered
([`messaging`](../messaging/) section 5). The **seen filter** is a Bloom filter
([`probabilistic`](../probabilistic/) section 3), and it must be sized for the **heavy tail, not
the average user**. For $n$ items and a false-positive rate (FPR) $p$, a filter needs
$m = -n \ln p / (\ln 2)^2$ bits and $k = (m/n) \ln 2$ hashes, where $\ln$ is the natural logarithm
([`probabilistic`](../probabilistic/) section 3 derives both). Ten items at 1% need 10 × 4.6 / 0.48 = 96
bits and 7 hashes. An average user sees ~150 items/day, 4,500 in 30 days; one 30-day filter at 1%
would need $4{,}500 \times 4.6 / 0.48 \approx 43{,}000$ bits = 5.3 KB with 7 hashes. A p99 user
scrolling ~4 hours a day sees ~1,500 items/day, 45,000 in 30 days. In that same 5.3 KB filter a bit
is still 0 with probability $e^{-7 \cdot 45{,}000 / 43{,}000} \approx 0.0007$, and a false positive
needs all 7 checked bits to be 1: $(1 - 0.0007)^7 \approx 0.995$. So 99.5% of unseen items look seen,
5,000 candidates shrink to ~25 and the most engaged users get an empty
feed. So size per **activity tier** (recomputed weekly; $m$ is linear in $n$). Entries must also
**age out**, and a Bloom filter cannot delete, so each user has **two rotating 15-day filters**:
inserts go to the current one, a lookup checks both, and every 15 days the previous one is
dropped and an empty one starts, so the last 15–30 days are always covered. A lookup is a false
positive if either filter says yes, so for small rates the FPRs add ($1 - (1-p)^2 = 2p - p^2 \approx 2p$)
and each filter is built for 0.5%: an
average user puts 15 × 150 = 2,250 items in one,
$m = 2{,}250 \times \ln 200 / (\ln 2)^2 \approx 2{,}250 \times 5.3 / 0.48 \approx 24{,}800$ bits ≈ 3.1 KB
with 8 hashes, **6.2 KB per user** for the
pair; a p99 user puts 22,500 in one, 31 KB each, **62 KB at p99**. (Inside a period, a
**scalable Bloom filter** that adds a slice with a tighter FPR whenever the current one reaches
its design count avoids mis-tiering a user whose activity jumps; see
[`probabilistic`](../probabilistic/) section 4, `ScalableBloomFilter`; its total FPR stays below $p$
because the slices get $p/2$, $p/4$, $p/8$, …: each one takes half of what is left, a geometric
series.) If heavy users are ~10% of requests, the fetch
is 260k/s × (0.9 × 6.2 + 0.1 × 62) KB = 260k/s × 11.8 KB ≈ **3.1 GB/s**, so co-locate it with the
user-feature row. The error direction is the right one: a
false positive hides an unseen item (harmless while the rate stays near 1%), a false negative
would re-show a seen one (never happens).

---

## 5. High-level design

```mermaid
flowchart LR
    C["Client app"] --> GW["API gateway<br/>auth, rate limits"]
    GW --> ORC["Rec orchestrator<br/>stateless, deadlines"]
    ORC --> FS[("Online feature store<br/>user, item, real-time")]
    ORC --> CG["Candidate sources<br/>two-tower ANN, item-to-item,<br/>follows, trending, fresh, explore"]
    CG --> ANN[("ANN index<br/>item embeddings vN")]
    ORC --> FLT["Filters<br/>seen Bloom, policy, blocks"]
    ORC --> LR["Light ranker<br/>CPU, 5,000 to 500"]
    ORC --> HR["Heavy ranker<br/>GPU, multi-task, 500"]
    ORC --> RR["Re-ranker<br/>diversity, freshness,<br/>policy, ad slots"]
    ORC -->|"impression rows"| K["Kafka<br/>impressions, events"]
    ORC -->|"feature snapshots"| FL[("Feature log<br/>by impression_id, TTL 3 days")]
    C -->|"engagement events"| EC["Event collector"]
    EC --> K
    K --> SJ["Stream jobs<br/>counters, session features"]
    SJ --> FS
    K --> LJ["Label join<br/>windowed by impression_id"]
    FL --> LJ
    LJ --> LH[("Lakehouse<br/>training examples")]
    LH --> TR["Training<br/>towers, rankers"]
    TR --> REG["Model registry<br/>canary, A/B"]
    REG --> HR
    REG --> IDX["Index builder<br/>item tower embeddings"]
    UP["Item ingest<br/>uploads, metadata"] --> IDX
    IDX --> ANN
```

Three loops share this picture:

- **Serving (milliseconds):** orchestrator → features → candidate sources → filters → light
  ranker → heavy ranker → re-ranker → response, logging one 150 B impression row per item (model
  version, experiment assignments, propensity) to Kafka and its 2 KB feature snapshot to the feature log.
- **Real-time learning (seconds):** events → Kafka → stream jobs that update item counters
  (impressions, completions in 5-minute windows) and the user's session features
  ([`stream_processing`](../stream_processing/)), read by the very next request.
- **Model learning (hours):** the label join attaches labels to impression ids and joins them to the
  snapshots in the feature log, producing training examples; trainers update the
  ranker (hourly incremental) and towers (daily); the registry canaries new versions; the index
  builder re-embeds items with the new item tower and builds a new index version.

**Critical path: one page**

```mermaid
sequenceDiagram
    participant C as Client
    participant O as Orchestrator
    participant F as Feature store
    participant R as Candidate sources
    participant L as Light ranker
    participant H as Heavy ranker
    participant X as Re-ranker
    participant K as Impression log
    C->>O: GET recs, surface for_you, count 10
    O->>F: user features, last 500 actions, session vector
    F-->>O: about 20 KB in 5 ms
    O->>O: user tower forward pass, 2 query embeddings
    par fan out with a 30 ms deadline
        O->>R: ANN top 1,500 per embedding
    and
        O->>R: item-to-item from the last 20 items
    and
        O->>R: follows, trending, fresh, explore quota
    end
    R-->>O: about 5,000 unique candidates
    O->>O: drop seen via Bloom, policy, blocks
    O->>L: score 5,000 with cached item features
    L-->>O: top 500
    O->>H: user context once plus 500 items
    H-->>O: P watch, E watch time, P like, P share, P skip
    O->>X: value score, diversity, freshness, policy
    X-->>O: 10 items now, 20 cached for next page
    O->>K: impression rows with model version, snapshots to the feature log
    O-)F: set seen bits for the 10 served items (async)
    O-->>C: 10 items with signed rec tokens
```

**Latency budget (p99 200 ms):** user features 10 ms · user tower 5 ms · candidate fan-out 30 ms
(deadline; a late source is dropped, not waited for) · filters 5 ms · light ranker 20 ms · item
features + heavy ranker 60 ms · re-rank 10 ms · logging (asynchronous) 0 ms · serialization and
network 20 ms · ~40 ms slack for fan-out tails ([`estimation`](../estimation/) section 9: the
p99 of the slowest of ten sources is far worse than the p99 of one). These are budgets enforced
by deadlines: measured p99s do not add up
([`33-vector-search-rag.md`](33-vector-search-rag.md) section 10 shows why).

**Critical path: turning an impression into a training example**

```mermaid
sequenceDiagram
    participant O as Orchestrator
    participant C as Client
    participant K as Kafka
    participant FL as Feature log
    participant J as Label join job
    participant L as Lakehouse
    participant T as Trainer
    O->>K: impression row imp_9 at t0, 150 B
    O->>FL: feature snapshot of imp_9, 2 KB, TTL 3 days
    C->>K: viewable impression imp_9 at t0 plus 1 s
    C->>K: watch 18 of 21 s and a like for imp_9
    K->>J: both streams, partitioned by user_id
    J->>J: keyed state of 150 B rows until watermark passes t0 plus 10 min
    J->>FL: hourly batch join of labelled ids to snapshots, sample negatives
    J->>L: example imp_9 with features at t0 and labels
    Note over J,L: events later than the window go to a side output and a correction table
    T->>L: read the closed hourly partition
    T->>T: train incrementally, evaluate on the next hour, register if better
```

---

## 6. Deep dives

### 6.1 Candidate generation: two-tower + ANN, collaborative filtering and heuristics

No single source finds everything: embeddings find "similar taste", co-visitation finds "people
who watched this watched that", follows find what the user explicitly asked for, and heuristics
find what is new or trending before any model knows about it.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Two-tower + ANN | User tower (history, context) and item tower (ID + content features) trained so engaged pairs have a high dot product; ANN over item vectors | Personalized, covers the long tail, one model for the whole corpus | Towers interact only through a dot product (less precise); index must match the tower version | The main personalized source |
| Item-to-item CF (co-visitation) | Count pairs of items engaged by the same user within a session; keep top 100 neighbours per item; expand the user's last 20 items | Strong, explainable, cheap at serving (KV lookups) | Needs interactions (fails for new items); popularity bias | "More like what you just watched" |
| Matrix factorization | Learn user and item vectors from the interaction matrix | Classic, simple | No context or content features; user vectors stale for new behaviour | Smaller catalogs, baseline |
| Graph sources | Follows, subscriptions, random walks on the user–item graph (Pixie-style) | Captures explicit intent and communities | Graph infra | Social products |
| Heuristics | Trending in region, fresh uploads, editorial, exploration pool | Covers cold items, events, policy needs | Not personalized | Always, with small quotas |

**Choice:** union of sources with **quotas** (e.g. two-tower 3,000, item-to-item 1,000, follows
500, trending/fresh 300, exploration 200), deduplicated. Quotas are the contract between the
teams that own sources and the ranking team; a new source earns quota by showing, in an A/B test,
that the ranker picks its items and engagement rises.

**Training the towers.** In-batch sampled softmax: for a batch of $B$ (user, engaged item) pairs,
every other item in the batch is a negative (the InfoNCE loss of the ML repo's
[rag module](https://github.com/aman1117/ml/tree/main/rag) section 6). The score of a pair is the
dot product $\langle \mathbf{u}, \mathbf{v}_i \rangle$ of the two vectors, and softmax turns scores
into probabilities: $e^{s_i} / \sum_j e^{s_j}$. Popular items appear in
more batches, so they are over-penalized as negatives: an item twice as popular is counted twice as
often in that sum. Dividing its $e^{s}$ by its sampling probability $Q(i)$ undoes this, and since
$e^{s} / Q = e^{s - \log Q}$ the correction is one subtraction (Yi et al., RecSys 2019):

```math
s^{c}(u, i) = \langle \mathbf{u}, \mathbf{v}_i \rangle - \log Q(i)
```

$Q(i)$ is estimated in a streaming fashion from how often item $i$ appears in batches
(the Count-Min idea of [`probabilistic`](../probabilistic/) section 6 works).

**The index.** HNSW over 100M items at 40 GB per replica, `ef_search` tuned for recall@1,500 ≥
0.95 against brute force on a sample of queries (measured, exactly as the checks in
[`search_geo`](../search_geo/) compare ANN to exact search). Three traps:

- **Version lockstep.** The user tower v7 and the item vectors in the index must come from the
  same training run; a v8 user embedding against a v7 index returns noise. Build `index_v8`
  beside `index_v7`, route each request's user tower and index by the same version, flip an alias.
- **Fresh items.** 231 uploads/s are inserted into the live HNSW (it supports incremental
  inserts); deletes are tombstones filtered at query time, and the index is rebuilt daily to
  remove them and restore graph quality.
- **Filters after ANN.** "Allowed in this region, not age-restricted" applied after retrieving
  1,500 can leave 200. Partition the index by large filter values (region) and filter during
  traversal for small ones ([`search_geo`](../search_geo/) section 8).

### 6.2 Multi-stage ranking, re-ranking and the latency budget

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| One stage | Score every candidate with one model | Simple, consistent | Either a weak model or 10x the GPUs | Catalogs ≤ 10⁴ |
| Two stages | Retrieval, then one ranker on ~1,000 | Fewer moving parts | Heavy model on 1,000 items: 2x the GPU bill; or a weak model | Medium scale |
| **Three stages** | Retrieval 5,000 → light ranker 500 → heavy ranker | Spends heavy compute where it matters | Stages can disagree (the light ranker prunes items the heavy one would love) | **Default at this scale** |
| Cascade with early exit | Stop scoring once confident | Saves compute | Hard to calibrate and debug | Later optimization |

**The heavy ranker** is multi-task: one network with shared layers predicting several
probabilities ($P$) and one average ($E$): $P(\text{watch more than half})$,
$E[\text{watch time}]$, $P(\text{like})$, $P(\text{share})$, $P(\text{skip})$,
$P(\text{not interested})$ (MMoE-style experts let tasks share without fighting, as in YouTube's
2019 "watch next" ranker). The final value is a weighted combination:

```math
\text{value}(u,i) = w_1 \, E[\text{watch}] + w_2 \, P(\text{like}) + w_3 \, P(\text{share}) - w_4 \, P(\text{not interested})
```

The weights are a **product decision tuned by A/B tests**, not learned, and they only make sense
if each head is **calibrated** (predicted 10% means 10%). Negative downsampling breaks
calibration: trained with negatives kept at rate $r = 0.1$, a predicted $p'$ must be corrected to
$p = p' / (p' + (1 - p')/r)$ (He et al., ADKDD 2014). Example: 100 clicks in 10,000 views is 1%.
Keep the clicks and a tenth of the other 9,900: now 100 of 1,090 rows are clicks, the model learns
9.2%, and the formula gives back 0.092 / (0.092 + 0.908 / 0.1) = 1%: each kept negative stands for
$1/r$ real ones. Monitor calibration per head in production.

**Sharing the user-side compute.** The heavy ranker encodes the user's 500-item history once per
request (the expensive sequence part), then scores 500 items against it. Batching 500 items with
one user context is what makes 0.2 GFLOP per item affordable; scoring them as 500 independent
requests would repeat the history encoding 500 times.

**Light ranker vs heavy ranker disagreement.** Train the light ranker to imitate the heavy
ranker's ordering (distillation on logged heavy-ranker scores), and measure the stage's recall:
on a 0.1% sample of requests, run the heavy ranker on all 5,000 and check how many of its top 10
survived the light ranker (target > 95%).

**Re-ranking** is a greedy pass over the top ~100 with a sliding window:

- **Diversity:** no two adjacent items from the same creator; ≤ 3 per page from one topic
  cluster; an MMR-style score
  $\lambda \cdot \text{value}(i) - (1-\lambda) \max_{j \in S} \text{sim}(i, j)$, which subtracts
  the similarity to the closest item already picked. Here $S$ is the set of picked items (the
  maximum counts as 0 while it is empty), sim is the cosine similarity of the item embeddings, and
  $\lambda$ between 0 and 1 sets value against variety.
- **Freshness:** a boost for items under 24 h that decays, so the feed is not only last week's hits.
- **Policy:** demote borderline content, enforce age and regional rules (hard filters already ran;
  re-ranking applies soft ones), cap sensitive topics per session.
- **Ad slots and business rules:** fixed positions filled by the ads system.

It costs ~10 ms and changes what users feel most; it is also where a principal puts the
long-term health levers (creator diversity, exposure for new creators) that a per-item engagement
model cannot see.

**Fallback ladder** under deadlines ([`reliability`](../reliability/) section 12): heavy ranker
late → light-ranker order; feature store late → default features (logged as such so training
knows); everything late → a per-region popular list cached in the orchestrator. Track each
fallback rate as an SLI.

### 6.3 Feature store: online/offline consistency and point-in-time-correct joins

**Training-serving skew** is the most common silent failure in production ML: the model is
trained on features computed one way and served features computed another way (different code,
different freshness, different defaults), and offline metrics look fine while online quality
drops.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Two code paths | Spark job for training features, service code for serving features | Fast to start | Skew guaranteed eventually (time zones, defaults, null handling) | Never for important features |
| Shared definitions, two materializations | One feature definition compiled to batch (offline store, as-of history) and streaming (online store) jobs | One source of truth; backfills for new features | Freshness still differs (online is minutes old, offline sees exact time) unless joins model the lag | Feast/Tecton/Michelangelo-style platforms |
| **Log features at serving** | The orchestrator logs the exact feature vector it scored to a TTL'd feature log keyed by impression id; training joins labels to it | Zero skew by construction | Only for features that existed at serving time; 150 TB/day written, 28.5 TB/day kept | **Default for the ranker** |

**Choice:** log-and-train for the production ranker ("train like you serve": Google's *Rules of
Machine Learning* recommends saving the features used at serving time), plus shared definitions
with point-in-time joins for **new** features, which do not exist in the logs and must be
backfilled over months of history before an experiment.

**Point-in-time correctness.** For a training example (user $u$, item $i$, impression time $t$),
each feature must take the value it had **at serving time**, not the latest value and not the
end-of-day value. If entity $e$ got the values $v_1, v_2, \dots$ at the times $ts_1, ts_2, \dots$:

```math
f_{\text{train}}(e, t) = v_k, \qquad k = \text{the index of the latest } ts_j \text{ with } ts_j \le t - \Delta_{\text{lag}}
```

$\Delta_{\text{lag}}$ is the online pipeline's delay (e.g. 30 s for streaming counters, the last
completed day for batch features); without it, training sees fresher values than serving ever
could. Example: an item's CTR was 2% at 12:00:00, 3% at 12:05:00 and 9% at 12:10:00. An impression
at 12:10:10 with a lag of 30 s may use values up to 12:09:40, so it gets 3%, exactly what serving
saw. This is an **as-of join** (a stream-table join keyed by entity, ordered by event time:
[`stream_processing`](../stream_processing/) sections 7 and 13). The classic leakage: an
item's "CTR today" computed at end of day includes the very click being predicted; offline AUC
jumps, online quality does not.

**Skew monitoring.** For a 1% sample of served requests, recompute every feature offline from
the definitions and compare with the logged value: the per-feature mismatch rate (target < 0.1%)
and distribution distance. Alert per feature, not per model; a single broken feature can cost
more than a year of model improvements.

### 6.4 Impression logging, labels, feedback loops and exploration

**Labels are joins.** A label is "what happened after impression $x$": a windowed join of the
impression stream with the event stream on `impression_id`. The window is a trade-off:

| Window | Label completeness | Training freshness | Use |
|---|---|---|---|
| 10 min | Watch, like, skip on short video: ~99% | Hourly models | Short-video heads |
| 24 h | Shares, comments, follows from the item | Daily | Slower heads |
| 7 days | "Returned tomorrow", long-term satisfaction | Weekly | Retention models, evaluation |

Implement it in the stream job with event-time watermarks (a watermark is the job's claim that every event
up to that time has probably arrived); events beyond the window go to a side
output and a correction table instead of silently becoming negatives
([`stream_processing`](../stream_processing/) section 10). Monitor the **join rate**: the share
of viewable impressions that found their impression row. A logging bug in one app version drops
it, and the model learns that this app's users "never engage".

**Where the feature snapshot lives.** The streaming join keeps only 150 B impression rows in
state (2.6M/s × 600 s × 150 B ≈ 230 GB at peak across the job, versus ~3.1 TB if the 2 KB
snapshots rode along, section 2). It emits `(impression_id, labels)` for every impression (no
event means a negative); an hourly batch job joins
those to the hour's snapshot files in the feature log (both bucketed by `user_id`, so it is a
local sort-merge join, not a scatter of random lookups), keeps every positive and 10% of
negatives with their sampling weight, and writes the training examples. Labels from the 24 h and
7-day windows are joined onto the training-example table by `impression_id` later, so the
snapshot store needs only a short TTL (3 days, enough to re-run a failed hour). The alternative,
sizing Kafka and the stream state for 5.2 GB/s, costs ~\$300k/month in cross-AZ transfer alone.

**Position bias.** Items at the top get more engagement because they are at the top. Log the
position and device; train with a shallow tower that takes position as input and adds its logit
to the main tower's, then serve with position unknown (YouTube's 2019 ranker). Otherwise the
model learns the *previous model's* ordering.

**Feedback loops.** The model only gets labels for what it showed, and it shows what it already
believes is good: popular items get more exposure, more labels, more confidence, more exposure.
Over months, diversity collapses and new creators starve.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| No exploration | Always show the top scores | Max short-term engagement | Rich-get-richer; no data on alternatives; models cannot be evaluated off-policy | Never at scale |
| ε-greedy slots | A fraction of slots filled from an exploration pool, propensities logged | Simple, unbiased data for evaluation | Pays the full engagement cost of random items | Small budgets, evaluation data |
| Sampling from the scores | Sample items with probability ∝ $\exp(\text{value}/\tau)$, log the probability | Explores near-misses cheaply; enables inverse propensity scoring | Needs calibrated scores, careful $\tau$ | **Default** |
| Bandits for new items | Thompson sampling or UCB on per-item engagement posteriors | Spends exploration where uncertainty is high | Per-item state, non-stationarity | Cold-start pools |

Two of these in one line each. Sampling with probability proportional to (∝) $e^{\text{value}/\tau}$:
items of value 1 and 2 are shown 27% and 73% of the time at $\tau = 1$, and 12% and 88% at
$\tau = 0.5$, so a smaller "temperature" $\tau$ explores less. A bandit keeps a range of plausible
engagement rates per item: Thompson sampling draws one rate from each range and shows the highest
draw, UCB shows the item with the highest upper end; either way an uncertain item gets its chance.

**Choice:** sample-from-scores for a small share of slots plus a bandit-managed pool for new
items, **logging the propensity** (the probability with which it was shown) of every shown item.
Propensities let you evaluate a new policy
offline with inverse propensity scoring and train with off-policy correction (YouTube's REINFORCE
recommender, WSDM 2019). Cost: if 5% of impressions are exploratory and they engage 30% less, the
engagement cost is 5% × 30% = **1.5%**, paid for data the system cannot otherwise get.

### 6.5 Cold start: new users and new items

**New items** (231/s) have no interactions, so co-visitation and ID embeddings know nothing.

- The item tower uses **content features** (creator, audio, text, visual embedding of frames,
  language), not only the item ID, so a new item gets a meaningful vector at upload; it is in the
  index within minutes.
- A **guaranteed exposure budget**: every new item gets ~200 impressions to users whose
  embeddings are near it, then graduates if its early completion rate beats its cohort. (At a 30%
  completion rate, 200 views leave a standard error of √(0.3 × 0.7 / 200) = 3.2 points, so they
  separate a hit from a flop, not 30% from 33%.) Budget:
  20M × 200 = 4B impressions/day = **5.3%** of the 75B daily impressions. That is the cold-start
  "tax", and it should be set explicitly by product, per creator tier.
- Real-time item counters (5-minute windows) let the ranker learn from those 200 impressions
  within minutes instead of the next daily training.

**New users** have no history:

- Context features (country, language, device, time, acquisition source) and a popular-by-region
  candidate source.
- Optional onboarding interests (pick topics) mapped to item clusters.
- **Session features** updated in seconds: after 5 swipes the user tower already has a session
  embedding, so the second page is personalized. This needs the real-time feature path (Kafka →
  stream job → online store within 10 s), which is why that path exists.
- Higher exploration for new users (their uncertainty is highest), decaying with history length.

**Evaluating changes (applies to all of the above).** Offline: recall@k for retrieval against
held-out engagements, AUC/log-loss and calibration per head for rankers, and off-policy estimates
from logged propensities; offline wins are necessary, not sufficient. Online: user-randomized A/B
tests on retention and watch time with latency, diversity and policy guardrails, as in
[`30-experimentation-platform.md`](30-experimentation-platform.md); interleaving (both rankers
merged into one list, credit by which ranker's items get engaged) to compare rankers with far
fewer users. Watch for the **shared-data trap**: a treatment model trained on data generated
mostly by the control model looks different at 1% traffic than it would at 100%.

---

## 7. Scaling and evolution

| Growth | What breaks | Fix |
|---|---|---|
| 10x eligible items (1B) | HNSW at ~400 GB per replica | IVF-PQ: 1B × 32 B codes = 32 GB per replica, re-rank a shortlist with full vectors; or shard HNSW by item and scatter-gather |
| 10x requests | Heavy ranker 2,200 GPUs; feature reads 52 GB/s | Fewer heavy-ranker candidates (500 → 300), distilled models, larger item L1 caches, page prefetch |
| 10x model size | Inference latency | Shared user-side compute, quantization, cache user-side encodings for a minute |
| Real-time models | Daily training is stale for trends | Hourly incremental training, then streaming parameter updates for embedding tables (variant 1) |

**Multi-region.** Serving is per region: models, indexes and item features are replicated
(read-only, versioned; a region can serve on yesterday's model). User features are homed in the
user's region and replicated asynchronously; a failed-over user gets slightly stale features,
which is acceptable. Events flow into regional Kafka clusters and are mirrored to the training
region; the label join runs per region (events and impressions are co-located by `user_id`).
Model rollout is region-by-region with the same canary gates.

---

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Heavy ranker GPUs overloaded or down | Deadline-exceeded rate | Light-ranker ordering; shed exploration traffic first | Slightly worse feed |
| Feature store slow | p99 > 10 ms | Defaults flagged in the log; cached last-known user features | Less personalized |
| ANN replica stale or wrong version | Version check per request, recall probe | Route to the matching version; fall back to other sources | Fewer fresh candidates |
| Bad model release | Canary gates: calibration, score distribution, online metrics | Automatic rollback to the previous version | ≤ canary traffic affected |
| Label pipeline lag | Watermark lag, join rate | Trainer refuses partitions below completeness threshold | Model staleness, not wrong data |
| Logging bug drops events for one app version | Join rate per app version | Exclude affected partitions from training; backfill | None if caught; skewed model if not |
| Feedback-loop collapse | Diversity and new-creator exposure trends | Raise exploration, diversity constraints | Gradual, which is why it needs a metric |
| Viral item | Hot key on item features and counters | In-process L1, pre-aggregated counters per partition ([`caching`](../caching/) section 11) | None |

The property to say out loud: **serving degrades to simpler models, never to an empty page**, and
**training refuses incomplete data rather than learning from it**.

---

## 9. Security, privacy and abuse

- **Engagement fraud.** Bot views and like farms poison labels and counters. Filter by account
  and device trust before events reach the label join and real-time counters; weight labels by
  trust; per-user rate limits on events.
- **Creator gaming.** Clickbait optimizes $P(\text{click})$ while lowering satisfaction: use
  completion, "not interested", and survey signals in the value formula.
- **Privacy.** User histories are personal data: deletion requests remove online features and
  history immediately, purge logs and training examples within the regulatory deadline, and
  models retrained on a schedule shorter than that deadline stop reflecting the user. Prefer user
  towers that read history over per-user ID embeddings: deleting the history then deletes what
  the model knows. In the EU, the Digital Services Act requires very large platforms to offer at
  least one recommender option not based on profiling.
- **Minors and sensitive content.** Hard filters by age and region before ranking; caps on
  sensitive topics per session in re-ranking; no sensitive inferences used as features.

---

## 10. Observability and SLOs

| SLI | SLO |
|---|---|
| Page latency | p99 < 200 ms |
| Fallback rate (any stage) | < 1% of requests |
| Real-time feature lag | p99 < 10 s |
| Impression–event join rate | > 99% per app version |
| Feature skew (logged vs recomputed) | < 0.1% mismatch per feature |
| Model staleness | Ranker < 2 h, towers < 36 h |

Model health dashboards: calibration per head, score distributions per version, stage recall
(light ranker vs heavy ranker on the sampled requests), ANN recall probe, diversity and
new-creator exposure. Product metrics live in the experimentation platform: watch time per DAU,
retention, "not interested" rate, and guardrails; the statistics (variance of ratio metrics, CUPED,
sequential tests) are in the experimentation-statistics section of
[`observability`](../observability/) and the paired tests of the ML repo's
[evals module](https://github.com/aman1117/ml/tree/main/evals) section 7.

---

## 11. Cost

Assumed prices, labelled, all on a **3-year-commitment basis** so CPU and GPU lines compare
fairly: general compute box (32 vCPU) \$500/month, i.e. 8 × the canonical 4-vCPU VM of
[the interview README's cost anchors](README.md) (\$140/month on demand) × 0.40 for a 3-year
commitment ≈ \$450, rounded up for disks and network; GPU \$2.50/hour, a committed H100-class price
(on-demand list prices at the large clouds are roughly 3–5x that); SSD-backed KV node
\$1,500/month; RAM \$10/GB-month; object storage \$0.02/GB-month; Kafka broker \$1,000/month;
cross-AZ transfer \$0.02/GB. Bought on demand, every CPU line is 2.5x (box ≈ \$1,120) and every
GPU line rises by your provider's on-demand/committed ratio; the ANN-vs-exact comparison of
section 2 (55 boxes vs 56 GPUs) is only meaningful when both sides use the same basis.

| Item | Arithmetic | \$/month |
|---|---|---|
| Heavy ranker GPUs | 220 × \$2.50 × 730 h | 401,500 |
| Orchestrators, sources, filters | 260k req/s ÷ 600 req/s per box ≈ 430 boxes × \$500 | 215,000 |
| Light ranker CPUs | 220 × \$500 | 110,000 |
| ANN replicas | 55 × \$500 | 27,500 |
| User feature store | 20 TB on ~40 SSD nodes × \$1,500 | 60,000 |
| Item feature cache | 100 GB × 3 replicas × \$10 | 3,000 |
| Kafka + stream jobs | 40 brokers × \$1,000 + 100 boxes × \$500 | 90,000 |
| Kafka cross-AZ | 260 MB/s of 150 B rows, ~52 MB/s compressed × 2.63M s = 137 TB × 4 zone crossings (producer 2/3, two followers, two consumer groups × 2/3) × \$0.02 | ~11,000 |
| Feature log (snapshots) | 150 TB/day × 3-day TTL = 450 TB × \$0.02, written from the orchestrator's zone | ~9,000 |
| Logs and training data | (1.6 PB events + 0.86 PB examples) × 10⁶ GB/PB × \$0.02 | ~49,000 (year-end) |
| Training GPUs | 256 GPUs (production + experiments) × \$2.50 × 730 | 467,000 |
| **Total** | | **≈ \$1.44M** |

That is \$1.44M ÷ 225B requests/month ≈ **\$0.0064 per 1,000 requests**, or ~\$0.003 per DAU per
month. Training is the largest line: not because of FLOPs (14.25B examples × ~0.6 GFLOP ≈
8.6 × 10¹⁸ FLOP per day, about half a GPU-day at 200 TFLOP/s), but because embedding tables for
a billion IDs must be sharded across many GPUs' memory and because dozens of model variants train
in parallel for experiments.

**Levers:** (1) heavy-ranker candidates 500 → 300 cuts the \$400k GPU line by 40% if stage recall holds;
(2) the number of parallel training experiments (an organizational, not technical, budget);
(3) item L1 hit rate (every point is fewer feature-cache boxes); (4) negative downsampling rate
for training storage.

---

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | Retrieval + ranking + "use ML" | Funnel with per-stage budgets, multi-task value formula, policy re-ranking | Asks what is optimized and who sets the weights; treats exploration and diversity as product-level budgets |
| Data & storage | A table of user–item interactions | Online/offline feature store, impression logs with ids, label windows | Logging as the source of truth for training (train like you serve), PIT joins only for backfill, skew SLOs per feature |
| Scaling | "Use a vector DB" | ANN sized in GB and QPS, replication vs sharding, GPU count from FLOPs per item | Funnel shape as the cost curve, shared user-side compute, index version lockstep across towers |
| Failure handling | Retries | Fallback ladder per stage, canary gates on calibration | Training refuses incomplete labels; join-rate and skew monitors catch silent failures before the model learns them |
| Cost / operability | Not discussed | GPU and feature-store costs | Training-experiment budget and exploration cost as explicit levers; \$ per 1,000 requests |
| Evolution | Retrain more often | Real-time features, hourly training | Feedback loops, propensity logging and off-policy evaluation; long-term metrics vs engagement proxies |

**Principal-only insights**

1. **The system writes its own training data.** What you log today bounds the model you can train
   tomorrow: impression ids, viewability, position, propensities and the feature snapshot are
   design decisions with multi-year consequences, and adding them later cannot recover history.
2. **Skew beats architecture.** A brilliant ranker fed features that differ between training and
   serving loses to a simple one fed consistent features; log-and-train plus per-feature skew
   SLOs is worth more than the next model.
3. **The objective is policy, and someone must own it.** The weights in the value formula trade
   watch time against satisfaction, creator health and integrity; put them in config owned by
   product, change them only through A/B tests with long-term holdouts, and never let a team
   silently optimize a proxy.
4. **Exploration is a budget, not a bug.** Without it the loop narrows and offline evaluation
   becomes impossible; 1–2% of engagement buys unbiased data and new-creator discovery.
5. **Do not build** a custom vector database, a bespoke feature store, or streaming training on
   day one: start with batch features, co-visitation plus a GBDT ranker, a library ANN index and
   impression logging done right; add real-time paths when an A/B test shows freshness pays.

---

## 13. Common mistakes and red flags

- Drawing one model box and calling it the design; no funnel, no budgets.
- Logging clicks but not impressions (no negatives) or not viewability (position-9 items look hated).
- Pushing every 2 KB feature snapshot through Kafka and the streaming label join (5.2 GB/s,
  ~3 TB of join state, ~\$300k/month cross-AZ) instead of a TTL'd feature log keyed by impression id.
- Sizing the seen filter for the average user: the heaviest users overfill it and get an empty feed.
- Computing training features with a separate batch job and no skew monitoring; "latest value"
  joins that leak the future.
- Brute-force scoring of the whole catalog, or ANN with filters applied after retrieval.
- No exploration, no propensities, then claiming offline replay evaluates a new policy.
- Optimizing CTR alone (clickbait), uncalibrated heads combined in one formula.
- Ignoring cold start for new items, or treating it as "use popularity".

---

## 14. Follow-up questions

1. How do you stop the ranker from just learning position?
   <details><summary>Answer</summary>

   Log position and device with every impression and train with a shallow "bias tower" that sees
   position and whose logit is added to the main model's only during training; at serving the
   bias term is dropped (position unknown), so the main tower learns relevance net of position.
   Use viewable impressions only, and validate with randomized-position data from a small
   exploration slice.

   </details>

2. Your new ranker wins offline AUC by 1% but loses online. Why?
   <details><summary>Answer</summary>

   Candidates: training-serving skew (a feature computed differently online; check logged vs
   recomputed values); leakage in offline features (a PIT bug made a feature look predictive);
   miscalibration that changes the value formula's trade-offs even with better ranking; the
   offline set is drawn from the old policy's impressions, so it rewards imitating the old model;
   AUC measures the wrong thing (watch time or satisfaction moved the other way). Check calibration
   per head and run the skew report first.

   </details>

3. How do you roll out a new two-tower model?
   <details><summary>Answer</summary>

   Re-embed all 100M eligible items with the new item tower (100M × a few ms of CPU or minutes on
   GPUs), build `index_v8` beside `index_v7`, measure recall vs brute force, then A/B with each
   request using user tower and index of the same version. Flip an alias at 100% and keep v7 for
   rollback. Downstream rankers that consume the embedding as a feature must be retrained for v8
   too: the embedding version is part of the feature schema.

   </details>

4. A video goes viral: what breaks?
   <details><summary>Answer</summary>

   Its feature key and real-time counters become hot: 10⁵+ reads/s on one item. Item features are
   in the in-process L1 so reads are fine; counters must be pre-aggregated per stream partition and
   merged (hot-key splitting from [`caching`](../caching/) section 11). The seen filter and
   diversity rules stop it being shown repeatedly; policy review queues prioritize items by
   velocity, because a viral policy violation is the worst case.

   </details>

5. How do you avoid showing the same item twice?
   <details><summary>Answer</summary>

   Per user, two rotating 15-day Bloom filters of items served (current and previous period; every
   15 days the previous one is dropped and an empty one starts, so the last 15–30 days are
   covered). A lookup checks both, so their FPRs add: each is built for 0.5%, ~1% combined. Size
   them by activity tier: 2,250 items per period for an average user is ~3.1 KB per filter,
   **6.2 KB** per user; 22,500 at p99 is ~31 KB per filter, **62 KB**. One size for all would hand
   the heaviest users a ~99% FPR and an empty feed. Both are fetched once per request
   (~3.1 GB/s at peak, co-located with the user-feature row) and every candidate is checked in
   memory; a false positive drops an unseen item, which is harmless. Update the current filter at
   serving time (served items), not only on viewable events, and update it **server-side**: the
   orchestrator sends ~10 items × 8 bit positions as bit-set operations (Redis `SETBIT`/`BF.MADD`
   style) on the KV node, which commute, so two concurrent requests from two devices cannot lose
   each other's bits. Fetching the blob, OR-ing locally and writing it back would race (last writer
   wins); if the store only supports whole values, use compare-and-swap on a version.

   </details>

6. Why does in-batch negative sampling need a correction?
   <details><summary>Answer</summary>

   In-batch negatives are other users' positives, so an item appears as a negative in proportion
   to its popularity; the model learns to push popular items down. Subtracting $\log Q(i)$, the
   item's sampling probability, from its logit corrects the softmax toward the full-corpus
   objective (Yi et al. 2019). Mixing in uniformly sampled negatives also helps the tail.

   </details>

7. How do you make a user's last three swipes change the next page?
   <details><summary>Answer</summary>

   A session feature path: client events → Kafka → a stream job keyed by `user_id` that updates a
   session vector and the last 20 actions in the online store within seconds; the next request's
   user tower reads them, and item-to-item expands from the last items. The ranker uses them as
   features, so the logged snapshot captures them for training. Budget: event to feature < 10 s.

   </details>

8. How do you measure whether recommendations are too narrow?
   <details><summary>Answer</summary>

   Per user: distinct topic clusters and creators per session, share of impressions from the top
   1% of items, new-creator exposure; system-wide: the Gini coefficient of exposure across items
   (0 = every item is shown equally often, 1 = one item gets everything; exposures 1, 1, 8 give 0.47).
   Put them as guardrails on every A/B test, because engagement-only experiments drift toward
   narrower feeds that win short-term and lose retention.

   </details>

9. How do you debug a sudden drop in watch time after a release with no model change?
   <details><summary>Answer</summary>

   Check the plumbing first: join rate and event volume per app version (a client logging bug
   looks like disengagement), fallback rates per stage (a slow dependency silently serving
   light-ranker order), feature skew report (an upstream table changed units or defaults), ANN
   version and recall probe. Model regressions without a model change are almost always data.

   </details>

10. How do you decide whether a new candidate source is worth it?
    <details><summary>Answer</summary>

    Offline: recall of held-out engagements that only this source retrieves (incremental recall).
    Online: give it quota in an A/B test and measure both engagement and how many of its items
    survive the rankers; a source whose items never reach the top 10 costs latency for nothing.
    Remove sources the same way: an ablation test.

    </details>

### Variants to practice

1. **The product must react within the session: a user's last three swipes should reshape the next page, and trends must be picked up in minutes, not after tomorrow's training.**

   <details><summary>What changes</summary>

   The decision that flips is batch learning: features and the model itself go online. Session
   features move from "nice to have" to the critical path (event → Kafka → stream job → online
   store in < 10 s at 2.6M engagement events/s peak), and the embedding tables are updated by streaming training
   that pushes parameter deltas to serving every minute or so (ByteDance's Monolith describes this
   design). The new bottleneck is consistency: serving reads parameters that change under it, so
   you need versioned parameter snapshots per request for logging and rollback, and a hard guard
   against a poisoned stream (bot bursts) training the live model within minutes. The mechanisms
   are the keyed state, watermarks and exactly-once checkpoints of
   [`stream_processing`](../stream_processing/) and the partitioned log of
   [`messaging`](../messaging/).

   </details>

2. **The catalog is small and slow-moving (about 20k titles, Netflix-like) and the page is a grid of rows with artwork.**

   <details><summary>What changes</summary>

   Candidate generation and ANN disappear: scoring every title is 20k × 128-d dot products per
   user, trivial, and the decision flips from online funnel to **offline precompute**: score all
   users nightly (200M × 20k = 4 × 10¹² pairs × 256 FLOP ≈ 10¹⁵ FLOP, seconds of GPU math; the
   real work is the heavier ranker on each user's top few hundred and writing the output) and
   cache the top 500 per user (200M × 500 × 8 B = 800 GB) with a light online re-rank for context.
   The hard problem moves to **page construction**: which rows, in what order, which artwork per
   title, de-duplicated across rows. With few items and long sessions, interleaving and
   long-horizon retention metrics dominate evaluation. The precompute-and-cache pattern and its
   staleness trade-offs are those of [`caching`](../caching/).

   </details>

3. **A regulator requires a non-personalized feed option and deletion of a user's history from all models within 30 days.**

   <details><summary>What changes</summary>

   Two decisions flip. The non-personalized option is a separate candidate and ranking path
   (regional popularity, follows in chronological order) that must meet the same latency and policy
   bar without user features, so the fallback ladder of 6.2 becomes a product. Deletion forces
   **models without per-user parameters**: user towers that read history (deleting the history
   deletes the user's influence on serving) and a retraining cadence under 30 days for anything
   trained on the user's examples, with lineage from example to model version so you can prove it.
   Logs need per-user tombstones honoured by every consumer, the compaction-with-tombstones
   mechanism of [`messaging`](../messaging/) section 4, and the access-control and audit patterns of
   [`security`](../security/).

   </details>

4. **The eligible corpus grows to 10B items (a marketplace or UGC platform) with heavy filters: in stock, ships to the user's country, age rating.**

   <details><summary>What changes</summary>

   HNSW in RAM stops fitting: 10B × 64 × 4 B = 2.56 TB of vectors plus graph per replica. The
   decision flips from replicated HNSW to **sharded IVF-PQ**: 32-byte codes make 320 GB, split over
   ~8 shards with scatter-gather and a full-vector re-rank of a shortlist, with recall measured
   against brute force on a sample. Filters become the bottleneck: post-filtering a top-1,500
   leaves too few items when only 5% of the corpus ships to a country, so partition the index by
   country (filter as routing) and filter during traversal for fine-grained attributes. The
   scatter-gather tail (the p99 of the slowest of 8 shards) now dominates the 30 ms retrieval
   budget, so you add replicas and hedged requests. The mechanisms are in
   [`search_geo`](../search_geo/) section 7 (scatter-gather, tail) and section 8 (IVF-PQ, filtered
   ANN).

   </details>

---

## 15. Real-world references

- **YouTube.** Covington, Adams and Sargin, *Deep Neural Networks for YouTube Recommendations*,
  RecSys 2016 (the candidate generation + ranking split, watch-time weighting); Yi et al.,
  *Sampling-Bias-Corrected Neural Modeling for Large Corpus Item Recommendations*, RecSys 2019
  (two-tower with logQ correction, streaming frequency estimation); Zhao et al., *Recommending
  What Video to Watch Next: A Multitask Ranking System*, RecSys 2019 (MMoE heads, shallow tower
  for position bias); Chen et al., *Top-K Off-Policy Correction for a REINFORCE Recommender
  System*, WSDM 2019.
- **ByteDance.** Liu et al., *Monolith: Real Time Recommendation System With Collisionless
  Embedding Table*, 2022 (online training, collisionless embedding tables, parameter sync to
  serving); TikTok newsroom, *How TikTok recommends videos #ForYou*, 2020 (signals used, the
  diversity and new-content measures, in general terms).
- **Meta.** Naumov et al., *Deep Learning Recommendation Model for Personalization and
  Recommendation Systems* (DLRM), 2019; Meta AI, *Powered by AI: Instagram's Explore recommender
  system*, 2019 (multi-stage funnel, account embeddings for candidate generation); He et al.,
  *Practical Lessons from Predicting Clicks on Ads at Facebook*, ADKDD 2014 (negative
  downsampling and calibration correction).
- **Netflix.** Gomez-Uribe and Hunt, *The Netflix Recommender System: Algorithms, Business Value,
  and Innovation*, ACM TMIS 2015 (page construction, A/B testing culture; reports that most hours
  streamed come from recommendations); Netflix Technology Blog, *Innovating Faster on
  Personalization Algorithms at Netflix Using Interleaving*, 2017.
- **Pinterest.** Eksombatchai et al., *Pixie: A System for Recommending 3+ Billion Items to 200+
  Million Users in Real-Time*, WWW 2018 (random walks on a graph held in memory); Ying et al.,
  *Graph Convolutional Neural Networks for Web-Scale Recommender Systems* (PinSage), KDD 2018.
- **X/Twitter.** Twitter Engineering, *Twitter's Recommendation Algorithm*, 2023, and the
  open-sourced pipeline (candidate sources, light and heavy rankers, heuristics and filters; see
  [`05-news-feed.md`](05-news-feed.md) section 6.3).
- **Feature stores and skew.** Uber Engineering, *Meet Michelangelo: Uber's Machine Learning
  Platform*, 2017 (shared feature store for training and serving); Feast, the open-source feature
  store (Gojek and Google Cloud, 2019); Zinkevich, *Rules of Machine Learning*, Google (training-
  serving skew; log the features used at serving); Sculley et al., *Hidden Technical Debt in
  Machine Learning Systems*, NeurIPS 2015 (feedback loops, entanglement).
- **ANN.** Malkov and Yashunin, *Efficient and Robust Approximate Nearest Neighbor Search Using
  Hierarchical Navigable Small World Graphs*, TPAMI 2018 (arXiv 2016); Jégou, Douze and Schmid,
  *Product Quantization for Nearest Neighbor Search*, TPAMI 2011; Johnson, Douze and Jégou,
  *Billion-scale similarity search with GPUs*, 2017 (FAISS).
- **Companion code:** [`search_geo`](../search_geo/) (ANN vs brute force, scatter-gather),
  [`probabilistic`](../probabilistic/) (the Bloom seen filter, Count-Min frequency estimates),
  [`stream_processing`](../stream_processing/) (windowed joins, watermarks); the ML repo's
  [rag module](https://github.com/aman1117/ml/tree/main/rag) (contrastive two-tower training,
  HNSW/IVF/PQ) and [evals module](https://github.com/aman1117/ml/tree/main/evals) (error bars and
  paired tests for offline comparisons).

Related designs: [`30-experimentation-platform.md`](30-experimentation-platform.md) (how every
change here is evaluated), [`05-news-feed.md`](05-news-feed.md) (ranked feeds and pagination),
[`22-search-engine.md`](22-search-engine.md) (retrieval and ranking for queries),
[`10-video-streaming.md`](10-video-streaming.md) (delivering the items).
