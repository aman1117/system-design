# Design Uber/Lyft ride hailing

> **Asked at:** Uber, Lyft, DoorDash, Grab, Amazon, Google, Meta, Microsoft · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`search_geo`](../search_geo/) (moving-object index, S2/H3), [`stream_processing`](../stream_processing/) (event-time windows, surge), [`consensus`](../consensus/) (leases, fencing), [`networking`](../networking/) (persistent connections), [`partitioning`](../partitioning/) (hot cells), [`reliability`](../reliability/) (degradation, cells), [`databases`](../databases/) (conditional writes), [`api_design`](../api_design/) (idempotency)
> **Prerequisite reading:** section 15 of [`search_geo`](../search_geo/) and [`driver_index.hpp`](../search_geo/driver_index.hpp), [`consensus/lock.hpp`](../consensus/lock.hpp) (fencing tokens), [`stream_processing/stream.hpp`](../stream_processing/stream.hpp) (sliding windows), [`api_design/idempotency.hpp`](../api_design/idempotency.hpp)

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

Candidates who treat this as "find the nearest car" spend 40 minutes on a geo index. You are being
graded on three harder things: an index that takes a quarter of a million writes per second and is
allowed to forget, a dispatcher that never gives one driver two riders while machines fail, and a
marketplace (price, match quality) computed from streams.

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants to see |
|---|---|---|
| 0–5 | Clarify product (on-demand, not pool), scale, what "match" means | You scope before drawing |
| 5–10 | Estimates: location writes, requests, concurrent trips, connections, ETA calls | Location writes dwarf everything; trip writes are small |
| 10–14 | APIs: location stream, quote, request, offer/accept | Streams for locations, idempotency for requests, signed quotes |
| 14–18 | Data model: soft state vs hard state | Storage chosen per access pattern and per cost of loss |
| 18–28 | High-level design, request-to-assignment sequence | Clean critical path, per-city partitioning |
| 28–43 | Deep dives: supply index, matching, exactly-one assignment, surge | Options tables, numbers, a defended choice |
| 43–55 | Scaling, failures, observability, cost, level-up | Hot cells, region failover, degraded modes, build vs buy |
| 55–60 | Follow-ups | Calm, quantitative answers |

## 1. Clarify the problem

- **Which products?** On-demand point-to-point rides. Pooling turns matching into route insertion;
  delivery adds a third party. Both are follow-ups.
- **Geography?** Global, hundreds of cities, but every interaction is local to a city: this decides
  the partitioning.
- **Location freshness?** Seconds: a 4 s update interval, which fixes the write rate.
- **Offer model?** One driver at a time, ~15 s to accept. Broadcasting to several drivers is an
  option to discuss, not assume.
- **Pricing and payment?** Upfront fare with dynamic (surge) multipliers per area; card charged after
  the trip by a separate payment system ([`17-payment-system.md`](17-payment-system.md)).

**Functional:** drivers go online and stream locations; riders see nearby cars, an upfront price and
pickup ETA; riders request a ride and the system offers it to a driver and assigns on acceptance;
both sides see live position and trip state; the fare is charged and the trip recorded.

**Non-functional**

| Property | Target | Why |
|---|---|---|
| Request-to-offer latency | p50 < 2 s, p99 < 5 s (half, and 99 of 100, are faster; excluding driver think time) | The rider is watching a spinner |
| Location freshness | p99 position age < 8 s (two intervals) | Stale supply means bad matches and ETAs |
| Assignment correctness | Never two concurrent rides per driver, never two drivers per ride | The invariant you defend |
| Trip-state durability | Acknowledged transitions never lost (RPO 0) | Billing, safety, disputes |
| Availability | 99.99% for request/accept per city; dots and surge may degrade | Friday night outages strand people |
| Consistency | Strong for assignment and trip state; seconds-stale for dots, surge, analytics | Pay for consistency only where an invariant needs it |

**Out of scope:** pooling, scheduled rides, driver onboarding, the payment processor, map tiles,
ETA model internals (routing is a service with a latency and a cost).

## 2. Back-of-the-envelope estimates

Assumptions (round numbers, not any company's figures): 20M completed trips/day; 25M requests/day
(20% cancelled or unfulfilled); 3 quotes per request; 1M drivers online at the global peak, updating
every 4 s (as in [`search_geo`](../search_geo/) section 15, so its measurements carry over); a driver
is busy 1,200 s per trip (5 min pickup + 15 min ride). Global peak/avg = 2x because time zones smooth
the curve (two cities that average 1 and peak at 5, twelve hours apart, together average 2 but peak
near 5, not 10); one city's Friday night is 3–5x its own average, a stadium exit 10x in a few cells.

With 86,400 s in a day:

```math
\frac{25\text{M requests}}{86{,}400\text{ s}} = 289\text{/s avg} \Rightarrow \approx 600\text{/s peak}, \qquad \frac{20\text{M trips}}{86{,}400\text{ s}} = 231\text{/s} \Rightarrow 463\text{/s peak}
```

**Concurrent trips** (Little's law, [`estimation`](../estimation/)): 463/s x 1,200 s = **555k busy
drivers at peak**, 55% of 1M online. Sanity check: utilization < 100%, and the idle 45% is the supply
you match against.

```math
\frac{1{,}000{,}000\text{ drivers}}{4\text{ s}} = 250{,}000\text{ writes/s}, \qquad 250{,}000 \times 200\text{ B} = 50\text{ MB/s} = 400\text{ Mb/s}
```

With cells of side $c = 500$ m and drivers moving $s = 40$ m between updates, only 10% of updates
change cell. A step at angle $t$ crosses a vertical side with chance $s \lvert \cos t \rvert / c$, on
average $2s/(\pi c)$; horizontal sides add the same, and corners counted twice are subtracted:
$4s/(\pi c) - s^2/(\pi c^2) = 0.100$ (`p_cross_formula` in
[`driver_index.hpp`](../search_geo/driver_index.hpp)). That is **25k cell-set moves/s**; the rest
overwrite a position in place.

| Quantity | Arithmetic | Peak |
|---|---|---|
| Quotes | 75M / 86,400 = 868/s x 2 | **1.7k/s** |
| Nearby-car kNN (straight line) | 75M sessions x 12 refreshes = 900M/day = 10.4k/s x 2 | **21k/s** |
| Routed ETAs | matching 600/s x 20 candidates = 12k/s; quotes 1.7k/s x 2 = 3.5k/s | **15.5k/s** |
| Rider pushes (driver position) | 555k active trips / 4 s; x 200 B = 28 MB/s | **139k/s** |
| Persistent connections | 1M drivers + 555k riders on trips + browsing (75M x 180 s / 86,400 = 156k avg, ~312k peak) | **≈ 2M** |
| Trip-state writes | 25M x ~8 transitions = 200M/day = 2.3k/s x 2 | **4.6k/s** |

| Storage | Arithmetic | Per year |
|---|---|---|
| Trips | 20M x 2 KB = 40 GB/day | 14.6 TB (44 TB with 3 replicas) |
| Location history | avg 500k online / 4 s = 125k/s x 86,400 = 10.8B points/day x 30 B (columnar) = 324 GB/day | ~118 TB (as raw 200 B messages: 2.2 TB/day) |
| Live index | 1M x ~64 B | **64 MB of RAM in total** |

**Machines** (replace with load-test numbers): with [`networking`](../networking/) `ws_fanout.hpp`'s
assumptions one 64 GB box holds ~700k connections, but you run ~50k per box so a crash means 50k
reconnects, not 700k: 2M / 50k = 40, plus two spares (N+2) in each of four regions = 48. Routing at
~5 ms CPU per ETA (graph query + traffic + ML correction): 15.5k/s x 5 ms = 77.5 busy cores (each
second brings 77.5 s of work, and one core does 1 s of work per second), ~155 at 50% utilization ≈
20 eight-core machines.

**So what.** (1) The supply index is tiny and write-dominated: in memory, soft state, never through a
replicated database. (2) Hard state is ~4.6k writes/s: a strongly consistent store is affordable, so
do not trade correctness for throughput you don't need. (3) Every interaction is local to a city:
the city (or a cell range in a megacity) is the shard, the deploy cell and the failure domain.
(4) Routing is the dominant compute and, if bought per call, the dominant bill (section 11).
(5) The connection tier is the largest fleet; its failure mode is the reconnect storm.

## 3. API design

A long-lived bidirectional stream per app (gRPC or WebSocket, [`networking`](../networking/)) carries
locations, offers and trip updates; HTTPS request/response carries everything that needs idempotency.

**Driver location stream** (fire-and-forget; a lost update is replaced 4 s later):

```protobuf
message LocationUpdate {
  double lat = 1;  double lng = 2;  float heading_deg = 3;  float speed_mps = 4;
  float accuracy_m = 5;
  int64 device_ts_ms = 6;   // event time, for ordering and for the stream jobs
  uint32 seq = 7;           // per session; the server drops anything <= the last seen
  DriverStatus status = 8;  // OFFLINE, AVAILABLE, EN_ROUTE, ON_TRIP
}                           // driver_id comes from the auth token, never the body
```

**Quote:** a signed, expiring token, so the ride service verifies it instead of looking it up and the
rider pays the price they saw (HMAC as in [`api_design/webhooks.hpp`](../api_design/webhooks.hpp)):

```http
POST /v1/quotes   {"pickup": {"lat": 37.7793, "lng": -122.4193}, "dropoff": {...}, "product": "standard"}
201 {"quote_id": "q_7Hk2", "fare": {"amount": 4250, "currency": "USD"}, "surge_multiplier": 1.4,
     "pickup_eta_s": 240, "expires_at": "2026-11-18T18:04:10Z", "signature": "base64(HMAC(...))"}
```

**Request a ride** (idempotent; a mobile timeout must not create two rides):

```http
POST /v1/rides
Idempotency-Key: 6f1c3e0a-...            (one UUID per tap intent)
{"quote_id": "q_7Hk2", "payment_method_id": "pm_123"}
202 {"ride_id": "r_01J", "state": "MATCHING"}
```

Errors: `409 RIDE_ALREADY_ACTIVE`, `410 QUOTE_EXPIRED`, `422` same key with a different body (the
fingerprint rule of [`idempotency.hpp`](../api_design/idempotency.hpp)), `429` with `Retry-After`.

**Offer and accept:** pushed `{"type": "OFFER", "offer_id": "o_55", "ride_id": "r_01J",
"pickup_eta_s": 180, "expires_at": "...", "epoch": 912}`; the driver calls
`POST /v1/offers/o_55:accept` (the offer id is the idempotency key, so a double tap is one accept);
`200 {"state": "DRIVER_ASSIGNED"}` or `409 {"code": "OFFER_EXPIRED" | "OFFER_WITHDRAWN"}`.

**Trip events:** `POST /v1/rides/{id}:arrive | :start | :complete | :cancel`, each with the ride's
`version` as `If-Match` ([`etag.hpp`](../api_design/etag.hpp)); a stale version gets `412`, so a delayed
"arrived" never overwrites "on trip". Per-rider and per-driver token buckets
([`rate_limiters.hpp`](../reliability/rate_limiters.hpp)); trip history with keyset cursors
([`pagination.hpp`](../api_design/pagination.hpp)).

## 4. Data model and storage choice

Split data by what losing it costs.

**Soft state: the supply index** (RAM, per city shard, rebuilt from the stream):

```text
driver_pos: driver_id -> (lat, lng, cell, status, vehicle_type, last_seen_ms, seq)
cell_index: (cell_id, status) -> set of driver_id     # H3 res 8 or a ~500 m grid
expiry:     last_seen_ms < now - 20 s => removed (5 missed updates)
```

**Hard state: rides and assignment** (synchronously replicated, strongly consistent: sharded SQL or
NewSQL such as Spanner/CockroachDB):

```sql
CREATE TABLE rides (
  ride_id BIGINT PRIMARY KEY,             -- Snowflake-style (partitioning/ids.hpp)
  city_id INT NOT NULL, rider_id BIGINT NOT NULL, driver_id BIGINT,
  state TEXT NOT NULL,                    -- MATCHING, DRIVER_ASSIGNED, ARRIVED, ON_TRIP, COMPLETED, CANCELLED
  version INT NOT NULL, quote JSONB NOT NULL, fare_cents INT,
  idempotency_key TEXT NOT NULL, requested_at TIMESTAMPTZ, completed_at TIMESTAMPTZ,
  UNIQUE (rider_id, idempotency_key));
CREATE UNIQUE INDEX one_active_ride ON rides (rider_id)
  WHERE state IN ('MATCHING','DRIVER_ASSIGNED','ARRIVED','ON_TRIP');

CREATE TABLE driver_state (
  driver_id BIGINT PRIMARY KEY, city_id INT NOT NULL,
  status TEXT NOT NULL,                   -- OFFLINE, AVAILABLE, OFFERED, EN_ROUTE, ON_TRIP
  current_ride BIGINT, offer_id TEXT, offer_expires TIMESTAMPTZ,
  epoch BIGINT NOT NULL,                  -- fencing token of the last dispatcher that wrote
  version INT NOT NULL);
```

The partial unique index makes "one active ride per rider" a database fact, not racy code. Both
tables are partitioned by `city_id`: assigning driver X to ride R touches two rows in one city shard,
a single-shard transaction with no 2PC. Three consequences you should state before the interviewer
does: (1) unique indexes are enforced **per shard** (Postgres even requires the partition key in
every unique index of a partitioned table), so `one_active_ride` really means "per rider per city";
that is acceptable because a rider requests where they physically are, and a global guard, if you
want one, is a cheap `active_ride` row keyed by `rider_id` in a rider-sharded table. (2) Rider
trip history ("my trips", across cities) is a **different partition key**: serve it from a
rider-keyed copy built asynchronously from `ride-events`, not by scatter-gathering 300 city shards.
(3) A driver whose trip ends in a neighbouring city has their `driver_state` row handed over to
that city's shard when they go `AVAILABLE` there (one row move, at most a few per second per city
pair), so dispatch never needs a cross-shard transaction.

**Logs and derived data:** Kafka `driver-locations` (key `driver_id`, 3-day retention) and
`ride-events` (the rides table's outbox, [`messaging/outbox.hpp`](../messaging/outbox.hpp)); history in
columnar files in object storage by `date/city`; `surge:{city}:{cell}` in a KV store, written every
10 s with a 60 s TTL.

| Access pattern | Store | Key | Peak rate | Consistency |
|---|---|---|---|---|
| Position update | supply index | driver_id, cell | 250k/s | last writer by `seq` |
| Nearby available drivers | supply index | cells around point | 21k/s | seconds-stale OK |
| Surge lookup for quote | surge KV | (city, cell) | 1.7k/s | seconds-stale OK |
| Create ride | rides | ride_id, unique (rider, key) | 600/s | strong |
| Offer / assign | driver_state + rides | city shard, conditional write | 600/s | strong, fenced |
| Trip transitions | rides | ride_id + version | 4.6k/s | strong |
| Live position to rider | gateway subscription | ride_id | 139k/s | best effort |
| Rider trip history | rider-keyed history store (from `ride-events`) | (rider_id, requested_at), keyset cursor | low | seconds-stale OK |

## 5. High-level design

```mermaid
flowchart LR
    DA["Driver app"] -->|"locations, accepts"| GW["Connection gateways<br/>gRPC stream or WebSocket"]
    RA["Rider app"] -->|"live stream"| GW
    RA -->|"quote, request"| API["API gateway<br/>auth, rate limits"]
    GW -->|"positions"| LOC["Location service"]
    LOC --> GEO["Supply index shards<br/>per city, in memory"]
    LOC --> K["Kafka<br/>driver-locations, ride-events"]
    K --> FL["Stream jobs<br/>surge per H3 cell"]
    FL --> SURGE["Surge KV<br/>TTL 60 s"]
    API --> PR["Pricing and quotes"]
    PR --> SURGE
    PR --> ETA["ETA and routing<br/>road graph + live traffic"]
    API --> RIDE["Ride service<br/>state machine"]
    RIDE --> DB["Rides and driver_state<br/>consistent, per city"]
    RIDE --> DISP["Dispatch<br/>one leader per city partition"]
    DISP --> GEO
    DISP --> ETA
    DISP -->|"offer"| GW
    DB -->|"outbox"| K
    K --> LAKE["Object storage<br/>history, trips"]
    RIDE -->|"completed"| PAY["Payments"]
```

1. **Gateways** terminate ~2M streams and keep a registry `user_id → gateway` so dispatch can push.
2. **Location service** validates (`seq`, speed plausibility against spoofing), updates the city's
   index shard, and appends to Kafka without waiting: the index is the fast path, the log the durable one.
3. **Supply index** = `driver_index.GridIndex`: O(1) update (the same cost at any fleet size),
   ring-search kNN, TTL expiry; megacities split by cell ranges; each shard has a hot replica.
4. **Pricing** signs quotes from the pickup cell's surge, the route and fare rules.
5. **Ride service** owns the state machine, writes transitions conditionally, publishes via the outbox.
6. **Dispatch** is partitioned by city with one leader per partition holding a lease with a fencing
   epoch ([`consensus/lock.hpp`](../consensus/lock.hpp)); it batches requests, queries the index,
   re-ranks by ETA and sends offers.
7. **Stream jobs** compute supply/demand per cell (surge), ETA features and analytics.
8. **Payments** consumes `COMPLETED`, idempotent on `ride_id`.

```mermaid
sequenceDiagram
    participant R as Rider app
    participant A as Ride service
    participant DB as Rides DB
    participant D as Dispatch leader
    participant G as Supply index
    participant E as ETA service
    participant DR as Driver app
    R->>A: POST /rides with quote and Idempotency-Key
    A->>DB: insert ride MATCHING, unique rider and key
    A-->>R: 202 ride_id MATCHING
    DB-->>D: ride-requests event for the city
    Note over D: batch window up to 2 s
    D->>G: kNN available drivers near pickup, k = 20
    G-->>D: candidates, straight-line distance
    D->>E: one-to-many ETA, candidates to pickup
    E-->>D: road ETAs
    D->>D: assign over the whole batch
    D->>DB: driver X AVAILABLE to OFFERED, epoch checked
    D->>DR: push OFFER via gateway, expires in 15 s
    DR->>A: POST offers accept, key = offer id
    A->>DB: one txn: driver OFFERED to EN_ROUTE, ride MATCHING to ASSIGNED
    A-->>DR: 200 assigned
    A-->>R: push DRIVER_ASSIGNED with driver and ETA
```

A decline or expiry returns the driver to `AVAILABLE` with `WHERE offer_id = 'o_55'` and re-queues
the ride without that driver. **Write first, push second:** an offer that was never recorded can
never be accepted.

## 6. Deep dives

### 6.1 The supply index: 250k writes/s that may forget

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| PostGIS + GiST | `UPDATE ... SET geom`; `ORDER BY geom <-> pt LIMIT k` | SQL, exact geometry | every update = new row version + index entry + WAL + vacuum, durably, for data that expires in 20 s | small fleets, admin queries |
| Redis GEO | sorted set scored by a 52-bit geohash, one key per city | simple, fast | no per-member TTL (sweeper), one key per status filter, one key = one shard (a megacity is one hot key) | medium scale, quick start |
| In-memory grid service | `cell → set`, `driver → pos`; touch sets only on cell change | O(1) updates, 10% touch sets, TTL and filters built in, 64 MB per 1M drivers | a service to build and run | **the target** |
| Quadtree ([`quadtree.hpp`](../search_geo/quadtree.hpp)) | density-adaptive cells | great for skewed static points | moving points cause split/merge churn | static places ([`13-proximity-service.md`](13-proximity-service.md)) |

**Choice: in-memory grid, sharded by city, soft state.** [`search_geo`](../search_geo/) measured it:
with 500 m cells a 1 km query examined 40 drivers to return 28 and the 5 nearest took 2 rings.

- **Recovery time = update interval.** If a shard and its replica both die, a fresh process is full
  again 4 s later because every online driver re-reports. No WAL, no snapshot, no consensus.
- **Expire, don't delete.** A crashed app stops reporting; `last_seen` older than 20 s removes the
  driver lazily at query time and in a sweep. "Offline" is "no recent updates".
- **Cell ids everywhere.** H3/S2 ids are the shard key, the surge key and the analytics key
  ([`search_geo`](../search_geo/) section 13). Queries near a shard border ask the neighbour: the 3x3
  lesson of [`geohash.hpp`](../search_geo/geohash.hpp).
- **Hot cells are a read problem.** 5,000 drivers at an airport is a 5,000-element set scanned by many
  queries; keep it ordered by idle time (airports run FIFO queues) and cap candidates examined.

### 6.2 Matching: nearest is not best

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Greedy straight-line | closest available driver | no routing calls | 300 m across a river can be 15 min | prototypes |
| Greedy by ETA | kNN 20, route each, take the best | good per request | order-dependent: request 1 takes the driver request 2 needed | sparse areas |
| Batched assignment | every 1–2 s, requests x drivers ETA matrix, min-cost bipartite matching (one driver per request, smallest total pickup time; Hungarian/auction) | minimizes total pickup time | adds up to the window to latency | dense cities at peak |
| Broadcast offer | several drivers, first accept wins | fast acceptance | drivers race; needs exactly-one arbitration | low acceptance rates |
| Forward dispatch | assign a driver finishing a nearby trip | less idle time | depends on drop-off ETA accuracy | high utilization |

**Why batching pays.** Two drivers are 1 and 2 minutes from the first request, 2 and 10 from the
second. Greedy gives the first request its nearest driver, and the second waits 10: 11 minutes in
total. The best pairing takes 2 + 2 = 4.

**Choice: batched in dense areas, greedy-by-ETA in sparse ones.** Cost check: a dense area at peak
has ~50 open requests and ~150 candidates per 2 s window; 50 one-to-many routing calls give a 50 x
150 matrix; Hungarian on a padded 150 x 150 takes about $n^3 = 150^3 = 3.4$ million steps,
milliseconds. The price is up to 2 s of latency inside a 5 s p99 budget. You cannot prove the gain
on a whiteboard, so say how you'd measure it: **switchback experiments** by city and time slot,
because riders in one city share drivers and per-user A/B tests are biased: if the new method takes
the closest cars, the old group is left with worse ones, and the difference looks bigger than it is
(section 15).

### 6.3 Exactly one assignment

**Problem:** a failover, partition or retry must never offer or assign one driver to two rides; an
accept can arrive after the offer expired and the ride was re-offered.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Redis lock per driver | `SET NX PX`, then write | fast | an expired-lease holder paused by GC still writes ([`lock.hpp`](../consensus/lock.hpp)); failover can lose the lock | never alone for an invariant |
| Conditional write (CAS) | `UPDATE ... WHERE status = 'AVAILABLE'` | the DB decides atomically; 0 rows = lost race | wasted work if many dispatchers fight | always, as the safety net |
| Single writer per city | one dispatch leader per partition | no contention, natural batching | two leaders can overlap during failover | the normal path |
| Lease + fencing epoch | election via etcd/ZooKeeper; writes carry the epoch; lower epochs rejected | makes "two leaders" harmless | coordination service in the control path | with the two above |

**Choice: single writer for efficiency, fencing epoch + conditional writes for safety.** The leader's
lease comes from a Raft-backed service ([`raft.hpp`](../consensus/raft.hpp)) with a monotonically
increasing epoch, and every write carries it:

```sql
UPDATE driver_state SET status = 'OFFERED', offer_id = :offer, epoch = :epoch,
       offer_expires = now() + interval '15 seconds', version = version + 1
 WHERE driver_id = :driver AND status = 'AVAILABLE' AND epoch <= :epoch;

BEGIN;  -- accept: both rows, both conditions, commit only if each touched exactly 1 row
UPDATE driver_state SET status = 'EN_ROUTE', current_ride = :ride, offer_id = NULL
 WHERE driver_id = :driver AND status = 'OFFERED' AND offer_id = :offer AND offer_expires > now();
UPDATE rides SET state = 'DRIVER_ASSIGNED', driver_id = :driver, version = version + 1
 WHERE ride_id = :ride AND state = 'MATCHING';
COMMIT;
```

This is the "one atomic statement" toolbox of [`databases`](../databases/) section 10 plus the
fencing token of [`consensus`](../consensus/) section 13: a deposed leader's write to a driver the new
leader has touched has a lower epoch and matches 0 rows (for full fencing, also check a per-city
`dispatch_epoch` row in the same transaction, as the storage does in `lock.hpp`); a late accept matches
0 rows; a double accept is one (idempotency key `o_55`); and because the ride row must still be
`MATCHING`, a ride offered twice by two leaders is still assigned at most once.
At 600 assignments/s the row locks live for one round trip. Why keep a leader at all? Uncoordinated
dispatchers would all pick the same best drivers and lose races constantly: the CAS keeps it
**correct**, the single writer keeps it **efficient**, and correctness never depends on the lease.

### 6.4 Surge pricing from streams

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Batch job every few minutes | SQL over recent events | simple | a stadium exit is over before the price reacts | historical analysis |
| Online Redis counters | increment per cell, decay | seconds fresh | processing-time semantics; retries double count | rough dashboards |
| Event-time stream job | Kafka → Flink, sliding 2 min windows every 10 s per H3 cell, watermarks, checkpoints | correct with out-of-order events, exactly-once state, replayable | a streaming platform to run | **the target** |

**Choice: event-time sliding windows**, exactly `SlidingWindows` + `WindowOperator` in
[`stream.hpp`](../stream_processing/stream.hpp) with aligned checkpoints from
[`checkpoint.hpp`](../stream_processing/checkpoint.hpp). State: 300 cities x ~3,000 active H3 res-8 cells
(~0.7 km² each) = 900k cells x 12 panes (2 min / 10 s) x ~40 B ≈ **430 MB**: small. Filter the 250k/s
input to status changes and per-cell counts early.

- **Event time:** phones buffer updates in tunnels; processing-time windows miscount exactly when the
  network is bad (the negative control in `streaming_check.cpp`).
- **Smooth and clamp:** raw ratios oscillate (price up → riders leave → price down); smooth over H3
  k-rings (the cell and all cells up to k steps away: 7 cells for k = 1, 19 for k = 2) and time; cap
  where policy or regulation requires.
- **Quote lock:** the signed quote freezes the multiplier; the request path never reprices.
- **Fail safe:** surge entries have a 60 s TTL; if the job dies they expire and pricing falls back to a
  city default, a deliberate degraded mode instead of a frozen Friday-night price.

## 7. Scaling and evolution

| Growth | What breaks | Fix |
|---|---|---|
| 10x drivers (2.5M updates/s) | gateways, Kafka ingress (500 MB/s), megacity shards | more gateways; cell-range shards; adaptive update rate (stationary every 15 s, moving every 4 s) |
| 10x requests in one city | that city's dispatch leader, routing | split dispatch by cell clusters; cap candidates; cached (cell, cell, 5-min) ETA grid for a coarse first pass |
| 10x routing | CPU and cost | one-to-many matrix queries; cache coarse ETAs; ML correction on cheaper graph queries |
| New products (delivery, pooling) | the ride state machine, the matching objective | generalize to jobs/tasks; pooling uses insertion heuristics; keep the supply index and assignment invariant shared |
| Multi-region | latency, blast radius | home each city to its nearest region as a cell ([`architecture`](../architecture/) `cells.hpp`); pre-assigned failover region; global services (accounts, payments) off the per-request path |

**Region failover for trip state.** Async replication loses acknowledged transitions in the lag
(RPO > 0). Put rides and driver_state on a consensus-replicated store with replicas in three nearby
regions: each write pays the RTT to the nearest other replica, since the leader plus one follower is a
majority of three (tens of ms,
[`quorum_latency.hpp`](../consensus/quorum_latency.hpp)), affordable at 4.6k human-triggered writes/s.
The soft state is rebuilt in the new region within one update interval after gateways reconnect.
For total loss of a home region, the driver app can hold a signed digest of its active ride and
replay it to the new region (Uber's 2015 talk describes this, section 15). What does not change at
100x: per-city independence, which is why the system scales by adding cities.

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Supply shard crash | health check | replica serves; new process full after 4 s | seconds of missing dots |
| Gateway crash (50k connections) | LB health, drops | jittered reconnect ([`networking`](../networking/) reconnect storm); registry entries expire | seconds without updates |
| Dispatch leader dies or pauses | lease expiry | new leader, higher epoch, reloads open requests; old writes fenced | matching pauses ~5–10 s in one city |
| Accept after expiry | CAS matches 0 rows | `409 OFFER_EXPIRED`, driver back to available | "offer expired" |
| Kafka down | producer errors | index path does not wait for Kafka; surge falls back by TTL | stale surge, analytics gap |
| Routing overloaded | latency burn | shed nearby-car ETAs, then quotes, never dispatch; fallback straight-line x city speed | rougher ETAs |
| Retry storm after brownout | goodput falls as load rises | retry budgets, jitter, shedding ([`metastable.hpp`](../reliability/metastable.hpp)) | avoided metastable outage |
| Home region outage | multi-signal health | consensus quorum outside; promote failover region; rebuild soft state | seconds to a minute for that region's cities |
| Bad dispatch deploy | canary match/accept rates | city-by-city rollout, auto rollback | canary cities only |

## 9. Security, privacy and abuse

- **GPS spoofing:** fake-location apps to sit in surge zones or inflate routes. Reject impossible
  speeds and teleports, cross-check network hints, and compute fares from server-side map-matched
  routes, never client-reported distance.
- **Fraud:** stolen cards and colluding fake riders/drivers; risk scoring at request time, velocity limits.
- **Location privacy:** trajectories reveal homes and routines. Retain raw points only as long as
  support, safety and law require, then coarsen; apply minimum-count thresholds before publishing any
  aggregate (the Strava heatmap case in [`search_geo`](../search_geo/)); audited, purpose-bound access.
- **Contact and safety:** masked phone numbers; trip sharing; anomaly detection (unexpected stops,
  route deviation) from the same location stream.
- **Scraping:** quotes reveal prices and supply; per-account/device limits, quotes bound to the account.

## 10. Observability and SLOs

| SLI | SLO | Why |
|---|---|---|
| Request-to-first-offer latency | p99 < 5 s per city | the rider experience |
| Match rate | city baseline; alert on drops | marketplace health, not just system health |
| Position freshness at query time | p99 < 8 s | stale supply = bad matches |
| Assignment invariant violations | 0 (audit job: drivers with 2 active rides) | the correctness SLO; pages immediately |
| Trip transition availability | 99.99% | drivers must be able to finish trips |
| ETA error | median absolute error vs actual | model or traffic-feed regressions |
| Stream lag (event time behind wall clock) | < 30 s | surge correctness |

Dashboards per city: a global average hides a dead city. Multi-window burn-rate alerts (errors now ÷
errors the SLO allows, [`observability`](../observability/) `slo.hpp`) on request latency and
transition errors.

## 11. Cost

Assumed on-demand prices (approximate): 8-vCPU VM \$0.35/h ≈ \$255/month; 4-vCPU \$0.17/h ≈
\$124/month; block storage \$0.08/GB-month; object storage \$0.023/GB-month; egress \$0.05/GB.

| Component | Arithmetic | ≈ \$/month |
|---|---|---|
| Connection gateways | 48 x \$255 | 12,300 |
| Supply index | 30 shards x 2 x \$124 | 7,400 |
| Kafka | average 25 MB/s (500k drivers online on average) x 259,200 s (3-day retention) = 6.5 TB x 3 replicas = 19.4 TB x \$0.08 = \$1,600; 9 brokers sized for the 50 MB/s peak x \$0.70/h x 730 = \$4,600 | 6,200 |
| Routing / ETA | 20 x \$0.50/h x 730 | 7,300 |
| Stream jobs | 10 x \$255 | 2,600 |
| Rides DB | 12 nodes x \$0.70/h x 730 = \$6,100; 44 TB x \$0.08 = \$3,500 | 9,600 |
| Location history (after year 1) | 118 TB x \$0.023 | 2,700 |
| Stateless services | ~100 x \$255 | 25,500 |
| Egress (rider pushes) | average 277k active trips (231/s x 1,200 s) / 4 s x 200 B = 14 MB/s x 2.63M s = 37 TB x \$0.05 | 1,800 |
| **Total** | | **≈ 75,000** |

The bill that matters is the one you avoid. Routing bought per call at even an assumed \$1 per 1,000
elements (commercial list prices are typically higher): a day's volume is the **average** rate, half
the 15.5k/s peak, so 7.75k/s x 86,400 = 670M elements/day = **\$670k/day**, ~\$20M/month, about
270x the whole table above. Self-hosting routing on map data is the
main cost decision. Second lever: the update interval; adaptive 4–15 s cuts gateway, Kafka and
history cost roughly proportionally.

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | End-to-end flow, nearest driver, latency targets | Soft vs hard state; names the assignment invariant; per-city scope | Frames a marketplace: the objective (pickup time, utilization, earnings) and how to measure it (switchbacks) |
| Data & storage | Redis GEO + SQL | In-memory grid with TTL and churn math; CAS; outbox | RPO per data class: 4 s-recovery soft state, consensus store for trips, history with retention |
| Scaling | Shards by geohash, adds caches | City as partition and cell; hot cells; batched matching math | Global vs city peak; adaptive update rate; when to split a megacity; what does not change at 100x |
| Failure handling | Replicas, retries | Lease + epoch + CAS; degraded surge/ETA; reconnect storms | Region failover with client-held state; city-by-city deploys; invariant audit as an SLO |
| Cost / operability | Counts servers | Per-city dashboards, burn-rate alerts | Routing build vs buy with \$ math; cost of update frequency; team seams (maps, dispatch, pricing) |
| Evolution | Adds features | Generalizes to delivery | Shared supply index and assignment service across products; experimentation as part of the design |

Principal-only insights:

- **Recovery time equals the update interval.** The supply index needs no durability because every
  driver re-reports in 4 s. Refusing to push 250k writes/s through a replicated database is the
  clearest judgement signal in this interview.
- **Correctness must not depend on the lease.** The single dispatcher is an efficiency device, the
  fenced conditional write the correctness device. "Two dispatchers? They lose races; nobody is
  double-assigned."
- **The objective is harder than the index.** Matching, surge stability and earnings interact;
  design the measurement (city-level switchbacks, marketplace simulation) before the algorithm.
- **One multiplication decides build vs buy.** 670M routed elements/day makes maps and routing a
  strategic in-house platform with its own team.
- **Cities are cells.** Deploy, fail and recover city by city; keep global services off the
  per-request path.

## 13. Common mistakes and red flags

- 30 minutes on geohash vs quadtree, none on double assignment.
- Location updates into a durable replicated database.
- "Use a distributed lock" without fencing ([`lock.hpp`](../consensus/lock.hpp)).
- Matching by straight-line distance and stopping there.
- Processing-time surge counters, or repricing at request time.
- Ignoring shard borders; using global peak for city capacity (or vice versa).
- No idempotency on request/accept; no degraded mode when surge or ETA fails.

## 14. Follow-up questions

1. A driver's app stops sending updates mid-trip. What happens?
   <details><summary>Answer</summary>

   Presence and trip state are separate. The driver expires from the index after 20 s (irrelevant:
   they are on a trip); the ride stays `ON_TRIP`; the rider sees "location unavailable". When the app
   reconnects it uploads buffered points with event times, and the fare is computed from the
   map-matched route; long gaps fall back to the planned route and are flagged for review.

   </details>

2. Why push offers instead of letting drivers poll?
   <details><summary>Answer</summary>

   1M drivers polling every 2 s is 500k mostly empty req/s and adds up to 2 s per offer. The stream
   already exists for locations, so a push costs one RTT and nothing else. Keep `GET /offers/current`
   as a fallback while the stream reconnects.

   </details>

3. How does pooling change the design?
   <details><summary>Answer</summary>

   Matching becomes insertion: for vehicles whose remaining route passes near the pickup, try
   inserting the pickup and drop-off at each position, compute added time with the router, and pick
   the cheapest insertion that keeps every passenger's detour under a limit. Windows grow to tens of
   seconds because waiting can find a better match. The invariant becomes "capacity per vehicle".

   </details>

4. A stadium empties: 20,000 requests in 15 minutes in four cells.
   <details><summary>Answer</summary>

   20,000 / 900 s = 22 req/s concentrated in a few cells: dispatch for that area, routing and those
   surge cells are hot, not the index. Split dispatch by cell, lengthen the batch window, cap
   candidates, use designated pickup zones, let surge pull supply in, pre-position drivers for known
   events, and shed nearby-car dots before dispatch.

   </details>

5. How do you compute 15k ETAs/s cheaply?
   <details><summary>Answer</summary>

   Roads are links with travel times, and an ETA is the smallest sum of times along a path.
   Preprocess that graph (contraction hierarchies or customizable route planning) for
   sub-millisecond queries; use one-to-many queries for the dispatch matrix; apply live traffic as
   edge-weight updates; correct the graph ETA with a learned model; cache coarse (cell, cell, time
   bucket) ETAs for dots and first passes.

   </details>

6. What consistency does the rider's view of the car need?
   <details><summary>Answer</summary>

   Recent and in order, nothing more: drop out-of-order points by `seq`, interpolate on the client,
   never block. The ride's state (assigned driver, fare) is the opposite: strongly consistent and
   versioned.

   </details>

7. A dispatch leader resumes after a GC pause longer than its lease and sends an offer.
   <details><summary>Answer</summary>

   A new leader already holds a higher epoch. The old leader's offer transaction checks the per-city
   `dispatch_epoch` row (and the driver row's epoch), finds a newer epoch, and commits nothing.
   Because offers are written before they are pushed, nothing reaches the driver. Even without the
   epoch check, the ride row's `state = 'MATCHING'` condition lets only one accept win, so the worst
   case is a wasted offer, never a double assignment.

   </details>

8. How do you stop a rider from getting two rides by double-tapping?
   <details><summary>Answer</summary>

   The idempotency key makes retries replay the stored response
   ([`idempotency.hpp`](../api_design/idempotency.hpp)); the partial unique index on active rides rejects
   a second ride even with a new key (`409 RIDE_ALREADY_ACTIVE` with the existing id).

   </details>

9. How do you roll out a new matching algorithm safely?
   <details><summary>Answer</summary>

   Replay historical supply and demand in a marketplace simulator; then switchback experiments
   (alternate algorithms by city and 30-minute slot) so treatment and control don't share drivers;
   guardrails on cancellations, driver earnings and ETA error with automatic stop; city-by-city rollout.

   </details>

10. Why partition by city rather than a global geohash prefix?
    <details><summary>Answer</summary>

    Cities carry the business rules, pricing, regulation and traffic, and nearly every interaction is
    within one, so cross-shard work becomes a rare border case and the city becomes a deploy and
    failure cell. Megacities split further by cell range; small cities share a shard. A geohash split
    cuts cities on arbitrary lines and gives the dense downtown prefix all the load.

    </details>

### Variants to practice

1. **The product becomes food delivery: a courier can carry up to 2 orders, and every order has a
   predicted preparation time.**

   <details><summary>What changes</summary>

   "Nearest is not best" (6.2) gains a time dimension: the courier should arrive when the food is
   ready, not as early as possible, so an order can wait in the batch until close to its ready time
   and the batching window grows from 2 s to minutes, giving the optimiser far more to combine. The
   assignment invariant changes from a status flip to a capacity check: `driver_state` carries
   `active_jobs`, and the offer is a conditional update `WHERE active_jobs < 2` plus a
   route-compatibility check, still fenced by the dispatch epoch of 6.3
   ([`databases`](../databases/) section 10). The state machine gains a third party, the restaurant,
   and new costs for the objective: food waiting for a courier, and a courier waiting at the
   counter. One active ride per rider no longer applies, since one customer may have several orders
   in flight.

   </details>

2. **The fleet is autonomous: the company owns every vehicle, there is no accept or decline, and empty
   vehicles can be repositioned at will.**

   <details><summary>What changes</summary>

   The 15 s offer and accept round of section 3 disappears, so assignment is a command, and the
   exactly-once machinery of 6.3 moves into the command channel: a vehicle executes a command only
   with the current dispatch epoch and acknowledges it idempotently. Matching becomes fleet
   optimisation, global batched assignment plus rebalancing empty vehicles toward forecast demand,
   so the per-cell stream of 6.4 turns into a demand-forecasting input
   ([`stream_processing`](../stream_processing/)). Surge pricing loses its supply-side purpose
   (supply is fixed) and remains only to shape demand. Supply is no longer allowed to vanish: a
   vehicle missing from the index is a stranded asset, so the 20 s expiry of 6.1 becomes an alert,
   not a cleanup.

   </details>

3. **Drivers report location every 1 s instead of every 4 s, for precise airport pickups and smoother
   live ETAs.**

   <details><summary>What changes</summary>

   Writes rise to 1 M/s and Kafka ingress to 200 MB/s, but the expensive cell-set moves do not: with
   $s = 10$ m per update `p_cross` is 0.025, so 1 M x 0.025 = 25k moves/s, the same as today,
   because cars do not cross cells any faster ([`search_geo`](../search_geo/) section 15). The
   in-memory index absorbs it; the cost lands on the gateways (4x frames), Kafka, location history
   (~1.3 TB/day columnar instead of 324 GB) and drivers' batteries and data plans. So the decision
   is an adaptive rate: 1 s only on pickup approach and in dense pickup zones, 4 s on trips, 15 s
   when stationary, with history downsampled to 4 s before storage.

   </details>

4. **Regulators require every fare to be computed from the actual GPS trace and kept auditable for 7
   years.**

   <details><summary>What changes</summary>

   Location updates are fire-and-forget (section 3) and Kafka keeps them for 3 days, fine for
   dispatch but not evidence, so for on-trip segments the trace becomes hard state. The driver app
   buffers the full trace with its per-session `seq`, signs it and uploads it at trip end, retrying
   until acknowledged; the server reconciles it with the streamed points and computes the fare from
   the reconciled trace. Storage is cheap: 1,200 s at one point per 4 s is 300 points x 30 B = 9 KB
   per trip, 180 GB/day for 20 M trips, ~460 TB over 7 years in object storage. Integrity is the
   hard part: chain each day's trip hashes into a Merkle root that is published or anchored
   ([`security`](../security/) section 16), and version the fare code, because a dispute replays the
   stored trace through the rules in force at the time.

   </details>

## 15. Real-world references

- **Uber, "H3: Uber's Hexagonal Hierarchical Spatial Index"** (Uber Engineering blog, 2018):
  hexagonal cells at 16 resolutions for marketplace analysis such as pricing and supply/demand; one
  neighbour distance makes k-ring smoothing uniform. Open source.
- **Matt Ranney, "Scaling Uber's Real-time Market Platform"** (talk, 2015; summarized in High
  Scalability, "How Uber Scales Their Real-Time Market Platform", 2015): supply and demand services in
  dispatch, geospatial sharding with Google S2 cells, Ringpop (open-source consistent hashing with SWIM
  gossip for application-level sharding), and driver phones holding trip state for datacenter failover.
- **Uber, "Project Mezzanine: The Great Migration"** (2015) and **"Designing Schemaless, Uber
  Engineering's Scalable Datastore Using MySQL"** (2016): trip storage moved off a single PostgreSQL
  instance onto Schemaless, an append-only sharded layer on MySQL.
- **Fu and Soman, "Real-time Data Infrastructure at Uber"** (SIGMOD 2021): Kafka, Flink with a SQL
  layer, and Pinot as a shared platform; dynamic pricing is a documented use case.
- **Uber, "DeepETA: How Uber Predicts Arrival Times Using Deep Learning"** (2022): routing-engine ETAs
  corrected by a learned model.
- **Geisberger, Sanders, Schultes, Delling, "Contraction Hierarchies"** (WEA 2008) and **Delling,
  Goldberg, Pajor, Werneck, "Customizable Route Planning"** (SEA 2011, Microsoft Research): fast
  routing queries and fast re-weighting for live traffic.
- **Lyft Engineering, "Matchmaking in Lyft Line"** (2016 series): shared-ride matching from greedy
  pairing toward constraint-aware batched matching.
- **Lyft Engineering, "Experimentation in a Ridesharing Marketplace"** (2016 series) and **DoorDash,
  "Switchback Tests and Randomized Experimentation Under Network Effects at DoorDash"** (2018): why
  user-level A/B tests are biased in two-sided marketplaces.
- **Google S2 Geometry** (s2geometry.io): Hilbert-curve cells; the curve is built in
  [`search_geo/space_curves.hpp`](../search_geo/space_curves.hpp).
- Related: [`13-proximity-service.md`](13-proximity-service.md) (static, read-heavy points),
  [`06-chat-system.md`](06-chat-system.md) (connection gateways), [`17-payment-system.md`](17-payment-system.md).
