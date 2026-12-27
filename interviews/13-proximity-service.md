# Design Yelp / nearby places (proximity service)

> **Asked at:** Google (Maps), Meta, Amazon, Uber, DoorDash, Yelp, Microsoft (Bing Maps) · **Difficulty:** ★★☆ · **Time:** 45–60 min
> **Concepts:** [`search_geo`](../search_geo/) (geohash, quadtree, S2/H3), [`caching`](../caching/), [`databases`](../databases/), [`partitioning`](../partitioning/), [`messaging`](../messaging/) (CDC), [`blob_storage`](../blob_storage/) (photos), [`replication`](../replication/)
> **Prerequisite reading:** sections 10–14 of [`search_geo/README.md`](../search_geo/README.md) with [`search_geo/geohash.hpp`](../search_geo/geohash.hpp) and [`search_geo/quadtree.hpp`](../search_geo/quadtree.hpp); the CDC indexing pipeline (section 8 of the same README); cache-aside and invalidation in [`caching`](../caching/).

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

"Find ramen open now within walking distance" combines a spatial query, filters, ranking and a
read-mostly catalogue. The geohash math is the part candidates rehearse; the parts that
separate levels are elsewhere: Manhattan has thousands of places per square kilometre and
Wyoming almost none, so a fixed radius is wrong everywhere; "open now" is a time-zone problem;
the index is small enough to replicate but must stay fresh after owner edits; and the dominant
cost is not the index at all, it is the photos.

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants to see |
|---|---|---|
| 0–5 | Clarify: search inputs, filters, ranking, write path, freshness | Read/write ratio stated; reviews scoped out |
| 5–10 | Estimates: QPS, places, index size, density | Index fits in RAM; density varies ~2,000x |
| 10–15 | API and data model | Cursor pagination, ETags; source of truth vs search index |
| 15–25 | High-level design: search tier, details tier, CDC indexing, photos via CDN | Clean read path; derived index |
| 25–40 | Deep dives: spatial index, density-adaptive radius, ranking and "open now", sharding and freshness, caching | Numbers from the geo module; trade-offs |
| 40–45 | Failures, privacy, cost, evolution | Location privacy; image bytes dominate cost |

## 1. Clarify the problem

- **What does a search take?** A point (GPS or map centre) or a map viewport, an optional
  radius, a category or free text, filters (open now, price, rating). Viewport search
  ("search this area") is a bounding box, not a circle.
- **How are results ranked?** Not by distance alone: rating, review count, relevance and
  distance blend. Pure distance sort is a filter mode.
- **Who writes?** Business owners and moderators edit places; users write reviews (a separate
  service whose aggregates feed ranking). Edits are rare.
- **Freshness?** An owner's edit visible to its owner immediately and in search within a minute.
- **Global?** Yes; queries are local to the user, which matters for sharding and regions.

**Functional requirements**

1. `search(lat, lng, radius?, category | text, filters)` → ranked, paginated places.
2. `search(viewport, ...)` for the map.
3. `get(place_id)` → details (hours, address, photos, rating).
4. Owners create and update places; changes reach search within ~1 minute.

| Non-functional | Target | Why |
|---|---|---|
| Search latency | p99 < 200 ms server-side (99 of 100 are faster) | Interactive map panning |
| Details latency | p99 < 100 ms | Most traffic |
| Availability | 99.99% reads, 99.9% writes | Reads are the product; edits can wait |
| Consistency | Eventual for search (≤ 1 min), read-your-writes for an owner's own edits | Search is a derived view |
| Scale | 200M places, 100M DAU | Section 2 |

**Out of scope:** reviews internals, reservations and payments, turn-by-turn routing, ads
(mention as a ranking input), real-time moving objects (that is
[12-ride-hailing.md](12-ride-hailing.md)).

## 2. Back-of-the-envelope estimates

Assumptions: 100M DAU; 5 searches per user per day; 3 detail views per search; 200M places;
1% of places edited per day; peak/average = 3 (lunch and dinner in big markets); a day has 86,400 s.

**Read QPS**

```math
\text{search: } \frac{100\text{M} \cdot 5}{86{,}400} = \frac{5 \times 10^{8}}{86{,}400} \approx 5{,}800/\text{s},\ \text{peak} \approx 17{,}400/\text{s} \qquad \text{details: } 3\times \Rightarrow 17{,}400/\text{s},\ \text{peak} \approx 52{,}000/\text{s}
```

**Write QPS:** 1% of 200M places = 2M edits/day = 23/s. Rating aggregates from ~10M reviews/day add
116/s. Searches alone outnumber edits ~250:1, and all index updates together ~42:1.

**Storage**

- Source of truth: ~1 KB per place (name, address, hours, categories, attributes) ×
  200M = **200 GB**: one PostgreSQL primary with replicas, for now.
- Compact geo index: ~30 B of fields (id, float32 coordinates, cell id, category bits, rating,
  price) plus a 672-bit (84 B) open-hours bitmap ≈ 100–120 B per place × 200M ≈ **20–24 GB**:
  fits in one server's RAM, as [`search_geo`](../search_geo/) section 14 computes.
- General-purpose search index (text fields, doc values, BKD geo points): ~500 B of searchable
  source per place, ~1.5x on disk → ~**150 GB per copy**.
- Photos: 10 per place × ~200 KB including derived sizes = 2 MB × 200M = **400 TB**.

**Density** is the number that shapes the query. Assume ~2,000 places/km² in a dense
downtown, ~50 in suburbs, ~1 in rural areas. A fixed 2 km radius returns

```math
\pi \cdot 2^2 \cdot 2{,}000 \approx 25{,}000 \text{ candidates downtown} \qquad \pi \cdot 2^2 \cdot 1 \approx 13 \text{ rural}
```

**Bandwidth:** a search response of 20 results × ~300 B ≈ 6 KB → 17,400 × 6 KB ≈ 100 MB/s at
peak. Photos: 1.5B detail views/day × 5 images × ~30 KB = **225 TB/day** from the CDN.

**So what?**

1. The index is small and read-mostly: **precompute, replicate everywhere, refresh by CDC.**
2. Server QPS is modest (17k); **locality (each region's peak lands on its few local shards) and
   availability, not global throughput, set node counts.**
3. **Density varies ~2,000x**, so radius must adapt (section 6.2).
4. **Image bytes dwarf everything** (225 TB/day vs ~9 TB/day of API responses): cost lives in
   the CDN, not the geo index (section 11).

## 3. API design

```http
GET /v1/places/search?lat=40.7411&lng=-73.9897&category=ramen&open_now=true&min_rating=4&limit=20
Authorization: Bearer <token>
```

```json
{
  "results": [
    {"place_id": "p_7Hq2", "name": "Menkoi", "lat": 40.7420, "lng": -73.9885,
     "distance_m": 140, "rating": 4.6, "review_count": 512, "price": 2,
     "open_now": true, "closes_at_local": "22:00", "thumbnail": "https://img.example.com/p_7Hq2/t/1.webp"}
  ],
  "search_radius_m": 1200,
  "next_page_token": "eyJ2IjoxLCJzbmFwIjoiZHI1cnN1IiwiYWZ0ZXIiOlswLjgzMSwicF83SHEyIl19"
}
```

- **Radius is optional:** the server picks it from local density (6.2) and returns the radius
  used so the client can draw it. Viewport search uses `bbox=minLat,minLng,maxLat,maxLng`.
- **Pagination:** an opaque, signed keyset token encoding `(index snapshot, last score,
  last place_id)`; offsets would skip or repeat results as the index refreshes
  ([`api_design/pagination.hpp`](../api_design/pagination.hpp)). Cap at ~5 pages: people
  refine rather than scroll.
- **Details:** `GET /v1/places/{id}` with `ETag`; an owner passes `min_version` from their last
  write to get read-your-writes.
- **Owner writes:** `POST /v1/places` with `Idempotency-Key`; `PATCH /v1/places/{id}` with
  `If-Match: "<version>"` so two editors cannot silently overwrite each other
  ([`api_design/etag.hpp`](../api_design/etag.hpp)); `412` on conflict.
- **Rate limits:** per API key and per IP (scraping is the main abuse); `429` with
  `Retry-After`.

## 4. Data model and storage choice

**Source of truth: PostgreSQL** (transactions for owner edits and moderation, foreign keys,
200 GB fits one primary; shard by `place_id` hash when it doesn't).

```sql
CREATE TABLE places (
  place_id      BIGINT PRIMARY KEY,          -- Snowflake-style id
  name          TEXT NOT NULL,
  lat           DOUBLE PRECISION NOT NULL,
  lng           DOUBLE PRECISION NOT NULL,
  geohash       CHAR(12) NOT NULL,           -- for ops queries and shard routing
  categories    INT[] NOT NULL,
  price_level   SMALLINT,
  tz            TEXT NOT NULL,               -- IANA zone, e.g. 'America/New_York'
  weekly_hours  JSONB NOT NULL,              -- local-time intervals per weekday
  special_hours JSONB,                       -- holidays, closures
  status        TEXT NOT NULL,               -- active | closed | pending_review
  owner_id      BIGINT,
  version       BIGINT NOT NULL,             -- optimistic concurrency, CDC ordering
  updated_at    TIMESTAMPTZ NOT NULL
);
CREATE TABLE place_stats (place_id BIGINT PRIMARY KEY, rating_sum BIGINT, rating_count INT,
                          popularity REAL, updated_at TIMESTAMPTZ);
```

**Search document** (derived; one per place, written with `version` as an external version so
an old update can never overwrite a newer one):

```json
{"place_id": "p_7Hq2", "location": {"lat": 40.7420, "lon": -73.9885}, "cell_l12": "89c25a1",
 "categories": [431, 17], "name": "Menkoi", "price": 2, "bayes_rating": 4.57,
 "review_count": 512, "popularity": 0.82, "open_bitmap_utc": "<672 bits, next 7 days>",
 "version": 41}
```

| Access pattern | Rate (peak) | Store | Key / index |
|---|---|---|---|
| Nearby search with filters | 17k/s | Search index (geo + filters + score) | geo shard by cell range; BKD on `location` |
| Place details | 52k/s | Redis cache → Postgres replicas | `place_id` |
| Owner edit | 23/s | Postgres primary | `place_id`, `If-Match` version |
| Rating aggregate update | 116/s | Postgres `place_stats` → CDC | `place_id` |
| Index update | ~140/s | CDC → Kafka → indexer | Kafka key `place_id` (per-place order) |
| Photo read | ~87k/s avg, ~260k/s peak images | CDN → object storage | `/{place_id}/{size}/{n}.webp` |

## 5. High-level design

```mermaid
flowchart LR
    C["Mobile and web clients"] --> CDN["CDN<br/>photos, map tiles"]
    C --> GW["API gateway<br/>auth, rate limits"]
    GW --> SS["Search service<br/>radius choice, query plan,<br/>rerank, hydrate"]
    SS --> RC["Candidate cache<br/>cell, category, radius"]
    SS --> IDX["Search index<br/>geo shards x replicas<br/>per region"]
    SS --> DM["Density map<br/>places per cell, in RAM"]
    GW --> DS["Details service"]
    DS --> R["Redis cache"]
    DS --> PGR[("Postgres replicas")]
    GW --> OW["Owner write service"]
    OW --> PG[("Postgres primary")]
    PG --> PGR
    PG -->|"WAL"| CDC["CDC connector"]
    CDC --> K["Kafka: place-changes"]
    K --> IXR["Indexer<br/>enrich, hours bitmap"]
    IXR --> IDX
    K -->|"invalidate"| R
    REV["Review service"] -->|"rating aggregates"| PG
    CDN --> OBJ[("Object storage<br/>photos")]
```

**Read path.** The search service looks up local density, picks a radius (or uses the viewport),
checks the candidate cache of the user's cell, otherwise queries the index shard covering that cell
plus a margin (6.5), using geo + category + filters and a cheap score, re-ranks the top few hundred
with the full formula using the user's exact location, and hydrates names and thumbnails from the
details cache. **Write path.** Owner edits commit to Postgres; CDC streams the row change to Kafka;
the indexer recomputes derived fields (Bayesian rating, open-hours bitmap) and upserts the document
with its version; the same event invalidates the details cache.

```mermaid
sequenceDiagram
    participant U as App
    participant S as Search service
    participant D as Density map
    participant Q as Candidate cache
    participant I as Index shard us-east-3
    participant H as Details cache
    U->>S: search lat 40.7411 lng -73.9897 ramen open_now
    S->>D: density of cell dr5ru
    D-->>S: about 1900 places per km2, ramen share 0.6 percent
    S->>S: radius for 60 candidates, round to 1.2 km bucket
    S->>Q: get dr5ru6 ramen r1200
    Q-->>S: miss
    S->>I: geo_distance 1.76 km around the cell centre, category 431, open bitmap slot now
    I-->>S: 158 candidates with cheap scores
    S->>Q: put candidates, TTL 60 s
    S->>S: exact distance from user, 74 within 1.2 km, full score, keep 20
    S->>H: multi-get 20 summaries
    H-->>S: names, thumbnails
    S-->>U: 20 results, search_radius_m 1200, page token
```

```mermaid
sequenceDiagram
    participant O as Owner app
    participant W as Write service
    participant P as Postgres primary
    participant K as Kafka via CDC
    participant X as Indexer
    participant I as Search index
    O->>W: PATCH hours, If-Match version 40
    W->>P: UPDATE where version = 40, set 41
    P-->>W: 1 row
    W-->>O: 200, version 41
    P->>K: WAL change for place p_7Hq2
    K->>X: change event, key p_7Hq2
    X->>X: rebuild open bitmap in UTC for 7 days
    X->>I: upsert with external version 41
    Note over I: searchable after next refresh, about 1 s
```

## 6. Deep dives

### 6.1 The spatial index

A lat/lng B-tree selects a band 2 km (0.018 degrees) tall around the planet: with 200M places over
~120 degrees of populated latitude that is 200M × 0.018 / 120 = 30,000 rows to return a few dozen
([`search_geo`](../search_geo/) section 10). You need a key whose 1-D order keeps 2-D neighbours
together, or a tree built for two dimensions.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Geohash keys in a sorted store | Prefix = cell = key range; query 3x3 cells or an exact cover, filter by haversine (the distance along the Earth's surface) | Any KV store, Redis `GEOSEARCH`; readable | Distortion near poles; edge effects need neighbours | Plain KV backends, cell ids for caching |
| Quadtree in memory | Split leaves above capacity | Adapts to density | Pointer structure; must be rebuilt per replica | Custom in-memory index |
| S2 / H3 cells | Cells in Hilbert-curve order (a path through all cells that always steps to a neighbour, so close cells get close ids) on a cube / hexagons; coverings | Low distortion, 64-bit ids, coverer API | Opaque ids; library dependency | Sharding, analytics, company-wide cell standard |
| **BKD tree (Lucene `geo_point`)** | k-d tree blocks on disk inside each segment | Geo + text + filters + scoring in one query | General engine overhead (~150 GB vs 20 GB) | Default for place search |
| R-tree (PostGIS GiST) | Bounding-box tree in the database | Polygons, joins, transactions | Database CPU on the read path | Small scale, polygon-heavy |

Numbers you can quote from the module: a single geohash cell misses 39% of true neighbours (recall
0.61: of the places truly in range, 61% were returned, over 140 queries in
[`search_geo/search_check.cpp`](../search_geo/search_check.cpp)); the 3x3 block finds all but reads
33x the hits for a 1 km circle; an exact cover at precision 6–7 reads 1.15–2.5x the hits for 16–238
seeks. A quadtree with capacity 16 never has a leaf above 16 points where a fixed grid's fullest
cell had 291.

**Choice: a Lucene-based engine (Elasticsearch/OpenSearch) with `geo_point`** for the search
tier: one query does geo filtering, category and attribute filters and a scoring function,
and it is a well-trodden operational path. Store an S2 or geohash cell id per document anyway:
it is the shard key, the cache key and the analytics dimension. If the interviewer removes the
engine, build per-category sorted arrays of `(geohash12, place_id)` (the `GeohashIndex` of
[`search_geo/geohash.hpp`](../search_geo/geohash.hpp)): an exact cover becomes a few binary-search
range scans, ~100 B per place, 20 GB per replica. That is ~7x smaller than the general
engine and the right move at 100x QPS.

### 6.2 Density: choosing the radius

A fixed radius returns 25,000 candidates downtown and nothing in the countryside.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Fixed radius | Always 2 km | Simple | 25k candidates or zero | Never as the only mode |
| Expanding radius | Start small, double until ≥ k results | Adapts | 1–3 extra round trips in sparse areas | Fallback |
| Best-first k-nearest | Quadtree priority queue (`QuadTree.knn`) | Exact k nearest, one pass | Needs the tree; "nearest" ignores quality | Pure distance mode |
| **Density map → radius** | Precomputed places per cell per category; solve for the radius that yields a target candidate count | One round trip; predictable cost | A map to rebuild nightly | Default |

**Choice: density-derived radius with one expansion as fallback.** For a target of $N$
candidates and local density $\rho$ (places/km² of that category), a circle of radius $r$ holds
$N = \pi r^2 \rho$ places; solve for $r$:

```math
r = \sqrt{\frac{N}{\pi \rho}} \qquad \text{ramen downtown: } \rho = 2{,}000 \times 0.6\% = 12,\ N = 60 \Rightarrow r = \sqrt{\frac{60}{37.7}} \approx 1.26 \text{ km}
```

All categories downtown ($\rho = 2{,}000$, $N = 400$): $r = \sqrt{400/6{,}283} \approx 250$ m.
Rural ($\rho = 1$): $r \approx 11$ km. Clamp to [100 m, 25 km] and round to a few buckets
(250 m, 600 m, 1.2 km, ...) so results are cacheable. The density map holds one number per non-empty (geohash-5 cell,
top-level category) pair: ~4.9 km cells over populated land give a few million entries, tens
of MB in RAM, rebuilt nightly from the index. If the first query returns fewer
than $k$ after filters (open now removes many at 3 a.m.), double once.

### 6.3 Ranking, filters and "open now"

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Distance only | Sort by haversine distance | Predictable | A 2.1-star place next door wins | "Sort by distance" mode |
| Rating only | Sort by mean stars | Simple | 5.0 from 3 reviews beats 4.6 from 500 | Never raw |
| **Blended score** | $w_1 \cdot \text{bayes} + w_2 \cdot e^{-d/d_0} + w_3 \cdot \text{popularity} + w_4 \cdot \text{text}$ | Balances quality and convenience | Weights need offline metrics and A/B tests | Default |
| Learned ranker | Gradient-boosted trees over features, top few hundred | Best relevance | Training data, feature store | After v1 |

**Bayesian average** shrinks small samples toward the global mean $m$ with prior weight $C$, as if
every place started with $C$ = 20 imaginary reviews of 3.8 stars:

```math
\text{bayes} = \frac{C m + n \bar r}{C + n} \qquad m = 3.8,\ C = 20: \quad \frac{76 + 3 \cdot 5.0}{23} = 3.96 \quad \text{vs} \quad \frac{76 + 500 \cdot 4.6}{520} = 4.57
```

so the well-reviewed 4.6 outranks the lucky 5.0. **Distance decay** $e^{-d/d_0}$ is 1 at the door,
0.37 at distance $d_0$ and 0.14 at $2d_0$, with $d_0$ tied to the chosen radius (dense areas
penalise distance faster, since walking 1 km downtown skips hundreds of alternatives).

**"Open now" is a time-zone problem.** Hours are stored in local time with an IANA zone;
daylight-saving transitions and holiday overrides make "local 11:00–22:00" map to different UTC
instants on different days. The indexer precomputes, for the next 7 days, a UTC bitmap of 15-minute
slots: $7 \times 96 = 672$ bits = 84 bytes per place, rebuilt nightly and on every hours edit. "Open
now" becomes one bit test at slot $\lfloor (t - t_0) / 15 \text{ min} \rfloor$ (rounded down; $t_0$
is the start of the bitmap), with no time-zone arithmetic on the query path and correct across zone
borders and DST.

Two-stage execution: the index applies hard filters and a cheap score to pick a few hundred
candidates; the search service computes exact distances from the user's true position and the
full blend for those only.

### 6.4 Sharding, replication and freshness

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Full replica per node | Every node holds every place | No routing | 150 GB per node in a general engine | Compact custom index (20 GB) |
| Hash by place_id | Scatter-gather to every shard | Even data | Every query fans out; tail latency | Never for local queries |
| **Geo shards by cell ranges** | Contiguous Hilbert/S2 ranges balanced by place count | A query hits 1 shard (2–4 at borders) | Rebalance when a city grows | Default |
| Per-city shards | Shard = metro | Intuitive | 1,000x size skew between cities | Small footprints |

**Choice: 8 geo shards of ~19 GB**, each a contiguous range of S2 cells balanced by place
count, so Manhattan and Montana can share a shard only if their counts add up. A query's
cover lands in one shard most of the time; at a border the search service queries both and
merges (the 3x3 lesson at shard scale). Scatter-gather to all shards would turn one slow
replica into every query's tail ([`search_geo`](../search_geo/) section 7: at 16 shards a 1%
hiccup rate already hits $1 - 0.99^{16} = 0.15$, ~15% of queries).

**Replication across 3 regions, sized per region.** Globally the peak needs only
$17{,}400 / (2{,}000 \times 0.6) \approx 15$ node-equivalents (assuming ~2,000 geo-filtered
queries/s per node, run at 60%: 1,200/s), which suggests "2 copies of every shard in every region,
two copies per 64 GB node = 24 nodes". That is wrong in the place that matters: users search near
themselves, so a region's **own** peak lands on the few shards that cover its geography, while
copies of distant shards sit idle. Size each region from its regional peak (its share of the
5,800/s average × the same 3x peak) and its local shards' share, with
$\text{copies} = \max(2, \lceil \text{shard peak} / 1{,}200 \rceil)$, one hot copy per node, and
one copy of each distant shard (two per node) for remote queries and failover:

| Region (share of users) | Regional peak | Local shards (hottest) | Local copies | Distant shards | Nodes |
|---|---|---|---|---|---|
| Americas (45%) | $0.45 \times 5{,}800 \times 3 \approx 7{,}800$/s | 4 (~2,600/s, big metros) | 3 + 2 + 2 + 2 = 9 | 4 → 2 nodes | 11 |
| Europe/Africa (35%) | ~6,100/s | 2 (~3,050/s each) | 3 + 3 = 6 | 6 → 3 nodes | 9 |
| Asia-Pacific (20%) | ~3,500/s | 2 (~1,750/s each) | 2 + 2 = 4 | 6 → 3 nodes | 7 |

**27 nodes** instead of 24, and the extra copies sit exactly on the hot shards; the 60% target
lets a hot shard lose one of three copies and run at ~70%. A **region loss** sends, say, the
Americas' 7,800/s to Europe, which holds one copy of each Americas shard (2,000/s flat out against
a 2,600/s hottest shard). Rather than pre-provisioning a neighbour's hot shards everywhere (\~+9
nodes per region), add replicas on failover: a 19 GB shard copies from a peer in well under a
minute at 10 Gbit/s, and meanwhile the candidate cache (6.5) and smaller default radii absorb the
hottest cells, with the extra 50–150 ms the failover already costs.

**Freshness:** CDC lag (~1 s) + Kafka + indexer batching (≤ 5 s) + refresh (1 s) ≈ 10 s
typical, inside the 1-minute target. Kafka is keyed by `place_id` and the indexer writes with
external versions, so replays and reorders are harmless ([`messaging`](../messaging/)). The
owner's read-your-writes is solved on the details path, not by making search synchronous:
the write returns `version 41`, the owner's app sends `min_version=41`, and the details
service bypasses a cache entry older than that.

### 6.5 Caching what is cacheable

| Layer | Key | TTL | Hit ratio driver |
|---|---|---|---|
| CDN | image URL (immutable, versioned) | 1 year | Popular places' photos |
| **Candidate cache** | (cell of the query point: geohash-6 for radius buckets from 1.2 km, geohash-7 below; category, radius bucket, filter set, open slot) | 60 s | Zipf over busy cells × common categories |
| Details cache (Redis, cache-aside) | `place_id` | 1 h + CDC invalidation | Zipf over places |
| Density map | in process | nightly | n/a |

Caching **final results** per exact point is useless (no two users stand at the same point);
caching per snapped point returns wrong distances. Caching **candidates** per cell and re-ranking
with the user's exact location lets everyone in the cell share the expensive part, and keeps answers
exact **only if the fetch covers every user in the cell**. A geohash-6 cell measures 805 m × 611 m in
Paris (1,223 m wide at the equator, × cos 48.9°). A list fetched within 1.2 km of one user misses on
average 20% of what lies within 1.2 km of another user in that cell.

So fetch around the cell centre with radius $r + h$, where $h$ is half the cell's diagonal (505 m in
Paris, 555 m in Manhattan), and drop by exact distance from the user afterwards. A place within $r$
of a user who stands at most $h$ from the centre is never more than $r + h$ from the centre (the
triangle inequality). The margin costs area: $(1.76/1.2)^2 = 2.1$ times the candidates in Manhattan.
Keep it near 2x by taking the largest cell with $h$ at most about $r/2$: geohash-6 from 1.2 km up,
geohash-7 ($h \approx 0.1$ km) for the 250 m and 600 m buckets, where a geohash-6 margin would read
up to 10x.

Details use cache-aside with delete-on-CDC-event; the stale-set race and its fixes are in
[`caching/races.hpp`](../caching/races.hpp). Size: 52k/s over a Zipf catalogue; caching the hottest
20% of places (40M × ~1 KB = 40 GB, two replicas) is near the cost optimum shape of
[`caching`](../caching/) section 12.

## 7. Scaling and evolution

| Growth | What breaks | Fix |
|---|---|---|
| 10x places (2B POIs, every address) | 1.5 TB per index copy | Switch to the compact custom index (200 GB) or more geo shards; drop text fields not searched |
| 10x QPS (public Places API) | Index nodes, cache | Candidate cache + compact replicated index; per-key quotas |
| Polygon queries ("delivers to me") | Points-only index | Store each delivery zone as an S2 covering; index `cell -> restaurant ids`; point lookup = a few cell ids |
| Personalization | Global ranking | Re-rank stage with user features (cuisine affinity, past visits), not a per-user index |
| Real-time signals (wait times, busyness) | Hourly aggregates | Stream job per cell ([`stream_processing`](../stream_processing/)) writes a fast-changing side table joined at re-rank |

**Multi-region:** Postgres primary in one region with cross-region replicas (writes are 23/s
and can tolerate a remote round trip); the search index rebuilt from the same Kafka stream in
every region, so regions converge independently. A region loss shifts users to the nearest
region, which already holds one copy of every shard and adds replicas of the failed region's
hot shards within minutes (section 6.4).

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Index node down | Cluster health | Replica in region serves; rebalance | None |
| Whole region down | Probes | DNS shift; other regions hold one copy of every shard and add replicas of the hot ones | +50–150 ms; a few minutes of smaller radii and cached candidates |
| CDC connector stuck | Lag metric, canary edit not visible in 2 min | Restart from the last committed WAL position; backfill by `updated_at` | Search stale for edits |
| Bad index mapping or analyzer deploy | Canary queries, zero-result rate | Build a new index, switch an alias, keep old for rollback | None if staged |
| Postgres primary fails | Replication health | Promote a replica; owner writes pause ~30 s | Edits fail briefly; reads unaffected |
| Redis cluster loss | Hit ratio drop | Gutter pool, request coalescing ([`caching/stampede.hpp`](../caching/stampede.hpp)); DB replicas sized for a cold cache | Slower details |
| Hot cell (stadium event, tourist hub) | Shard p99 | Candidate cache absorbs; extra replicas of that shard | None |
| Wrong hours for a timezone change | Customer reports; DST canaries | Bitmap rebuilt nightly from tz database updates | "Open" shown wrongly |

## 9. Security, privacy and abuse

- **User location is sensitive.** Log only coarsened locations (geohash-6, ~1 km) with short
  retention; never log location with user id in analytics without consent; aggregate heatmaps
  only above a minimum count per cell (the Strava lesson in [`search_geo`](../search_geo/)).
- **Trilateration:** exact distances to a place from many query points reveal its exact location:
  each distance is a circle around the query point, and three circles meet in one point. For
  home-based businesses or private listings, show an area, round distances (e.g. to 100 m) and
  jitter the displayed pin.
- **Fake listings and hijacked pages:** owner verification (postcard, phone, document checks)
  before edits go live; edits to name, address and phone go through moderation.
- **Ranking manipulation:** review fraud detection lives in the review service; ranking uses
  trust-weighted aggregates and caps the influence of new accounts.
- **Scraping:** the catalogue is the asset. Per-key quotas, result caps per query, anomaly
  detection on systematic grid scans of coordinates.

## 10. Observability and SLOs

| SLI | SLO / alert |
|---|---|
| Search p99 latency, by region and density bucket | < 200 ms; burn-rate alerts (errors now ÷ errors the SLO allows) |
| Zero-result rate, by country | Alert on 2x baseline (a broken filter or shard) |
| Index freshness: synthetic edit on a test place until searchable | < 60 s; page at 5 min |
| CDC lag | < 10 s |
| Candidate and details cache hit ratios | Alert on sudden drops |
| Shard balance (docs and QPS per shard) | Rebalance at 1.5x mean |
| Quality: click-through rate, "directions" taps per search | Launch gates for ranking changes |

## 11. Cost

Approximate on-demand list prices; CDN at committed-volume pricing (list prices start several
times higher).

| Component | Arithmetic | \$/month |
|---|---|---|
| Search index nodes | 27 × \$0.77/h (16 vCPU, 64 GB) × 730 (sized per region, 6.4) | ~15,200 |
| Search and details services | ~20 × \$0.34/h × 730 | ~5,000 |
| Postgres | primary + 2 replicas × ~\$1.00/h × 730 + storage | ~2,500 |
| Redis | 80 GB (2 copies) on ~4 nodes × \$0.43/h × 730 | ~1,300 |
| Kafka + CDC | small cluster | ~1,500 |
| Photo storage | 400 TB × \$0.023/GB | ~9,200 |
| **Photo delivery** | 225 TB/day details + ~75 TB/day list thumbnails = 300 TB/day × 30 = 9 PB × ~\$0.02/GB | **~180,000** |
| **Total** | | **~\$215,000** |

The geo search tier is ~10% of the bill; **image storage and delivery are ~88%.** The levers are image
formats (WebP/AVIF often cut bytes substantially versus JPEG), serving the right size per
device, lazy-loading below-the-fold photos, and longer client caching. Shaving 30% of image
bytes saves more than the entire search tier costs.

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | Radius search with geohash | Filters, ranking, owner edits, freshness | Read/write ratio drives the architecture; privacy of user location and of home businesses |
| Data & storage | Places table + geohash column | Postgres truth, CDC-fed search index, versioned upserts | Compact custom index vs general engine (20 vs 150 GB) as a 10x/100x decision |
| Scaling | Shard by geohash prefix | Geo shards balanced by count, density-adaptive radius | Locality: each region is sized from its own peak on its own hot shards, not from global QPS |
| Failure handling | Replicas | CDC lag and backfill, alias swaps | Freshness canaries, DST canaries, cold-cache capacity |
| Cost / operability | Absent | Node count | Image bytes are the bill; levers ranked by dollars |
| Evolution | Absent | Polygons, personalization | Cell ids (S2/H3) as a company-wide standard for shards, caches and analytics |

**Principal-only insights**

- **Density, not distance, is the design parameter.** Derive the radius from the expected
  candidate count; every downstream cost then becomes predictable.
- **Cache candidates, not answers.** Location makes answers unique; candidates per cell are
  shared. Fetched with a margin of half a cell diagonal and re-ranked by exact distance, they give
  the answer of an uncached query, at most 60 s old.
- **Time is the hidden dimension.** "Open now" across time zones, DST and holidays is a
  precomputation problem, done at write time.
- **The bill is pictures.** The geo index is a rounding error next to image delivery.
- **Ranking is a feedback loop with a business owner.** Popularity → impressions → clicks →
  popularity starves new places (the Bayesian prior pins a 0-review place at $m = 3.8$ forever if it
  never gets shown). Reserve a small exploration budget per result page (for example 1 of 20 slots
  for a place with fewer than 10 reviews), measure it, and own the policy questions that ride on the
  same score (sponsored results, fairness to new businesses, regulator scrutiny of
  self-preferencing) explicitly, not as weights someone tuned.
- **What not to build:** a custom spatial index before a general engine stops meeting latency
  or cost; adopt a cell system once and share it across teams.

## 13. Common mistakes and red flags

- A B-tree on `lat` and `lng` as the plan, or querying only the user's own geohash cell.
- A fixed radius everywhere; sorting by distance only or by raw average rating.
- Scatter-gather to hash-partitioned shards for a local query.
- Updating the search index synchronously in the write transaction (dual write).
- Ignoring time zones for "open now".
- Caching final results keyed by raw coordinates.
- Never mentioning photos and the CDN in the cost.

## 14. Follow-up questions

1. **Design it without Elasticsearch.**
   <details><summary>Answer</summary>

   Per-category sorted arrays of `(geohash12, place_id)` plus a columnar side array of
   attributes, built offline from the CDC-maintained table and replicated to every search node
   (~20 GB). A query picks the precision from the radius, computes an exact cover
   (`cover_circle`), binary-searches each cell's key range, filters by haversine and attributes,
   and scores. Updates go to a small in-memory delta merged at query time, with a full rebuild
   every few hours.

   </details>

2. **How do you support "search this area" on a map?**
   <details><summary>Answer</summary>

   A bounding-box query covered by cells at a precision tied to the zoom level. At low zoom,
   return aggregated clusters per cell (counts, a representative top place) instead of
   individual pins; precompute cluster aggregates per cell and zoom so panning is a cache hit.

   </details>

3. **How do you answer "restaurants that deliver to me"?**
   <details><summary>Answer</summary>

   It is the inverse query: point-in-polygon over delivery zones. Store each zone as an S2
   covering (a few dozen cells at mixed levels) and index `cell -> restaurant ids`. A user's
   point maps to one cell id per level (~30 lookups), giving candidates; verify exactly with the
   polygon only for those.

   </details>

4. **k nearest vs within radius: how do you implement k nearest?**
   <details><summary>Answer</summary>

   Best-first search on a tree (pop nodes by minimum possible distance; a popped point is the
   next nearest) or ring search on a grid: search ring after ring, and stop when the k-th best
   distance so far is no larger than the distance from you to the edge of the searched block. "One
   more ring after k are found" is not enough: standing at the right edge of your cell, a place in a
   corner of ring 1 can be 2.49 cell sides away and a place in ring 3 only 2.01. With the density
   map, one expanded radius query usually suffices.

   </details>

5. **Why not Redis GEO alone?**
   <details><summary>Answer</summary>

   `GEOSEARCH` on a sorted set scored by a 52-bit geohash is fast for pure radius queries, but
   one key lives on one shard, and filters, text and ranking must be done in your service. It
   is a fine choice for moving objects or a single attribute; for place search you would
   rebuild most of a search engine around it.

   </details>

6. **How do rating changes reach ranking?**
   <details><summary>Answer</summary>

   The review service updates `place_stats` aggregates; CDC streams them; the indexer
   recomputes the Bayesian rating and upserts. To avoid 116 index writes/s of tiny changes,
   batch per place over a minute; rating freshness of minutes is fine.

   </details>

7. **A city has a huge event; one shard's p99 triples. What do you do?**
   <details><summary>Answer</summary>

   Short term: add replicas of that shard (replicas copy from peers in minutes) and rely on the
   candidate cache, which absorbs repeated queries from the same cells. Long term: split the
   shard's cell range at the median place count, which is a metadata change plus a copy.

   </details>

8. **How would you migrate from geohash to S2 cell ids?**
   <details><summary>Answer</summary>

   Add the new field to every document (reindex into a new index behind an alias), dual-write
   both fields, switch readers per feature behind flags (sharding last, since it moves data),
   verify results match on shadow traffic, then drop geohash. Analytics tables keep both
   columns for a transition period.

   </details>

9. **How do you keep the user's location private while still personalizing?**
   <details><summary>Answer</summary>

   Use precise location only in the request path, never stored with identity; store coarse
   cells with short retention for analytics; personalize from explicit signals (saved places,
   cuisines) rather than location history unless the user opted in.

   </details>

10. **What changes for a global Places API sold to developers?**
    <details><summary>Answer</summary>

    Per-key quotas and billing, stricter abuse detection (grid scraping), stable versioned
    responses, higher cache value (many apps query the same busy cells), and probably the
    compact custom index to make QPS cheap. Field masks let callers pay only for the fields
    they request.

    </details>

### Variants to practice

1. **One million food trucks and pop-ups move during the day and update their position every minute.**

   <details><summary>What changes</summary>

   The pipeline of section 6.4 (CDC, Kafka, indexer, refresh) is built for ~140 updates/s of static
   places; 1 M moving places at one update a minute add ~16,700/s, 120x, each a delete and reinsert
   in a segment-based engine. Split the catalogue: moving places live in an in-memory grid with TTL
   expiry, the supply index of [`12-ride-hailing.md`](12-ride-hailing.md)
   ([`search_geo`](../search_geo/) section 15), and the search service queries both and merges
   before re-ranking. Their candidates are never held in the 60 s candidate cache of 6.5, and the
   nightly density map either ignores them or is kept per hour, because a lunchtime cluster of
   trucks changes local density.

   </details>

2. **Users search along a route: "coffee within a 5-minute detour on my drive to the airport".**

   <details><summary>What changes</summary>

   The query shape flips from a circle to a corridor: cover a buffered polyline with S2 cells
   ([`search_geo`](../search_geo/) section 13) and query every geo shard that covers it, so one
   query may touch several shards and the scatter-gather tail of 6.4 comes back. Straight-line
   distance stops being the ranking signal: a candidate's cost is its detour time, which needs a
   one-to-many routing call per query (the ETA service of
   [`12-ride-hailing.md`](12-ride-hailing.md)), so cap candidates per corridor before routing. A 30
   km route with a 1 km buffer on each side is $30 \times 2 + \pi \cdot 1^2 \approx 63$ km², ~3,000
   places of all categories at suburban density (section 2) and several dozen coffee shops, which
   bounds the routing work. The candidate cache
   still pays when keyed per (cover cell, category) rather than per query.

   </details>

3. **An emergency closure must disappear from search within 5 seconds and never show as "open" again.**

   <details><summary>What changes</summary>

   Section 6.4's ~10 s typical freshness and the 60 s candidate cache of 6.5 both break this: a
   cached candidate list can show a closed place for a minute after the index is right. Keep the
   cache, but carry `(place_id, version)` in cached candidates and filter them at re-rank against a
   small in-memory map of recently changed places fed from the same Kafka topic: at 23 edits/s a 60
   s window is ~1,400 entries, so every search node holds it. Shorten the indexer batch from ≤ 5 s
   to ~1 s and give closures a priority lane in it. This is filter-at-read, the move the news feed
   makes for deletes, applied to a geo cache ([`caching`](../caching/) section 8).

   </details>

4. **A filter "has a table for 4 at 19:30" must use live availability from a reservation system that
   changes thousands of times a second.**

   <details><summary>What changes</summary>

   Availability is too volatile for the index of section 6.1 (every booking would be a reindex), so
   it becomes a join at query time: the index returns geo candidates (74 after the distance check in
   the sequence of section 5), the search service batch-checks their availability against the
   reservation service, and only then ranks and paginates. If 10% of the 17,400 searches/s at peak
   use the filter, that is ~130k availability lookups/s, so cache per `(place, slot)` for a few
   seconds, rely on the booking step to re-check, and fetch more candidates than needed because
   filtering after retrieval underfills pages ([`partitioning`](../partitioning/) section 10). The
   page token must tolerate availability changing between pages, so it encodes the last score and
   place id, never an offset into a filtered list.

   </details>

## 15. Real-world references

- **Yelp Engineering, *Moving Yelp's Core Business Search to Elasticsearch* (2017):** Yelp's
  move of business search onto Elasticsearch, combining geo, text and custom ranking.
- **Elasticsearch `geo_point` on Lucene points (BKD trees):** Lucene 6 introduced dimensional
  points in 2016 and Elasticsearch 5 moved `geo_point` onto them.
- **Redis `GEOADD` / `GEOSEARCH` documentation:** places stored in a sorted set scored by a
  52-bit interleaved geohash.
- **Google S2 Geometry library (s2geometry.io)** and **Uber Engineering, *H3: Uber's Hexagonal
  Hierarchical Spatial Index* (2018):** cell systems for coverings, sharding and aggregation
  (case study 16.5 in [`search_geo`](../search_geo/)).
- **AWS, *Geo Library for Amazon DynamoDB* (2013):** geohash-based radius queries on a plain
  key-value store, the "you implement the covering" pattern.
- **PostGIS documentation (GiST spatial indexes, `ST_DWithin`):** the in-database R-tree option.
- **Strava Global Heatmap (2017–2018):** aggregated location data revealed sensitive sites;
  the reason for minimum counts per cell (case study 16.6 in [`search_geo`](../search_geo/)).
- **Foursquare's 2010 outage** (case study 14.9 in [`partitioning`](../partitioning/)): a
  location app's shard imbalance, a reminder that geographic data skews.

Related designs: [12-ride-hailing.md](12-ride-hailing.md) (moving objects),
[08-typeahead.md](08-typeahead.md) (place-name autocomplete),
[22-search-engine.md](22-search-engine.md), [26-hotel-reservation.md](26-hotel-reservation.md).
