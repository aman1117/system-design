# Design a News Feed (Facebook / Twitter home timeline)

> **Asked at:** Meta, X/Twitter, LinkedIn, Instagram, Pinterest, Google, Amazon, Microsoft, and any company with a social or activity feed · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`caching`](../caching/), [`messaging`](../messaging/), [`partitioning`](../partitioning/), [`databases`](../databases/), [`api_design`](../api_design/), [`reliability`](../reliability/), [`estimation`](../estimation/), [`stream_processing`](../stream_processing/)
> **Prerequisite reading:** the hot-key and cost-model sections of [`caching`](../caching/) (run [`caching/hot_keys.hpp`](../caching/hot_keys.hpp)), the celebrity problem in [`partitioning`](../partitioning/) ([`partitioning/hotkeys.hpp`](../partitioning/hotkeys.hpp)), fan-out and the outbox in [`messaging`](../messaging/), keyset cursors in [`api_design/pagination.hpp`](../api_design/pagination.hpp). Media upload and the CDN are covered in [`27-instagram.md`](27-instagram.md); notifications in [`07-notification-system.md`](07-notification-system.md).

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

The news feed is the canonical "read-heavy, skewed, eventually consistent" problem. Every
candidate draws "fan-out on write vs fan-out on read". What separates levels is whether you can
*derive* where the boundary between them sits, size the timeline cache down to the byte, keep
ranked pagination stable, and say what happens when a 100-million-follower account posts during
the World Cup final.

---

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants to see |
|---|---|---|
| 0–5 | Clarify: follow graph shape (asymmetric follow vs symmetric friends), ranked vs chronological, freshness target, celebrities, media | You find the requirement that drives the design (skewed follower counts) before drawing boxes |
| 5–10 | Estimates: feed QPS, post QPS, fan-out amplification, timeline cache size | Numbers that *decide* things: 25:1 read/write, ~200x write amplification, cache fits in RAM |
| 10–15 | API and data model: post, feed with cursor, follow; posts by author, graph, timeline cache | Opaque cursors, idempotent post, partition keys chosen from access patterns |
| 15–25 | High-level design: write path (post → log → fan-out workers → timelines), read path (timeline → merge → rank → hydrate) | Two clean paths, async fan-out, ids-only cache, hydration as a separate step |
| 25–40 | Deep dives: hybrid push/pull with a derived threshold; timeline cache layout; ranking + stable pagination; hot posts | Trade-offs with arithmetic, not adjectives |
| 40–45 | Failures, 10x scale, multi-region, cost, wrap-up | Graceful degradation (chronological fallback), the main cost lever, what you'd build first |

## 1. Clarify the problem

**Questions to ask, and why each matters:**

| Question | Why it matters |
|---|---|
| Asymmetric follow (Twitter, Instagram) or symmetric friendship (Facebook)? | Asymmetric graphs have accounts with 10^8 followers; symmetric graphs are capped (Facebook caps friends at 5,000), which changes the fan-out problem completely |
| Chronological or ranked? | Ranked feeds need candidate generation, features and a model in the read path, and break naive pagination |
| How fresh must the feed be? | "Within seconds" forbids batch jobs; "within a minute" for celebrities permits pull-on-read |
| Edits, deletes, blocks, private accounts? | Deletes and privacy must apply to feeds already materialized; this decides where filtering happens |

**Functional requirements**

1. A user publishes a post (text, optional media references, visibility).
2. A user follows and unfollows other users.
3. A user loads the **home feed**: posts from accounts they follow (plus later, recommended
   posts), ranked, paginated by infinite scroll, with a "new posts" indicator.
4. A user views another user's **profile timeline** (their posts, newest first).
5. Deleted posts, blocked or muted authors and posts the viewer is no longer allowed to see
   disappear from feeds.

**Non-functional requirements**

| Property | Target | Reasoning |
|---|---|---|
| Feed latency | p50 < 100 ms, p99 < 300 ms server-side (half of the loads, and 99 of 100, are faster) | The first screen; ranking has to fit inside it |
| Post latency | p99 < 500 ms to acknowledge | The author waits on it |
| Freshness | p99 < 5 s from post to followers' feeds for normal authors; < 60 s for the largest accounts | Users notice minutes, not seconds |
| Availability | 99.95% for feed reads, 99.9% for posting | A stale feed beats an error page; reads get the higher target |
| Durability | An acknowledged post is never lost (RPO = 0 within a region) | Posts are user content; timelines are a derived cache |
| Consistency | Eventual for followers; **read-your-writes** for the author | Authors who don't see their own post re-post it |

**Out of scope (say it):** ranking-model training, ads auction, search, direct messages
([`06-chat-system.md`](06-chat-system.md)), notifications ([`07-notification-system.md`](07-notification-system.md)),
media upload/transcoding ([`27-instagram.md`](27-instagram.md)).

## 2. Back-of-the-envelope estimates

Assumptions (state them out loud, they are the knobs): **500 M DAU**, 1 B registered users,
**10 feed loads** per user per day (a page of 20 posts each, pagination included), **0.4 posts**
per user per day, average **200 followees** (so also 200 followers on average, since every edge
has two ends), peak = **3x** average for diurnal traffic, 10–30x for world events
([`estimation`](../estimation/) has the tweets-per-second record case).

**Read QPS** (a day has 86,400 s)

```math
\frac{500\text{M} \times 10}{86{,}400\ \text{s}} = \frac{5\times 10^{9}}{86{,}400} \approx 57.9\text{k feed loads/s avg};\quad \times 3 \approx 174\text{k/s peak}
```

**Write QPS**

```math
\frac{500\text{M} \times 0.4}{86{,}400} = \frac{2\times 10^{8}}{86{,}400} \approx 2{,}315\ \text{posts/s avg};\quad \times 3 \approx 6.9\text{k/s peak}
```

Reads outnumber writes 57,900 / 2,315 = **25:1**, and each read returns 20 posts, so posts are
*read* about 500 times per write.

**Fan-out amplification (push model)**

```math
2{,}315 \times 200 = 463\text{k timeline inserts/s avg};\quad 6.9\text{k} \times 200 \approx 1.39\text{M/s peak}
```

The average hides the tail. One account with 100 M followers posting 10 times a day is
10^9 inserts/day = 11.6 k/s on average *for one account*, delivered as 100 M-insert bursts. If
the top 1,000 accounts average 20 M followers and post 5 times a day, they generate
1,000 × 20 M × 5 = 10^11 inserts/day ≈ **1.16 M/s**, 2.5x the 463 k/s average-based figure.
The average of a product is not the product of the averages: nine users with 10 followers who post
once and one with 1,000 followers who posts ten times make 10,090 inserts, while the averages (109
followers, 1.9 posts) predict 2,071. The most-followed accounts also post the most, so total fan-out
is dominated by the head of the distribution. Celebrities are the problem, not the average user.

**Storage**

| Item | Arithmetic | Result |
|---|---|---|
| Post row | id 8 B + author 8 B + created 8 B + text ~140 B avg (UTF-8) + media refs, flags, counters ~100 B | ~300 B |
| Posts per year | 2×10^8 × 365 × 300 B = 21.9 TB; × 3 replicas | **~66 TB/year** |
| Follow graph | 10^9 users × 200 edges = 2×10^11 edges; two directions × 16 B (two ids) = 6.4 TB; × 2 index overhead × 3 replicas | **~38 TB** |
| Media | 20% of posts carry 1 MB of renditions: 2×10^8 × 0.2 × 1 MB | 40 TB/day, see [`27-instagram.md`](27-instagram.md) |

**Timeline cache (the number that shapes the design)**

Store **ids, not posts**: (post_id 8 B, author_id 8 B) = 16 B per entry, capped at **800**
entries per user, only for active users:

```math
500\text{M} \times 800 \times 16\ \text{B} = 6.4\ \text{TB raw};\quad \times 2 \text{ replicas} = 12.8\ \text{TB}
```

At ~100 GB usable per cache node that is **~130 nodes**. If you naively used a Redis sorted set
per user (800 entries exceed the default `zset-max-listpack-entries` of 128, so Redis switches
to a skiplist at roughly 80 B per entry), the same data costs 500 M × 800 × 80 B = 32 TB per
copy: **5x** more RAM for the same information. Data structure choice is a cost decision.

**Read fan-out per feed load:** 1 timeline read + 20 post lookups + ~20 author lookups + ~20
counter lookups ≈ 60 keys, batched into ~4 multi-gets. At peak: 174 k × 60 ≈ **10 M key
lookups/s**, ~700 k cache RPCs/s. This, not the timeline, is the read-side load.

**Bandwidth:** a hydrated page is ~20 KB of JSON: 174 k × 20 KB = 3.5 GB/s = **28 Gb/s** peak API
egress. Media thumbnails: 20 posts × 20% × 200 KB = 0.8 MB per load; 57.9 k × 0.8 MB = 46 GB/s
= **~370 Gb/s** average, served by a CDN.

**Machines:** feed service at ~2 k loads/s per box at 60% target utilization: 174 k / (2 k × 0.6) =
145 boxes at peak. **Capacity policy A** (keep the SLO-safe 60% even after losing one of 3 zones;
policy B would instead accept ~85% emergency utilization during the loss, see
[`estimation`](../estimation/) `servers_needed` and [`principal`](../principal/) section 11): with
$z = 3$ zones the two survivors carry everything, so the fleet needs $z/(z-1) = 1.5$ times that,
plus two spare boxes (N+2) per zone: 145 × 1.5 + 3 × 2 ≈ **224 boxes** (the cheat-sheet formula in
[`README.md`](README.md) section 5.1). Fan-out workers at ~50 k pipelined inserts/s each: 1.39 M /
(50 k × 0.6) ≈ 47 workers, with no zone-loss factor on purpose: a lost zone shows up as Kafka lag
(freshness) for the minutes the autoscaler needs, not as errors, so the async tier buys its headroom
on demand.

**So what.** (1) Reads dominate 25:1, so precompute: the read path must be a few cache
lookups. (2) Push costs ~200 inserts per post on average but 10^8 for one celebrity post, so the
design is a **hybrid**, and section 6.1 derives the threshold. (3) The ids-only timeline cache
fits in ~13 TB of RAM; cache *layout* is a 5x cost lever. (4) Hydration (10 M lookups/s) and
media egress (~370 Gb/s), not the timeline itself, are the dominant read costs.

## 3. API design

Public REST/JSON at the edge, gRPC between services ([`api_design`](../api_design/)).

**Publish a post** (idempotent: a mobile client retries after a timeout and must not double-post):

```http
POST /v1/posts
Authorization: Bearer <token>
Idempotency-Key: 7c1e9a52-4f0b-4c1f-9d7e-2b8b51f0a3d1

{ "text": "Ship it.", "media_ids": ["m_8812"], "visibility": "public", "reply_to": null }
```

```json
201 Created
{ "post_id": "1790012345678901248", "author_id": "42", "created_at": "2026-11-18T12:00:00.123Z",
  "visibility": "public", "status": "published" }
```

The key is stored with a request fingerprint as in [`api_design/idempotency.hpp`](../api_design/idempotency.hpp):
a retry replays the stored 201; the same key with a different body gets 422; a concurrent
duplicate gets 409. Post IDs are 64-bit, time-ordered and returned as **strings** (JavaScript
loses integers above 2^53).

**Load the home feed**

```http
GET /v1/feed?limit=20&cursor=eyJzIjoiZnNfOTEiLCJvIjoyMH0.sig
```

```json
200 OK
{
  "items": [
    { "post_id": "1790012345678901248",
      "author": { "id": "42", "handle": "ada", "display_name": "Ada", "avatar_url": "https://cdn.example.com/a/42/v3_96.webp" },
      "text": "Ship it.", "media": [{ "type": "image", "url": "https://cdn.example.com/m/8812/1080.webp", "w": 1080, "h": 1350 }],
      "created_at": "2026-11-18T12:00:00.123Z",
      "counts": { "likes": 1203, "replies": 87 }, "viewer": { "liked": false },
      "source": "in_network" }
  ],
  "next_cursor": "eyJzIjoiZnNfOTEiLCJvIjo0MH0.sig",
  "feed_session": "fs_91"
}
```

- The **cursor is opaque and signed** (base64url JSON + HMAC, bound to the user and expiring, as
  `CursorCodec` in [`api_design/pagination.hpp`](../api_design/pagination.hpp)); it encodes a feed
  session id and an offset into that session's ranked list (section 6.3). Clients cannot forge
  or edit it, so you can change the encoding later.
- "New posts" indicator: `GET /v1/feed/new?since=<feed_session>` returns a count; the client
  polls every 60 s while foregrounded (cheap: one timeline head read), or receives a hint over an
  existing real-time connection.

**Profile timeline:** `GET /v1/users/{id}/posts?cursor=...`, keyset on `(created_at, post_id)`,
never offsets (`offset_page` vs `keyset_page`).

**Follow / unfollow:** `PUT /v1/me/following/{user_id}` (204; idempotent by construction: PUT of
the same edge twice is a no-op) and `DELETE /v1/me/following/{user_id}`.

**Delete:** `DELETE /v1/posts/{id}` → 204; filtering at hydration hides it at once (section 6.4).
Internally, the fan-out and timeline services speak gRPC (`Timeline.Append(user_ids, entry)`,
`Timeline.Get(user_id, max_post_id, limit)`) with deadlines.

**Rate limits and errors:** per-user token buckets ([`reliability/rate_limiters.hpp`](../reliability/rate_limiters.hpp))
on posting (e.g. 50 posts/hour) and following (e.g. 400 follows/day) stop spam accounts from
weaponizing fan-out; 429 with `Retry-After`. Errors use a machine-readable `code`
(`POST_TOO_LONG`, `MEDIA_NOT_READY`, `RATE_LIMITED`).

## 4. Data model and storage choice

**Posts**: system of record, sharded by `author_id`, so a profile timeline is a single-shard
range scan. The post ID embeds the **logical shard**, Instagram-style (41 bits time, 13 bits
logical shard, 10 bits sequence; `instagram_id` in [`partitioning/ids.hpp`](../partitioning/ids.hpp)),
so `GET post by id`, the hydration hot path, routes without a lookup table.

```sql
-- MySQL/PostgreSQL, 4,096 logical shards on ~64 physical primaries (+2 replicas each)
CREATE TABLE posts (
  post_id     BIGINT PRIMARY KEY,          -- time-ordered, contains logical shard
  author_id   BIGINT NOT NULL,
  created_at  TIMESTAMP(3) NOT NULL,
  text        VARCHAR(1120),               -- 280 chars x up to 4 bytes
  media_ids   JSON,
  visibility  TINYINT NOT NULL,            -- public, followers, private
  reply_to    BIGINT NULL,
  deleted_at  TIMESTAMP(3) NULL,
  KEY by_author (author_id, post_id DESC)
);
```

**Follow graph**: two denormalized adjacency tables, because both directions are hot:
`following` (who do I follow: feed rebuild, celebrity merge) and `followers` (who follows me:
fan-out). Partitioned by the first id. A celebrity's follower list is **split into chunks**
`(followee_id, chunk_no)` of 10 k ids so fan-out can be parallelized and no partition holds
100 M rows (the "split the entity" mitigation in [`partitioning`](../partitioning/)).

Tables: `following(follower_id → followee_id)`, `followers((followee_id, chunk_no) →
follower_id)`, `follower_counts(user_id → count, is_push_eligible)`. A graph-aware cache
(TAO-style write-through, [`caching`](../caching/)) fronts both.

**Timeline cache** (Redis or Memcached-style KV, not durable, rebuildable):

| Key | Value | Notes |
|---|---|---|
| `tl:{user_id}` | packed array of (post_id, author_id, flags), newest first, ≤ 800 | 16 B/entry; delta-encoding the post ids alone saves only ~10% (section 6.2) |
| `recent:{author_id}` | last 100 post ids of every author who posted in the last ~30 days | ≤ 800 B each, ~100–200 GB in total; for **pull-mode** authors very hot: replicated, in-process L1 |
| `fs:{user_id}:{session}` | ranked list of ~500 post ids for one feed session | TTL 30 min |
| `post:{post_id}` | serialized post | hydration cache, look-aside with leases |

**Why these stores.** Posts are written at only ~7 k/s peak and read mostly from cache, so a
boring, well-understood sharded relational store wins: transactions for the outbox, secondary
index for profiles, mature tooling (Vitess-style resharding). A wide-column store
(Cassandra/ScyllaDB with `((author_id), post_id DESC)`) is equally valid; pick the one your
team operates. The timeline is a **derived cache**: if it is lost you rebuild it, so paying for
durable replicated storage of 6.4 TB × 3 is waste.

**Access patterns**

| Access pattern | Rate (peak) | Served by | Key |
|---|---|---|---|
| Read home timeline ids | 174 k/s | timeline cache | `tl:{viewer}` |
| Read celebrity recent posts | 174 k × ~20 followed celebrities, mostly L1 hits | recent-posts cache | `recent:{author}` |
| Hydrate posts | ~3.5 M/s keys | post cache → posts DB on miss | `post:{id}` → shard from id |
| Append to timelines (fan-out) | 1.39 M/s | timeline cache | `tl:{follower}` |
| List followers of author | 6.9 k/s posts × chunks | graph store | `(followee_id, chunk)` |
| Profile timeline | ~20 k/s | posts DB (single shard) + cache | `(author_id, post_id DESC)` |
| Rebuild a timeline on miss | ~1–2 k/s (cold logins) | following + per-author recent posts | `following[viewer]` |

## 5. High-level design

```mermaid
flowchart LR
    C["Mobile / web client"] --> GW["API gateway<br/>auth, rate limits"]
    GW --> PS["Post service"]
    GW --> FS["Feed service<br/>stateless"]
    PS --> PDB[("Posts DB<br/>sharded by author")]
    PDB -->|"outbox / CDC"| K["Kafka: post-events<br/>keyed by author_id"]
    K --> FO["Fan-out workers"]
    FO --> GR["Graph service<br/>followers, chunks"]
    FO -->|"push: append ids"| TL[("Timeline cache<br/>ids only, 800 per user")]
    FO -->|"every author"| RC[("Recent posts<br/>per author")]
    K --> SI["Search indexer,<br/>notifications, ranking features"]
    FS --> TL
    FS --> RC
    FS --> CG["Candidate sources<br/>out-of-network"]
    FS --> RK["Ranker<br/>light then heavy"]
    FS --> HC[("Post and user cache<br/>look-aside, leases")]
    HC -.->|"miss"| PDB
    FS --> SS[("Feed sessions<br/>ranked ids, TTL 30 min")]
    C -->|"media"| CDN["CDN"]
```

**Write path.** The post service inserts the post and an outbox row in one transaction, then
returns 201. A CDC relay (log tailing, [`messaging/outbox.hpp`](../messaging/outbox.hpp)) publishes
`PostCreated` to Kafka keyed by `author_id`, so one author's events stay ordered. Fan-out
workers first append the post to `recent:{author}` (kept for every recently active author:
timeline rebuilds, follow backfills and the pull merge all read it), then look up the author's
follower count: below the threshold they page through follower chunks and append
`(post_id, author_id)` to each follower's timeline; above it they stop there. The same event
feeds the search indexer, notifications and feature pipelines: one log, many independent
consumer groups ([`messaging`](../messaging/)).

```mermaid
sequenceDiagram
    participant A as Author app
    participant P as Post service
    participant DB as Posts DB
    participant R as CDC relay
    participant K as Kafka post-events
    participant F as Fan-out worker
    participant G as Graph service
    participant T as Timeline cache
    A->>P: POST /v1/posts with Idempotency-Key
    P->>DB: BEGIN, insert post, insert outbox row, COMMIT
    P-->>A: 201 Created, post_id
    R->>DB: tail binlog
    R->>K: PostCreated keyed by author_id
    K->>F: consume, partition of author
    F->>T: append post_id to recent list of author
    F->>G: follower count and chunk list
    alt push author, below threshold
        loop each chunk of 10k followers, in parallel
            F->>G: read chunk, drop inactive 30d+
            F->>T: pipelined append post_id to tl of each follower
        end
    else pull author, above threshold
        F->>F: no per-follower writes, readers merge the recent list
    end
    F->>K: commit offset after all chunks done
```

Fan-out is **at-least-once**: a worker crash replays the event, so appends must be idempotent.
The packed array dedupes by `post_id` on insert (the list is sorted by time-ordered ID, so a
duplicate lands next to its twin and one comparison finds it).

**Read path.** The feed service reads `tl:{viewer}` (ids), merges `recent:{a}` for each followed
pull-mode author (in-process L1 hits), adds out-of-network candidates, filters (blocks, mutes,
deleted, visibility), ranks, stores the ranked ids as a feed session, hydrates the first 20 and
returns.

```mermaid
sequenceDiagram
    participant C as Client
    participant F as Feed service
    participant T as Timeline cache
    participant RC as Recent posts and L1
    participant RK as Ranker
    participant H as Post cache
    participant S as Feed sessions
    C->>F: GET /v1/feed, no cursor
    F->>T: get tl of viewer, up to 800 ids
    F->>RC: multi-get recent of followed pull authors
    F->>F: merge, dedupe, filter blocks, mutes, tombstones
    F->>RK: score about 1,000 candidates
    RK-->>F: ranked ids
    F->>S: store ranked list as session fs_91, TTL 30 min
    F->>H: multi-get first 20 posts and authors
    H-->>F: posts, misses filled from DB under a lease
    F-->>C: 20 items + cursor for fs_91 offset 20
```

**Latency budget (p99 300 ms):** timeline + recent multi-get 10 ms; merge and filter 10 ms;
feature fetch 40 ms; ranking ~1,000 candidates 80 ms; hydration 30 ms; serialization and
network 30 ms; ~100 ms of slack for tail effects (with ~4 cache shards per load, each slow 1% of the
time, a load meets a slow one with chance $1 - 0.99^4 = 0.04$: the fan-out-tail formula in
[`estimation`](../estimation/)).

## 6. Deep dives

### 6.1 Fan-out on write, on read, or hybrid, and where exactly the line is

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| **Push** (fan-out on write) | On post, append the id to every follower's timeline | Reads are one key lookup; latency independent of followee count | Write amplification = follower count; 10^8 inserts for a celebrity post; wasted work for inactive followers | Most authors; read-heavy products |
| **Pull** (fan-out on read) | On read, fetch recent posts of every followee and merge | No write amplification; always fresh; deletes trivially honored | Read cost = followees × lookups; 200-way scatter-gather per load, tail latency grows with fan-out | Small scale, or when you have an in-memory index per user (Facebook Multifeed, LinkedIn FollowFeed) |
| **Hybrid** | Push for normal authors, pull for authors above a follower threshold; merge at read | Bounds write amplification and read fan-out | Two code paths; merge logic; threshold tuning | Asymmetric graphs at scale (Twitter-like) |
| **Per-edge selective** | Decide push or pull per (producer, consumer) pair by comparing the producer's post rate with the consumer's read rate | Minimizes total cost provably: the total is a sum with one separate term per edge, so the cheaper choice on every edge gives the cheapest sum (Feeding Frenzy, SIGMOD 2010) | Per-edge state and complexity | Refinement once the hybrid exists |

**Derive the cost per edge.** For one follow edge, push costs one insert *per post* by the
author; pull costs one extra lookup *per feed load* of the follower. With $p$ posts/day by the
author, $r$ feed loads/day by the follower, and an insert as expensive as a lookup ($\iff$ reads
"exactly when"):

```math
\text{push cheaper} \iff p < r \qquad (0.4 \text{ posts/day} \ll 10 \text{ loads/day} \Rightarrow \text{push wins 25x for typical authors})
```

That says push almost everywhere, which is right for the *count* of operations but wrong for
celebrities, because operations are not equal:

- A celebrity's push writes go to **100 M distinct keys** in one burst: with the fan-out fleet's
  1.39 M inserts/s, one post occupies the whole fleet for 72 s and delays everyone else's posts.
- A celebrity's pull reads all hit **one key**, `recent:{author}`. One hot key is the easiest
  thing in caching to serve: an in-process L1 with a 1 s TTL turns 174 k reads/s into
  ~220 fetches/s (one per feed server per second), as measured by `hot_keys.hpp` (a 100-key L1
  absorbed 44% of all reads and flattened shard load from 3.03x to 1.25x the mean).

**Pick the threshold from a budget, and the budget from the SLO that binds.** The threshold is
the share $s$ of peak fan-out capacity $C$ that one post may use, times the window $T$ it may use
it for: $F_{\max} = s \cdot C \cdot T$, linear in the budget you choose. Here the binding SLO is
freshness, so let a single post use at most 10% of fan-out capacity (140 k inserts/s) and finish
within the 5 s freshness target:

```math
F_{\max} = 0.1 \times 1.39\text{M/s} \times 5\ \text{s} \approx 700\text{k followers}
```

So: **push below ~500 k–1 M followers, pull above**, with a few thousand pull-mode accounts. The
read side pays ~20 extra L1 lookups per load (the typical user follows a handful to a few dozen
of them). A stricter **isolation** budget, "one post may never take more than 1% of the fleet
for 1 s", gives $0.01 \times 1.39\text{M} \times 1 \approx 14\text{k}$ followers: 50x lower,
so far more accounts become pull and every load merges many more `recent:` lists. Use it only
if fan-out capacity, not freshness, is what binds (for example during a world event, when the
threshold can be lowered temporarily). The worked interview in
[`../principal/`](../principal/README.md) section 8 uses these same assumptions and derives the
threshold the same way (`estimation_drill.celebrity_threshold` prints both budgets). Two refinements:

- **Skip inactive followers.** Push only to followers active in the last 30 days (a bit per
  follower in the chunk). If 40% of edges are dormant, 463 k/s becomes 278 k/s; a dormant
  user's timeline is rebuilt by pull when they return (section 6.2).
- **Hysteresis.** An account crossing 1 M followers flips to pull, but it must not flap at
  999,999. Flip at 1 M, flip back at 800 k, and backfill when switching to push.

**Choice:** hybrid with a derived threshold, active-only push, idempotent appends. This is what
Twitter described publicly for its home timelines (fan-out into in-memory timelines, with the
highest-follower accounts handled differently).

### 6.2 The timeline cache: what to store, how much, and what happens on a miss

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Store full posts in each timeline | Fan out the post body | No hydration | 300 B × 200 copies per post; edits/deletes must touch every copy | Never at scale |
| **Ids in RAM, capped** | `tl:{user}` = packed (post_id, author_id), ≤ 800 | 16 B/entry, 6.4 TB total; edits free (hydrate later) | Hydration step; cap limits deep scroll | Default |
| Ids in a durable store (Cassandra, RocksDB) | Same, on SSD | Survives restarts; cheap per GB | ~1 ms reads, compaction load from 1.4 M inserts/s | When RAM cost dominates and p99 allows |
| No materialization, per-user index of followees' actions | Aggregators query leaf servers holding recent actions, rank at read | No fan-out at all | A specialized in-memory index fleet | Facebook Multifeed style, symmetric graphs |

**Sizing and the cap.** 800 entries at 0.4 posts/day/followee × 200 followees = 80 inserts/day
per user, so 800 covers ~10 days, far beyond what anyone scrolls. A user who scrolls past it falls
back to pull for older pages (rare and acceptable).

**Layout.** A packed array per user (append = read-modify-write via a server-side script, or a Redis
list of 16-byte strings with `LPUSH` + `LTRIM`) costs 16–25 B per entry; a sorted set costs ~80 B.
Storing only the difference from the previous post id (delta-varint, 7 useful bits per byte) saves
less than it seems: a timeline gets one post every $86{,}400 / 80 = 1{,}080$ s, about $2^{20}$ ms,
and the 23 shard and sequence bits below the millisecond make that a difference of about $2^{43}$,
so ~7 B per id and ~15 B per 16 B entry. The real saving needs the author id gone too: 16 → ~7 B,
**2.4x**, but then block and mute filters by author can run only after hydration. Choose the packed
array: **12.8 TB vs 64 TB** for two copies, \$128 k vs \$640 k per month at \$10/GB-month (section
11).

**Misses.** Cache nodes fail and users return after months. A miss triggers a **rebuild**:
read `following[viewer]` (200 ids), multi-get `recent:{a}` for each, merge the newest 800.
That is ~200 lookups, ~20 ms when parallelized. Two dangers:

1. **Rebuild storms.** When a cache node holding 1/130 of timelines dies, 500 M / 130 ≈ 3.8 M
   users rebuild on their next load. Spread over ~1 h of their natural traffic it is ~1 k
   rebuilds/s (fine); if you restart *all* nodes, it is a stampede on the graph and posts DB.
   Replicate the cache (2 copies, read from the survivor), rate-limit rebuilds per shard, and
   serve a degraded "recent posts from your top 50 followees" while rebuilding
   ([`reliability`](../reliability/) load shedding).
2. **The rebuild-vs-append race.** A rebuild reads followees' recent posts at time $t_0$ and
   writes the merged list at $t_1$; a fan-out append that lands in between is overwritten and
   that post never appears (a fan-out worker will not retry an append that succeeded). The same
   stale-set race as [`caching/races.hpp`](../caching/races.hpp), with a timeline instead of a
   value. Fix: the rebuild **merges** into whatever is there (union by `post_id`, keep the newest
   800) in one server-side script, or writes conditionally on a per-timeline version that every
   append bumps; and coalesce concurrent rebuilds of one user (several devices opening the app)
   into one with a per-user singleflight lock.

### 6.3 Ranking and pagination that does not shuffle under the user

**The problem.** A ranked feed re-scored on every page request changes order between page 1 and
page 2: posts jump pages, so users see duplicates or miss items. Keyset pagination on
`post_id` works for chronological feeds only.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Chronological, keyset cursor on `post_id` | `WHERE post_id < cursor` over the merged timeline | Stable, cheap, no session state | No ranking | Chronological products, "Following" tab |
| Re-rank every page, exclude seen ids | Pass seen ids in the cursor or server-side | Fresh | Cursor grows; ranking cost per page | Small pages, few pages |
| **Ranked snapshot per session** | Rank ~1,000 candidates once, store ~500 ids as `fs:{user}:{session}`, pages are offsets into it | Stable pages, ranking cost paid once | 2–8 KB of session state per active session; stale after 30 min | Default for ranked feeds |

**Choice:** ranked snapshot. Session state: 500 ids × 8 B = 4 KB; with ~10 M concurrent
sessions at peak that is 40 GB, trivial. Pull-to-refresh creates a new session. The new-posts
indicator compares the timeline head with the session's newest candidate.

**Ranking pipeline.** Candidate generation (~1,000: in-network from the timeline and pull
authors, out-of-network from embeddings/graph walks) → **light ranker** (cheap model, prune to
~200) → **heavy ranker** (neural model on features: author affinity, engagement predictions,
recency, media type) → **policy layer** (diversity: no more than 2 consecutive posts from one
author; in-network/out-of-network balance; integrity filters) → ads blended. Twitter's 2023
write-up of its "For You" pipeline describes the same shape: ~1,500 candidates, roughly half
in-network, a ~48 M-parameter neural ranker, then heuristic filters.

**Fallback.** If the ranker times out (deadline 80 ms, [`reliability`](../reliability/)), return
the merged candidates **chronologically**. A slightly worse feed is better than a 500. Track the
fallback rate as an SLI.

### 6.4 Hydration, hot posts, counters and deletes

**Hot posts.** A viral post appears in 50 M feeds within minutes: `post:{id}` is the hottest key in
the system. With Zipf α ≈ 1, the top key alone can be several percent of all hydration traffic
([`partitioning`](../partitioning/) derives its share, $1/H$ with
$H = 1 + 1/2 + \dots + 1/n \approx \ln n + 0.58$: for $n = 10^8$ posts $H = 19$, so 5%), and
whichever shard holds it runs hot regardless of how many shards you add.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| In-process L1 (100–10 k keys, 1 s TTL) | Each feed server caches the hottest posts | Absorbs the top keys; 1 fetch/s/server | 1 s staleness on counts and edits | Always, for read-hot keys |
| Hot-key replicas `post:{id}#r` | Write r copies, read a random one | Spreads one key over r shards | r writes per update | Hot keys that change often |
| Leases + stale-while-revalidate | First misser fills; others wait or get stale | No stampede on expiry | Waiters see fill latency | Every look-aside fill ([`caching/stampede.hpp`](../caching/stampede.hpp)) |

**Counters.** Like counts on a viral post take ~10^4 writes/s on one row. Write likes to a
sharded counter (`likes:{post}#{0..15}`, salted as in [`partitioning/hotkeys.hpp`](../partitioning/hotkeys.hpp))
or to a log aggregated every second by a stream job ([`stream_processing`](../stream_processing/));
the displayed count is approximate by design ("1.2K").

**Deletes and privacy.** Do not chase 100 M timeline entries to remove a deleted post. Write a
tombstone (`deleted_at`), invalidate `post:{id}`, and **filter at hydration**: a deleted,
blocked, or no-longer-visible post is dropped before ranking or before rendering. The timeline
entries age out under the 800 cap. The same read-time filter handles blocks, mutes and
private-account changes, which keeps the write path dumb and the privacy decision in one place.

**Read-your-writes for the author.** Fan-out takes up to seconds; the author's own feed load
merges `recent:{self}` (or the last post id from the client) so their post appears immediately.

## 7. Scaling and evolution

| Scale | What breaks | Fix |
|---|---|---|
| **10x** traffic and users | Fan-out ~14 M inserts/s peak; timeline RAM ~128 TB for two copies; hydration ~100 M keys/s | Lower the push threshold, push only to followers active in 7 days, drop the author ids and delta-encode the post ids (~2.4x, section 6.2), put the timeline tail on a flash-backed tier (CacheLib-style), bigger L1s |
| 10x ranking | Ranker becomes the largest compute line | Cache rankings for 1–5 min per user, distill the heavy model, smaller candidate sets |
| **100x** | Single-region graph store and posts DB | Multi-region, users and posts homed by region (below) |
| Events (World Cup) | 25x posting bursts, fan-out lag | Kafka absorbs the burst; prioritize authors with the most *active* followers; temporarily raise the pull share |

**Multi-region.** Each user has a home region. Posts are written in the author's home region and
replicated asynchronously (Kafka mirroring of `post-events`); each region runs its own fan-out
into timelines **for users homed there**, so a post is fanned out once per region, not once per
follower across oceans. A cross-region follow costs one event copy per region (~5 regions), not
one per follower. The graph store replicates globally (read-mostly). On a region failure, users
fail over to another region whose timelines for them are cold: serve pull-built feeds and
rebuild lazily; an RPO of seconds for posts is acceptable only if the product says so (state it).

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Timeline cache node dies | Health checks; miss rate per shard | Replica serves; rebuild-on-miss rate-limited; degraded pull feed | None or a slightly older feed |
| Fan-out workers lag (Kafka consumer lag) | Lag in seconds per partition; canary-post freshness | Autoscale workers; prioritize small-follower authors; shed fan-out to dormant users | New posts appear late |
| Ranker slow or down | Deadline exceeded rate | Chronological fallback; circuit breaker ([`reliability/resilience.hpp`](../reliability/resilience.hpp)) | Less relevant feed, still fast |
| Posts DB shard primary fails | Replication health, write errors | Semi-sync replica promotion (~30 s); posting returns 503 with retry for that shard | Some authors can't post for seconds |
| Graph store down | Error rate | Fan-out pauses (events wait in Kafka, retention of days); feeds served from existing timelines | Freshness only |
| Poison event crashes fan-out | Repeated failure at one offset | Retry topic then DLQ ([`messaging`](../messaging/)); alert on DLQ depth | One post not fanned out until redriven |
| Region loss | Synthetic probes, GSLB | Fail users over; pull-built feeds; rebuild timelines | Seconds of lost posts if async replication |

The design property to say out loud: **every derived structure (timelines, sessions, recent
lists, counters) can be rebuilt from the posts table and the graph**, so cache loss degrades
latency and freshness, never correctness.

## 9. Security, privacy and abuse

- **Authorization at read time.** Visibility (private account, followers-only, blocked) is
  checked during hydration, not only at fan-out, because follow edges and settings change after
  fan-out. Hydration fails closed: if the visibility check errors, drop the post.
- **Deletion and GDPR.** Tombstone immediately, invalidate caches, purge from the posts DB,
  search index, feature stores and backups within the regulatory deadline; derived timelines
  age out. Keep a deletion log so replays of old events do not resurrect content.
- **Fan-out abuse.** Bots that follow millions or post in bursts weaponize the push path.
  Per-user rate limits on posts and follows, follow-velocity anomaly detection, and fan-out
  only to followers who pass integrity checks.
- **Ranking manipulation and scraping.** Engagement rings target the ranker (weight engagement
  by account trust; integrity classifiers on `post-events` can down-rank after publication);
  scrapers harvest the graph (per-account and per-device limits, opaque cursors).

## 10. Observability and SLOs

| SLI | SLO | How measured |
|---|---|---|
| Feed availability | 99.95% of `GET /v1/feed` return 2xx in < 1 s | Load balancer logs |
| Feed latency | p99 < 300 ms | Server histograms (merge sketches, never average percentiles: nine servers with a p99 of 10 ms and one of 1,000 ms average to 109 ms, while 1 load in 10 is on the slow one: [`observability`](../observability/)) |
| Freshness | p99 < 5 s post → in followers' timelines | **Canary accounts** that post every minute and followers that poll; plus `now - event_time` at append |
| Ranked-feed quality guardrail | Chronological fallback rate < 0.5% | Counter on fallbacks |
| Empty-feed rate | < 0.1% of loads for users with ≥ 1 followee | Counter |

Dashboards: fan-out lag per partition, push/pull insert rates, rebuild rate per shard, hot-key
top-k, hit ratios, ranker timeouts. Page on multi-window burn rates (errors now ÷ errors the SLO
allows) of the availability and freshness SLOs ([`observability/slo.hpp`](../observability/slo.hpp)),
not on CPU.

## 11. Cost

Approximate list-price assumptions, labelled: cache RAM all-in **\$10 per GB-month** (the
[`caching`](../caching/) cost model); a 16-vCPU general compute box **\$500/month** (this doc's own assumption: about four of the [cheat sheet's](README.md) ~\$140 4-vCPU VMs, less a modest commitment discount); SSD block storage
**\$0.10 per GB-month**; CDN egress at very high volume **\~\$0.01 per GB** (negotiated; list
prices are several times higher).

| Item | Arithmetic | \$/month |
|---|---|---|
| Timeline cache (packed, 2 copies) | 12,800 GB × \$10 | 128,000 |
| Post/user hydration cache incl. hot-key copies | ~1,000 GB × \$10 | 10,000 |
| Feed service (zone-loss sized, section 2) | 224 boxes × \$500 | 112,000 |
| Ranker (CPU/GPU inference) | ~300 boxes × \$1,000 (assumed) | 300,000 |
| Fan-out workers + Kafka | 50 × \$500 + ~10 brokers × \$1,000 | 35,000 |
| Posts DB (first year, 66 TB growing) | avg ~33 TB (0 to 66 TB, filled evenly) × 1,000 × \$0.10 + 192 DB hosts × \$800 | ~157,000 |
| API egress | 28 Gb/s peak, ~9.3 Gb/s avg = 1.16 GB/s × 2.59 M s = 3.0 PB × \$0.01/GB | 30,000 |
| **Media CDN** | 46 GB/s × 2.59 M s ≈ 119 PB × \$0.01/GB | **~1,190,000** |

**Reading the table.** The total is ~\$2.0 M/month; media delivery is ~60% of it; ranking is the
second lever; the timeline cache is small *only because* it stores packed ids: as sorted sets it
would be \$640 k. Levers in order: (1) image format and size (AVIF/WebP at the displayed resolution
cuts bytes 30–50%, see [`27-instagram.md`](27-instagram.md)); (2) ranker cost per load (cache
rankings for a few minutes, smaller candidate sets); (3) push only to recently active followers
(cuts fan-out and timeline RAM by the dormant fraction); (4) drop the author ids and delta-encode
the post ids (2.4x less timeline RAM).

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | Post, follow, chronological feed; mentions celebrities | Ranked feed with stable pagination, freshness SLO, read-your-writes for author, privacy at read time | Frames the feed as a product surface with a quality guardrail (fallback rate, empty-feed rate); asks which metrics the business optimizes and what must never happen (privacy leaks) |
| Data & storage | Posts table + Redis timelines | Ids-only timelines sized to the byte; graph in both directions; sharded posts with shard-in-ID | Treats every derived structure as rebuildable; picks data layout as a cost lever (packed vs zset 5x); per-region homing of users and posts |
| Scaling | "Fan-out on write, except celebrities" | Derives the push/pull threshold from fan-out capacity and freshness SLO; active-only push; hot-post mitigation | Per-edge cost model (push iff posts/day < loads/day, then corrected for key distribution); plans the 10x and 100x path and multi-region fan-out once per region |
| Failure handling | Retries, replicas | Rebuild-on-miss with rate limits; chronological fallback; idempotent fan-out | Designs degradation modes explicitly (stale, chronological, pull-only), with SLIs for each; rebuild storms and event spikes as named scenarios |
| Cost / operability | Not discussed | Cache sizing and machine counts | Full cost table, identifies media egress and ranking as dominant, orders the levers; canary-post freshness probing |
| Evolution | — | Adding out-of-network candidates | Pipeline designed so new candidate sources, rankers and ads plug in without touching fan-out; migration path from chronological to ranked with A/B and fallback |

**Principal-only insights for this problem**

1. **Operations are not equal: count keys, not ops.** Push wins on raw operation count for
   almost every edge (posts/day ≪ loads/day), yet celebrities must be pulled, because pull
   reads converge on one cacheable key while push writes scatter across 10^8 keys. Saying
   this, with the L1 arithmetic, is the single clearest principal signal.
2. **The timeline is a cache, so design for its loss.** If you can rebuild everything from posts
   and graph, you can store timelines in cheap volatile RAM with no backups, restart freely and
   reshape the layout later. The real engineering is rate-limiting the rebuild.
3. **Privacy belongs on the read path.** Filtering at hydration makes blocks, deletes and
   visibility changes take effect instantly and in one audited place; filtering only at
   fan-out leaks content for days. It costs one extra check per post, which is cheap insurance.
4. **The expensive part is not the feed.** At these assumptions media egress is ~\$1.2 M of a
   ~\$2.0 M monthly bill and ranking is next; optimizing the timeline cache further is
   bikeshedding. A principal spends design time where the money and the user-visible latency are.
5. **Ranking changes the contract.** Moving from chronological to ranked turns pagination into
   session state, introduces a model in the critical path that needs a deadline and a fallback,
   and makes "freshness" a ranking feature rather than an ordering guarantee. Plan the migration
   (both feeds live behind a flag, chronological as permanent fallback) instead of a rewrite.

## 13. Common mistakes and red flags

- Pure fan-out on write "with Kafka to absorb it": ignores that one celebrity post is 10^8
  writes and a minute of the whole fleet.
- Pure fan-out on read with a 200-way scatter-gather on every load and no per-user index: the
  p99 of the slowest of 200 lookups is your feed latency ($1 - 0.99^{200} = 0.87$: 87% of loads meet
  at least one lookup slower than its own p99).
- Offset pagination on a ranked feed (`?page=3`): duplicates and skips as ranking shifts.
- No idempotency on post creation or fan-out appends; double posts on mobile retries.
- Ignoring the author's read-your-writes: "my post disappeared" is the top support ticket.
- Filtering privacy only at fan-out time; forgetting that blocks happen after delivery.
- No degraded mode when ranking or the graph store fails.

## 14. Follow-up questions

1. **A user follows a new account. When do that account's posts appear?**

   <details><summary>Answer</summary>

   Fan-out only affects future posts, so backfill: on follow, append the followee's last N posts
   (from `recent:{author}` or the posts DB) into the follower's timeline, merged by id. It is one
   small async job per follow (follows are ~10^3–10^4/s), idempotent because appends dedupe by
   post id. On unfollow, don't scrub the timeline: filter at read time using the `following`
   set (or a small "recently unfollowed" set), and let entries age out.

   </details>

2. **How do you show the "N new posts" pill without a WebSocket per user?**

   <details><summary>Answer</summary>

   Poll a cheap endpoint every 30–60 s while the app is foregrounded: it reads the head of
   `tl:{user}` and counts ids newer than the session's newest candidate. At 50 M foregrounded
   users / 60 s that is ~830 k/s of single-key reads, cheap compared with feed loads. If the app
   already holds a real-time connection (chat, notifications), send a "feed has new items" hint
   over it instead; never push the posts themselves.

   </details>

3. **How would you implement "edit post"?**

   <details><summary>Answer</summary>

   Timelines hold ids, so an edit is an update of the post row (with a version) plus an
   invalidation of `post:{id}`; every feed shows the new text on its next hydration. Use the
   lease or versioned-delete protocol from [`caching/races.hpp`](../caching/races.hpp) so a slow
   reader cannot repopulate the cache with the pre-edit version. Keep edit history for
   transparency and abuse review.

   </details>

4. **Your freshness p99 jumped from 4 s to 90 s at 20:00. Walk me through debugging.**

   <details><summary>Answer</summary>

   Check Kafka consumer lag per partition: if one partition lags, a single author (keyed by
   `author_id`) is stuck: a big push-mode account whose fan-out is slow, or a poison event being
   retried. If all lag, the fan-out fleet is saturated (an event spike) or the timeline cache
   or graph store slowed down (check their p99 and error rates). Mitigate: move the hot author to
   pull mode, park poison events in a retry topic, add workers, and temporarily skip fan-out to
   dormant followers.

   </details>

5. **Facebook has symmetric friendships capped at 5,000. Does your design change?**

   <details><summary>Answer</summary>

   The celebrity problem mostly disappears for personal profiles (Pages and public figures are
   followed asymmetrically and remain large). With a bounded fan-out and heavy ranking over many
   content types, a pull model with a per-user in-memory index becomes attractive: Facebook's
   Multifeed has aggregators that query leaf servers holding recent actions and rank at read
   time, avoiding fan-out writes entirely. You trade write amplification for a specialized
   read-time index fleet.

   </details>

6. **How do you guarantee a post is never fanned out twice or lost if a worker crashes mid-way?**

   <details><summary>Answer</summary>

   You can't avoid replays with at-least-once delivery, so make effects idempotent: appends
   dedupe by `post_id`. Commit the Kafka offset only after all chunks for the event are done;
   for 1 M-follower authors, track per-chunk completion in a small state table so a replay skips
   finished chunks. The outbox + CDC relay guarantees the event exists if and only if the post
   committed ([`messaging/outbox.hpp`](../messaging/outbox.hpp) shows dual writes losing events under
   crashes).

   </details>

7. **How do you migrate from pure push to hybrid without downtime?**

   <details><summary>Answer</summary>

   Add the read-time merge first (behind a flag, for an empty pull set), then start maintaining
   `recent:{author}` for all authors. Flip accounts to pull mode in descending follower count,
   a cohort at a time, comparing feed contents (shadow reads) between the old and new path.
   Push continues for flipped accounts during a verification window, then stops. Rollback is
   flipping the flag back. Expand, verify, contract.

   </details>

8. **Estimate the cost of one celebrity post in the push model and in the pull model.**

    <details><summary>Answer</summary>

    Push: 100 M appends; at 1.39 M inserts/s that is 72 s of the entire fan-out fleet, plus
    100 M × 16 B = 1.6 GB of timeline RAM per copy. Pull: one append to `recent:{author}`;
    then each of the followers' feed loads does one extra lookup, almost all served from a
    1-second L1 on each of ~224 feed servers, so the cache sees ~220 fetches/s for that key.
    The pull model converts 10^8 scattered writes into one hot read that caching handles.

    </details>

### Variants to practice

1. **The feed is strictly chronological and users can scroll back a full year without gaps.**

   <details><summary>What changes</summary>

   The ranked snapshot of section 6.3 disappears, because a keyset cursor on `post_id` is stable,
   but the 800-entry cap of section 6.2 covers only ~10 days. A year is 80 x 365 = 29,200 entries,
   467 KB per user at 16 B and 234 TB per copy for 500 M users, so RAM is out: either serve older
   pages from a durable SSD timeline store (the third row of the 6.2 table,
   [`storage_engines`](../storage_engines/)), or by pull, merging the 200 followees'
   `(author_id, post_id DESC)` ranges. Because post IDs are time-ordered, one `post_id` cursor
   drives that k-way merge across all followees (take the newest head of the 200 sorted lists, again
   and again), so the cursor stays small. Deep scrolling is rare, so pull is usually the cheaper
   answer; measure the share of loads beyond page 40 (800 entries at 20 per page) before buying 234
   TB.

   </details>

2. **Every post, celebrity posts included, must reach followers' feeds within 1 s p99 (a live-sports
   product).**

   <details><summary>What changes</summary>

   Section 6.1 derives the push/pull threshold from the freshness SLO, so it moves:
   $F_{\max} = 140\text{k/s} \times 1\ \text{s} = 140\text{k}$ followers instead of 700k, many more
   accounts become pull-mode, and each feed load merges more `recent:{author}` lists. The pull
   side's own staleness now counts: a 1 s L1 TTL alone spends the whole budget, so drop it to ~200
   ms (still only ~1,100 fetches/s per hot key from 224 feed servers) or push invalidations to it.
   Polling every 60 s for the "new posts" pill no longer fits; clients get a hint over a persistent
   connection, the gateway tier of [`06-chat-system.md`](06-chat-system.md)
   ([`networking`](../networking/) section 14). The fan-out path (CDC relay, Kafka, workers) gets an
   end-to-end latency budget measured per hop.

   </details>

3. **The timeline RAM budget is cut 10x, from 12.8 TB to about 1.3 TB.**

   <details><summary>What changes</summary>

   Push to 800 entries per active user no longer fits, so the 6.1 trade tilts toward pull: the
   per-author `recent:{author}` lists (100–200 GB, section 4) become the main structure and feeds
   are built at read time. The cost moves from RAM to read fan-out: 174k loads/s x ~200 followees is
   ~35 M list reads/s, 3.5x the hydration load of section 2, affordable only when lists are batched
   per cache shard and the merge runs close to the data (Facebook's Multifeed and LinkedIn's
   FollowFeed are pull designs for this reason). A middle point fits the budget exactly: cap
   timelines at 80 entries, one day of inserts at 0.4 x 200, which is 500 M x 80 x 16 B = 640 GB per
   copy and 1.28 TB for two, and fall back to pull for anything older. The cost model of
   [`caching`](../caching/) section 12 decides between the two.

   </details>

4. **The app must work offline: the last 200 feed items are downloaded to the device and shown on a
   plane.**

   <details><summary>What changes</summary>

   Filter-at-hydration (section 6.4) is no longer enough, because items already on a device were
   hydrated before a later delete, block or visibility change. The sync protocol must carry
   invalidations: on reconnect the device sends the ~200 post ids it holds (1.6 KB) and the server
   answers with those now deleted or invisible to that viewer, stateless and cheap, or the server
   keeps a per-user change log like the inbox log of [`06-chat-system.md`](06-chat-system.md)
   ([`api_design`](../api_design/) section 4 for the cursor). Prefetch is a bandwidth decision: 200
   items at ~1 KB of JSON is 200 KB per sync, but thumbnails (20% of posts at ~200 KB) push it to ~8
   MB, so media prefetch runs on Wi-Fi only. Deletion now has a hard edge you must state: a device
   that never reconnects keeps what it downloaded, so the guarantee covers servers and devices at
   their next sync.

   </details>

## 15. Real-world references

- **Twitter, home timelines (2012).** Raffi Krikorian, *Timelines at Scale*, QCon San Francisco
  2012. Described fan-out of tweets into in-memory (Redis-backed) home timelines that store tweet
  ids, more than 300 k QPS of timeline reads at the time, and separate handling for accounts with
  very large follower counts, whose tweets were merged at read time.
- **Twitter, ranked "For You" (2023).** Twitter Engineering, *Twitter's Recommendation
  Algorithm*, 2023, and the open-sourced code: ~1,500 candidates per request, about half
  in-network and half out-of-network, ranked by a ~48 M-parameter neural network, then
  heuristics and filters for balance and diversity.
- **Facebook, Multifeed.** Engineering at Meta, *Serving Facebook Multifeed: Efficiency,
  performance gains through redesign*, 2015: News Feed built at read time by aggregators that
  query leaf servers holding users' recent activity, ranked per request; the post covers
  disaggregating aggregators (CPU-heavy) and leaves (memory-heavy) onto different hardware.
- **Meta TAO and Memcache.** Bronson et al., *TAO: Facebook's Distributed Data Store for the
  Social Graph*, USENIX ATC 2013; Nishtala et al., *Scaling Memcache at Facebook*, NSDI 2013
  (leases, regional pools, invalidation from the commit log). Both are case studies in
  [`caching`](../caching/).
- **LinkedIn, FollowFeed (2016).** LinkedIn Engineering, *FollowFeed: LinkedIn's Feed Made
  Faster and Smarter*, 2016: a fan-out-on-read timeline service that stores per-member activity
  timelines and ranks at query time, replacing an earlier system as membership grew.
- **Feeding Frenzy.** Silberstein, Terrace, Cooper and Ramakrishnan, *Feeding Frenzy:
  Selectively Materializing Users' Event Feeds*, ACM SIGMOD 2010 (Yahoo! Research): the per-edge
  push/pull decision from producer and consumer rates, the formal version of section 6.1.
