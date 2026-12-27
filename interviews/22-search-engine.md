# Design a search engine (Twitter-style real-time search)

> **Asked at:** Google, Meta, X/Twitter, LinkedIn, Microsoft (Bing), Amazon, Databricks, Elastic · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`search_geo`](../search_geo/) (inverted index, BM25, WAND, segments, scatter-gather), [`partitioning`](../partitioning/), [`stream_processing`](../stream_processing/), [`messaging`](../messaging/), [`caching`](../caching/), [`probabilistic`](../probabilistic/) (SimHash), [`reliability`](../reliability/) (hedging, deadlines)
> **Prerequisite reading:** sections 3–8 of [`search_geo/README.md`](../search_geo/README.md) with [`search_geo/inverted_index.hpp`](../search_geo/inverted_index.hpp) and [`search_geo/distributed_search.hpp`](../search_geo/distributed_search.hpp); the inverted-index job in [`stream_processing/mapreduce.hpp`](../stream_processing/mapreduce.hpp); the fan-out tail in [`estimation`](../estimation/).

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

You will design search over a firehose of short public posts: half a billion new documents a
day, searchable within seconds, ranked either by time ("Latest") or by relevance and
engagement ("Top"), with deletions that must vanish fast, over an archive of years. The
inverted index is the easy part (you built one). The design is about **time**: partitioning by
it, terminating early on it, tiering storage by it, and paying the scatter-gather tax as rarely
as possible. Section 7 notes what changes for web search.

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants to see |
|---|---|---|
| 0–5 | Clarify: corpus, query types, Latest vs Top, freshness, deletes, archive | Freshness and deletion SLOs named early |
| 5–10 | Estimates: ingest rate, index bytes per post, RAM, query fan-out | Real-time tier in RAM, archive on SSD; fan-out cost |
| 10–15 | API, query language, ingest events, shard RPC | Cursor pagination; idempotent ingest |
| 15–25 | High-level design: ingest → real-time shards; batch → archive; query → blender | Doc-partitioned, time-tiered |
| 25–40 | Deep dives: partitioning, real-time indexing, query execution and tail, ranking, deletes | Module numbers: compression, WAND, hedging |
| 40–45 | Failures, cost, evolution to web search | Defense in depth for deletes; cost of fan-out |

## 1. Clarify the problem

- **Corpus:** public posts up to ~280 characters, with authors, hashtags, mentions, links,
  language. Private content is excluded (or needs a separate per-user design).
- **Queries:** keywords, quoted phrases, `#hashtags`, `from:user`, `-exclude`, `since:`,
  `lang:`; two modes: **Latest** (reverse chronological) and **Top** (relevance × engagement ×
  recency).
- **Freshness:** a post searchable within seconds; during live events, this is the product.
- **Deletes:** a deleted post or a suspended account must disappear from results quickly;
  legally withheld content must be hidden per country.
- **Archive:** full history searchable, slower and less queried.

**Functional requirements:** index every public post and its later edits, deletes and
engagement; answer Latest and Top queries with filters; paginate stably; support full-archive
queries with date ranges.

| Non-functional | Target | Why |
|---|---|---|
| Indexing latency | p50 < 2 s, p99 < 10 s from post to searchable | Live events |
| Query latency | p50 < 100 ms, p99 < 300 ms (real-time tier) | Interactive |
| Deletion latency | p99 < 60 s to disappear from results | Trust, legal |
| Availability | 99.95% | Degrade to partial results, not errors |
| Consistency | Eventual; results may miss the last seconds of posts | Search is a derived view |

**Reading the targets:** p50 < 100 ms, p99 < 300 ms means that half of the queries take less than
100 ms and 99 of every 100 less than 300 ms. 99.95% availability allows about 22 minutes of failure
in 30 days.

**Out of scope:** the post store itself, timelines ([05-news-feed.md](05-news-feed.md)),
typeahead ([08-typeahead.md](08-typeahead.md)), ads ranking.

## 2. Back-of-the-envelope estimates

Assumptions: 500M new posts/day; peak ingest 5x average during global events; ~15 indexed
tokens per post; 200M daily searchers × 2 searches; internal consumers (alerts, saved searches,
moderation tools) double the query load; peak query/average = 3; 1 trillion posts in the
archive.

**Ingest**

```math
\frac{5 \times 10^{8}}{86{,}400 \text{ s}} \approx 5{,}800 \text{ posts/s average}, \qquad \times 5 \approx 29{,}000 \text{ posts/s peak}
```

At ~1 KB per ingest event, peak Kafka traffic is ~29 MB/s: small.

**Real-time index bytes.** Per post: 15 postings × ~8 B (doc id plus one position, lightly
compressed for fast appends) = 120 B, plus ~64 B of per-document fields (author, timestamp,
language, flags, engagement counters) ≈ **~200 B**.

```math
5 \times 10^{8} \times 200 \text{ B} = 100 \text{ GB/day} \qquad 7 \text{ days} = 700 \text{ GB per replica} \Rightarrow 16 \text{ shards} \times 44 \text{ GB}
```

**Archive.** Sealed segments are recompressed with delta + bit packing (the 3.4–4.4x of
[`search_geo/inverted_index.hpp`](../search_geo/inverted_index.hpp)): ~60 B per post.
$10^{12} \times 60 \text{ B} = 60$ TB per replica; at ~1.1 TB usable per ~1.9 TB NVMe node (headroom for merges and reloads),
**~55 nodes per replica**.

**Queries**

```math
\frac{2 \times 10^{8} \cdot 2}{86{,}400} \approx 4{,}600/\text{s}, \times 3 \approx 14{,}000/\text{s user peak}; \times 2 \text{ internal} \approx 28{,}000/\text{s}
```

- A results cache with 10–60 s TTLs absorbs repeated queries during events (assume 40% hits):
  ~16,800/s reach the real-time tier.
- **Fan-out:** every query visits all 16 shards: $16{,}800 \times 16 \approx 270{,}000$
  shard-queries/s. At an assumed 4,000 queries/s per shard replica run at 70%, each shard needs
  $16{,}800 / 2{,}800 = 6$ replicas: **96 real-time nodes** (128 GB RAM each).

**So what?**

1. The last week fits in RAM across ~16 shards; the archive is 60 TB on SSD. **Two tiers,
   split by time.**
2. **Query fan-out, not data, sets the fleet** (96 nodes to hold 700 GB). Every technique that
   avoids touching a shard (caching, early termination, tier skipping) is money.
3. Ingest is small in bytes but large in documents: indexing must be append-only and
   lock-free, not a database update per post.

## 3. API design

```http
GET /v1/search?q=%22rust%20async%22%20from%3Atokio_rs%20-job&mode=latest&limit=20&cursor=eyJtYXgiOjE4NTk...
Authorization: Bearer <token>
```

```json
{
  "results": [
    {"post_id": "1859263318264012800", "author": "tokio_rs", "created_at": "2026-11-18T12:03:11Z",
     "text": "rust async ...", "metrics": {"likes": 412, "reposts": 61}}
  ],
  "next_cursor": "eyJtYXhfaWQiOjE4NTkyNjMzMTgyNjQwMTI3OTl9",
  "partial": false
}
```

- **Cursor = `max_id`** for Latest: post ids are time-ordered (Snowflake,
  [`partitioning/ids.hpp`](../partitioning/ids.hpp)), so "the next page" is "older than this id",
  stable under concurrent inserts. For Top, the cursor encodes `(score, post_id)` of the last
  result plus a ranking snapshot id. No offsets: page 50 would make every shard return 1,000
  hits (the `from + size` problem, [`search_geo`](../search_geo/) section 7).
- `partial: true` tells the client some shards timed out (degrade, don't fail).
- **Rate limits** per user and per API key; expensive operators (leading wildcards, huge ORs)
  are rejected with `400` or cost more quota.

**Ingest events** (Kafka, keyed by `post_id` so all events of a post are ordered):

```protobuf
message PostIndexed {
  fixed64 post_id = 1;  fixed64 author_id = 2;  int64 created_at_ms = 3;
  string text = 4;      string lang = 5;        repeated string hashtags = 6;
  repeated fixed64 mentions = 7;  uint32 version = 8;  bool is_reply = 9;
  repeated string withheld_in = 10;  // country codes
}
message PostDeleted   { fixed64 post_id = 1; uint32 version = 2; }
message AuthorAction  { fixed64 author_id = 1; enum Kind { SUSPEND = 0; RESTORE = 1; PROTECT = 2; } Kind kind = 2; }
message Engagement    { fixed64 post_id = 1; uint32 likes = 2; uint32 reposts = 3; uint32 replies = 4; }
```

Indexing is idempotent by `(post_id, version)`: a replayed event with an old version is ignored.

**Shard RPC** (blender → shard), with a deadline so a slow shard cannot hold the query:

```protobuf
message ShardQuery { QueryPlan plan = 1; Mode mode = 2; uint32 k = 3; fixed64 max_id = 4;
                     uint32 deadline_ms = 5; }
message ShardHit   { fixed64 post_id = 1; float cheap_score = 2; bytes features = 3; }
```

## 4. Data model and storage choice

| Structure | Where | Key / partition | Contents |
|---|---|---|---|
| Post store (source of truth) | Distributed KV, outside this design | `post_id` | text, author, metadata |
| Real-time segment | RAM on real-time shard; shard = hash(post_id) mod 16 | ~16M docs per segment (~12 h of one shard's posts at the average rate) | term → postings (newest first), positions, per-doc forward arrays |
| Archive segment | NVMe on archive shards; files in object storage | (time range, hash bucket) | bit-packed postings, skip data, block-max scores |
| Author filter set | RAM on every shard | `author_id` | suspended, protected, deleted authors |
| Tombstone bitmap | RAM per segment | local doc id | deleted posts |
| Results cache | Redis / in-process | normalized query + mode + time bucket | top results without viewer filters |
| Engagement counters | Forward arrays in shards, fed by stream | local doc id | likes, reposts, replies (approximate, fresh) |

**Why build on a custom or Lucene-style inverted index, not a database?** A query intersects
posting lists of millions of entries and scores candidates; databases' secondary indexes do
neither efficiently. **Why doc-partitioned?** A shard holds *all* terms for its posts, so each
shard returns only its top k (section 6.1).

| Access pattern | Rate (peak) | Structure | Cost |
|---|---|---|---|
| Latest query | ~70% of 16.8k/s | RT segments, newest first, stop at k | Proportional to k / s (s = share of posts that match) |
| Top query | ~30% | RT segments with WAND, then rankers | A few % of matches scored |
| Archive query | ~2% (date ranges, deep pages) | Archive tier, time-pruned | One time slice at a time |
| New post | 29k/s | Append to one shard's active segment | O(tokens) |
| Delete | ~100/s; bulk on suspensions | Tombstone + author filter | O(1) |
| Engagement update | ~100k/s | Overwrite forward-array counters | O(1), may coalesce |

## 5. High-level design

```mermaid
flowchart LR
    C["Clients"] --> GW["API gateway"]
    GW --> FE["Search frontend<br/>parse, spell, rewrite"]
    FE --> RCACHE["Results cache"]
    FE --> BL["Blender<br/>tier planner, merge, rank"]
    BL --> RT["Real-time tier<br/>16 shards x 6 replicas<br/>last 7 days in RAM"]
    BL --> AR["Archive tier<br/>time-sliced shards on NVMe"]
    BL --> RK["Rankers<br/>light then heavy"]
    BL --> HY["Hydration and visibility<br/>post store, blocks, country"]
    PS["Post service"] --> K["Kafka<br/>posts, deletes, authors, engagement"]
    K --> ING["Ingesters<br/>tokenize, language, spam,<br/>SimHash near-dups"]
    ING --> RT
    K --> LAKE[("Lake: post events")]
    LAKE --> BAT["Daily archive builder<br/>MapReduce inverted index"]
    BAT --> OBJ[("Object storage<br/>sealed segments")]
    OBJ --> AR
    K -->|"deletes, suspensions"| AR
```

**Query path.** The frontend parses the query, rewrites it (spelling, synonyms for Top) and
checks the results cache. The blender sends the plan to one replica of each real-time shard
with a deadline; for Latest it stops once the newest k across shards is known; it touches the
archive tier only if the real-time tier cannot fill the page or the query has an old date
range. Top results go through the light and heavy rankers; finally hydration fetches post
bodies and the visibility filter drops anything deleted, blocked or withheld for the viewer.

**Ingest path.** Ingesters tokenize, detect language, score spam, and send each post to its
shard, where a single writer appends it to the active in-memory segment. Every day, sealed
real-time data is rebuilt into compact archive segments by a batch job (the inverted-index job
of [`stream_processing/mapreduce.hpp`](../stream_processing/mapreduce.hpp) at scale), uploaded to
object storage and loaded by the archive tier; then the real-time tier drops days older than 7.

```mermaid
sequenceDiagram
    participant U as Client
    participant F as Frontend
    participant B as Blender
    participant S as 16 real-time shards
    participant R as Rankers
    participant H as Hydration and visibility
    U->>F: q = rust async, mode top
    F->>F: parse, rewrite, results cache miss
    F->>B: plan, deadline 250 ms
    B->>S: ShardQuery k=50, deadline 120 ms
    Note over B,S: hedge to a second replica if no reply after 20 ms, about the p99 of one shard
    S-->>B: 16 x 50 hits with cheap scores and features
    B->>R: light ranker on 800, heavy ranker on top 100
    R-->>B: top 40
    B->>H: hydrate 40, drop deleted, blocked, withheld
    H-->>B: 34 visible
    B-->>F: top 20 plus cursor
    F-->>U: results, partial false
```

```mermaid
sequenceDiagram
    participant P as Post service
    participant K as Kafka
    participant I as Ingester
    participant S as Shard 11 single writer
    participant Q as Readers on shard 11
    P->>K: PostIndexed id 1859..., version 1
    K->>I: event, about 100 ms after posting
    I->>I: tokenize, lang en, spam score, hashtags
    I->>S: append to active segment
    S->>S: write postings and forward fields, then publish new max doc id
    Note over S,Q: readers only scan up to the published max doc id, so no locks
    Q->>S: next query sees the post, about 1-2 s after posting
```

## 6. Deep dives

### 6.1 Partitioning the index

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| **Document-partitioned** | Each shard holds all terms for a subset of posts; every query visits every shard | Shards independent; ships only k hits each; local writes | Fan-out tail; work grows with shard count | Default (Lucene, Earlybird) |
| Term-partitioned | Each shard holds full posting lists for some terms | A 2-term query touches 2 shards | AND ships posting lists; `#worldcup` is a hot shard; one post updates ~15 shards | Rarely |
| **Time-tiered** on top of doc partitioning | Recent posts in RAM tier, older in SSD tier, archive sliced by time | Latest queries skip old data; old data stored cheaply | A planner and two tier operations | Social search |
| Partition by author | `from:` queries hit one shard | Cheap author search | Everything else fans out; celebrity skew | A secondary index for `from:` |

`term_partition_cost` in [`search_geo/distributed_search.hpp`](../search_geo/distributed_search.hpp)
shows the AND problem: a 3-term query on 8,000 documents already ships ~1 KB of postings, and it
grows with the corpus; a doc-partitioned shard ships ten hits. During an event every query
contains the same hashtag, so term partitioning would put the hottest posting list on one
machine.

**Choice: doc-partitioned by `hash(post_id)` within time tiers.** Hashing spreads each
moment's posts evenly over the 16 real-time shards (no "current hour" hot shard, which range
partitioning by time would create). Time enters one level up: tiers and segments are time
ranges, so the planner prunes whole tiers and segments by date.

**Why only k per shard is enough:** a post in the global top k is beaten by at most k−1 posts
anywhere, so by at most k−1 on its own shard: it is in its shard's top k (`merge_top_k`). **Global
statistics:** with hash routing and tens of millions of posts per shard, local IDF converges. (IDF
says how rare a word is. Among tens of millions of randomly placed posts its share is almost the
same on every shard.) The module's measurement (0/200 identical top-10 lists with local stats on
1,000-doc shards) is the small-shard warning, not a problem at this size.

### 6.2 Real-time indexing: searchable in about a second

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Lucene near-real-time | Buffer → refresh every ~1 s creates a small segment; merges later | Off-the-shelf; durable via translog | Many tiny segments under 29k docs/s; merge write amplification | Most companies (Elasticsearch/OpenSearch) |
| **Single-writer, append-only in-memory segments** | One writer thread per shard appends postings; readers scan up to a published max doc id | Visible immediately, no locks, no merges until sealing | Custom code; RAM only; durability comes from Kafka replay | Twitter-scale firehose (Earlybird) |
| Micro-batch rebuild | Rebuild small index every N seconds | Simple | Seconds-to-minutes staleness, rebuild cost | Low-freshness corpora |

**Choice: single-writer append-only segments**, the Earlybird approach. Doc ids within a segment
increase with arrival time, and postings are appended at the tail, so a reader that walks **from the
tail backwards** sees the newest posts first. The writer fills postings and forward fields, then
publishes the new max doc id with a memory barrier; readers never look beyond it, so no locking is
needed. Freshness budget: Kafka ~0.1 s + ingester batching ≤ 0.5 s + append ≈ 0.6 s when nothing
waits, and **1–2 s typical** with some queueing, well inside the 10 s p99.

**Durability without fsync:** the shard is a cache of the Kafka log. On restart a replica
loads the latest segment snapshot from its peers or object storage and replays Kafka from the
snapshot's offset ([`stream_processing/checkpoint.hpp`](../stream_processing/checkpoint.hpp)
shows the snapshot + replay pattern). Because indexing is idempotent by `(post_id, version)`,
replaying an overlap is harmless.

**Sealing:** when a segment reaches ~16M docs it becomes read-only and is compacted (postings
re-encoded with delta + bit packing, block-max scores computed): the
`SegmentedIndex` / `merge_segments` idea from [`search_geo`](../search_geo/) section 6.

### 6.3 Query execution: early termination and the fan-out tail

**Latest queries terminate early.** Postings are newest-first, so a shard walks backwards in time
until it has k matches older than the cursor. For a query matching 1% of posts and k = 20, the shard
covers only the newest ~2,000 posts' worth of time (about a second of one shard's peak ingest): a
single-term query reads exactly 20 postings, an AND reads each term's postings inside that window. A
query for `the` (stop words are kept for phrases) stops after ~20 postings. Cost is proportional to
$k/s$, where $s$ is the share of posts that match (here $20/0.01 = 2{,}000$ posts), independent of
index size; the expensive Latest queries are the rare-match ones, which may scan back days and touch
the archive.

**Top queries skip with WAND.** Each term's (or each block's) maximum score contribution lets
the shard skip documents that cannot enter the current top k. The module's `top_k_wand` fully
scored only **13.4%** of 341,553 matching documents on two-term queries; block-max WAND (per
128-posting block bounds) skips more. Do not compute exact total hit counts: they force a full
traversal (the reason Elasticsearch defaults `track_total_hits` to 10,000).

**The tail.** A query is as slow as its slowest shard. If each shard is slow with chance $p$, and
independently of the others, all $S$ shards are fast with chance $(1-p)^S$:

```math
P(\text{slow}) = 1 - (1 - p)^{S} \qquad p = 1\%,\ S = 16:\ 1 - 0.99^{16} \approx 15\%
```

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Wait for all shards | Plain scatter-gather | Complete results | p99 = worst shard (~156 ms simulated at 16 shards) | Batch |
| **Hedged requests** | Re-send to another replica after 20 ms, about the shard's p99 (p98.7 in the simulation) | p99 156 → 35 ms in `simulate_fanout` for ~1.3% extra requests | Extra load, needs idempotent reads | Default |
| **Deadline + partial results** | Answer without shards that miss the deadline; flag `partial` | Bounded latency | Slightly incomplete | Latest during incidents |
| Fewer, bigger shards | Reduce S | Lower fan-out probability | Longer per-shard work, slower recovery | Tune once |
| **Results cache** | Cache top results per normalized query, 10–60 s TTL | Skips the fan-out entirely | Staleness; viewer filters after cache | Event spikes (Zipf queries) |

**Choice: all three bold rows.** Hedging after 20 ms (numbers from
[`search_geo/distributed_search.hpp`](../search_geo/distributed_search.hpp) `simulate_fanout`; "The
Tail at Scale" technique), a 120 ms shard deadline inside a 250 ms query budget, and a results cache
whose entries are **viewer-independent** (blocks, mutes and country filters are applied after the
cache, so one entry serves everyone). Hedging earlier, at the shard's p95 of 15.5 ms, would re-send
the 5% of calls that are slower and improve the p99 only from 35 to 31 ms. Request coalescing in the
cache ([`caching/stampede.hpp`](../caching/stampede.hpp)) stops a trending query from stampeding all
shards when its entry expires.

**The cache must not break the freshness and deletion SLOs.** A 60 s TTL on a Latest page would
make a 2 s indexing pipeline look like a 60 s one, and could serve a deleted post for a minute.
Two rules fix both: (1) hydration and the visibility filter run on **every** response, cache hits
included, so a deleted post leaves cached pages at serve time, not at TTL expiry; (2) a cached
Latest entry is refreshed **incrementally**: on a hit older than ~2 s, the blender fans out a
`since_id` query (posts newer than the entry's newest id), which terminates after a handful of
postings, and prepends the delta (still a 16-way fan-out, but a nearly free one per shard). Top
entries can keep 30–60 s TTLs because their ranking moves slowly.

### 6.4 Ranking for Top

BM25 adds up, for each query word, how rare the word is times how often it appears in the text (with
less credit for each repeat and in long texts). Short posts break its assumptions: term frequency is
almost always 1 and length normalization is noise, so textual relevance mostly says "matches or
not". What separates results is engagement, recency, author quality and the viewer's network.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| BM25 only | Lexical score | Cheap | Ignores quality and freshness | First-stage only |
| Hand-tuned blend | BM25 × recency decay × log(engagement) × author score | Explainable | Plateaus; weights drift | v1 |
| **Multi-stage learned ranking** | Cheap score per shard → light model on ~800 → heavy model on ~100 | Best quality per CPU | Features to serve, training pipeline | Default at scale |
| Embedding retrieval + fusion | ANN over post embeddings alongside lexical retrieval | Semantic matches | Separate ANN index, freshness | Later addition |

**Choice: multi-stage.** Each shard returns its top 50 by a cheap score (BM25 ×
$2^{-\text{age}/6\text{h}}$ × log engagement); the blender has $16 \times 50 = 800$ candidates; a
gradient-boosted light ranker (~2 µs per candidate → 1.6 ms per query) keeps 100; a neural heavy
ranker (~50 µs each → 5 ms) orders them. In the cheap score, the factor $2^{-\text{age}/6\text{h}}$
halves every 6 hours: 1, then 1/2, then 1/16 after a day. At 16,800 queries/s × 30% Top:
$5{,}040 \times 6.6 \text{ ms} \approx 33$ vCPUs are busy all the time with model math. **Sizing the
fleet from that number:** assume feature assembly and RPC (de)serialization roughly double it (~66
vCPU busy at peak); keep each node ≤ 70% busy even after losing one of three zones, so the heavy
ranker's queueing tail stays small: $66 / 0.7 \times 3/2 \approx 141$ vCPU → **9 nodes of 16 vCPU**
(3 per zone; ~46% busy normally, ~69% with a zone down). The ranker fleet is small next to the
shards; it grows ~1.7x (all 28,000 queries/s instead of the 16,800 cache misses) if Top is
personalized and cache hits must be reranked too (Variant 4). Features that change quickly
(engagement counts) come from the shards' forward arrays, which a stream of `Engagement` events
overwrites in place; slow features (author reputation) come from a feature store snapshot. Ranking
changes ship behind offline metrics (NDCG on labelled queries: 1 is a perfect order, and a good
result counts less the lower it stands) and A/B tests, like any launch.

### 6.5 Deletes, suspensions and visibility

A deleted post appearing in search is a trust and sometimes legal incident. Postings are
append-only, so deletion is a filter, applied in layers:

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Rewrite segments | Physically remove postings | Clean | Hours of merge work per delete | At sealing/compaction only |
| **Tombstone bitmap per segment** | Mark local doc id deleted; readers skip it | O(1), visible in < 1 s | Deleted docs still count in statistics until compaction | Per-post deletes |
| **Author filter set** | Suspended/protected author ids in a hash set on every shard | One update hides millions of posts | Check per candidate | Account actions |
| **Hydration check** | Post store says deleted or invisible → drop | Ground truth, catches every missed event | Needs over-fetching | Always, last line |

**Choice: all three layers, plus over-fetch.** A suspension of an account with 2M posts is one
`AuthorAction` event, applied on every shard in about a second, instead of 2M deletes. The
hydration check makes the system correct even if an event is lost; the blender asks rankers for
~2x the needed results so a page still fills when some are dropped (the sequence above dropped
6 of 40). Country-withheld posts carry `withheld_in` and are filtered per viewer after the cache.
Measure deletion latency end to end with a canary post deleted every minute.

## 7. Scaling and evolution

| Growth | What breaks | Fix |
|---|---|---|
| 10x posts | RAM tier 7 TB | 3-day RAM tier + SSD "warm" tier for days 4–30; more shards |
| 10x queries | Real-time replicas | Results cache, more replicas (stateless to add: copy segments), cost-based rejection of expensive queries |
| Live mega-event | One query shape everywhere | Results cache with coalescing; precomputed event pages |
| Semantic search | Lexical recall gaps | Add an ANN tier over embeddings; fuse with reciprocal rank fusion (each list gives a post 1/(60 + its rank); add them up) |
| Multi-region | Cross-region latency | Each region holds full replicas of both tiers, fed by mirrored Kafka; freshness + one cross-region hop |

**Web search instead of posts.** The corpus comes from a crawler
([09-web-crawler.md](09-web-crawler.md)) instead of a firehose; documents are long, so BM25 with
positions and fields (title, anchor text) matters; query-independent quality (link analysis,
spam scores) is a major signal; freshness is hours to days for most pages, so batch-built index
tiers dominate, with a small real-time tier for news. The index is 10–100x larger, so tiering by
document quality (search the best documents first, the rest only if needed) replaces tiering by
time; and serving is document-partitioned with heavy replication and caching, as described in
Barroso, Dean and Hölzle's 2003 paper.

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Real-time replica dies | Health checks | Other 5 replicas absorb; new replica loads snapshot + replays Kafka | None |
| Slow shard (GC, noisy neighbour) | Per-shard p99 | Hedging, deadlines, partial results | Rarely `partial` |
| Ingest lag | Kafka consumer lag; canary post | Scale ingesters; shed engagement updates before posts | Freshness degrades |
| Lost delete event | Hydration check catches it | Reconcile tombstones daily against the post store | None |
| Bad tokenizer or ranking deploy | Canary queries, zero-result rate, CTR | Staged rollout; reindex into a new index and alias-swap | Limited to canary |
| Archive builder fails | Freshness of last sealed day | Keep days in the RAM tier longer (capacity headroom of a day) | None |
| Region loss | Probes | Route to other regions | Latency |
| Query of death (regex, giant OR) | CPU spikes per query | Cost limits, per-query CPU budget, reject patterns | One user gets 400 |

## 9. Security, privacy and abuse

- **Visibility is the core security property:** protected accounts' posts never enter the
  public index; blocks, mutes and country withholding are applied per viewer after caching.
- **Spam and manipulation:** spam scores at ingest, near-duplicate collapse with SimHash
  ([`probabilistic/minhash.hpp`](../probabilistic/minhash.hpp)) so a copy-paste campaign cannot
  fill a page, author quality in ranking.
- **Expensive queries as DoS:** cap terms, disallow leading wildcards and regex, charge quota
  by cost. **Scraping:** quotas, result caps, signed short-lived cursors.
- **Personal data:** search logs reveal what people look for; retain briefly, aggregate for
  quality metrics, honour account deletion across indexes and logs.

## 10. Observability and SLOs

| SLI | SLO / alert |
|---|---|
| Indexing latency (canary post every 10 s until searchable) | p99 < 10 s; page at 30 s |
| Deletion latency (canary delete until gone) | p99 < 60 s |
| Query latency p50/p99 by mode and tier | 100 / 300 ms; burn-rate alerts (error rate ÷ allowed error rate) |
| Partial-result rate, hedge rate | < 1% / ~1–2% |
| Per-shard p99 and GC pauses | Outlier shard alerts |
| Zero-result rate, CTR, NDCG on a labelled set | Quality dashboards and launch gates |
| Kafka lag per ingester partition | Alert on growth |

## 11. Cost

Approximate on-demand list prices; reserved capacity lowers compute 30–40%.

| Component | Arithmetic | \$/month |
|---|---|---|
| Real-time tier | 96 × \$1.00/h (16 vCPU, 128 GB) × 730 | ~70,000 |
| Archive tier | 2 replicas × 55 nodes × \$0.69/h (8 vCPU, ~1.9 TB NVMe) × 730 | ~55,400 |
| Rankers (6.4: ~66 vCPU busy at peak, zone-loss headroom) | 9 × \$0.68/h (16 vCPU) × 730 | ~4,500 |
| Frontend, blender, results cache | ~16 nodes | ~6,000 |
| Ingesters + Kafka | ~6 nodes + small cluster | ~6,000 |
| Archive builder (daily batch) + segment storage (60 TB × \$0.023/GB) | | ~4,400 |
| **Total** | | **~\$146,000** |

The real-time tier is the biggest line, and its size is set by **query fan-out**, not data: 96
nodes hold 700 GB. Levers: raise the results-cache hit rate (each 10 points of hit rate removes
~16 nodes), early termination for Latest, fewer replicas off-peak, and a cheaper archive (one
replica plus rebuild-from-object-storage for rarely queried old slices).

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | Inverted index + Elasticsearch | Freshness SLO, Latest vs Top, archive | Deletion latency as a trust and legal SLO; visibility rules as the core correctness property |
| Data & storage | One index | RAM tier + SSD archive, segments, compression | Time as the organizing axis: partitioning, early termination and tiers all follow from it |
| Scaling | More shards | Doc-partitioning, replicas, scatter-gather | Fan-out is the cost driver: caching, tier pruning and hedging before adding shards |
| Failure handling | Replicas | Hedging, deadlines, partial results | Shards as caches of the log: replay to rebuild; defense-in-depth deletes |
| Cost / operability | Absent | Node count | Cost per query and per shard-query; canaries for freshness and deletion |
| Evolution | Absent | Semantic retrieval | Clear path to web search (quality tiers) and hybrid retrieval without re-architecture |

**Principal-only insights**

- **Organize everything around time.** Hash within tiers for balance, time across tiers for
  pruning; Latest queries become "read the first k".
- **The shard is a cache of the log.** Durability lives in Kafka and object storage; any
  replica can be rebuilt by snapshot + replay, which makes recovery and resharding routine.
- **Deletes are a layered contract,** not an index operation: tombstones for speed, author
  filters for scale, hydration for truth, canaries to prove it.
- **Every shard you touch is a tax.** The cheapest query is a cache hit; the next cheapest
  touches one tier.
- **What not to build:** below roughly a billion documents or without a seconds-level
  freshness requirement, Elasticsearch/OpenSearch with time-based indexes and aliases does all
  of this; build custom only when freshness or cost at scale demands it.
- **Time tiering makes resharding free.** Because every segment is a time range that ages out of
  the RAM tier in 7 days, changing the shard count means "new segments use 24 shards" and waiting
  a week; nothing is migrated. Hash-by-id without tiers would force a live re-split of 700 GB of
  RAM-resident index under 29k writes/s.
- **Caches and SLOs interact.** A results cache can silently violate the freshness and deletion
  SLOs it sits in front of; the principal answer applies visibility on every hit and refreshes
  Latest entries with a `since_id` delta instead of trusting a TTL (6.3).

## 13. Common mistakes and red flags

- Term-partitioning "so a query touches fewer machines" without noticing posting-list shipping
  and hot terms.
- Range-partitioning by time so all writes hit the newest shard.
- Offset pagination; exact total hit counts.
- Deleting by rewriting postings; or forgetting suspended accounts and withheld content.
- No deadlines or hedging; p99 equal to the worst shard.
- Viewer-specific filtering inside the cached result.
- "Use Elasticsearch" with no sizing, refresh or shard reasoning.

## 14. Follow-up questions

1. **Why not term-partition the index?**
   <details><summary>Answer</summary>

   An AND query must ship whole posting lists between machines to intersect them, and the
   volume grows with the corpus; popular terms (an event hashtag) make one machine hot; and every
   new post updates ~15 shards. Doc-partitioning ships only k hits per shard and keeps writes
   local; you pay fan-out instead, which hedging and caching control.

   </details>

2. **How do you make a post searchable within a second without fsync per post?**
   <details><summary>Answer</summary>

   Append to an in-memory segment with a single writer and publish the max doc id; readers see
   it immediately. Durability comes from Kafka: a crashed replica restores a snapshot and replays
   from its offset, and idempotent `(post_id, version)` indexing makes replay safe.

   </details>

3. **How do you paginate Latest results stably?**
   <details><summary>Answer</summary>

   Use `max_id` cursors: ids are time-ordered, so the next page is "posts with id < last id".
   New posts don't shift pages, and each shard can start from the cursor instead of skipping
   results.

   </details>

4. **A celebrity's account is suspended. How do 2M posts disappear within a minute?**
   <details><summary>Answer</summary>

   One `AuthorAction` event updates the author filter set on every shard (one hash-set insert
   each); shards drop candidates by author during retrieval. The hydration check against the post
   store backs it up. Physical removal happens later at compaction.

   </details>

5. **How do you change the tokenizer (e.g. better CJK segmentation)?**
   <details><summary>Answer</summary>

   Build new indexes with the new analyzer: real-time shards from Kafka replay of the last 7
   days, archive via the batch builder; run both, compare results on shadow traffic, switch an
   alias per tier, keep the old version for rollback. Query parsing must use the matching
   analyzer per index version.

   </details>

6. **A breaking event sends 10x queries for one hashtag. What protects the shards?**
   <details><summary>Answer</summary>

   The results cache with request coalescing: one fan-out per TTL per query shape, served to
   everyone, with viewer filters applied afterwards. Latest queries for a hot term terminate after
   ~k postings. If needed, lower the TTL's freshness slightly rather than add replicas.

   </details>

7. **How would you add semantic search?**
   <details><summary>Answer</summary>

   Embed posts at ingest with a two-tower model and add an ANN index (HNSW or IVF-PQ) per time
   tier; retrieve lexical and semantic candidates in parallel and fuse them (reciprocal rank
   fusion) before the light ranker. Freshness requires the ANN index to accept inserts; deletes
   still go through the same visibility layers.

   </details>

8. **How many shards, and why 16?**
   <details><summary>Answer</summary>

   Shard size is set by RAM per node (700 GB / 44 GB per shard) and recovery time (copying 44 GB
   takes minutes); shard count multiplies fan-out: at a 1% per-shard hiccup rate, 16 shards make
   15% of queries wait on a slow one versus 63% at 100. Choose the fewest shards that fit RAM,
   then scale throughput with replicas.

   </details>

9. **How do engagement counts stay fresh for ranking without reindexing?**
   <details><summary>Answer</summary>

   They live in per-segment forward arrays, overwritten in place by a stream of `Engagement`
   events (coalesced per post per few seconds). They are features, not postings, so updates
   never touch the inverted index.

   </details>

### Variants to practice

1. **Search must also cover protected (followers-only) posts and the viewer's direct messages.**

   <details><summary>What changes</summary>

   Section 1 excluded private content, and the design depends on that: one global index, a
   viewer-independent results cache, and visibility applied as a filter after retrieval. A viewer
   can see the protected posts of perhaps tens of accounts out of hundreds of millions, so
   retrieving from a global index and filtering would discard almost every candidate and never fill
   a page. The decision that flips is the partitioning key for private content: DMs go into a
   per-user index partitioned by user (one partition per query, the Gmail shape), and protected
   posts into an index partitioned by author, queried for the viewer's followed protected authors
   (the "partition by author" row of 6.1, now primary) and merged with public results
   ([`partitioning`](../partitioning/)). The results cache can only hold the public part, and an
   unfollow or block must revoke access within the 60 s deletion SLO, so the author filter becomes
   per viewer ([`security`](../security/)).

   </details>

2. **Posts become editable at any time, and search must match only the current text within 10 s of an edit.**

   <details><summary>What changes</summary>

   Postings are append-only, so an edit is a tombstone on the old local doc id plus an append of the
   new version, idempotent by `(post_id, version)`. The trap is time: the design assumes a post
   lives in the segment of its arrival, so tiers, segment pruning and Latest's early termination all
   walk arrival order, and a 3-year-old post edited today lands in today's segment with its old
   `created_at`. The decision that flips is "segment time = post time": Latest must not surface the
   edit as new, so either index edits into a small overlay segment that is merged by `created_at`
   during the backward walk, or re-insert into the tier that owns the original date. Archive
   segments now need a per-segment `post_id → live doc id` map and tombstones, so a delete or edit
   on the 60 TB archive is no longer rare, and daily compaction must physically drop superseded
   versions ([`search_geo`](../search_geo/) section 6).

   </details>

3. **A research and compliance product sends half of all queries over the full 1-trillion-post archive, with date ranges and exact total match counts.**

   <details><summary>What changes</summary>

   Archive queries were ~2% and cost bounded by $k/s$; exact totals were refused because they force
   a full traversal (6.3). Now the archive's 55 nodes per replica, sized for storage, become
   query-bound: a full-range count traverses every matching posting in every time slice, with no
   early termination and no WAND. The decision that flips is the interaction model: counts come from
   pre-aggregated (term, day) → count tables built by the daily archive job, so a 10-year count is a
   sum of ~3,650 rows per term, while full result sets become asynchronous export jobs over time
   slices with quotas, not 300 ms interactive queries
   ([`stream_processing`](../stream_processing/)). Boolean combinations cannot be summed from
   per-term counts, so either restrict exact counts to single terms and phrases or run them as batch
   jobs, and say which in the API.

   </details>

4. **Top must be personalized: posts from accounts the viewer follows, and the engagement of their network, rank first.**

   <details><summary>What changes</summary>

   Each shard returns its top 50 by a viewer-independent cheap score, so a relevant post from a
   followed account with little global engagement is cut at the shard and no later ranker can
   recover it: personalization in the blender comes too late. The decision that flips is the first
   stage, and there are two ways to make it viewer-aware. Send viewer context to every shard, for
   example a Bloom filter of the viewer's ~1,000 followed author ids (about 1.2 KB at 10 bits each,
   [`probabilistic`](../probabilistic/)) that the cheap score boosts, which makes every shard
   response viewer-specific and kills the results cache for Top; or keep the viewer-independent
   candidates cached and add a second retrieval over an author-partitioned index of followees'
   recent posts, merged before ranking. The second keeps the fan-out cacheable, but either way every
   Top query is now reranked per viewer, so ranker cores scale with all Top traffic, not just cache
   misses; weigh that against the 16-nodes-per-10-points cache lever of section 11.

   </details>

## 15. Real-world references

- **Busch, Gade, Larson, Lok, Luckenbill and Lin, *Earlybird: Real-Time Search at Twitter*
  (ICDE 2012):** in-memory, document-partitioned real-time index; single writer with lock-free
  readers; newest-first traversal (case study 16.3 in [`search_geo`](../search_geo/)).
- **Twitter Engineering, *Building a complete Tweet index* (2014):** a full-archive index built
  offline and served alongside the in-memory real-time index: the two tiers of section 5.
- **Brin and Page, *The Anatomy of a Large-Scale Hypertextual Web Search Engine* (WWW 1998)**
  and **J. Dean, *Challenges in Building Large-Scale Information Retrieval Systems* (WSDM 2009
  keynote):** early Google's term-range "barrels", the later move to document-partitioned
  in-memory serving and faster integer codes.
- **Barroso, Dean and Hölzle, *Web Search for a Planet: The Google Cluster Architecture* (IEEE
  Micro, 2003):** replicated, document-partitioned index serving on commodity machines.
- **Dean and Barroso, *The Tail at Scale* (CACM 2013):** hedged and tied requests for fan-out.
- **Broder et al., *Efficient Query Evaluation using a Two-Level Retrieval Process* (CIKM
  2003)** and **Ding and Suel, *Faster Top-k Document Retrieval Using Block-Max Indexes*
  (SIGIR 2011):** WAND and block-max WAND, built in [`search_geo/inverted_index.hpp`](../search_geo/inverted_index.hpp).
- **Lucene / Elasticsearch near-real-time search:** refresh, translog, segment merging
  (case study 16.2 in [`search_geo`](../search_geo/)).
- **Curtiss et al., *Unicorn* (VLDB 2013)** and **LinkedIn, *Did you mean "Galene"?* (2014):**
  social-graph search and Lucene-based search with offline-built base indexes plus live updates.

Related designs: [08-typeahead.md](08-typeahead.md), [09-web-crawler.md](09-web-crawler.md),
[05-news-feed.md](05-news-feed.md), [15-distributed-message-queue.md](15-distributed-message-queue.md).
