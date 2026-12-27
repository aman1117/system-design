# Design a real-time gaming leaderboard

> **Asked at:** game studios (Riot, Epic, EA, Activision Blizzard, Roblox, King), Amazon, Microsoft (Xbox), Google, Meta · **Difficulty:** ★★☆ · **Time:** 45 min
> **Concepts:** [`caching`](../caching/) (Redis sorted sets, hot keys, stampedes), [`partitioning`](../partitioning/) (hot keys, scatter-gather, range vs hash), [`databases`](../databases/) (rank queries, idempotent updates), [`stream_processing`](../stream_processing/) (windows, exactly-once), [`observability`](../observability/) (sketches for approximate rank), [`estimation`](../estimation/) (fan-out tail)
> **Prerequisite reading:** section 11 of [`caching`](../caching/) and [`hot_keys.hpp`](../caching/hot_keys.hpp), section 8 of [`partitioning`](../partitioning/) and [`hotkeys.hpp`](../partitioning/hotkeys.hpp), [`partitioning/secondary_index.hpp`](../partitioning/secondary_index.hpp) (scatter-gather), [`observability/sketches.hpp`](../observability/sketches.hpp)

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

The textbook answer is one line: "Redis sorted set, `ZADD` and `ZREVRANK`". The interviewer knows
it. What they grade is everything around it: why a database `COUNT(*)` can't give a rank, how big
one sorted set can get before it stops fitting one machine, what to do when one board is the
hottest key in the company, how windows reset without deleting 50 million entries, how retries
avoid double-counting, and whether "your exact rank among 100 million" is even worth paying for.

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants to see |
|---|---|---|
| 0–5 | Clarify: score rule (best vs cumulative), windows, views (top N, my rank, friends), exactness, cheating | You ask about exact vs approximate rank |
| 5–9 | Estimates: events/s, board updates/s, members per board, memory | One board fits in RAM; the write fan-out across boards is the load |
| 9–13 | APIs: server-reported results, top N, my rank with neighbours, friends | Results come from game servers, idempotent by match id |
| 13–17 | Data model: event log, per-player totals, sorted sets, score encoding | Source of truth vs derived view; tie-breaks |
| 17–25 | High-level design + score-to-rank sequence | Ingestion via a log, idempotent absolute writes |
| 25–40 | Deep dives: rank data structure, one board beyond one node, windows, correctness and rebuild | Options tables with numbers |
| 40–45 | Failures, cheating, cost, level-up, follow-ups | Approximate rank for the tail, rebuild as RTO |

## 1. Clarify the problem

- **What is a score?** Two families: *best score* (high score in a level, max over matches) and
  *cumulative* (points or wins summed over a season). They need different update operations.
- **Which windows?** Daily, weekly, season, all-time. Fixed calendar windows (reset at a time) are
  cheap; sliding "last 24 hours" boards are expensive (section 6.3). Ask which one the product needs.
- **Which views?** Top 100 (same for everyone), my rank with 5 players above and below, friends
  board, per-country boards.
- **Exact rank for everyone?** The question that decides the architecture. Exact rank for the top
  10,000 and a percentile ("top 3%") for everyone else is usually what the product wants.
- **How real-time?** A player finishing a match expects their new rank within a second or two.
- **Who reports scores?** Game servers (authoritative), never the client: cheating is the main
  long-term threat.

**Functional:** ingest match results; maintain boards per (window, scope); serve top N, a player's
rank and neighbours, friends ranking; reset windows on schedule and archive final standings;
remove banned players.

**Non-functional**

| Property | Target | Why |
|---|---|---|
| Score-to-visible latency | p99 < 2 s | "I just won, where am I now?" |
| Read latency | p99 < 50 ms for top N and my rank | Shown in menus and after every match |
| Exactness | exact for top 10k; ≤ 0.1 percentile error beyond (if approximate) | Product decision with a cost |
| Durability | no accepted result is ever lost or double-counted | Prizes and rewards depend on it |
| Availability | 99.95%; degrade to slightly stale boards rather than errors | Not on the gameplay critical path |
| Season end | final standings reproducible and auditable | Rewards, disputes |

**Reading the targets:** p99 < 50 ms means that 99 of every 100 reads take less than 50 ms. 99.95%
availability allows about 22 minutes of failure in 30 days.

**Out of scope:** matchmaking, the game server, skill rating (Elo/TrueSkill) internals, rewards
delivery.

## 2. Back-of-the-envelope estimates

Assumptions: 50M DAU, 100M players ranked in a season, 10 matches per DAU per day; each player views
a board 5 times a day plus their rank after each match; peak = 5x average (evenings and tournaments);
4 windows (daily, weekly, season, all-time) x 2 scopes (global + the player's country).

**Score events**

```math
\frac{50\text{M} \times 10}{86{,}400\text{ s}} = 5{,}787\text{ events/s avg} \;\Rightarrow\; \times 5 \approx 29{,}000\text{ events/s peak}
```

**Board updates** (each event touches every board the player is on):

```math
29{,}000 \times 4\text{ windows} \times 2\text{ scopes} = 232{,}000\text{ sorted-set updates/s peak}
```

For best-score boards only improvements write, so this is the upper bound (cumulative boards hit it).

**Reads**

```math
\frac{50\text{M} \times (5 + 10)}{86{,}400\text{ s}} = 8{,}680\text{ reads/s avg} \;\Rightarrow\; \approx 43{,}000\text{ reads/s peak}
```

The top-100 part of those reads is identical for everyone, so it is a cache hit; the per-player part
("my rank") is ~43k/s of $O(\log N)$ rank lookups, mostly on the global season board.

**Memory.** A Redis sorted set member costs roughly 100 B with short player ids (skip-list node +
hash entry + the member string; measure with `MEMORY USAGE`):

| Board family | Members | Arithmetic | Memory |
|---|---|---|---|
| Global season / all-time | 100M each | 2 x 100M x 100 B | 20 GB |
| Global weekly / daily | 70M + 50M | 120M x 100 B | 12 GB |
| Country boards (same members, split) | 320M | 320M x 100 B | 32 GB |
| Version hashes for the write fence (6.4) | 640M | 640M x ~60 B | ~38 GB |
| **Total primary** | 640M | | **~102 GB**, ~205 GB with one replica each |

**Rank cost.** Redis's skip list promotes a node with probability 1/4, so 100M members need about
$\log_4(10^8) \approx 13.3$ levels. Follow a search path backwards: at each node it goes up a level
with chance $p = 1/4$, so each level takes $1/p = 4$ steps on average, and a search visits roughly
$13.3 \times 4 \approx 53$ nodes (Pugh's bound). Each is a likely cache miss (~100 ns), so a rank
lookup costs single-digit microseconds. A single Redis shard serves on the order of 100k simple
operations/s (one core); budget ~50k/s per shard to keep headroom.

**Durable data:** events 500M/day x 100 B = 50 GB/day ≈ **18 TB/year** in the log archive;
per-player totals 100M x 2 families (season, all-time) x 50 B = 10 GB.

**So what.** (1) The largest single board (100M members, 10 GB, ~16 GB with its version hash)
**fits one machine**: do not shard a
board until you must. (2) The hottest key is the global season board: ~29k writes + ~43k rank reads =
~72k ops/s on one key, beyond one shard's budget, so you need read replicas and caching, not more
shards. (3) The cluster's real load is the 8x write fan-out across boards, spread over many keys,
which shards naturally by board. (4) The sorted sets are a derived view; durability lives in the
event log, so rebuild time is your recovery time.

## 3. API design

**Report a result** (game server → leaderboard ingestion, mutually authenticated, never from a client):

```http
POST /v1/results
Authorization: mTLS (game-server identity)
Idempotency-Key: match_8f2e                       // the match id: one result per match
{ "match_id": "match_8f2e", "mode": "ranked", "ended_at": "2026-11-18T19:02:11Z",
  "players": [ {"player_id": "p_1", "points": 35, "best_score": 128450},
               {"player_id": "p_2", "points": -10, "best_score": 97000} ],
  "signature": "base64(HMAC(server_key, body))" }
202 {"accepted": 2}
409 {"code": "MATCH_ALREADY_REPORTED"}            // replay returns the original 202
```

**Top N** (identical for all callers, CDN/in-process cacheable for 1 s):

```http
GET /v1/boards/season-12:global/top?limit=100
200 Cache-Control: public, max-age=1
{ "board": "season-12:global", "as_of": "2026-11-18T19:02:12.400Z",
  "entries": [ {"rank": 1, "player_id": "p_77", "name": "Kestrel", "score": 98120}, ... ] }
```

**My rank and neighbours:**

```http
GET /v1/boards/season-12:global/players/p_1?around=5
200 { "rank": 1843227, "rank_type": "exact", "score": 4410, "percentile": 98.16,
      "above": [...5 entries...], "below": [...5 entries...] }
```

For players outside the exact tier (section 6.2 at scale) the response says
`"rank_type": "approximate"` and returns a percentile; the client renders "top 2%". The percentile
is the share of players ranked below: $1 - 1{,}843{,}227 / 100{,}000{,}000 = 0.9816$.

**Friends board:** `GET /v1/boards/season-12:global/friends/p_1` → friends sorted by score with
ranks within the friend group. **Browse:** `GET /v1/boards/{board}/entries?cursor=...&limit=50` with
an opaque keyset cursor on `(encoded_score, player_id)` ([`pagination.hpp`](../api_design/pagination.hpp)):
offset pagination at rank 40,000,000 would walk 40M entries.

Board ids encode window and scope: `daily-2026-11-18:country-IN`, `weekly-2026-W47:global`,
`season-12:global`. Rate limits per player on reads (token bucket,
[`rate_limiters.hpp`](../reliability/rate_limiters.hpp)); `404` for unknown boards; `410 BOARD_CLOSED`
for archived windows (served from the archive instead).

## 4. Data model and storage choice

**Source of truth: the event log** (Kafka topic `match-results`, key `player_id`, archived to object
storage): `{event_id: "match_8f2e:p_1", player_id, mode, points, best_score, ended_at}`. Any board for
any window can be recomputed from it.

**Per-player totals** (a wide-column or sharded SQL store, partition key `player_id`):

```sql
CREATE TABLE player_totals (
  player_id     TEXT,
  board_family  TEXT,          -- 'season-12', 'alltime'
  total_points  BIGINT,
  best_score    BIGINT,
  best_at       TIMESTAMPTZ,
  last_event_id TEXT,          -- idempotency watermark per player
  country       TEXT,
  PRIMARY KEY (player_id, board_family));

CREATE TABLE applied_events (  -- dedupe, TTL 7 days
  event_id TEXT PRIMARY KEY, applied_at TIMESTAMPTZ);
```

Daily and weekly boards are **not** persisted per player: they are derived from the log (and
snapshotted at window close), which saves 2 of 4 durable writes per event (section 11).

**Derived view: Redis sorted sets**, one key per board, hash-tagged so a board lives on one shard:

```text
lb:{season-12:global}            member = player_id, score = encoded value
lb:{season-12:country-IN}
lb:{daily-2026-11-18:global}     TTL = window end + 7 days
lb:{season-12:global}:top1000    cached JSON of the top 1,000, refreshed every second
```

**Score encoding with a tie-break.** Redis scores are IEEE doubles: integers are exact only up to
$2^{53} \approx 9.0 \times 10^{15}$. Equal scores sort by member string, which is arbitrary. To rank
ties by "who got there first", pack the time into the low bits. A 97-day season needs $2^{23}$ s =
8,388,608 s, leaving 30 bits for the score (max 1,073,741,823). Example: score 4,410, reached 100 s
after the start, is stored as 4,410 x 8,388,608 + 8,388,507 = 37,002,149,787. In general:

```math
\text{encoded} = \text{score} \cdot 2^{23} + (2^{23} - 1 - t_{\text{seconds since window start}}) < 2^{53}
```

Higher score wins; at equal score, a smaller $t$ gives a larger remainder and ranks higher. Decode:
divide by $2^{23}$ and round **down** (37,002,149,787 gives 4,410 again). Rounding toward zero, as
`/` does in many languages, would turn a total of −10 into −9. A weekly board needs only 20 bits of
time (604,800 s is less than $2^{20} = 1{,}048{,}576$).

| Access pattern | Store | Key | Peak rate | Consistency |
|---|---|---|---|---|
| Ingest result | Kafka | player_id | 29k/s | durable, ordered per player |
| Apply to totals | player_totals | (player, family) | 29k/s x 2 families | conditional on event id |
| Update boards | Redis | lb:{board} | 232k/s | absolute values, idempotent |
| Top N | top1000 cache / CDN | board | ~1/s origin | 1 s stale |
| My rank + neighbours | Redis replica | lb:{board} | 43k/s | ms-stale |
| Friends board | Redis `ZMSCORE` | lb:{board} + friend list | low | ms-stale |
| Season final standings | event log / totals | board family | once | exact, audited |

## 5. High-level design

```mermaid
flowchart LR
    GS["Game servers"] -->|"signed results"| ING["Ingestion API<br/>auth, idempotency by match"]
    ING --> K["Kafka<br/>match-results by player"]
    K --> AGG["Score aggregator<br/>dedupe, apply, encode"]
    AGG --> DB["player_totals<br/>source of truth per player"]
    AGG --> R["Redis cluster<br/>one sorted set per board"]
    R --> RR["Read replicas"]
    K --> AC["Anti-cheat consumer"]
    AC -->|"ban: remove from boards"| AGG
    K --> ARC["Object storage<br/>event archive"]
    CL["Game clients"] --> API["Leaderboard read API"]
    API --> TOP["Top-N cache<br/>1 s TTL"]
    API --> RR
    API --> FR["Friends service"]
    TOP --> RR
    WIN["Window scheduler"] -->|"close, snapshot, expire"| R
    WIN --> ARC
```

1. **Ingestion** authenticates game servers, verifies the signature, dedupes by match id
   ([`idempotency.hpp`](../api_design/idempotency.hpp)) and appends one event per player to Kafka, keyed
   by player so a player's events stay ordered.
2. **Score aggregator** (a consumer group, one partition per worker) applies each event to
   `player_totals` with a conditional write, computes the new absolute values and a per-player
   version, and writes them to every board the player belongs to through a compare-and-set script
   (6.4; pipelined, one round trip per batch).
3. **Redis cluster** holds one sorted set per board; the hottest boards have 2 read replicas.
4. **Read API** serves top N from a 1 s cache, rank and neighbours from replicas (`ZREVRANK` then
   `ZRANGE board max(0, r-5) r+5 REV`), friends via `ZMSCORE`.
5. **Window scheduler** opens new keys at window start, snapshots closing boards to the archive and lets
   old keys expire.
6. **Anti-cheat** consumes the same log; a ban is just another event (remove from all boards).

```mermaid
sequenceDiagram
    participant GS as Game server
    participant I as Ingestion API
    participant K as Kafka
    participant A as Aggregator
    participant DB as player_totals
    participant R as Redis primary
    participant C as Client
    GS->>I: POST results, key = match id
    I->>K: append event per player, key = player id
    I-->>GS: 202 accepted
    K->>A: event match_8f2e for p_1
    A->>DB: update totals if event not applied yet
    DB-->>A: new total 4410, best 128450
    A->>R: versioned CAS script per board, 8 boards, pipelined
    Note over A,R: absolute value plus version: replays and zombie writes are no-ops
    C->>R: ZREVRANK and neighbours on a replica
    R-->>C: rank 1843227, 5 above, 5 below
```

## 6. Deep dives

### 6.1 Which data structure gives a rank?

"Rank" = how many players have a higher score. With $N$ players on the board you need it in
$O(\log N)$ steps for one player, and the top $k$ in $O(\log N + k)$.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| SQL `SELECT COUNT(*) WHERE score > :s` with an index | B-tree range count | familiar, durable | a B-tree does not store subtree counts: counting 50M higher entries reads 50M index entries (seconds); see [`query_plan.hpp`](../databases/query_plan.hpp) | small boards, offline reports |
| Redis sorted set | skip list whose forward pointers store **spans**; rank = sum of spans along the search path, plus a hash for score by member | $O(\log N)$ rank, range by rank and score, `ZADD GT` for best-score | one key lives on one shard; memory ~100 B/member | **up to ~100M per board** |
| Order-statistic tree in a custom service | balanced tree with subtree sizes | same complexity, your own memory layout | you build replication, persistence, ops | you outgrow Redis's per-key limits |
| Score histogram (Fenwick tree over buckets) | count players per score bucket; rank ≈ players in higher buckets + interpolation | tiny memory, $O(\log B)$, shards trivially (sum counts) | approximate: error ≤ the population of one bucket | the long tail at huge scale |

**Choice: Redis sorted sets for exact boards**, with the histogram as the scaling escape hatch
(6.2). Mechanism worth saying out loud: Redis keeps a skip list (Pugh 1990) with level probability
1/4, so a node has $1 + 1/4 + 1/16 + \cdots = 4/3$ forward pointers on average. It stores at each
pointer how many nodes it skips; the search for a score accumulates those spans, so the rank falls
out of the same $O(\log N)$ walk. Small sets (≤ 128 entries by default) use a compact listpack
instead. The operations you will use: `ZADD key GT` (Redis 6.2+: only raise a best score), `ZADD`
with an absolute value for cumulative totals, `ZREVRANK`, `ZRANGE key start stop REV WITHSCORES`
(6.2+; the older `ZREVRANGE` is deprecated but equivalent), `ZMSCORE` (6.2+, friends),
`ZREMRANGEBYRANK` (trim), `ZCOUNT` (count in a score range, used for sharded ranks).

### 6.2 One board beyond one node

The global season board is 10 GB and ~72k ops/s at today's scale. At 10x (1B players, 100 GB,
300k writes/s) one key cannot hold it.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| One key + read replicas + top-N cache | writes to the primary, rank reads to replicas | exact, simple | writes and memory bounded by one node | **today: ≤ ~100M, ≤ ~50k writes/s** |
| Hash-shard members over K keys | player in shard `h(p) mod K`; rank = $\sum_k$ `ZCOUNT(shard_k, s, +inf)`; top N = merge of K top-N lists | exact, scales writes and memory K-fold | every rank is a K-way scatter-gather: the slowest shard sets the latency ([`estimation`](../estimation/) fan-out tail) | 10x, exact ranks required |
| Range-shard by score | shard k owns scores in $[b_k, b_{k+1})$; rank = cached sizes of higher shards + local rank | one shard per lookup; top N on one shard | players move between shards as scores change; boundaries need rebalancing as the distribution shifts | stable score distributions |
| Exact top tier + approximate tail | sorted set holds only scores ≥ the 10,000th; a histogram over all scores answers percentiles | tiny, fast, shards trivially | tail ranks approximate | **huge boards: the product usually wants this** |

**Choice: one key with replicas now; exact top 10k + histogram for the tail at 10x.** The numbers:
hash-sharding with $K = 16$ makes every "my rank" call 16 parallel `ZCOUNT`s. If each shard's p99 is
2 ms, 1% of its calls are slower. All 16 are fast with chance $0.99^{16} = 0.85$ (if they are slow
independently of each other), so 15% of the merged calls wait for a slow shard, and the p99 of the
merged call is set by the slow tail. The tiered design avoids that: the top tier is 10,000 members
(1 MB), and the histogram with 100,000 score buckets is 100,000 counters x 8 bytes = 800 KB, updated
with two increments per score change (old bucket −1, new bucket +1) and queried in $O(\log B)$ with
a Fenwick tree. (The tree stores the sums of blocks of 1, 2, 4, 8, ... buckets, so "how many players
are above this bucket" is a sum of at most 17 blocks.) The histogram's error is at most one bucket's
population; with buckets chosen at quantile boundaries of last week's distribution, 1B players /
100,000 buckets = 10,000 players per bucket, i.e. ±0.001 percentile. Nobody can tell rank 48,213,557
from 48,213,560, and nobody needs to; quantile sketches with mergeable guarantees are the same idea
([`sketches.hpp`](../observability/sketches.hpp), DDSketch).

### 6.3 Windows: daily, weekly, season, and the reset

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| One key, delete everything at reset | `DEL` or `ZREMRANGEBYRANK` at midnight | one key name | deleting 50M members blocks Redis (use `UNLINK`), and the board is empty and wrong while it happens | never at scale |
| One key per window | `lb:{daily-2026-11-18:global}`; writers compute the key from the event time; old keys expire | reset is free: new key starts empty; old board stays readable for disputes | 4x keys and memory during overlap | **fixed windows** |
| Sliding window via buckets | hourly sorted sets; the 24 h board = `ZUNIONSTORE` of 24 sets | true sliding board | union of 24 sets of millions of members is $O(N \log N)$ per refresh: seconds of CPU per board | small populations only |
| Sliding window via stream job | keyed event-time sliding windows emit per-player totals per slide | correct, incremental | every slide rewrites every active player's total | when the product truly needs sliding |

**Choice: one key per fixed window, keyed by event time.** The aggregator derives the key from
`ended_at`, not arrival time, so a result delayed past midnight still lands in yesterday's board while
it is open for late data (allowed lateness, [`stream.hpp`](../stream_processing/stream.hpp)). At close plus
grace (say 10 minutes), the scheduler snapshots the board to the archive (`ZRANGE key 0 -1 REV`
streamed in pages of rank ranges), publishes final standings from the snapshot, and sets a 7-day
TTL. Ask which timezone
"daily" means: per-country boards can reset at local midnight; a global board needs one reference time.
Push back on sliding windows: a fixed daily board is usually what the product means.

### 6.4 Correctness: idempotency, ordering, rebuild

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Client calls `ZINCRBY` directly | increment on every result | trivial | a retried request double-counts; no audit trail; trivially cheatable | never |
| App dual-writes DB and Redis | write totals, then Redis | simple | a crash between the writes leaves them inconsistent; retries double-increment Redis | prototypes |
| Log → aggregator → absolute writes | dedupe by event id in the DB; write the **absolute** total to Redis | replays are harmless; Redis is rebuildable from DB or log | one more hop (~100s of ms) | **the target** |
| Stream processor with exactly-once state | Flink keyed state per player, checkpointed; idempotent sink | handles windows and late data natively | a streaming platform to run | large scale, many derived boards |

**Choice: log → aggregator → absolute writes.** The rule: **never send increments to the view**.
The aggregator applies `points` to `player_totals` inside a conditional write that records the event
id; whatever happens next (crash, retry, Kafka redelivery) the next attempt reads the same total and
issues the same `ZADD p_1 <encoded total>`, which is idempotent. This is "at-least-once delivery +
idempotent effect = exactly-once result" from [`messaging`](../messaging/) and the transactional/
idempotent sinks of [`checkpoint.hpp`](../stream_processing/checkpoint.hpp).

**Absolute writes are idempotent but not ordered: fence them with a per-player version.** Picture a
consumer-group rebalance. Aggregator A (paused by GC, about to lose partition 7) has computed
`total = 4410`; aggregator B now owns partition 7, applies the next event and writes `4460`. A wakes
up and its pipelined `ZADD p_1 4410` lands last: the board shows a score that went **down**, and it
stays wrong until p_1 plays again. Replays make this worse, not better. `ZADD GT` would block it only
for scores that never fall, but totals do fall (penalties, corrections, decayed windows, bans). Two
fixes, both cheap:

- **Per-player version, compare-and-set in Lua (the choice).** `player_totals` keeps a `version`
  bumped on every applied event; the aggregator ships `(member, encoded score, version)` and a
  script writes only if the version is newer (KEYS = board, version hash; ARGV = member, score,
  version):

  ```lua
  local cur = tonumber(redis.call('HGET', KEYS[2], ARGV[1]) or '-1')
  if cur < tonumber(ARGV[3]) then
    redis.call('HSET', KEYS[2], ARGV[1], ARGV[3])
    redis.call('ZADD', KEYS[1], ARGV[2], ARGV[1])
  end
  ```

  Hash-tag both keys (`lb:{season}`, `lbv:{season}`) so they share a slot. Cost: one more hash
  field per member, roughly +50–70 B, so the 10 GB season board grows to ~15–17 GB; batch the
  script per shard to keep one round trip.
- **Generation fencing.** Stamp each write with the consumer-group generation (or a lease epoch from
  [`consensus`](../consensus/)) and reject writes from older generations. It stops zombies wholesale
  with one stored number per board, but it does not order two writes from the same generation, so
  the per-player version is still the safer default.

**Rebuild is the recovery plan.** If a Redis shard is lost with its replica, rebuild each board from
`player_totals` (season/all-time) or by replaying today's log (daily/weekly): 100M members pipelined
at ~500k `ZADD`/s ≈ 200 s per large board. Keep RDB snapshots to cut that further, but you never
depend on Redis persistence for correctness. During a rebuild serve the last archived snapshot with
`"as_of"` set honestly.

**Does the pipeline meet "p99 < 2 s score-to-visible"?** Budget it hop by hop: ingestion + Kafka
append with `acks=all` ~10–20 ms; aggregator poll and batch ≤ 100 ms; conditional write to
`player_totals` ~5–10 ms; one pipelined `ZADD` round trip per shard ~1–2 ms; replica lag ~ms. That
is ~150 ms at p50, so the 2 s p99 is spent almost entirely on **consumer lag** after a rebalance or
a burst: alert on lag at 1 s, not 5 s. The top-N view adds its caches on top (1 s origin refresh +
1 s CDN `max-age` = up to 2 s more), which is acceptable for a list everyone shares, but "my rank"
must read a replica, not a cache older than the score.

## 7. Scaling and evolution

| Growth | What breaks | Fix |
|---|---|---|
| 10x players (1B) | memory and writes of the biggest board | exact top tier + histogram (6.2); country boards stay exact |
| 10x read traffic (tournament finals) | replicas of one key | cache "my rank" per player for 1–2 s; more replicas; top N at the CDN |
| Many games/modes | number of boards (keys) | boards are independent keys: shards by board for free; per-game cells |
| Multi-region | latency and global ordering | ingest regionally into regional logs; one global aggregator region writes global boards (1–2 s cross-region lag is fine); regional replicas for reads; country boards homed near the country |
| Custom boards (clans, events) | long tail of tiny boards | small sets are compact listpacks; TTL everything |

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Redis primary fails | cluster failover | replica promoted; a few in-flight `ZADD`s lost, re-applied from the log (absolute values) | seconds of stale ranks |
| Shard lost with replicas | cluster state | rebuild from totals/log (~200 s per big board); serve archived snapshot meanwhile | minutes of stale boards |
| Aggregator lag | consumer lag metric | scale consumers (partitions by player); boards show `as_of` | ranks a few seconds behind |
| Zombie aggregator after a rebalance | rejected-CAS counter in the script | per-player version makes its stale write a no-op (6.4) | none |
| Duplicate results | idempotency key, event-id dedupe | replay returns original response; DB conditional write | none |
| Hot key overload | per-key ops, replica CPU | more replicas, longer top-N cache, short client-side rank cache | slightly staler ranks |
| Window close bug (missed reset) | expected key absent at window start | writers derive key from event time, so a scheduler bug can't merge windows | none if writers are correct |
| Mass ban wave | anti-cheat output spike | removals are events through the same path, rate-limited | boards shift |

## 9. Security, privacy and abuse

- **Cheating is the threat that matters.** Scores come only from authoritative game servers over
  mTLS with signed payloads; never trust client-reported scores. Validate plausibility (score per
  minute of play, impossible combos), keep replays for top players, run anomaly detection on the
  event stream, and verify the top tier before prizes.
- **Bans and shadow bans:** a banned player is removed from public boards (`ZREM` via a ban event)
  but may still see themselves (shadow ban) to slow down cheat iteration.
- **Privacy:** display names, not account ids; opt-out of public boards; minors' data handled under
  the relevant children's privacy rules; country boards must not reveal precise location.
- **Scraping and abuse:** rate limits on browsing deep pages; cursors are opaque and signed.

## 10. Observability and SLOs

| SLI | SLO | Why |
|---|---|---|
| Score-to-visible latency (event time → `ZADD` acked) | p99 < 2 s | the real-time promise |
| Read latency (top N, my rank) | p99 < 50 ms | menus |
| Rank correctness (sampled audit: Redis rank vs recount from totals) | 100% match for top tier; ≤ 0.1 percentile for tail | exactness promise |
| Double-count incidents | 0 | rewards depend on it |
| Aggregator consumer lag | p99 < 1 s | the dominant term of the 2 s budget (6.4) |
| Hottest key ops/s vs budget | < 70% | hot key early warning |

Dashboards per board family; alert with burn rates (error rate ÷ allowed error rate) on latency SLOs
([`slo.hpp`](../observability/slo.hpp)); the nightly audit compares sampled ranks with a recount from
`player_totals`.

## 11. Cost

Assumed prices (approximate): memory-optimized cache node with ~26 GB at \$0.44/h ≈ \$320/month;
8-vCPU VM \$0.35/h ≈ \$255/month; DB node \$0.70/h ≈ \$510/month; object storage \$0.023/GB-month;
managed on-demand NoSQL writes ≈ \$0.625 per million (assumption).

| Component | Arithmetic | ≈ \$/month |
|---|---|---|
| Redis | ~205 GB with replicas / ~20 GB usable per node = 11 → 12 nodes x \$320 | 3,800 |
| `player_totals` (self-managed, 6 nodes) | 6 x \$510 | 3,100 |
| Aggregators | 6 x \$255 | 1,500 |
| Read API | 43k/s / ~5k per VM = 9, + headroom = 12 x \$255 | 3,100 |
| Kafka | 3 brokers x \$0.70/h x 730 | 1,500 |
| Event archive | 18 TB/year x \$0.023 (after a year) | 400 |
| **Total** | | **≈ 13,400** |

The lever is **what you persist per event.** Persisting every window per event in a managed on-demand
store: 500M events/day x 4 windows = 2B writes/day x \$0.625/M = \$1,250/day ≈ **\$37,500/month**, almost
three times the whole table above. Persisting only the season and all-time totals (daily/weekly derived from
the log) halves that, and a self-managed store at 29k writes/s costs ~\$3,100. Redis memory is cheap at
this scale; it becomes the lever only at 1B players, where the tiered design (10k exact + 800 KB
histogram) turns a 100 GB board into a few MB.

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | Top N and my rank with a sorted set | Windows, friends, ties, server-authoritative scores | Asks whether exact rank for all is needed; proposes exact top tier + percentiles as a product choice |
| Data & storage | Redis as the database | Event log as truth, totals table, Redis as a derived view; score encoding within $2^{53}$ | Persist only what can't be derived; rebuild time as RTO; archive for disputes |
| Scaling | Shards Redis | Hot key analysis, replicas, top-N cache; sharded rank via `ZCOUNT` scatter-gather | Fan-out tail math rejects scatter-gather; histogram/sketch tail; regional ingestion, global aggregator |
| Failure handling | Redis persistence | Idempotent absolute writes, dedupe by event id | Correctness independent of Redis durability; honest `as_of` during rebuilds |
| Cost / operability | Node counts | Per-board dashboards, audits | Per-event write amplification as the cost driver with \$ math |
| Evolution | More boards | Clans, events, seasons | Anti-cheat as a first-class consumer of the same log; season-end audit trail |

Principal-only insights:

- **Exactness is a product decision with a price tag.** Exact ranks for the top 10,000 and
  percentiles for the rest remove the hardest scaling problem (one ordered structure over a billion
  members) at no user-visible cost.
- **The leaderboard is a view, not a database.** Truth is the event log and per-player totals;
  Redis can be lost and rebuilt in minutes, so you don't pay for synchronous persistence or treat its
  failover as data loss.
- **Absolute writes, never increments, into a view, fenced by a per-player version.** Absolute values
  make retries, redeliveries and rebuilds safe without distributed transactions; the version makes a
  zombie aggregator's late write a no-op instead of a score that goes backwards.
- **Windows are keys.** A reset is "start writing a new key", never a delete; it also preserves the
  old board for disputes.
- **Cheating outlives every technical decision.** Server-authoritative ingestion cannot be
  retrofitted once clients write scores; decide it on day one.
- **The load grows with boards per player, not players.** Each event already fans out to 8 boards
  (232k writes/s from 29k events/s); every new scope (clans, brackets, events, regions) multiplies
  it, and the global season board's primary absorbs every event (29k/s against a ~50k/s budget).
  Set a budget for boards-per-event and push long-tail scopes (friends, clans) to read-time
  computation with `ZMSCORE`, so product growth doesn't silently become a write-scaling project.

## 13. Common mistakes and red flags

- `SELECT COUNT(*) ... WHERE score > ?` per request against the primary database.
- Clients posting their own scores; `ZINCRBY` from request handlers (double counts on retry).
- Sharding one board by player hash without noticing every rank becomes a K-way scatter-gather.
- Deleting a 50M-member key at midnight to reset a daily board.
- Ignoring ties, or packing a tie-break into a double beyond $2^{53}$ and silently losing precision.
- Offset pagination deep into a 100M-member board.
- Treating Redis as the only copy of scores that pay out prizes.

## 14. Follow-up questions

1. How do you get the 5 players above and below me?
   <details><summary>Answer</summary>

   `ZREVRANK board p_1` gives rank r (0-based) in $O(\log N)$; `ZRANGE board max(0, r-5) r+5 REV
   WITHSCORES` returns the neighbours in $O(\log N + 11)$. Clamp the start yourself: a negative index
   means "from the end" in Redis, so for the third-placed player (r = 2) an unclamped `r-5 = -3`
   returns an empty or wrong range. Both on a replica; the second call depends on the first, so it is
   two round trips, or one with a tiny Lua script (`ZREVRANGE` is the deprecated pre-6.2 spelling).

   </details>

2. How do you build a friends leaderboard?
   <details><summary>Answer</summary>

   Read-time: fetch the friend list (median a few hundred, capped), call `ZMSCORE board f1 ... fn`,
   sort in the service, and compute positions within the group; ~200 lookups in one command take well
   under a millisecond. Precomputing a board per user would turn each score update into one write per
   friend (29k/s x 200 = 5.8M writes/s): fan-out on read is the right call here.

   </details>

3. Two players reach the same score. Who ranks higher?
   <details><summary>Answer</summary>

   Whoever got there first, if you pack the time into the low bits of the encoded score
   (score x $2^{23}$ + ($2^{23}$ − 1 − t)), which keeps the value below $2^{53}$ so the double is exact.
   Without it Redis orders equal scores by member string, which is arbitrary. Some games prefer
   shared ranks ("1, 2, 2, 4"): display 1 + the number of members with a strictly higher score,
   i.e. `ZCOUNT` over encoded values from $(s + 1) \cdot 2^{23}$ to `+inf`.

   </details>

4. A season ends at 00:00 UTC; how do you publish final, auditable standings?
   <details><summary>Answer</summary>

   Keep accepting results with `ended_at` before the deadline during a grace period (late data), then
   freeze: recompute the top tier from `player_totals` (or a log replay), compare with Redis, snapshot
   the full board to the archive, and publish from the snapshot. Rewards are paid from the archived,
   audited snapshot, never from a live key.

   </details>

5. Redis loses a shard and its replica. What do users see and how long until recovery?
   <details><summary>Answer</summary>

   Boards on that shard are served from the last archived snapshot with an honest `as_of`; the
   aggregator rebuilds them from `player_totals` or by log replay at ~500k `ZADD`/s, about 200 s for a
   100M board, then switches reads back. No score is lost because Redis is not the source of truth.

   </details>

6. How would you support "rank among players in my skill bracket"?
   <details><summary>Answer</summary>

   Brackets are scopes, like countries: one sorted set per (window, bracket) updated by the
   aggregator. If players move between brackets, the move is an event: remove from the old board, add
   to the new one with the absolute score.

   </details>

7. How do you detect a cheater who posts plausible but slightly inflated scores?
   <details><summary>Answer</summary>

   Statistical checks on the event stream: score rate vs historical distribution for that level,
   improvement curves, consistency across sessions, device and network signals; replays and server-side
   simulation for top-tier players before rewards. Ban decisions are events; the board update is mechanical.

   </details>

8. Why not compute ranks in a relational database with a window function?
   <details><summary>Answer</summary>

   `RANK() OVER (ORDER BY score DESC)` sorts or scans the whole board per query: fine for a nightly
   report, impossible at 43k lookups/s on 100M rows. A B-tree index helps find a score but cannot count
   the entries above it without reading them, because it does not store subtree sizes.

   </details>

9. How do you make "my rank" fast for the long tail at 1B players?
   <details><summary>Answer</summary>

   Keep only the top 10,000 in the sorted set. Maintain a histogram of all scores in ~100,000 buckets
   with a Fenwick tree for prefix sums; rank ≈ players in higher buckets + interpolation inside the
   bucket. Error ≤ one bucket (≈10,000 players, ±0.001 percentile); memory 800 KB; it shards trivially
   because counts add.

   </details>

10. A tournament final drives 10x reads on one board for 30 minutes. What changes?
    <details><summary>Answer</summary>

    The top N is already cached; serve it from the CDN with a 1 s TTL. Cache each player's rank for
    1–2 s in the API tier (singleflight per player, [`stampede.hpp`](../caching/stampede.hpp)), add replicas
    for the hot key ahead of time (the event is scheduled), and shed browsing of deep pages first.

    </details>

### Variants to practice

1. **The product insists on a true sliding "last 24 hours" board for 50 million daily players, updated in real time.**

   <details><summary>What changes</summary>

   The key-per-fixed-window design of 6.3 makes a reset free because nothing ever has to be
   subtracted; a sliding board subtracts continuously, since every point expires exactly 24 hours
   after it was earned. The decision that flips is the aggregator: per-player event-time state with
   expiry timers (the stream-processor row of 6.4), which keeps each player's non-empty buckets for
   the last day, about 10 entries × 16 B × 50M players ≈ 8 GB of keyed state, and writes the new
   absolute total (or `ZREM` at zero) when a bucket expires
   ([`stream_processing`](../stream_processing/)). Expiries roughly double board writes, and the
   granularity decides their shape: hourly buckets rewrite every player who was active in that hour
   yesterday at once on the hour boundary, while minute buckets or per-event timers spread the same
   work evenly. The absolute-write rule still makes replays harmless, because an expiry recomputes
   the total rather than decrementing it.

   </details>

2. **For an esports final, viewers in five regions must see the same global top 100 within 200 ms of a match ending.**

   <details><summary>What changes</summary>

   Section 7 funnels everything through one global aggregator region and accepts 1–2 s of lag; a
   match in Asia scored in a US region pays two intercontinental one-way trips (~100 ms or more
   each) before anyone in Asia sees it, and the 1 s top-N cache plus CDN `max-age` alone exceed the
   budget. The decision that flips is central aggregation: home each player in one region, keep each
   region's top 100 exactly there, and broadcast only changes to it to every other region, which
   merges five lists locally. The merge is exact because a player's total lives in exactly one
   region, so the global top 100 is contained in the union of the regional top 100s
   ([`partitioning`](../partitioning/)). Viewers receive pushed deltas over WebSockets instead of
   polling a cache, and only top-tier changes, a handful per second, cross regions
   ([`networking`](../networking/)).

   </details>

3. **Players belong to clans (10 million of them), and clan boards rank clans by their members' cumulative points with per-member contributions.**

   <details><summary>What changes</summary>

   The aggregator is partitioned by player, so it cannot compute a clan's absolute total without
   reading every member's total, and sending increments to the view breaks the rule of 6.4 that
   makes retries safe. The decision that flips is single-stage aggregation: the player aggregator
   emits `(event_id, clan_id, points)` to a topic keyed by clan, and a clan aggregator dedupes on
   event id with a conditional write to `clan_totals` and writes absolute clan totals and per-member
   contributions ([`messaging`](../messaging/), [`stream_processing`](../stream_processing/)). Stamp
   `clan_id` on the event at ingestion so points stay with the clan they were earned for when a
   player switches; that is a product rule you state, not an accident of timing. Each event now fans
   out to clan boards as well: two of them (say season and weekly) add 29k × 2 = 58k writes/s at
   peak, so check it against the boards-per-event budget of section 12.

   </details>

4. **The game has no authoritative servers: matches run peer-to-peer on phones and clients submit their own scores.**

   <details><summary>What changes</summary>

   Section 9's first rule, scores only from game servers over mTLS, is impossible, so trust flips
   from the ingestion path to verification after the fact. Re-simulating every reported result from
   signed input logs at an assumed 1 CPU-second each would be 500M CPU-seconds a day, about 5,800
   cores busy around the clock; instead verify only results that would enter an exact top tier or
   prizes, a tiny fraction. Unverified results update the approximate tail histogram immediately
   (low stakes) but enter the top 10,000 only after a quarantine and replay check, so the exact tier
   is now "verified" by construction. Device attestation, per-device rate limits and plausibility
   rules cut the replay queue, and bans become the retroactive removal events of section 8
   ([`security`](../security/)).

   </details>

## 15. Real-world references

Few studios publish leaderboard internals; the public record is mostly data-structure papers and
platform documentation.

- **Redis documentation, sorted sets and `ZADD`/`ZRANK`/`ZMSCORE`:** sorted sets are a skip list plus a
  hash table (listpack-encoded when small); `ZADD` gained the `GT`/`LT` options and `ZMSCORE` was added
  in Redis 6.2 (2021). The leaderboard is the canonical sorted-set use case in Redis's own docs.
- **William Pugh, "Skip Lists: A Probabilistic Alternative to Balanced Trees"** (Communications of the
  ACM, 1990): the structure under Redis sorted sets; Redis adds span counts for rank.
- **Peter Fenwick, "A New Data Structure for Cumulative Frequency Tables"** (Software: Practice and
  Experience, 1994): the binary indexed tree behind the histogram rank in 6.2.
- **Masson, Rim and Lee, "DDSketch: A Fast and Fully-Mergeable Quantile Sketch with Relative-Error
  Guarantees"** (VLDB 2019): mergeable percentile estimation, implemented in
  [`observability/sketches.hpp`](../observability/sketches.hpp).
- **AWS Database Blog, "Build a real-time gaming leaderboard with Amazon ElastiCache for Redis"**
  (2019): a sorted set (`ZADD`, `ZREVRANK`, `ZREVRANGE`) on a managed Redis service replaces a
  relational `ORDER BY` for ranks, with player details merged from MySQL.
- **Google Play Games Services leaderboards** (developer documentation): daily, weekly and all-time time
  spans and public vs friends collections, the same window and scope model as section 4.
- **Redis Cluster specification:** a key maps to one of 16,384 hash slots, so one sorted set lives on
  one shard; hash tags (`{...}`) co-locate keys. This is why a single board's limits are a single
  node's limits.
- Related designs: [`25-distributed-cache.md`](25-distributed-cache.md) (running the Redis tier),
  [`18-ad-click-aggregator.md`](18-ad-click-aggregator.md) (windowed counting at scale),
  [`02-rate-limiter.md`](02-rate-limiter.md).
