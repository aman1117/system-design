# Design search autocomplete (typeahead)

> **Asked at:** Google, Meta, Amazon, Microsoft, LinkedIn, Uber and any company with a search box · **Difficulty:** ★★☆ · **Time:** 45–60 min
> **Concepts:** [`search_geo`](../search_geo/) (top-k trie), [`caching`](../caching/), [`stream_processing`](../stream_processing/), [`probabilistic`](../probabilistic/), [`partitioning`](../partitioning/), [`messaging`](../messaging/), [`blob_storage`](../blob_storage/), [`reliability`](../reliability/)
> **Prerequisite reading:** section 9 of [`search_geo/README.md`](../search_geo/README.md) and [`search_geo/trie.hpp`](../search_geo/trie.hpp); windows and watermarks in [`stream_processing`](../stream_processing/); heavy hitters in [`probabilistic`](../probabilistic/); hot keys and the cost model in [`caching`](../caching/).

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

Typeahead looks like a data-structure question ("use a trie") and is really a systems
question: a read path that answers every keystroke in milliseconds at a million requests per
second, fed by a write path that turns billions of logged searches into a ranked, safe, fresh
index. The trie is ten minutes of the interview. The rest is where the counts come from, how
a snapshot reaches a fleet without breaking it, how trends appear in minutes, and how you
never show an offensive or private suggestion.

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants to see |
|---|---|---|
| 0–5 | Clarify: queries vs entities, k, personalization, freshness, safety | You surface the hidden requirements (freshness, safety) unprompted |
| 5–10 | Estimates: keystroke QPS, log volume, index size | The index fits in RAM; QPS, not data, sizes the fleet |
| 10–15 | API (including client behaviour) and data model | Debounce, cancellation, cacheability; the log as source of truth |
| 15–25 | High-level design: offline build, streaming overlay, in-memory serving | Clean read/write split; immutable snapshots |
| 25–40 | Deep dives: index structure, ranking and freshness, scaling, safe rollout | Numbers behind each choice; the decrement trap; per-request cost |
| 40–45 | Failures, 10x evolution, what you would not build | Stale beats empty; blast radius of a bad snapshot |

## 1. Clarify the problem

- **What are we completing?** Past *queries* (Google-style) or *entities* (people, products)?
  Query completion is ranked by aggregate popularity and needs privacy filtering; entity
  completion is a prefix search over a catalogue. This doc designs query completion.
- **How many suggestions, from which prefix length?** k = 10 from the first character. Short
  prefixes are both the most frequent and the most expensive to compute: that asymmetry
  drives the data structure.
- **Personalized?** Own recent searches first. Personalization breaks shared caching unless
  you merge on the client.
- **How fresh?** Breaking news within minutes; the long tail can be an hour old. Two
  pipelines, not one.
- **Safety and legal?** A suggestion is speech by the operator: offensive, defamatory or
  private completions are incidents. Removals need a minutes-level SLA.

**Functional requirements:** (1) `suggest(prefix, locale)` returns up to 10 completions ranked
by recency-weighted popularity, with the user's matching history first; (2) a spiking query
appears within 5 minutes; (3) a blocked phrase disappears everywhere within 5 minutes;
(4) only queries searched by enough distinct users are ever suggested.

| Non-functional | Target | Why |
|---|---|---|
| Server latency | p99 < 15 ms (99 of 100 requests are faster) | A keystroke every ~150–250 ms; the network takes most of the budget |
| End-to-end | p95 < 100 ms keystroke to render | Later answers are discarded by the client |
| Availability | 99.99% | Degrade to a stale snapshot or no suggestions, never an error |
| Consistency | Eventual, snapshot-consistent per server | Slightly different lists for two users are harmless |
| Freshness | base ≤ 1 h, trending ≤ 5 min, blocks ≤ 5 min | Matches the two-speed design |

**Out of scope:** ranking the results page ([22-search-engine.md](22-search-engine.md)),
spelling correction beyond a mention, ads, voice.

## 2. Back-of-the-envelope estimates

Assumptions (round on purpose): **500M daily searchers × 10 searches = 5B searches/day**; an
average query is ~20 characters, but debounce, cancellation, accepted suggestions and the
browser's per-prefix cache leave **~6 requests per search**; peak/average = 3; a day has 86,400 s.

```math
\frac{5 \times 10^{9} \cdot 6}{86{,}400 \text{ s}} \approx 347{,}000 \text{ req/s average} \qquad \times 3 \approx 1.04\text{M req/s peak}
```

**Query log.** $5 \times 10^{9} / 86{,}400 \approx 58{,}000$ searches/s (174,000/s peak).
At ~200 B per event: $5 \times 10^{9} \cdot 200 \text{ B} = 1$ TB/day raw (~250 GB
compressed); peak ingest $174{,}000 \cdot 200 \text{ B} \approx 35$ MB/s, a small Kafka topic.

**Index.** Assume 1B distinct normalized queries in 30 days, of which ~100M pass the privacy and
quality filters. A path-compressed trie (radix tree) over $n$ strings has at most $2n$ nodes: at
most $n$ where a string ends, and fewer than $n$ forks (each fork has at least two children, so a
tree has fewer forks than ends). That is 200M. Each node caches 15 completion ids (10 served + 5
spares for serve-time filtering) × 4 B = 60 B, plus ~20 B of edge label and child offsets:

```math
200\text{M} \cdot 80 \text{ B} = 16 \text{ GB} \; + \; 100\text{M} \cdot (20 \text{ B text} + 8 \text{ B score}) = 2.8 \text{ GB} \; \approx 19 \text{ GB}
```

**Servers.** Assume a 16-vCPU server answers 50,000 in-memory lookups/s (microseconds of work; RPC
handling dominates), run at 60% = 30,000 req/s. $1.04\text{M} / 30{,}000 \approx 35$ servers at
peak; losing one of four regions puts the rest at 60% × 4/3 = 80%, fine for an incident; add 2
spares per region: **43 servers**. Responses are ~500 B: $1.04\text{M} \cdot 500 \text{ B} = 520$
MB/s fleet-wide before gzip.

**So what?**

1. The index (~19 GB, ~38 GB while double-buffering a swap) **fits in one server's RAM:
   replicate it, don't shard it.**
2. **QPS sizes the fleet, so every avoided request is money:** 6 → 5 requests per search
   removes a sixth of the servers.
3. The write side (35 MB/s) is small: hourly batch plus one stream job.
4. Short prefixes dominate traffic and are the costliest to compute, so they **must be
   precomputed** (section 6.1).

## 3. API design

```http
GET /v1/suggest?q=system%20d&locale=en-US&limit=10&seq=14
```

```json
{
  "prefix": "system d",
  "seq": 14,
  "snapshot": "en-US/2026-11-18T11:00Z/v873",
  "suggestions": [
    {"text": "system design", "source": "global"},
    {"text": "system design primer", "source": "global"},
    {"text": "system dynamics", "source": "trending"}
  ]
}
```

- **Client contract:** debounce 50–100 ms; cancel the in-flight request on the next
  keystroke; echo `seq` so a late reply for `sys` never overwrites the reply for `syst`;
  cache per prefix (backspace is free); merge the user's own matching history locally.
- **Caching:** the response is global per `(locale, prefix)`, so it carries
  `Cache-Control: public, max-age=60`. Sixty seconds, not five minutes, because cached copies
  count against the 5-minute block and trend SLAs: a blocked phrase is gone after ≤ 1 min of
  push plus ≤ 1 min of cache, and a trend is visible after ~2 min of pipeline plus ≤ 1 min.
  Backspace still hits the cache. Personal data never enters it.
- **Errors:** overload or timeout returns `200` with an empty list (the box just shows
  nothing); a prefix over 100 chars is `400`; abusive clients get `429` from a per-IP and
  per-session token bucket ([`reliability/rate_limiters.hpp`](../reliability/rate_limiters.hpp)),
  e.g. 20 req/s with a burst of 40. No pagination: k is small and fixed.

Internal RPC (prefix normalized at the edge: NFKC, lowercase, collapsed whitespace):

```protobuf
message SuggestRequest  { string prefix = 1; string locale = 2; uint32 limit = 3; }
message Suggestion      { string text = 1; float score = 2; Source source = 3; }
message SuggestResponse { repeated Suggestion suggestions = 1; string snapshot_id = 2; }
```

**Writes** never come from the suggest API (anyone could inflate counts): the search backend
emits one event per executed search to the topic `search-queries`. The safety team's
`PUT /v1/blocklist/entries/{id}` is idempotent by id, audited, and must reach every server
within 5 minutes.

## 4. Data model and storage choice

| Data | Store | Key / partitioning | Fields |
|---|---|---|---|
| Search events | Kafka `search-queries` (3 days), then the lake (Parquet in object storage, 90 days) | Kafka key = hash(normalized query): one query's counts aggregate on one partition | `query, locale, ts, user_hash, accepted_rank` |
| Decayed counts | Lake table, rewritten hourly | `(locale, query)` | `score_decayed, users_30d (HLL), last_seen, flags` |
| Index snapshot | Object storage, immutable, versioned | `snapshots/{locale}/{version}/index.bin` + manifest with checksum | Radix tree as flat arrays (nodes, labels, top-15 ids, strings) |
| Trending overlay | Object storage, pushed every minute | `overlay/{locale}/{minute}` | `prefix -> [(query, score)]` for ~10k queries |
| Blocklist | PostgreSQL (small, transactional, audited) | `entry_id` | `pattern, match_type, locales, reason, author` |
| Personal history | Wide-column store, TTL 90 days; cached on device | `user_id` | last 50 queries with timestamps |

**Why not a database on the read path?** 1M lookups/s at p99 < 15 ms, each needing the top 10
of a subtree, is a precomputed in-memory structure. A `prefix -> top10` KV store works (it is
the sharded variant of 6.3) but adds a network hop per keystroke for nothing while the data
fits in RAM. **Why the log is the source of truth:** the index is a pure function of
(log window, blocklist, ranking code), so losing every server costs a reload, and a bad
ranking change is fixed by rebuilding: the Kappa idea from [`stream_processing`](../stream_processing/).

O(n) means the work grows in step with n; O(log n) means that doubling n adds one step.

| Access pattern | Rate | Served by | Cost |
|---|---|---|---|
| Top-k for a prefix | ~1M/s peak | Radix tree in RAM on every server | O(prefix length) hops, ~1 µs |
| Trending for a prefix | same calls | Overlay hash map | one lookup |
| Is this suggestion blocked? | every response | Token automaton compiled from the blocklist | O(response length) |
| User history | once per session | Device; history store at sign-in | one partition read |
| Append event | 58k/s | Kafka | sequential append |
| Rebuild counts and index | hourly | Batch over the lake | last hour + counts table |

## 5. High-level design

```mermaid
flowchart LR
    U["Search box<br/>debounce, cancel, cache,<br/>merges own history"] --> LB["Regional L7 load balancer"]
    LB --> SS["Suggest service x43<br/>radix tree + overlay<br/>+ serve-time blocklist"]
    U -->|"executed search"| SB["Search backend"]
    SB --> K["Kafka: search-queries"]
    K --> FL["Stream job<br/>1-min windows, trend score"]
    K --> LAKE[("Data lake, 90 days")]
    LAKE --> AGG["Hourly batch<br/>decayed counts, HLL users,<br/>privacy and PII filters"]
    AGG --> BLD["Index builder<br/>top-15 per node"]
    BL[("Blocklist DB")] --> BLD
    BL -->|"push within 1 min"| SS
    BLD --> VAL["Validator<br/>golden prefixes, size delta"]
    VAL --> OBJ[("Object storage<br/>versioned snapshots")]
    FL -->|"overlay every minute"| SS
    OBJ -->|"canary, then fleet"| SS
```

**Read path.** A suggest server walks the radix tree for the prefix, takes the cached
top-15, merges overlay entries for the same prefix, drops anything the blocklist matches and
returns 10. No I/O. **Write path.** A stream job counts per query per minute and publishes a
small *trending overlay*; an hourly batch recomputes decayed counts, applies the privacy floor,
builds and validates a snapshot per locale; servers load it into a second buffer and swap a
pointer.

```mermaid
sequenceDiagram
    participant C as Browser
    participant E as Regional LB
    participant S as Suggest server
    participant T as Snapshot v873
    participant O as Trending overlay
    C->>C: keystroke, 75 ms debounce, prefix cache miss
    C->>E: GET /v1/suggest q=system d seq=14
    E->>S: SuggestRequest locale en-US
    S->>T: walk 2-3 edges, read cached top-15
    S->>O: lookup prefix
    S->>S: merge by score, drop blocked, keep 10
    S-->>C: 200 OK with seq=14 and snapshot id
    C->>C: drop if older than last shown, merge local history, render
```

## 6. Deep dives

### 6.1 The serving structure: cache the top-k at every node

[`search_geo/make_figures.cpp`](../search_geo/make_figures.cpp) measures the naive trie of
[`search_geo/trie.hpp`](../search_geo/trie.hpp) on a 300,000-query Zipf log (a 48,172-node trie;
the figure in [`search_geo`](../search_geo/README.md) section 9): an uncached `suggest` visits
all 48,172 nodes for the empty prefix, ~3,700 for one letter, ~750 for two, ~65 for three.
**The prefixes typed first and most often cost the most.** At 100M queries a one-letter subtree
holds millions of nodes.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Trie, walk subtree per request | Find node, DFS, heap of k | Smallest, trivial updates | Millions of nodes for 1–2 chars | Never at scale |
| **Trie with top-k cached per node** (`TopKTrie`, a character trie; production path-compresses it into a radix tree) | Each node stores the best k below it, from its children's lists | O(prefix length), ~1 µs | ~1.5x nodes in list entries (72,701 for 48,172 nodes at k=10); updates touch the root path | Index fits in RAM |
| Prefix hash table (`PrefixHashTable`) | `prefix -> top-k` for every prefix up to length L | One lookup; shards by hash | No sharing between prefixes; long prefixes need a fallback | When sharded (6.3) |
| Sorted array + range-max tree | Binary-search the prefix range, extract the k best with a max segment tree | ~4 GB instead of ~19 GB (strings, scores, a 2n-entry tree) | k × O(log n) cache misses: ~50–100 µs | Memory-bound, 10x corpus |
| Weighted FST (Lucene completion suggester) | Automaton sharing prefixes and suffixes; best-first by arc max weight | Very compact; built into Elasticsearch | Rebuild to update | Entity completion in an existing cluster |

**Choice: a radix tree with top-15 cached per node, built offline as an immutable,
pointer-free array layout.** Lookup cost is the prefix length; 19 GB is affordable;
immutability removes every concurrency question from a 1M req/s path.

- **Why cached lists are correct:** any completion in a node's top k is in the top k of the
  child subtree containing it, so a node's list = best k of its own term plus its children's
  lists (`TopKTrie._recompute`).
- **The decrement trap:** maintaining lists incrementally ("update the changed term in each
  ancestor list, re-sort") breaks when a count *drops*: the right replacement was never
  cached. The check's `StaleTrie` returns 47 wrong answers out of 2,460 prefixes after 3,000
  random increments and decrements; `TopKTrie` matches brute force. Production sidesteps it:
  the base is rebuilt from scratch and only the small overlay changes online.
- **Why 15, not 10:** serve-time filters (a phrase blocked since the build) can drop entries;
  if more than 5 are dropped, the server falls back to the parent prefix's list.

### 6.2 Ranking and freshness: a slow accurate base plus a fast overlay

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| All-time counts | Count forever | Stable | Yesterday's news wins; spikes take days | Static catalogues |
| 30-day sliding window | Count in window | Forgets | Cliffs; still slow for spikes | Simple products |
| **Decayed count** | $s \leftarrow s \cdot 2^{-\Delta t/H} + c_{\Delta t}$: with $H$ = 7 days, 1,000 old searches count as 500 after a week, 250 after two | Smooth, incremental, one number per query | Half-life $H$ is a product knob | Base index |
| **Trend score on short windows** | Last 5 min vs expected rate | Minutes to surface | Needs baselines and abuse gates | Overlay |
| Mutable trie updated per event | Increment on every server | Second-level freshness | 58k updates/s × 43 servers, ancestor repair, divergent replicas | Do not build |

**Base:** half-life $H = 7$ days gives an hourly factor $2^{-1/168} = 0.99588$ (a week has 168
hours; multiplying by it 168 times halves the score): the batch multiplies the counts table by it
and adds the last hour, never rescanning 30 days. Score = decayed count × quality multipliers
(acceptance and click-through rates). The **privacy floor** uses a HyperLogLog of distinct users per
query ([`probabilistic/hll.hpp`](../probabilistic/hll.hpp)): at least, say, 50 users.

**Overlay:** the stream job keys by query (Kafka already partitions that way), counts in
1-minute tumbling windows with a 10 s bounded-out-of-orderness watermark (the
`WindowOperator` of [`stream_processing/stream.hpp`](../stream_processing/stream.hpp)) and sums
the last five panes. It compares the 5-minute count $c$ with the expected count $\mu$ from the
decayed base rate. A random count with mean $\mu$ typically strays by about $\sqrt{\mu}$ (Poisson), so
$z$ says how many typical strays away $c$ is; the $+1$ avoids dividing by zero for new queries:

```math
z = \frac{c - \mu}{\sqrt{\mu + 1}} \qquad \mu = 20,\ c = 600:\ z = \frac{580}{\sqrt{21}} \approx 127 \qquad \mu = 50{,}000,\ c = 51{,}000:\ z \approx 4.5
```

The first is news; the second is a popular query having a normal day. A query trends only if
**$z \ge 10$** **and** it clears volume gates. Why 10 and not the textbook 3–4: ~8M distinct queries
are tested every 5 minutes, so even a pure-Poisson world would push hundreds of them over $z = 4$ by
chance in every window. The normal curve says
$8 \times 10^{6} \times 3.2 \times 10^{-5} \approx 250$; small counts have a longer tail, and with
the average of 2.2 searches per query and window it is ~750, three times that. Real counts are burstier still
(their variance is larger than their mean); at 10 chance crossings vanish while news (127 above)
clears easily. Tune it per locale against labelled past trends. The volume gates (≥ 200 searches and
≥ 100 distinct users in 5 minutes) mean one bot cannot manufacture a trend. The overlay keeps
~10,000 trending queries per locale, i.e. about $10{,}000 \times 20 = 200{,}000$ prefix entries, a
few MB pushed each minute. Freshness budget: 10 s watermark + up to 60 s window + ≤ 60 s publish ≈ 2
minutes worst case.

**Exact counts or sketches?** ~8M distinct queries per 5 minutes × 64 B ≈ 0.5 GB of keyed
state across the job: count exactly. Count-Min plus a heap or Space-Saving
([`probabilistic/cms.hpp`](../probabilistic/cms.hpp),
[`probabilistic/heavy_hitters.hpp`](../probabilistic/heavy_hitters.hpp)) earn their place when
dimensions multiply (per city × hour × device) or one process must watch the whole stream.

Both sources score in the same unit (expected searches per hour), so the server merges them
by taking the best 10 of the union.

### 6.3 Scaling the read path: replicate, shard or cache

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| **Full replica per server** | Every server holds every locale | No fan-out or routing | RAM grows with corpus | Index ≤ ~30% of RAM (now) |
| Shard by prefix range | `a–c`, `d–f`, ... | A typing session stays on one shard | `s` vastly outweighs `x`; split hot ranges | Rarely |
| Shard by hash of full prefix | Consistent hashing ([`partitioning/hashing.hpp`](../partitioning/hashing.hpp)) | Even load, any size | Prefix-table layout; each keystroke hits a different shard | Corpus beyond one server |
| Commercial CDN | Cache `(locale, prefix)` at the edge | Latency for distant users | Per-request pricing (below) | Only without regional presence |
| **Client cache + client-side personalization** | Browser caches per prefix, merges own history | Free; keeps responses global | Device storage, sync | Always |

**Choice: full replicas in four regions plus the client.** Why not a CDN for this tiny
response:

```math
\text{own fleet: } \frac{\$24{,}200/\text{month}}{9.1 \times 10^{11} \text{ req/month}} \approx \$2.7 \times 10^{-8}/\text{req} \qquad \text{CDN: } \frac{\$0.01}{10{,}000 \text{ req}} = \$10^{-6}/\text{req}
```

(Approximate list prices: \$0.77/hour for a 16-vCPU, 64 GB instance on demand, so 43 servers cost
\$24,200 a month; ~\$0.01 per 10,000 HTTPS requests at a commercial CDN in the US/EU.) Serving a
500-byte in-memory answer yourself is ~38x cheaper per request: for ~900B requests a month that is
~\$900k vs ~\$24k. (A server that is busy all day would be ~140x cheaper, but the fleet is sized for
the peak and for losing a region, so on average it uses only 27% of its 30,000 req/s.)
Companies that own edge points of presence run the suggest service there; everyone else
serves from regions and lets the browser cache.

**Hot prefixes are a non-problem.** In [`caching/hot_keys.hpp`](../caching/hot_keys.hpp) the
hottest key drives its shard to 3x the mean. With full replication every server answers every
prefix, so ten million people typing the same three letters after a news event spread across
the fleet. Stay replicated as long as you can.

**At 10x corpus (~190 GB)**: materialize `prefix -> top-15` for prefixes up to 25 characters,
hash-shard over 8–16 shards per region; or keep full replication with the sorted array +
range-max layout (~40 GB). Prefer the latter if 100 µs per lookup fits: no routing tier.

### 6.4 Building and shipping snapshots safely

A snapshot is a global config push: a corrupt one shows every user garbage within minutes.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Mutate live index | Apply deltas in place | Freshest | Divergence, read-path locking, no rollback | Never for the base |
| Delta patches | Ship changed entries | Small | Ordering bugs, drift | The overlay |
| **Rebuild + atomic swap** | New immutable file, validate, load into spare buffer, swap pointer | Deterministic, testable, instant rollback | 2x RAM during swap; ~19 GB per server per hour | Base index |

**Choice: hourly rebuild, validated and staged.**

1. **Build** per locale: sort the ~100M surviving queries, build the radix tree, fill top-15
   lists in one post-order pass, serialize to flat arrays (offsets, not pointers; mmap-able).
2. **Validate:** golden prefixes return plausible non-empty lists; node count and size within
   ±5% of the last version; zero blocklist hits in any cached list; sampled prefixes match a
   brute-force top-k from the counts table (the property [`search_geo/search_check.cpp`](../search_geo/search_check.cpp) tests).
3. **Publish** with a checksum in the manifest; servers verify after download (end-to-end
   integrity, [`blob_storage`](../blob_storage/)).
4. **Roll out** to 2% canary servers for 10 minutes comparing acceptance rate, empty-response
   rate and latency; then region by region.
5. **Roll back** by swapping the pointer: the previous version stays loaded for an hour; 48
   versions stay in object storage.

Transfer: download once per region and fan out peer-to-peer; cross-region copies are
$19 \text{ GB} \times 3 \times 24 \approx 1.4$ TB/day. **Serve-time blocklist:** a removal
cannot wait for the next build, so each server compiles the blocklist into a token-level
Aho–Corasick automaton and checks every outgoing suggestion; updates are pushed within a minute.

## 7. Scaling and evolution

| Growth | What breaks | Fix |
|---|---|---|
| 10x QPS | Fleet size | More stateless replicas; edge PoPs if owned; fewer requests per search (return the next prefix level's lists with each response) |
| 10x corpus | 190 GB per replica | Hash-sharded prefix table or sorted array + range-max (6.3) |
| Many more locales | Build time | Parallel per-locale builds; small locales share pools |
| Seconds-level freshness | Minute overlay | 10 s panes in the stream job; base stays hourly |
| Typo tolerance | `sytem` finds nothing | On thin results, expand the prefix within edit distance 1, that is one letter inserted, deleted or replaced (Levenshtein automaton over the tree), ranked lower |
| Generative suggestions | Unseen long-tail queries | A small language model for the tail only, under a strict latency budget and the same safety filter |

**Multi-region:** events flow to the region that builds each locale (EU locales in the EU if
residency requires); snapshots replicate everywhere. Servers are stateless consumers of
immutable files, so a region fails with no data recovery: traffic moves.

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Suggest server dies | LB health checks | Others absorb; autoscaler replaces | None |
| Region down | Probes, error rate | DNS/anycast shift; others at ~80% | +20–80 ms for shifted users |
| Bad snapshot | Validator; canary acceptance and empty rate | Never leaves canary; pointer rollback | ≤ 2% of servers for ≤ 10 min |
| Build late or failing | Snapshot age > 2 h | Serve last good snapshot; overlay continues | Slightly stale base |
| Stream job lag | Consumer lag, overlay age | Overlay entries expire after 15 min | Trends appear late |
| Blocklist push fails | Per-server blocklist version | Server stops serving overlay if its blocklist is > 10 min old | Fewer trends, never unsafe ones |
| History store slow | Client timeout | Global-only suggestions | No personal entries |
| Bot campaign on trends | Distinct-user gates, anomaly alerts | Per-user caps; manual block | None if gates hold |

The rule: **stale beats empty, and empty beats wrong.**

## 9. Security, privacy and abuse

- **Privacy floor:** a query typed by one person ("jane doe 555-0100") must never surface.
  Distinct-user threshold per query (HLL), PII patterns (emails, phone and card-like digit
  runs) removed at build, no input from incognito sessions.
- **Manipulation:** count distinct users, not events; cap each user's contribution per query
  per day; weight by account age; alert when distinct users jump without matching result clicks.
- **Offensive and defamatory suggestions:** policy-backed blocklist at build and serve time
  plus a report flow with an audit trail; autocomplete suggestions have been the subject of
  defamation lawsuits in several countries.
- **History:** encrypted, user-deletable, ≤ 90 days server-side, kept on device when possible.
- **Scraping the corpus prefix by prefix:** per-IP and per-session rate limits.

## 10. Observability and SLOs

| SLI | SLO / alert |
|---|---|
| Server p99 latency | < 15 ms; multi-window burn-rate alerts (errors now ÷ errors the SLO allows, [`observability`](../observability/)) |
| End-to-end p95 (real-user monitoring) | < 100 ms per region |
| Success (non-error, non-empty where the last hour had results) | 99.99% |
| Base snapshot age | < 2 h; page at 3 h |
| Trending freshness: a synthetic query injected into a test locale | appears < 5 min; page at 10 |
| Blocklist version lag per server | < 5 min |
| Blocked suggestions served | 0; any is an incident |

Quality is monitored like an SLO: **acceptance rate**, **keystrokes saved per search** and
mean reciprocal rank of the accepted suggestion (1 for the first place, 1/2 for the second, 0 if none
is accepted; one of each averages 0.5) gate every snapshot and ranking launch.

## 11. Cost

Approximate on-demand list prices; reserved capacity typically saves 30–40%.

| Component | Arithmetic | \$/month |
|---|---|---|
| Suggest servers | 43 × \$0.77/h × 730 h | ~24,200 |
| Kafka | 4 brokers × ~\$0.80/h × 730 + 9 TB disk (3 days × 1 TB × RF 3) × \$0.08/GB | ~3,100 |
| Stream job | 6 nodes × ~\$0.40/h × 730 | ~1,750 |
| Hourly batch | ~200 vCPU × 0.25 h × 720 runs = 36,000 vCPU-h × \$0.048 | ~1,700 |
| Index builds | one 32-vCPU machine, ~20 min per hour | ~400 |
| Log storage | 250 GB/day × 90 days = 22.5 TB × \$0.023/GB | ~520 |
| Cross-region snapshots | 1.4 TB/day × 30 × ~\$0.02/GB | ~860 |
| Personal history store | ~6-node wide-column cluster | ~2,500 |
| **Total** | | **~\$35,000** |

Serving is ~70% and scales with requests, so the levers are **requests per search**
(6 → 4 removes a third of the fleet), **reserved instances**, and only then index size.

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | Trie, top 10 by count | Freshness, personalization, per-keystroke latency budget | Safety and privacy as the main product risks, with a removal SLA and a privacy floor |
| Data & storage | Trie in memory, counts in a DB | Log as source of truth, decayed counts, immutable snapshots | Picks the layout by memory and CPU numbers now and at 10x (cached tree vs prefix table vs range-max array) |
| Scaling | "Shard by first letter" | Replicate while it fits; hash-shard later; debounce | Sizes the fleet from requests per search and attacks that number; CDN vs own-server cost per request |
| Failure handling | Replicas behind an LB | Stale snapshot on build failure; canary | Snapshot = global deploy: validation, staged rollout, pointer rollback; stale > empty > wrong |
| Cost / operability | Absent | Instance count | Monthly model with the dominant term; acceptance rate as a launch gate |
| Evolution | Absent | Typo tolerance, trending | Two-speed pipeline that can absorb generative suggestions behind the same safety filter |

**Principal-only insights**

- **The client is half the system.** Debounce, cancellation, sequence numbers, per-prefix
  caching and client-side personalization set both latency and fleet size.
- **Do not build a mutable distributed trie.** An hourly deterministic base plus a minute-level
  overlay makes correctness (the decrement trap), rollback and testing easy.
- **Every suggestion is a statement by the company.** The privacy floor, PII filters and
  serve-time blocklist sit on the core path with SLOs.
- **The snapshot is the blast radius.** Validation and staged rollout are worth more than any
  latency optimization.
- **Quality is the metric:** a faster index with worse acceptance rate is a regression.

## 13. Common mistakes and red flags

- Walking the subtree per request: fails on the short prefixes that dominate traffic.
- Writing counts to a database per keystroke, or using a database on the read path.
- Sharding by first letter without noticing the skew.
- Ignoring the client: no debounce, no cancellation, stale responses overwriting newer ones.
- "A trie per user" for personalization.
- No privacy threshold; no way to remove a suggestion now; no rollback for a bad index.
- Careful storage math, and no mention that QPS drives the cost.

## 14. Follow-up questions

1. **How do you personalize without breaking caching?**
   <details><summary>Answer</summary>

   Keep the server response global per `(locale, prefix)` and merge personal candidates on the
   client: the device holds the last ~50 queries (synced at sign-in), filters them by prefix and
   shows matches first. Coarse signals (country, language) become a few list variants, keeping
   the cache key space small. Per-user tries are never needed.

   </details>

2. **How would you match in the middle of a query ("design" → "system design")?**
   <details><summary>Answer</summary>

   Insert each query under every word start ("system design interview" under `system`,
   `design` and `interview`), each entry pointing to the full query. With ~3 words per query
   the index grows ~3x (~60 GB), which pushes you to the sharded prefix table or the range-max
   layout. Rank infix matches below prefix matches.

   </details>

3. **Walk me through a breaking-news query reaching suggestions.**
   <details><summary>Answer</summary>

   Searches reach Kafka within a second; the 1-minute window closes after the 10 s watermark;
   the 5-minute sum clears $z \ge 10$ and the volume gates; the next per-minute overlay
   includes it; servers swap the overlay. About 2 minutes worst case. The next hourly base
   picks it up through decayed counts, and the overlay entry expires when the spike ends.

   </details>

4. **Why not Elasticsearch's completion suggester?**
   <details><summary>Answer</summary>

   For entity completion over a catalogue you already index, it is the right call: an
   in-memory FST per shard with weights from a field. For global query completion at ~1M req/s
   you still compute popularity, decay, trends and privacy floors elsewhere, and a
   general-purpose cluster per keystroke costs more than a purpose-built in-memory tree.

   </details>

5. **How do you remove a suggestion everywhere within 5 minutes?**
   <details><summary>Answer</summary>

   Write the entry (audited, idempotent); a publisher pushes the compiled patterns to every
   server within a minute; servers filter each outgoing list, using the 5 spares per node to
   keep 10 results. The next build excludes the phrase permanently. Alert on per-server
   blocklist version lag and stop serving trends from a lagging server.

   </details>

6. **The corpus grows to 1B suggestible queries. What changes?**
   <details><summary>Answer</summary>

   The cached tree grows to ~190 GB. Either hash-shard a `prefix -> top-15` table over 8–16
   shards per region (consistent hashing, a routing tier) or switch to a sorted array plus a
   range-max tree (~40 GB, ~50–100 µs per lookup) and keep full replication. I would pick the
   latter if the latency budget allows, because full replication keeps operations simple and
   hot prefixes harmless.

   </details>

7. **How do you evaluate a new ranking formula?**
   <details><summary>Answer</summary>

   Offline, replay a day of logs: at each prefix length, how often is the finally submitted
   query in the top k, the mean reciprocal rank, keystrokes saved. Online, an A/B test on
   acceptance rate, keystrokes saved and downstream search success, with reports per million
   suggestions as a guardrail.

   </details>

8. **How do you handle languages without spaces, or IME input?**
   <details><summary>Answer</summary>

   Per-locale normalization and indexes. For Chinese and Japanese the prefix often arrives as
   a romanized or kana composition string, so completions are also indexed under their
   phonetic forms; infix matching needs a word segmenter instead of whitespace. Ranking,
   snapshots and the overlay are unchanged.

   </details>

9. **Ten million people type the same three letters at once. What happens?**
   <details><summary>Answer</summary>

   Nothing special: every server holds the full index, so the load balancer spreads the hot
   prefix across the fleet, and browsers cache the response for a minute. A hot key only hurts
   when one shard owns it, which is a reason to stay replicated as long as possible.

   </details>

10. **What do you show for an empty prefix?**
    <details><summary>Answer</summary>

    The user's recent searches (client-side) plus the locale's top trending queries (one
    precomputed list, cacheable for a minute). It is the most requested "prefix", so it is a
    constant-time lookup cached at every layer.

    </details>

### Variants to practice

1. **Typeahead completes products in a shop, and an out-of-stock or delisted product must vanish from
   suggestions within 10 seconds.**

   <details><summary>What changes</summary>

   The hourly rebuild of section 6.4 and the per-minute overlay are both too slow, and mutating the
   radix tree in place walks into the decrement trap of section 6.1. Do what Lucene does for
   deletes: keep the immutable snapshot and apply a live bitmap of suppressed product ids at serve
   time, pushed as deltas every second (100 M products is a 12.5 MB bitmap;
   [`search_geo`](../search_geo/) section 6). The spare-entry rule of 6.1 (cache 15, serve 10, fall
   back to the parent prefix when more than 5 are dropped) now fires constantly during a sale, so
   raise the spares or scan the subtree live for the affected prefixes. The `max-age=60` of section
   3 must drop to a few seconds, or browsers keep showing what is gone.

   </details>

2. **Suggestions must work offline in a mobile keyboard within a 20 MB on-device budget.**

   <details><summary>What changes</summary>

   The 19 GB index of section 2 cannot ship, so the decision becomes which completions to ship: the
   head of the distribution per locale, encoded as a weighted FST or the sorted-array layout of 6.1,
   both far more compact than a radix tree with 15 cached ids per node. Size it by measured
   coverage, the share of last week's accepted suggestions the 20 MB set would have produced, not by
   a guessed count. Updates ship as periodic diffs, and trends and blocklist removals arrive
   whenever the device is online; the blocklist must be enforced on the device too, because a
   removed phrase can no longer be filtered at serve time. Privacy improves: personal history never
   leaves the device ([`search_geo`](../search_geo/) section 9).

   </details>

3. **Typeahead is sold as a service to 50,000 customer sites with corpora from 1,000 to 50 M entries
   each.**

   <details><summary>What changes</summary>

   Full replicas (section 6.3) assumed one corpus that fits a server; the sum of all tenants does
   not, and most tenants are tiny. Place tenants on shards by size through a tenant-to-shard
   directory, give the few large tenants dedicated replicas, and isolate noisy ones in cells
   ([`partitioning`](../partitioning/) section 13). Rebuild cost now scales with the tenant: a
   10,000-entry corpus rebuilds in milliseconds, so small tenants get a new snapshot on every change
   instead of hourly, while large ones keep the build, validate and canary pipeline of 6.4. The
   privacy floor of 6.2 does not apply to catalogue entities, but tenant isolation does: tenant A's
   suggestions must never reach tenant B, so the tenant id is part of every cache key and every
   snapshot path.

   </details>

4. **The search box also completes the user's own private items (documents, contacts, mail subjects)
   alongside public queries.**

   <details><summary>What changes</summary>

   Private items can never enter the shared index or a shared cache, so the response is no longer
   global per `(locale, prefix)` and the `Cache-Control: public` of section 3 becomes `private`.
   Keep the global path and add a per-user index: ~10,000 items x 50 B is ~500 KB per user, 50 TB
   for 100 M users, too big to replicate everywhere, so it is sharded by `user_id` and loaded into
   a serving node's memory when the search box gains focus, one fetch per session instead of per
   keystroke. That only works with **user-affinity routing**: the 43 global servers sit behind a
   load balancer that sprays keystrokes, so the next keystroke would land on a node without the
   index. Add a private-suggest tier routed by consistent hashing on `user_id` with bounded load
   ([`partitioning`](../partitioning/)); it serves the private part and calls the replicated
   global path for the rest. Size it by Little's law: 174,000 searches/s at peak × ~60 s resident
   after the last keystroke ≈ 10 M users × 500 KB = 5 TB, ~40 nodes of 128 GB, which is also
   about what its ~1 M keystrokes/s need. Losing a node remaps ~1/40 of users, who reload their
   index on the next keystroke. Every private suggestion is checked against the item's current ACL at serve time,
   because shared documents lose members ([`security`](../security/) section 7), and the merge with
   global suggestions runs on the server inside the 15 ms budget. The privacy floor protects
   aggregated queries; per-user data needs authorization instead.

   </details>

## 15. Real-world references

- **LinkedIn, *Cleo: the open source technology behind LinkedIn's typeahead search*
  (LinkedIn Engineering, 2012):** in-memory prefix indexes including per-member network
  data, global and personal candidates merged per request (case study 16.4 in
  [`search_geo`](../search_geo/)).
- **Facebook, *The Life of a Typeahead Query* (Facebook Engineering, 2010):** a user's own
  connections prefetched into the browser for instant local matches while servers supply
  global results: the client-side merge of 6.3.
- **Curtiss et al., *Unicorn: A System for Searching the Social Graph* (VLDB 2013):** the
  in-memory, document-partitioned index behind Facebook's typeahead and graph search.
- **Google, *How Google autocomplete works in Search* (The Keyword, 2018) and *How Google
  autocomplete predictions are generated* (2020):** predictions built from real searches,
  freshness for trending topics, and policies for removing predictions.
- **Bar-Yossef and Kraus, *Context-Sensitive Query Auto-Completion* (WWW 2011); Shokouhi and
  Radinsky, *Time-Sensitive Query Auto-Completion* (SIGIR 2012):** the "most popular
  completion" baseline and why time-aware counts beat all-time counts.
- **Elasticsearch completion suggester documentation; M. McCandless, *Using Finite State
  Transducers in Lucene* (2010):** the FST alternative for entity completion.
- **Metwally, Agrawal and El Abbadi, *Efficient Computation of Frequent and Top-k Elements in
  Data Streams* (ICDT 2005):** Space-Saving, implemented in
  [`probabilistic/heavy_hitters.hpp`](../probabilistic/heavy_hitters.hpp).

Related designs: [22-search-engine.md](22-search-engine.md),
[18-ad-click-aggregator.md](18-ad-click-aggregator.md) (the same windowed counting at billing
accuracy), [25-distributed-cache.md](25-distributed-cache.md) (hot keys).
