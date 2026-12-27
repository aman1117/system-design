# Design maps and navigation (Google Maps-style): routing, ETA and tiles

> **Asked at:** Google (Maps), Apple (Maps), Microsoft (Bing Maps), Uber, Lyft, Amazon (logistics), Meta, TomTom, HERE, Mapbox · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** core: [`search_geo`](../search_geo/) (cells, quadtree = tile pyramid, Z-order and Hilbert ids), [`stream_processing`](../stream_processing/) (event-time windows for segment speeds), [`networking`](../networking/) (CDN, origin shield), [`caching`](../caching/) (hit-ratio math, TTLs); also: [`partitioning`](../partitioning/) (graph and geo partitions), [`blob_storage`](../blob_storage/) (tile archives, small-file problem), [`reliability`](../reliability/) (degraded modes, shedding), [`security`](../security/) (location privacy, abuse), [`observability`](../observability/) (SLOs), [`estimation`](../estimation/), [`architecture`](../architecture/) (cells, releases)
> **Prerequisite reading:** [`search_geo`](../search_geo/) sections 11–13 with [`space_curves.hpp`](../search_geo/space_curves.hpp); [`stream_processing`](../stream_processing/) sections 7–9 with [`stream.hpp`](../stream_processing/stream.hpp); [`networking`](../networking/) section 12 with [`cdn.hpp`](../networking/cdn.hpp); [`caching`](../caching/) sections 1, 4 and 7; [`blob_storage`](../blob_storage/) section 12.

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

"Shortest path" is the part everyone rehearses, and Dijkstra is the wrong answer: on a continental
road graph it takes seconds per query. The interview is about three other things. **Preprocessing**
that makes a query take a millisecond *and* can absorb a new traffic picture every minute;
**ETAs** built from millions of noisy phone positions that must be matched to roads, aggregated
without leaking anyone's commute, and corrected by a model; and **tiles**, a read path of a million
requests per second whose cost is almost entirely CDN bytes. Three different systems share one
artifact: the map release.

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants to see |
|---|---|---|
| 0–5 | Clarify: directions vs live navigation, traffic, tiles, offline, modes | You split the product into routing, traffic/ETA and map display |
| 5–10 | Estimates: route queries, concurrent navigators, probe points, tile requests, graph size | Navigation refreshes, not the directions button, size routing; the graph fits in one box |
| 10–14 | APIs: directions, navigation session, tiles, offline manifest | Route tokens, versioned tiles, cacheable responses |
| 14–18 | Data model: graph artifact, segment speeds, profiles, tiles | Stable segment ids; artifacts vs databases |
| 18–26 | High-level design; directions sequence; traffic-minute sequence | Map release pipeline, routing replicas, probe pipeline, CDN |
| 26–42 | Deep dives: routing algorithm, live metrics, ETA from probes, tiles and CDN, releases and offline | Paper numbers, options tables, a defended choice |
| 42–55 | Scaling, failures, privacy and abuse, SLOs, cost, level-up | CDN bytes dominate cost; fake-traffic abuse; degraded modes |
| 55–60 | Follow-ups | Calm, quantitative answers |

## 1. Clarify the problem

- **Which surfaces?** Map display (pan and zoom), directions with alternatives, turn-by-turn
  navigation with live rerouting. Search and geocoding are a separate system
  ([`22-search-engine.md`](22-search-engine.md), [`13-proximity-service.md`](13-proximity-service.md)).
- **Which modes?** Driving first; walking and cycling are other cost functions on the same graph.
  Public transit is a different algorithm (variant 3).
- **Traffic?** Live: "traffic updates every minute" is the requirement to design around.
- **Coverage and scale?** Global, hundreds of millions of daily users, a world road graph.
- **Offline?** Users download a region and get display, search and routing without a network.
- **Data source?** Assume you own a map-building pipeline fed by licensed data, community edits and
  imagery; the pipeline's internals (conflation, imagery ML) are out of scope, its *output* is not.

**Functional:** render the map at any zoom; compute driving routes with traffic-aware ETAs and up to
3 alternatives; run navigation sessions that refresh ETA and offer faster routes as traffic changes;
ingest probe positions from consenting devices to estimate traffic; publish map updates; offer
offline regions.

**Non-functional**

| Property | Target | Why |
|---|---|---|
| Directions latency | p50 < 200 ms, p99 < 1 s server-side, continental routes included | The user is waiting with the keyboard down |
| Tile latency | p99 < 100 ms from the edge for cached tiles | Panning must feel physical |
| Traffic freshness | Segment speeds published every 60 s; incident to visible in a few minutes | Stale traffic means wrong routes |
| ETA accuracy | Most trips within ±10% of actual (measured, per city) | The number users judge the product by |
| Availability | 99.99% tiles and directions; navigation must degrade, never stop | People are driving |
| Consistency | Route and its ETA computed on one map release and one traffic snapshot | Steps and geometry must agree |
| Privacy | No individual trajectory recoverable from published traffic | Probes are location histories |

**Out of scope:** search and geocoding internals, satellite and street imagery, place pages, map
editing tools, the ML internals of the ETA model (you design where it sits and how it is fed).

## 2. Back-of-the-envelope estimates

Assumptions (round numbers, not any company's figures): 500M DAU; 4 map sessions per user per
day with ~40 tile requests each; 1 directions request per user per day; 20% of DAU navigate
(100M sessions/day, 25 minutes on average); navigating phones record 1 GPS point per second and
upload in 10 s batches, plus ~15% more points from background contributors; peak/average = 3
(commutes).

**Routing load.** Directions: $500\text{M} / 86{,}400 = 5{,}800$/s average, **17.4k/s peak**.
Concurrent navigators by Little's law ([`estimation`](../estimation/) section 5):

```math
\frac{100\text{M sessions} \times 25\text{ min}}{1{,}440\text{ min/day}} = 1.74\text{M average} \Rightarrow 5.2\text{M peak}
```

Each session re-checks its ETA and looks for a faster route once per traffic update (60 s), and
leaves the route about once per 10 minutes:

```math
\frac{5.2\text{M}}{60\text{ s}} = 86.8\text{k refreshes/s}, \qquad \frac{5.2\text{M}}{600\text{ s}} = 8.7\text{k reroutes/s} \quad\Rightarrow\quad \approx 113\text{k route computations/s at peak}
```

**Probes.** 5.2M × 1.15 ≈ 6M points/s peak; 32 B per point (delta-encoded time,
lat, lng, speed, heading, accuracy) = **192 MB/s ≈ 1.5 Gb/s** (× 8 bits per byte). Uploads: 5.2M ÷ 10 s
≈ 520k requests/s plus background contributors ≈ **600k/s peak**. Per day:
1.74M × 1.15 × 86,400 ≈ 173B points × 32 B = **5.5 TB/day**.

**Road graph** (assumption; CRP's 2013 OpenStreetMap instances already had 163M vertices for North
America and 189M for the "Old World", section 15): a routable world graph of ~500M vertices and
~1.1B directed arcs.

| Item | Arithmetic | Size |
|---|---|---|
| Arcs | 1.1B × 12 B (head, cost, packed class/flags) | 13 GB |
| Vertices | 500M × 12 B (coordinates, first-arc offset) | 6 GB |
| Arc geometry for drawing routes | shape points, delta-encoded | ~20 GB |
| CRP overlay topology, all levels | paper: 2.9 GiB North America + 3.4 GiB Old World (1 GiB = 1.07 GB) | ~7 GB |
| One metric (cell matrices) | paper: ~200 MiB per continent | ~0.4 GB per metric |
| **Per routing replica** | | **~45 GB of RAM** |

**Traffic and profiles.** Live speeds on ~100M covered arcs; ~10% change meaningfully per minute
→ 10M × 6 B = 60 MB raw, ~20 MB compressed per minute per replica (330 KB/s). Historical profiles
of 672 quarter-hour bins (7 days × 96) at 1 B each would be $1.1\text{B} \times 672 = 740$ GB;
clustering profiles into ~10k shapes (2 B id + 1 B scale per arc) makes it **3.3 GB**.

**Tiles.** 500M × 4 × 40 = 80B requests/day; half are served from the device
cache, so 40B reach the CDN = 463k/s average, **1.39M/s peak**. At ~20 KB per vector tile:
$40\text{B} \times 20\text{ KB} = 800$ TB/day = **74 Gb/s average, ~220 Gb/s peak, 24 PB/month**.
The pyramid: zoom $z$ has $4^z$ tiles, so z0–14 is a geometric series with sum $(4^{15} - 1)/3$ = 358M tiles
(mostly empty ocean; check it on z0–2: 1 + 4 + 16 = 21 = (64 − 1)/3), and a planet vector tile set is on
the order of 100 GB.

**Machines.** Routing at ~8 ms of CPU per directions request (query, path unpacking, 3
alternatives, ETA model) and ~3 ms per refresh: 17.4k × 8 + 86.8k × 3 + 8.7k × 8 ≈ 470k ms of work per
second = 470 busy vCPUs, ~940 at 50% utilization, ≈ 30 servers of 32 vCPU /
256 GB, ×1.5 to survive a zone ≈ **45–60 servers worldwide**. Dijkstra instead (2.5 s per
continental query, section 6.1): $113\text{k/s} \times 2.5\text{ s} = 283{,}000$ busy cores.

**So what.**
1. **Preprocessing is not optional:** it turns 283,000 cores into a few hundred, and seconds into milliseconds.
2. **The graph fits in one machine's RAM (~45 GB):** replicate it whole; never shard a query across machines.
3. **Navigation refreshes are 5x the directions load** and are paced by the traffic cadence, so the
   two are designed together: refreshing faster than traffic changes buys nothing.
4. **Traffic is a stream problem** (6M points/s, 600k uploads/s), and per-segment data is sparse (section 6.3).
5. **Tiles are a bytes problem:** 24 PB/month through a CDN is the dominant cost (section 11).

## 3. API design

**Directions** (cacheable for a few seconds only for identical requests; normally computed):

```http
GET /v1/directions?origin=52.5200,13.4050&destination=48.1374,11.5755&mode=drive
    &depart_at=now&alternatives=3&avoid=tolls
Authorization: Bearer <token>
```

```json
{
  "routes": [{
    "summary": "A9", "distance_m": 584210, "duration_s": 19980, "duration_in_traffic_s": 21360,
    "eta_confidence": {"p10_s": 20400, "p90_s": 22800},
    "polyline": "u{~vHk|zpA...", "legs": [{"steps": [{"maneuver": "turn-right", "distance_m": 420, "street": "Unter den Linden"}]}],
    "traffic_spans": [{"from_idx": 0, "to_idx": 812, "level": "slow"}]
  }],
  "route_token": "rt_v1.map=2026-11-18.1.traffic=1795014060.sig=...",
  "map_release": "2026-11-18.1"
}
```

The `route_token` pins the map release and traffic snapshot, so a later refresh can explain *why*
the ETA moved and the navigation service can re-evaluate the same path on new speeds.

**Navigation session** (one long-lived stream per navigating device, gRPC or WebSocket,
[`networking`](../networking/) section 13): `POST /v1/navigation/sessions {"route_token": ...}`
returns a session id; on the stream the client sends probe batches and the server pushes
`{"type": "ETA_UPDATE", "duration_s": ...}`, `{"type": "BETTER_ROUTE", "saves_s": 240, ...}` and
incident notices. Probe batches carry `{"session": "s_9", "seq": 412, "points": [[t_ms, lat_e7,
lng_e7, speed_cm_s, heading, acc_m], ...]}`; the server drops any `seq` it has already accepted, so
retried uploads are idempotent.

**Tiles** (served by the CDN; the origin rarely sees them):

```http
GET /v1/tiles/basemap/14/8802/5373.mvt          -> 200, Content-Encoding: gzip, ETag: "c8f1...",
                                                    Cache-Control: max-age=86400, stale-while-revalidate=604800
GET /v1/tiles/traffic/14/8802/5373.mvt          -> Cache-Control: max-age=60
GET /v1/styles/default.json, /v1/glyphs/{fontstack}/{range}.pbf, /v1/sprites/...   (immutable, versioned URLs)
```

**Offline:** `GET /v1/offline/regions/de-berlin/manifest?have=2026-10-01.1` returns the list of
changed tile and graph chunks (by content hash) since the release the device has; chunks are
immutable, CDN-cached objects.

**Platform APIs** (developers): a one-to-many / many-to-many matrix endpoint for fleets
([`12-ride-hailing.md`](12-ride-hailing.md)), per-key quotas with token buckets
([`rate_limiters.hpp`](../reliability/rate_limiters.hpp)), `429` with `Retry-After`. Errors: `404
NO_ROUTE` (island, closed area), `422` unroutable point (snapped more than 500 m from a road),
`503` with a cached or straight-line fallback flag when degraded.

## 4. Data model and storage choice

Most of this system's data is **built artifacts**, not database rows: a map release is compiled
once, written to object storage and memory-mapped by every server that needs it.

```text
release/2026-11-18.1/
  graph/        vertices.bin, arcs.bin, turns.bin, geometry.bin     (arrays, mmap)
  partition/    cell ids per vertex for 5 levels (2^8 .. 2^20 vertices per cell)
  overlay/      CRP overlay topology (metric independent)
  ids/          stable_segment_id <-> arc index, both directions
  tiles/        basemap archive per z6 region (one file + directory index)
  offline/      region packs as content-addressed chunks
  profiles/     arc -> (profile_cluster_id, free_flow_speed)
```

```text
arc (12 B in memory):  head_vertex u32 | base_cost u32 | road_class u4, speed_cat u4,
                       access_mask u8 (car, truck, bike, foot, bus...), flags u16 (oneway, toll, ferry, tunnel)
stable_segment_id:     u64, survives releases; matched by geometry when the road is redrawn
live_speed (in RAM, per minute):  segment_id -> (travel_time_ds u16, confidence u8, samples u8)
incident:              id, segment_ids[], type (closure, crash, works), start, expected_end, source, confidence
```

**Stable segment ids are a contract.** Traffic history, live speeds, incident reports and partner
feeds are keyed by segment, and the graph is rebuilt every release. If ids changed with each build,
years of speed profiles would orphan overnight. Ids are persisted across builds by matching
geometry, and split or merged roads map old ids to new ones with offsets (the idea behind dynamic
location referencing standards such as OpenLR).

**Tiles are packed, not one object per tile.** 358M mostly tiny objects per release is the
small-file problem of [`blob_storage`](../blob_storage/) section 12: store one archive per region
with a directory index (the approach of single-file formats such as PMTiles) and let the tile origin
serve byte ranges. Tile ids are quadkeys: the bits of $x$ and $y$ interleaved, one base-4 digit per
zoom level (in binary $x$ = 2 is 10 and $y$ = 1 is 01, which gives the digits 1, 2: each is the $x$ bit + 2 ×
the $y$ bit),
which is the Z-order curve of [`space_curves.hpp`](../search_geo/space_curves.hpp)
`z_index`; a tile's descendants share its prefix, so "every tile under this z6 tile" is one key
range.

| Access pattern | Peak rate | Store | Key |
|---|---|---|---|
| Route query | 113k/s | routing replica RAM (whole graph) | vertex ids from snapping |
| Snap point to road | 113k/s | per-replica R-tree or S2 cell index of arcs | cell id |
| Live speed update | 1 snapshot/min, ~20 MB delta | Kafka compacted topic `segment-speeds` → replicas | segment id |
| Probe ingest | 6M points/s | Kafka `probes` | pseudonymous trip id (rotates) |
| Navigation session state | 5.2M sessions | session store (RAM, TTL 2 h) | session id |
| Tile fetch | 1.39M/s at the edge | CDN → shield → tile origin → object storage | z/x/y (quadkey) |
| Map release artifacts | daily | object storage, immutable | release id / path |
| Probe history | 5.5 TB/day, 30-day raw retention | object storage, columnar by date and region | date, S2 cell |

## 5. High-level design

```mermaid
flowchart LR
    APP["Mobile and web clients"] -->|"tiles, styles"| CDN["CDN edge PoPs"]
    CDN --> SH["Origin shield"]
    SH --> TO["Tile origin<br/>range reads on archives"]
    APP -->|"directions"| GW["API gateway<br/>auth, quotas"]
    APP -->|"nav stream, probes"| NG["Navigation gateways<br/>5M streams"]
    GW --> RT["Routing replicas<br/>whole graph + CRP overlay"]
    NG --> NS["Navigation sessions<br/>refresh every 60 s"]
    NS --> RT
    RT --> ETA["ETA correction model"]
    NG --> K["Kafka<br/>probes, segment-speeds"]
    K --> MM["Map matching<br/>HMM, fixed lag"]
    MM --> AGG["Segment speed job<br/>event-time windows"]
    AGG --> K
    K --> CUST["Customizer agent<br/>on each replica"]
    CUST --> RT
    AGG --> TT["Traffic tile builder"]
    TT --> TO
    MB["Map build pipeline<br/>daily release"] --> OBJ[("Object storage<br/>releases, tiles, packs")]
    OBJ --> RT
    OBJ --> TO
    HIST["Profile builder<br/>batch, weekly"] --> OBJ
    K --> HIST
```

1. **Map build** compiles sources into a versioned release: graph, partition, overlay topology,
   stable ids, tile archives, offline packs. Everything downstream names the release it uses.
2. **Routing replicas** memory-map the whole release (~45 GB) and run CRP queries; a local
   **customizer agent** applies each minute's speed snapshot to the overlay (section 6.2).
3. **Navigation sessions** hold each active route, re-evaluate its ETA on every new snapshot and
   ask the router for a better route; they push only when the saving clears a threshold.
4. **Probe pipeline**: gateways → Kafka → map matching → windowed per-segment speeds → a compacted
   `segment-speeds` topic consumed by customizers, the traffic-tile builder and the profile builder.
5. **Tiles**: vector basemap tiles from release archives, a separate short-TTL traffic layer, both
   behind a CDN with an origin shield ([`networking`](../networking/) section 12).

```mermaid
sequenceDiagram
    participant C as Client
    participant G as API gateway
    participant R as Routing replica
    participant M as ETA model
    C->>G: GET directions origin, destination, depart now
    G->>R: route request, pinned to the replica's release
    R->>R: snap both points to arcs via cell index
    R->>R: CRP query on overlay with live metric, about 2 ms
    R->>R: alternatives via penalty or via-node search
    R->>R: unpack shortcuts to arcs, build polyline and steps
    R->>R: time-dependent ETA along each path
    R->>M: features of 3 routes, segments, time, city
    M-->>R: corrected ETA and p10, p90
    R-->>G: routes, route_token with release and snapshot
    G-->>C: 200 routes
```

```mermaid
sequenceDiagram
    participant P as Phones
    participant K as Kafka probes
    participant MM as Map matcher
    participant A as Speed aggregator
    participant S as segment-speeds topic
    participant CU as Customizer on replica
    participant N as Navigation sessions
    P->>K: batch of 10 points every 10 s
    K->>MM: trip partition, ordered by seq
    MM->>MM: Viterbi with 3-point fixed lag, emit segment traversals
    MM->>A: traversal segment, entry and exit times
    A->>A: 5 min sliding window every 60 s, watermark 60 s
    A->>S: snapshot 1795014060, 10M changed segments
    S->>CU: delta, about 20 MB compressed
    CU->>CU: re-customize overlay cells, about 1 s per continent on 12 cores
    CU->>CU: swap metric pointer atomically
    CU-->>N: snapshot 1795014060 live on this replica
    N->>N: re-evaluate ETA for active sessions, ask for better routes
```

The customizer builds the new metric next to the old one and swaps a pointer, so a query never
sees half a minute's speeds. A route token names its snapshot; replicas keep the previous metric
for a minute so a request pinned to it can still be answered.

## 6. Deep dives

### 6.1 Shortest paths at continental scale

Dijkstra settles vertices in order of distance, so a long query visits most of the continent. On
the 18M-vertex PTV Western Europe graph, Delling et al. measured **2.5 s and 9.4M scanned vertices**
per random travel-time query (5.6 s with turn costs) on a 3.33 GHz Xeon (section 15).

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Dijkstra / bidirectional | Settle by distance from both ends | No preprocessing, any metric | Seconds per continental query | Tiny graphs, correctness reference |
| A* / ALT | Lower bounds steer the search; ALT uses landmark distances and the triangle inequality: from v to the target t it takes at least d(v, L) − d(t, L), for any landmark L | Simple preprocessing, metric-flexible | Straight-line bounds are weak for travel time (must assume top speed); ALT gives roughly an order of magnitude, not three | Local queries, as a component |
| **Contraction hierarchies (CH)** | Order vertices by importance, contract them in order adding shortcuts; query = bidirectional search that only goes "up" | ~0.1–0.2 ms queries, a few hundred scans, small space | Re-contraction when the metric changes (minutes to tens of minutes); turn costs make preprocessing over 10x slower | Static metrics, on-device routing, many-to-many matrices |
| **Customizable route planning (CRP / MLD)** | Multi-level partition (metric independent) + per-cell shortcut matrices (metric dependent, recomputed in ~1 s) | Any metric, turn costs nearly free, ~1.5–2 ms queries, 71 MiB per extra metric | Queries ~10x slower than CH on good metrics; a partitioner to run | **Live traffic, many profiles** |
| Transit-node routing | Precompute distances between a few thousand "transit" vertices and each vertex's access nodes | Microsecond queries | Long preprocessing and large space; metric changes are painful | Static long-distance distance tables |

**The numbers you can quote.** CH (Geisberger et al., WEA 2008, Western Europe with 18.0M nodes and
42.2M edges, one 2 GHz core): the "economical" variant preprocesses in ~10 minutes (545 s ordering +
57 s hierarchy construction) for 0.22 ms queries; the "aggressive" one in ~30 minutes for 0.16 ms,
settling ~370 vertices, with *negative* space overhead versus the input graph. In Delling et al.'s
later comparison on 12 cores, CH preprocessed travel times in 109 s for 0.11 ms queries, but needed
1,753 s with turn costs and answered in 2.27 ms. CRP on the same graph: 654 s metric-independent
preprocessing (graph partitioning with PUNCH plus overlay topology), **1.1 s customization on 12
cores (~11 s on one)**, 71 MiB per metric, **1.67 ms queries** with turns. Paths are shortcuts until
unpacked: ~0.2 ms more with a shortcut cache.

**How CRP works in one paragraph.** Partition the graph into cells of at most $U_1$ vertices, group
those into cells of $U_2$, and so on (the paper's default: five levels from $2^8$ to $2^{20}$
vertices, plus a level-0 "phantom" level of 16 used only to speed up customization). For each cell,
the boundary vertices form a small clique (every pair is joined; 6 border points make 15 pairs) whose
edge weights are the shortest paths *through that
cell*: computing those cliques is customization, and higher levels are built from the cliques below,
so it is cheap. A query runs bidirectional Dijkstra that uses the original graph inside the source
and target cells and the highest-level cliques everywhere else: ~3,000 scans instead of 9.4M.

**Choice: CRP (the multi-level Dijkstra family) for the server, CH where the metric is static.** The
deciding requirement is "traffic every minute": CRP absorbs a new metric in ~1 s per continent,
CH needs a re-contraction. Delling et al. state that CRP is the core of Bing Maps' routing engine;
OSRM offers both a CH pipeline and a multi-level Dijkstra (MLD) pipeline whose separate
customization step is what you rerun when weights change. Keep CH for walking
and cycling profiles, for on-device offline routing (small, fast, metric fixed per download), and for
many-to-many matrices.

**Graph partitioning is the hidden lever.** Query time and customization both scale with the
number of boundary vertices. Road networks have natural small cuts (rivers, mountain ranges,
motorway corridors), and partitioners built for them (PUNCH, "natural cuts", Delling et al. 2011)
cut far fewer arcs than general tools like METIS: that is what makes the cliques small. This is
[`partitioning`](../partitioning/) section 1's goal (minimize cross-partition work) applied to a
graph instead of a key space.

### 6.2 Live traffic in the metric, every minute

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Re-run CH preprocessing | Contract again with new weights | Fastest queries | Minutes to tens of minutes per continent; turn costs 10x worse | Daily static metrics |
| Customizable CH (CCH) | Metric-independent order and shortcut structure; customize weights bottom-up | Seconds; CH-style queries | Queries slower than CH; more shortcuts | When CH query speed matters and metrics change |
| **CRP full customization per minute** | Recompute all cell cliques from the new arc costs | ~1 s per continent on 12 cores; any metric | ~14 s on 12 cores for the world (paper: 6.3 s North America, 7.5 s Old World) | **Every traffic snapshot** |
| CRP incremental | Recompute only the cells containing changed arcs, bottom to top | ~18 ms average per single arc change (paper's default configuration) | 10M changed arcs per minute would cost hours | Urgent closures between snapshots |
| Time-dependent search (TD-CH, profile search) | Arc costs are functions of entry time | Exact for departure-time routing | Heavy preprocessing and queries; live data does not fit profiles | Planning hours ahead |

**Choice: full customization each minute, incremental for closures, time-dependent evaluation
along candidate paths.** Each replica customizes locally from the speed delta: ~14 s on 12 cores
is ~170 core-seconds per minute, under 3 of 32 vCPUs on average. Shipping a customized metric instead would
move 400 MB per replica per minute; shipping the 20 MB delta and computing locally is cheaper and
keeps replicas independent. A closure reported between snapshots goes through the incremental path
(sub-second for a few arcs) and is applied with infinite cost: **a closure is a metric change, not a
graph rebuild**, which is the operational payoff of separating topology from metric.

**Long routes need time, not just traffic.** A 6-hour drive enters its last segment hours from now,
when today's jam has cleared. Query on the live metric (good for the first ~30–60 minutes of the
route), then re-evaluate each candidate path with time-dependent costs: for the segment entered at
time $t + h$, blend live and historical travel time with a weight that decays with the horizon,

```math
\hat{t}_{seg}(h) = w(h)\, t_{live} + \bigl(1 - w(h)\bigr)\, t_{profile}(\text{time of week at } t + h), \qquad w(h) = e^{-h/\tau},\ \tau \approx 20\text{–}30\text{ min}
```

and choose among alternatives on that ETA ($w$ is the weight of live data: 37% of it is left after $\tau$
minutes, 14% after $2\tau$). The linear pass along a path is microseconds; a full
time-dependent search would be the expensive way to get nearly the same answer.

### 6.3 ETA from live probe data

**Map matching.** Raw GPS is noisy (several metres in the open, tens of metres in urban canyons) and
sparse; snapping each point to the nearest road jumps between a motorway and the frontage road
beside it. The standard answer is a hidden Markov model (Newson and Krumm, ACM SIGSPATIAL 2009):
hidden states are candidate road positions within tens of metres of each point; the emission
probability falls off as a Gaussian of the GPS-to-road distance (they estimated a standard deviation
of about 4 m from their data); the transition probability favours candidate pairs whose *route*
distance matches the straight-line distance between the two fixes; Viterbi picks the most likely
road sequence. Example: one point on a motorway trip lies 5 m from the frontage road and 6 m from the
motorway. Alone, it snaps to the frontage road; but getting there and back would take a 400 m detour
between fixes that are 30 m apart, so the transitions keep it on the motorway. For live traffic, run it
with a **fixed lag** (commit a point once 3 later points have
arrived): at 1 Hz that is 3 s of lag on top of the 10 s upload batch, so ~13 s of latency instead
of waiting for the trip to end. Cost: ~5 candidates per point and short local route computations,
~50 µs per point → 6M points/s × 50 µs = **300 busy vCPUs** at peak.
Partition the `probes` topic by pseudonymous trip id so a trajectory stays on one matcher.

**From traversals to segment speeds.** The matcher emits traversals (segment, entry time, exit
time). The aggregator is exactly the event-time sliding window of
[`stream.hpp`](../stream_processing/stream.hpp): 5-minute windows sliding every 60 s, per segment,
watermark 60 s (a window waits that long for batches delayed in tunnels); processing-time windows would
miscount exactly when
the network is bad ([`stream_processing`](../stream_processing/) sections 7–9). Two subtleties
decide the quality:

- **Average travel times, not speeds.** Two probes cross a 1 km segment at 60 km/h (60 s) and
  20 km/h (180 s). The arithmetic mean speed, 40 km/h, predicts 90 s; the true mean travel time is
  120 s (the harmonic mean speed, 30 km/h). Arithmetic means of spot speeds bias ETAs optimistic
  by 25% here.
- **Data is sparse.** An arterial carrying 1,500 vehicles/h with 5% probe penetration sees
  $1{,}500 \times 0.05 / 60 = 1.25$ probes per minute; a residential street with 50 vehicles/h sees
  2.5 per hour, one every 24 minutes. So blend with the historical profile, weighting by sample count:

```math
\hat{t} = \frac{n\, \bar{t}_{live} + k\, t_{profile}}{n + k}, \qquad k \approx 3 \;\Rightarrow\; n = 1 \text{ gives } 25\% \text{ live},\ n = 12 \text{ gives } 80\%
```

Here $n$ is the number of live samples and $k$ says how many live samples the historical profile is worth.

Filter what is not traffic: a delivery van parked for 4 minutes, a pedestrian on the pavement, a bus
in its own lane, the phone of someone at a red light whose window catches only the stop.

**"Every minute" is not "one minute old".** Watermark 60 s + half of a 5-minute window (150 s) +
matching lag ~13 s + customization ~15 s ≈ 240 s puts the centre of the evidence ~4 minutes behind
real time. To see a fresh crash sooner, run a fast detector beside the windows: several traversals
in a row far slower than the profile on a normally fast segment raise an incident candidate within
~1 minute, confirmed by user reports or partner feeds.

**Your reroutes are traffic.** Navigation is not a passive observer: pushing `BETTER_ROUTE` to every
session behind a crash in the same traffic update herds them onto one detour. Say 300 sessions are
queued behind it and half accept within 5 minutes: 1,800 vehicles/h land on an arterial already
carrying 900 vehicles/h with a capacity of 1,500. The BPR volume-delay curve of transport planning,
$t = t_0 (1 + 0.15 (v/c)^4)$ with $v$ the flow in vehicles/h (not the speed), $c$ the capacity and $t_0$ the
free-flow time, puts the arterial at $1 + 0.15 \times 1.8^4 \approx 2.6$
times its free-flow time instead of $1.02$ times at $v/c = 0.6$, so a 10-minute detour becomes ~26
minutes and the promised 240 s saving turns into a loss. Because the evidence is ~4 minutes old,
the system sees that jam only after it has formed, while the motorway it emptied now looks fast:
the next update sends everyone back, and routes oscillate. Mitigations:

- **Count assigned flow.** The navigation service knows every active session's remaining path and
  ETA per segment; aggregate expected entries per segment per minute and publish them with each
  snapshot, so the router sees load that probes will only show minutes later.
- **Add projected load to the metric:** cost the segment at the BPR time for observed flow plus
  assigned flow (capacity estimated from road class and lanes, calibrated on historical peak flows),
  not at the probe speed alone.
- **Offer, do not broadcast.** Give the alternative to a randomized, staggered fraction of eligible
  drivers per update (say 20%), re-evaluating with the new assigned flow before the next fraction,
  with hysteresis: offer only when the saving exceeds max(2 minutes, 10%) and never offer the way
  back unless it saves clearly more.
- **Penalize through-traffic on residential road classes,** so detours stay on arterials that have
  the capacity (and cities do not ban you).
- **Measure realized versus predicted savings per reroute** (accepted trips against similar drivers
  who stayed): realized well below predicted on a corridor means the herding controls are too loose.

**ML correction.** Summing segment times misses intersection delays, turn penalties, and how a jam
propagates over the trip's duration. Train a model on completed trips to predict the residual
between the graph ETA and the actual duration, with features such as the route's segments (live,
historical, road classes), time of day and week, weather and region. Google and DeepMind described a
graph neural network over "supersegments" that reduced inaccurate ETAs by up to 50% in some cities,
on top of ETAs already accurate for over 97% of trips (2020); Uber's DeepETA (2022) corrects its
routing engine's ETA with a transformer. Serve it inside the routing request (~1 ms), output a
p10/p90 band as well as the point estimate, and measure it per city: a global mean hides a broken
city.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Static speed limits | Cost = length / limit | No data needed | Wrong in every city at rush hour | Bootstrap only |
| Historical profiles only | 672 bins per segment | Smooth, predictable | Misses today's crash | No live data, offline routing |
| **Live + profile blend + ML residual** | Section above | Accurate where data is dense, sane where sparse | Pipeline, model ops, privacy work | **Default** |
| End-to-end learned ETA | Model predicts trip time from route features only | Captures everything correlated | Opaque; still needs the router to choose the route | Research, as a correction layer |

### 6.4 The tile pyramid and the CDN

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Raster tiles, pre-rendered | 256 or 512 px images per z/x/y | Any client can show a PNG | Separate set per style, language and pixel density; must go to z18+ | Legacy clients, satellite imagery |
| Raster rendered on demand | Render metatiles on a miss (OSM's renderd renders 8×8 blocks), cache | Only viewed tiles exist | Render latency on misses; cache key explosion | Low-traffic or custom styles |
| **Vector tiles** | Geometry + attributes per tile (protobuf), styled on the device; generated to z14, overzoomed beyond | One tile set for every style, language and density; rotation and 3D; smaller | Client GPU work; generalization per zoom is subtle | **Default for apps** |
| Server-side dynamic layers | Generated per request (traffic, personal layers) | Fresh | Uncacheable unless TTL-bounded | Traffic overlay with 60 s TTL |

**Why vector tiles win on the CDN.** A raster tile set is keyed by (style, language, density, z, x,
y): 2 styles × 40 languages × 2 densities = 160 variants of the same geography, to z18 instead of
z14 ($4^{18} / 4^{14} = 256$ times more tiles per area). The per-PoP working set grows by roughly
four orders of magnitude and the hit ratio collapses. A vector tile set is one key space; labels in
40 languages are attributes inside the tile.

**Hit-ratio math.** A metro of 2,500 km² at 40° latitude: a z14 tile is
$40{,}075 / 2^{14} \times \cos 40^{\circ} = 1.87$ km on a side (the circle around the globe at 40° is
$\cos 40^{\circ}$ = 0.77 times as long as the equator), so 3.5 km², ~710 tiles at z14 and ~950 for
z0–14 (each lower zoom needs a quarter as many: 710 × (1 + 1/4 + 1/16 + …) = 710 × 4/3). At ~50 KB per
urban tile that is **50 MB per metro**: a PoP serving a region of a hundred
metros holds its whole working set (~3–5 GB) in RAM. Cold misses are negligible: ~10⁵ tiles per
PoP per day against $463\text{k/s} / 200 \text{ PoPs} \times 86{,}400 \approx 2 \times 10^8$
requests per PoP per day is 0.05%. The real misses are the **long tail**: a rural z14 tile viewed
$\lambda$ times per second with TTL $T$ hits with probability $\lambda T / (1 + \lambda T)$: one miss
loads it, then $\lambda T$ hits follow until it expires
(`ttl_hit_ratio` in [`cdn.hpp`](../networking/cdn.hpp)). That is 50% at one view per TTL. If 20% of requests
fall on such tiles the edge hit ratio is ~90%; an origin shield sees the tail of all its PoPs
combined and lifts the system ratio to ~98–99% ([`networking`](../networking/) section 12: a shield
makes many PoPs look like one cache to the origin). Origin: 1.39M × 1.5% ≈ 21k tile reads/s at peak, byte
ranges from release archives.

**Updates without a stampede.** Options: (a) put the release in every tile URL: simple and
immutable, but each daily release invalidates every edge at once and repays the cold misses
everywhere; (b) purge by tag on change: fast, but CDN purge APIs have rate limits and you must track
which tiles changed; (c) **TTL with ETag revalidation:** each tile carries a content-hash ETag and a
1-day TTL with `stale-while-revalidate`; after a release only the ~2% of tiles whose bytes changed
return new bodies, the rest answer `304` from the shield, and expiry times are naturally spread.
**Choice: (c) for basemap tiles, (a) for offline chunks, styles, fonts and sprites (immutable,
content-addressed), and a 60 s TTL for the traffic layer.** The traffic layer is small: per-segment
congestion levels keyed by the same segment ids that appear as features in the basemap tile, joined
on the device, so the heavy geometry is never re-sent every minute.

### 6.5 Map releases, stable ids and offline maps

A **release** is the unit of change: built daily from the previous release plus edits, validated
(routability regression tests: thousands of known routes must still exist and cost within bounds;
render diff tests), then rolled out region by region with the previous release kept warm.

- **Only dirty tiles are rebuilt.** Changed features' bounding boxes give the set of tiles at each
  zoom that must be regenerated. If ~2% of z14 tiles change per day (edits concentrate in cities),
  that is a few million tiles plus their ancestors: minutes on a few hundred cores, not a planet
  rebuild.
- **Routing data is compiled per release:** partition (reused when topology changes are local:
  CRP's partition can be patched for new arcs inside a cell), overlay topology, stable-id map,
  profiles. A replica loads the new release beside the old one, then switches; route tokens pinned
  to the old release are served until they expire (hours).
- **Urgent changes skip the release:** closures, new turn bans and temporary detours enter as metric
  overrides on the live path (6.2), within a minute.

**Offline maps.** A region pack contains vector tiles z0–14, the region's routing graph with a
border margin and a CH hierarchy for on-device queries (CH was designed with mobile memory in mind:
small space overhead, negative for the aggressive variant), compressed historical profiles, and an
address and POI index. For a 2,500 km² metro: ~50 MB tiles + ~30 MB graph + ~30 MB search ≈
**100–150 MB**. Packs are content-addressed chunks, so an update is a manifest diff: the device
sends the release it has and downloads only changed chunks, typically a minority. Offline routing
uses profiles, not live traffic; when connectivity returns, the app asks the server for a live
route and keeps the offline one as the fallback. Packs expire after a bounded age so a closed
bridge is not routed over forever.

## 7. Scaling and evolution

| Growth | What breaks | Fix |
|---|---|---|
| 10x navigators (50M concurrent) | Refresh load (870k/s), gateways, probe ingest | Server-side ETA re-evaluation on the stored path first (µs), full better-route query only for sessions whose path got slower by > x%; adaptive probe rate |
| More profiles (truck classes, EV, personal avoid lists) | Memory per metric, customization CPU | CRP: 71 MiB per extra metric, ~11 core-seconds per continent per customization; customize rare profiles on demand and cache |
| Larger graph (lane-level, 3x arcs) | 45 GB → 120 GB per replica | Split by continent with a top-level overlay for intercontinental queries; most queries are intra-continent |
| More tile traffic | CDN bytes | Tile size work (simplification per zoom, dropping invisible features), client cache, ISP-embedded caches |
| Many more data sources | Release build time | Incremental builds; per-region releases with a global stitching step |

**Multi-region.** Routing replicas exist in every region and each holds the whole graph, so any
region can serve any route; traffic snapshots are computed per region of the world and replicated
everywhere (20 MB/min). Probe ingestion is regional (data residency; probes from EU devices are
processed in the EU). The map build is global but releases are staged region by region, the cell
pattern of [`architecture`](../architecture/) section 10 applied to data rollouts.

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Routing replica crash | Health check | Stateless: requests retry on another replica; navigation sessions re-pin | One retried request |
| Speed pipeline stalls | Snapshot age > 3 min | Customizers keep the last metric, then decay toward profiles after 10 min; alert | ETAs slowly lose live detail |
| Bad traffic snapshot (all speeds 0 in a city) | Sanity checks: share of segments changed, city-level travel-time index jump | Reject snapshot, keep previous; canary customization on one replica first | None if caught |
| Bad map release (missing bridge) | Routability regression suite, canary region, route-length anomaly | Region-by-region rollout, instant rollback to the warm previous release | Detours in canary region |
| CDN PoP outage | Edge health, anycast withdrawal | Traffic shifts to neighbouring PoPs; shield absorbs extra misses | Slightly slower tiles |
| Tile origin overload after release | Shield miss rate | ETag revalidation (304s), request collapsing, `stale-if-error` | Stale tiles for minutes |
| Navigation gateway crash (100k streams) | Connection drop | Jittered reconnect ([`networking`](../networking/) section 14); client keeps navigating on its stored route | Seconds without updates, no lost guidance |
| Overload (event exits, holiday) | Latency burn | Shed better-route checks first, then alternatives, never basic directions ([`metastable.hpp`](../reliability/metastable.hpp) retry budgets) | Fewer reroute suggestions |
| Region down | Probes | Clients fail over to another region (whole graph everywhere); offline packs as last resort | Higher latency |

The client is part of the reliability design: a navigating phone holds its route and can guide
without the server; the server only makes it better.

## 9. Security, privacy and abuse

- **Probes are location histories.** Rotate pseudonymous trip ids (no stable device id in the
  probe stream), drop the first and last few hundred metres of each trip (homes and workplaces),
  keep raw points for days, not years, and publish a segment's speed only when it aggregates at least
  $k$ distinct trips ([`security`](../security/) section 17; the Strava heatmap case in
  [`search_geo`](../search_geo/) shows aggregates still leak when counts are tiny).
- **Fake traffic.** In 2020 artist Simon Weckert walked 99 phones in a handcart down Berlin streets
  and Google Maps showed a traffic jam. Defences: require diversity (distinct accounts, devices,
  network hints) per segment, cap any one account's influence, cross-check against the road's
  history and neighbouring segments, and treat "slow but contradicted by other probes" as low
  confidence.
- **Routing abuse.** Fake closure reports to divert traffic; rate-limit and require corroboration
  before a user report becomes a metric override.
- **Platform keys.** Matrix and directions APIs are expensive per call; per-key quotas, anomaly
  detection on scraping of travel-time tables.
- **Tile scraping** is mostly a cost problem: tokens on tile URLs, per-token quotas at the edge.

## 10. Observability and SLOs

| SLI | SLO | Why |
|---|---|---|
| Directions latency | p99 < 1 s per region | User waiting |
| ETA accuracy | Share of trips within ±10% of actual, per city and road class | The product's credibility |
| Traffic snapshot age at replicas | p99 < 2 min | Freshness requirement |
| Probe coverage | Share of arterial-km with ≥ 3 traversals in 5 min, per city | Where live data is real |
| Tile edge latency and system hit ratio | p99 < 100 ms; alert on hit-ratio drop | Bytes and origin load |
| Release health | Routability suite pass rate; canary route-length deltas | Map regressions |
| Reroute acceptance and "missed turn" rate | Baseline per city | Guidance quality |
| Realized vs predicted saving per accepted reroute | Realized ≥ ~70% of predicted, per corridor | Detects herding onto detours (6.3) |

Dashboards per city, not global averages; burn-rate alerts with
[`slo.hpp`](../observability/slo.hpp). Replay a sample of yesterday's trips against today's release
and model nightly: ETA regressions show up before users see them.

## 11. Cost

Prices: canonical VM ~\$140/month per 4 vCPU (so ~\$560 for 16 vCPU), object storage \$0.023/GB-month,
block storage ~\$0.08/GB-month. **Deviation:** CDN bytes at an assumed committed-volume \$0.02/GB
(the canonical list egress is ~\$0.05/GB at this tier; PB-scale CDN contracts are far lower).
Routing servers are memory-optimized 32 vCPU / 256 GB at an assumed ~\$1,240/month.

| Component | Arithmetic | ≈ \$/month |
|---|---|---|
| **CDN tile bytes** | 24 PB = $2.4 \times 10^7$ GB × \$0.02 | **480,000** |
| Offline pack downloads | 10M downloads × 200 MB = 2 PB × \$0.02 | 40,000 |
| Routing replicas | 60 × \$1,240 | 74,000 |
| Navigation gateways | 5.2M streams / 100k per server ≈ 52, ×1.5 + 2 ≈ 80 × \$560 | 45,000 |
| Probe ingest, map matching, aggregation | ~120 × \$560 | 67,000 |
| Kafka | 64 MB/s avg × 259,200 s (3 days) = 16.6 TB × 3 replicas × \$0.08 ≈ \$4k; 6 brokers ≈ \$6k | 10,000 |
| Tile origin and shields | 20 × \$560 | 11,000 |
| Map build and profile batch jobs | ~500 vCPU × 6 h/day × 30 at \$0.0475/vCPU-h | 4,000 |
| Storage: probes (30 days), releases, packs | 165 TB × \$0.023 + small | 5,000 |
| **Total** | | **≈ 740,000** |

**CDN bytes are ~65% of the bill; routing is ~10%.** At the canonical \$0.05/GB the tile line alone
would be \$1.2M. The levers, in order: tile bytes (generalization per zoom, dropping features users
cannot see, better encodings), client caching (10 more points of device hit ratio, 50% → 60%, cut CDN
bytes by a fifth: 40 misses per 100 instead of 50), and CDN contracts or ISP-embedded caches. The cost you
*avoided* is the routing
counterfactual: 283,000 busy cores for Dijkstra ≈ 566k vCPUs at 50% utilization ≈
566,000 ÷ 4 × \$140 ≈ **\$20M/month** for worse latency. Buying routing per call
instead (an assumed \$1 per 1,000 requests, illustrative): 113k/s ÷ 3 (average) × 2.6M s/month ≈ 98B
calls ≈ \$98M/month, which is why every company with this
volume builds it.

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | Dijkstra or A*, a traffic layer, tiles from a CDN | Separates routing, traffic/ETA and display; names navigation refresh as the load | Frames the map release as the shared artifact and live metrics as the core requirement |
| Data & storage | Graph in a graph database | Graph as a memory-mapped artifact; packed tiles; Kafka for probes | Stable segment ids as a cross-team contract; privacy-bounded probe retention |
| Scaling | Shard the graph by region | CH/CRP with paper numbers; whole graph per replica; hit-ratio math | Navigation load paced by traffic cadence; customization cost per profile; when to split by continent |
| Failure handling | Replicas | Snapshot sanity checks, release rollback, client-side guidance | Degraded ETA (decay to profiles), staged releases as cells, shedding order |
| Cost / operability | Server count | CDN bytes computed | Bytes are the bill; build vs buy routing with \$ math; per-city ETA SLOs |
| Evolution | Adds features | Truck/EV profiles as metrics | Lane-level graphs, transit, platform APIs on the same release and metric machinery |

Principal-only insights:

- **Separate what changes every minute from what changes every day.** Topology (partition,
  overlay structure) is daily; metrics (traffic, closures, profiles) are per minute. CRP makes that
  separation a data structure, and it is why closures, truck profiles and personalization all
  become "just another metric".
- **The refresh cadence is a product decision with a capacity price.** 5.2M navigators × 1/60 s is
  the largest routing load; refreshing every 10 s would be 6x the refresh load (260 → ~1,560 busy
  vCPUs), ~4x the routing fleet (469 → ~1,770 busy vCPUs), for data that changes once a
  minute.
- **Stable ids outlive every other design choice.** Traffic history, incident feeds and partner
  integrations reference segments; a release process that renumbers them silently destroys years of
  data. Make id persistence a tested invariant of the build.
- **Traffic data is personal data and an attack surface.** Minimum-count aggregation, trip-end
  trimming and short retention are design inputs, not compliance afterthoughts; and anyone with 99
  phones can try to steer traffic.
- **What not to build:** your own CDN before tile bytes justify it, a time-dependent search where a
  linear re-evaluation along candidate paths gives nearly the same ETA, and a graph database for a
  structure that is a read-only array.

## 13. Common mistakes and red flags

- Proposing Dijkstra or plain A* for continental routes without numbers.
- Storing the road graph in a graph database and querying it per request.
- "Precompute all-pairs shortest paths": (5 × 10⁸)² pairs is 2.5 × 10¹⁷ entries.
- Updating traffic by re-running a preprocessing that takes minutes, or never saying how traffic
  enters the routing data structure.
- Averaging spot speeds, ignoring sparse segments, ignoring map matching.
- Raster tiles for everything; no CDN math; invalidating every tile on every release.
- No privacy story for probe data; no abuse story for fake jams.
- Sharding one route query across machines when the graph fits in RAM.

## 14. Follow-up questions

1. Why not A* with a straight-line heuristic?
   <details><summary>Answer</summary>

   For travel time the heuristic must divide the straight-line distance by the *highest* speed in
   the network to stay admissible, which is a weak bound: on a long query it barely prunes. ALT
   (landmarks plus the triangle inequality) is better, roughly an order of magnitude fewer scans,
   but CH and CRP cut scans from ~9.4M to a few hundred or a few thousand. A* remains useful for
   short local searches and inside map matching.

   </details>

2. A bridge closes right now. How long until routes avoid it?
   <details><summary>Answer</summary>

   An authoritative closure is applied as a metric override with infinite cost through CRP's
   incremental customization: only the cells containing those arcs and their ancestors are
   recomputed, sub-second on each replica. New queries avoid it immediately; navigation sessions
   whose stored path crosses it are re-routed proactively. A *user-reported* closure waits for
   corroboration (several reports, probe traversals stopping) to resist abuse.

   </details>

3. How do you compute the ETA for "leave in two hours"?
   <details><summary>Answer</summary>

   Live traffic says little about two hours from now, so weight historical profiles for the
   departure time (672 quarter-hour bins per segment) and the live picture only for the near
   horizon ($w(h) = e^{-h/\tau}$). Compute candidate routes on a profile metric for that time of
   week (another CRP metric), then evaluate each path time-dependently and return a range (p10 to
   p90), not a point.

   </details>

4. How do you produce good alternative routes?
   <details><summary>Answer</summary>

   Generate candidates (penalize the arcs of the best route and query again, or via-vertex
   candidates from the two search spaces), then filter: each alternative must be meaningfully
   different (share less than ~70% of length), not much longer (within ~25–40% of the best), and
   locally optimal (no silly detours, checked by sampling sub-paths). CRP's overlay makes the
   repeated queries cheap; the filters are what make them sensible.

   </details>

5. GPS is terrible in a city centre or a tunnel. What happens to traffic and to navigation?
   <details><summary>Answer</summary>

   Map matching's HMM tolerates noise by choosing a consistent road sequence rather than nearest
   roads, and the emission model widens with the reported accuracy. In tunnels there are no fixes:
   the client dead-reckons on its route, and the matcher infers the traversal from the entry and
   exit fixes. For traffic, a long gap yields one traversal over several segments; split its time
   by profile proportions rather than discarding it.

   </details>

6. Someone walks 99 phones down a quiet street. What stops a fake jam?
   <details><summary>Answer</summary>

   Diversity and plausibility: count distinct accounts and device fingerprints, not points; cap
   influence per account and per network; compare against the segment's history and neighbours (a
   jam that appears on one street with free flow on every adjacent one is suspicious); require
   longer persistence before a quiet street's slowdown changes routes; feed confidence into the
   blend so low-confidence live data barely moves the metric.

   </details>

7. How does the client stay smooth when zooming from z14 to z18?
   <details><summary>Answer</summary>

   Vector tiles are generated to z14 with full detail for that area; beyond it the client
   overzooms: it renders the z14 tile's geometry at higher scale (coordinates have 4,096 units of
   precision per tile in the Mapbox Vector Tile convention). While a new tile loads, the client
   draws the parent tile scaled up, so there is never a blank screen.

   </details>

8. Your fleet product needs a 1,000 × 1,000 travel-time matrix every 30 seconds.
   <details><summary>Answer</summary>

   Do not run a million point-to-point queries. Bucket-based many-to-many on CH runs 1,000 backward
   searches, stores their small search spaces in buckets, then 1,000 forward searches that scan the
   buckets: roughly 2,000 searches instead of $10^6$. Customizable variants (CCH or CRP) keep the
   matrix traffic-aware. Price it per element, cap matrix size per key, and cache coarse
   cell-to-cell times for first-pass filtering ([`12-ride-hailing.md`](12-ride-hailing.md)).

   </details>

9. How do you roll out a new map release safely?
   <details><summary>Answer</summary>

   Validate offline (routability suite, render diffs, id persistence checks), then load it beside
   the current release on canary replicas in one region and shadow-compare routes and ETAs on live
   traffic. Promote region by region; keep the previous release warm for instant rollback; route
   tokens pin a release so in-flight navigation is never switched mid-route.

   </details>

10. How do you measure ETA quality, and what moves it?
    <details><summary>Answer</summary>

    Compare predicted and actual durations for completed trips: share within ±10% and ±20%, signed
    bias, and tail errors, per city, road class and trip length. Movement comes from three places:
    live coverage (probe penetration per segment), profile freshness (rebuilt weekly, holidays as
    special days), and the correction model. Bias matters as much as spread: users forgive "a bit
    early" more than "always late".

    </details>

11. Why not shard the graph across machines by region?
    <details><summary>Answer</summary>

    At ~45 GB the world graph fits on one server, so any replica answers any route with no network
    hops and no cross-shard coordination; sharding would turn every long route into a distributed
    query. Partitioning still exists, but inside the data structure (CRP cells), not across
    machines. Split across machines only when a lane-level or multi-modal graph outgrows RAM, and
    then by continent with a small top-level overlay.

    </details>

12. A crash blocks a motorway and the system pushes a faster route to every driver behind it. What
    goes wrong, and how do you prevent it?
    <details><summary>Answer</summary>

    The reroutes become the traffic. Hundreds of drivers accepting the same detour within minutes
    push an arterial past capacity: on the BPR curve $t = t_0 (1 + 0.15 (v/c)^4)$, going from
    $v/c = 0.6$ to $1.8$ raises its travel time from 1.02x to ~2.6x free flow, so the promised
    saving becomes a loss. The probes that reveal it arrive ~4 minutes later, when the motorway now
    looks empty, and the next update sends everyone back: oscillation. Prevent it by counting the
    assigned flow of active sessions per segment and adding that projected load to the metric (BPR
    on observed plus assigned flow), offering the alternative to a randomized, staggered fraction
    of drivers with hysteresis on the saving threshold, penalizing through-traffic on residential
    road classes, and tracking realized versus predicted saving per reroute to tune those controls
    per corridor.

    </details>

### Variants to practice

1. **The product adds truck routing: every vehicle has height, weight, length and hazardous-cargo
   attributes, and some roads ban some combinations.**

   <details><summary>What changes</summary>

   The decision that flips is "one live metric": restrictions become per-profile metrics, and
   CRP's separation pays off, since each profile is ~71 MiB and ~11 core-seconds per continent to
   customize (6.2). Quantize vehicles into a few dozen classes (height bands × weight bands × hazmat)
   rather than a metric per truck, customize popular classes every minute and rare ones on demand
   with a cache. Restriction data is far sparser and less reliable than speeds, so route tokens
   must carry the class and the release, and the API should return which restriction data was
   considered for audit. Routing in a truck class is still a single-replica query; capacity grows
   by memory per metric, not by sharding ([`partitioning`](../partitioning/) section 1).

   </details>

2. **Electric vehicles: plan the route with charging stops, given the battery's state of charge and
   live charger availability.**

   <details><summary>What changes</summary>

   Shortest path becomes a resource-constrained path: energy along each arc (a function of speed,
   slope and temperature) must never take the battery below a reserve, and charging time is a cost
   that depends on the charge curve. A practical design searches a small graph of charging stations
   whose edges are energy-feasible drives computed by the CRP router, then applies a label-setting
   search over (station, state of charge) pairs. Live charger availability is a fast-changing
   feed, cached for tens of seconds and treated like traffic, and the route must be re-planned
   when a charger goes offline, which is the navigation refresh loop of section 5 with a new trigger
   ([`stream_processing`](../stream_processing/)). A 500 km trip has dozens of candidate stations,
   not millions, so the extra search is milliseconds.

   </details>

3. **Add public transit: buses, trams and trains with timetables and real-time delays, combined
   with walking.**

   <details><summary>What changes</summary>

   Contraction and CRP assume time-independent arc costs; timetables are inherently time-dependent
   and have many Pareto-optimal answers (arrive earlier vs fewer transfers). The standard choice is
   a round-based algorithm over the timetable (RAPTOR, Delling, Pajor and Werneck), where round $k$
   finds the best arrivals with $k$ trips, combined with walking transfers precomputed from the
   road graph. A city timetable has millions of stop events, small enough for RAM, but real-time
   delays arrive as a feed that changes the timetable continuously, which suits RAPTOR because it
   needs no preprocessing. Partition by metro area, since transit networks are local, which turns
   the global replica of 6.1 into per-metro shards ([`partitioning`](../partitioning/) section 13).

   </details>

4. **The service must work for a country where most users are offline most of the day and data
   plans are expensive.**

   <details><summary>What changes</summary>

   Offline becomes the primary mode, so the region pack of 6.5 is the product and its size is the
   number to minimize: drop vector detail invisible at phone zooms, ship a CH hierarchy per profile
   instead of a full CRP overlay, and send updates as content-addressed chunk diffs so a monthly
   refresh is a few MB rather than the whole pack ([`blob_storage`](../blob_storage/) section 8).
   Live traffic shrinks to a tiny per-region speed summary (a few KB per corridor) pushed when the
   user connects. Probes are uploaded in bulk when on Wi-Fi, so traffic turns into a
   batch-and-profile problem with hours of latency, and the historical profiles carry most of the
   ETA accuracy. Peer-to-peer pack sharing between phones saves the most bandwidth, but needs
   signed chunks so a tampered map cannot spread.

   </details>

## 15. Real-world references

- **Geisberger, Sanders, Schultes and Delling, "Contraction Hierarchies: Faster and Simpler
  Hierarchical Routing in Road Networks"** (WEA 2008, Karlsruhe): node ordering by importance,
  shortcuts, upward bidirectional search; on an 18M-node Western Europe graph, the "economical"
  variant needs ~10 minutes of preprocessing for ~0.2 ms queries at +0.6 B/node of space overhead,
  and the ~30-minute "aggressive" variant reaches a *negative* overhead (−2.7 B/node).
- **Delling, Goldberg, Pajor and Werneck, "Customizable Route Planning"** (SEA 2011, Microsoft
  Research) and **"Customizable Route Planning in Road Networks"** (Transportation Science, journal
  version): metric-independent multi-level partition plus per-metric customization in about a
  second on 12 cores, turn costs, ~2 ms queries; the authors state it is the core of Bing Maps'
  routing engine. Also their comparison numbers for Dijkstra and CH used in section 6.1.
- **Delling, Goldberg, Razenshteyn and Werneck, "Graph Partitioning with Natural Cuts"** (IPDPS
  2011): PUNCH, the road-network partitioner behind CRP.
- **Bast, Delling, Goldberg, Müller-Hannemann, Pajor, Sanders, Wagner and Werneck, "Route Planning
  in Transportation Networks"** (2016 survey): the map of techniques (ALT, CH, CRP, TNR, transit
  algorithms such as RAPTOR) with trade-offs.
- **Dibbelt, Strasser and Wagner, "Customizable Contraction Hierarchies"** (SEA 2014; journal
  version ACM JEA 2016): CH with a metric-independent order for fast customization.
- **Newson and Krumm, "Hidden Markov Map Matching Through Noise and Sparseness"** (ACM SIGSPATIAL
  GIS 2009, Microsoft Research): the HMM formulation of section 6.3.
- **DeepMind and Google Maps, "Traffic prediction with advanced Graph Neural Networks"** (2020) and
  **Derrow-Pinion et al., "ETA Prediction with Graph Neural Networks in Google Maps"** (CIKM 2021):
  supersegments and a GNN correcting ETAs.
- **Uber Engineering, "DeepETA: How Uber Predicts Arrival Times Using Deep Learning"** (2022): a
  learned residual on top of a routing engine's ETA.
- **OSRM (Open Source Routing Machine)**: open-source router offering both CH and multi-level
  Dijkstra (MLD) pipelines, the two families compared in section 6.1; **Valhalla**: an open-source
  router built on a tiled, hierarchical routing graph.
- **Mapbox Vector Tile specification** and **Bing Maps Tile System** (Microsoft documentation):
  protobuf vector tiles with a 4,096-unit default extent; Web Mercator tiles addressed by quadkeys
  that interleave the bits of $x$ and $y$.
- **Simon Weckert, "Google Maps Hacks"** (2020): 99 phones in a handcart produced a virtual traffic
  jam in Berlin, the abuse case in section 9.
- Related designs: [`12-ride-hailing.md`](12-ride-hailing.md) (ETA as a dependency, many-to-many
  matrices), [`13-proximity-service.md`](13-proximity-service.md) (places on the map),
  [`10-video-streaming.md`](10-video-streaming.md) (CDN economics),
  [`42-object-storage.md`](42-object-storage.md) (where releases and tiles live).
