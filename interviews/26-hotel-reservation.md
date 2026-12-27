# Design a hotel reservation system (Booking.com/Expedia/Airbnb)

> **Asked at:** Booking.com, Expedia, Airbnb, Amazon, Google, Microsoft, Meta, Stripe, Uber · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`databases`](../databases/) (multi-row invariants, write skew, constraints), [`consensus`](../consensus/) (RPO 0, failover without split brain), [`api_design`](../api_design/) (idempotency, webhooks, ETags), [`architecture`](../architecture/) (sagas, outbox), [`caching`](../caching/) (derived read models), [`messaging`](../messaging/) (CDC, outbox), [`search_geo`](../search_geo/) (geo search)
> **Prerequisite reading:** sections 5, 9 and 10 of [`databases`](../databases/) with [`anomalies.hpp`](../databases/anomalies.hpp), section 3 of [`api_design`](../api_design/) with [`idempotency.hpp`](../api_design/idempotency.hpp) and [`webhooks.hpp`](../api_design/webhooks.hpp), [`architecture/saga.hpp`](../architecture/saga.hpp), [`messaging/outbox.hpp`](../messaging/outbox.hpp)

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

Hotel booking looks like ticket booking with dates, and that is the trap. The sibling problem
[`14-ticket-booking.md`](14-ticket-booking.md) is about one hot moment (a flash sale, seat holds, a
waiting room). This one is about four steady, subtle things: inventory that is a *vector of nights*
decremented atomically, overbooking that is a deliberate business policy and must be enforced
exactly, a search path that runs 500 times per booking and would read about a million times more
inventory cells than the booking path writes, so it must be served from a stale copy, and money
moving through a payment provider that does not take part in your transactions.

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants to see |
|---|---|---|
| 0–5 | Clarify: hotels (room types) or single units, who owns inventory, overbooking, prepay vs pay at hotel | You ask who the source of truth is |
| 5–10 | Estimates: searches vs bookings, inventory rows, availability matrix size | Reads ≫ writes; writes are tiny; search needs a derived index |
| 10–15 | APIs: search, offer re-check, reserve (idempotent), cancel, hotel inventory updates | Signed offers, idempotency keys, ETags |
| 15–20 | Data model: per-night inventory with the invariant in the DB | `CHECK (reserved + held <= total + overbook_limit)` |
| 20–27 | High-level design + booking sequence | Search vs booking paths, outbox to everything else |
| 27–45 | Deep dives: inventory model, concurrency + overbooking, availability search, payments, channel sync | Options tables, the newsvendor math, numbers |
| 45–55 | Scaling, failures, cost, level-up | Property-homed writes, RPO 0, payment fees ≫ infra |
| 55–60 | Follow-ups | |

## 1. Clarify the problem

- **Hotels or single units?** Hotels sell *room types* ("Deluxe King": 40 identical rooms) counted
  per night; the specific room is assigned at check-in by the hotel's property management system
  (PMS). Vacation rentals sell one unit by date range. You will design for hotels and show the unit
  variant.
- **Who owns the inventory?** For hotels connected to you, your system is the booking source of truth
  for its allotment; the hotel also sells on other channels (its own site, other travel agencies)
  through a channel manager. This shapes the consistency story (section 6.5).
- **Overbooking?** Hotels deliberately accept more reservations than rooms for some nights because a
  fraction of guests never show. The limit is set by the hotel's revenue management; your system must
  enforce it exactly.
- **Payment models?** Prepaid (charged at booking, often non-refundable) and pay-at-property (card
  guarantee only). Cancellation policies per rate plan.
- **Modifications?** Date changes and cancellations must be atomic with inventory.

**Functional:** search by destination, dates, guests; see room types and prices per property; reserve
one or more rooms for a date range; pay or guarantee; cancel or modify per policy; hotels manage
inventory, rates and restrictions; confirmations to guest and hotel.

**Non-functional**

| Property | Target | Why |
|---|---|---|
| Inventory invariant | for every (room type, night): reserved + held ≤ total + overbook_limit, always | Accidental oversell means walking guests you never chose to walk |
| Booking durability | an acknowledged reservation is never lost (RPO 0) | The guest arrives with a confirmation |
| Booking latency | p99 < 2 s excluding the payment provider | Conversion |
| Search latency | p99 < 300 ms | Conversion; most traffic is search |
| Search freshness | availability ≤ ~10 s stale; every booking re-checks live | Trade freshness for scale on the read path only |
| Payment correctness | exactly one charge per intended charge; every charge maps to a reservation | Money |
| Availability | 99.99% booking; search may degrade (fewer results, stale prices) | |

**Reading the targets:** p99 < 300 ms means that 99 of every 100 searches take less than 300 ms.
99.99% availability allows about 4.3 minutes of failure in 30 days.

**Out of scope:** ranking models, reviews, loyalty, the PSP internals ([`17-payment-system.md`](17-payment-system.md)),
the hotel's PMS.

## 2. Back-of-the-envelope estimates

Assumptions: 2M properties, 5 room types each = **10M room types**; inventory open 365 nights ahead;
2M reservations/day, average stay 3 nights; 500 searches per booking (look-to-book); peak = 5x average
for bookings, 3x for searches; a destination search considers ~2,000 properties.

**Bookings and inventory writes**

```math
\frac{2\text{M}}{86{,}400\text{ s}} = 23\text{ bookings/s avg} \Rightarrow 116\text{/s peak}; \quad 116 \times 3\text{ nights} = 350\text{ inventory row updates/s}
```

Add cancellations, modifications and hotel-side inventory edits and you are still at **~1,000 row
updates/s** platform-wide.

**Searches**

```math
2\text{M} \times 500 = 1\text{ billion searches/day} = 11.6\text{k/s avg} \Rightarrow \approx 35\text{k/s peak}
```

A search over 2,000 properties x 5 room types x 3 nights touches 30,000 inventory cells. Done against
the inventory database: 35k x 30k = **1.05 billion cell reads/s**. That rules out querying the source
of truth on the search path.

**Inventory table:** 10M room types x 365 nights = **3.65 billion rows** x ~40 bytes = 146 GB (~300
GB with indexes), sharded by property.

**Availability matrix for search** (a compact, derived copy): per room type per night a 2-byte count:

```math
10\text{M room types} \times 365 \times 2\text{ bytes} = 7.3\text{ GB}
```

The whole planet's availability fits in RAM on one search node; partition by region anyway for
throughput and locality. Rates are bigger: 10M x 3 rate plans x 365 nights x 4 bytes = 44 GB,
partitioned the same way.

**Reservations:** 2M/day x 2 KB = 4 GB/day ≈ 1.5 TB/year. **Payments:** if half are prepaid, 1M
charges/day ≈ 12/s.

**So what.** (1) The write path is ~1,000 row updates/s: a relational database with real
transactions, sharded by property, is easy; spend the design effort on **correctness**, not
throughput. (2) The read path is 500x more requests and, in cells touched (1.05 billion/s vs ~1,000
row updates/s), about a million times larger; it must be served from a **derived, slightly stale**
availability index in memory, with a live re-check at offer and booking time bridging the two
worlds. (3) Money moves through a PSP outside your transactions: idempotency, a saga and
reconciliation, not 2PC.

## 3. API design

**Search** (stale-tolerant, cacheable per query for a few seconds):

```http
GET /v1/search?dest=city:paris&checkin=2026-12-20&checkout=2026-12-23&guests=2&rooms=1&cursor=eyJ...
200 {"availability_as_of": "2026-11-18T18:10:02Z",
     "results": [{"property_id": "h_42", "name": "...", "from_price": {"amount": 61200, "currency": "EUR"},
                  "rooms_left_hint": 3}], "next_cursor": "eyJ..."}
```

Keyset cursors over the ranked list ([`pagination.hpp`](../api_design/pagination.hpp)); `rooms_left_hint`
is advisory.

**Offer** (live re-check against the inventory database; returns a signed, expiring offer that freezes
the price):

```http
GET /v1/properties/h_42/offers?checkin=2026-12-20&checkout=2026-12-23&guests=2
200 {"offers": [{"offer_id": "of_9Qx", "room_type": "deluxe_king", "rate_plan": "flex",
                 "nights": 3, "total": {"amount": 61200, "currency": "EUR"},
                 "cancellation": "free until 2026-12-18T23:59 local",
                 "expires_at": "2026-11-18T18:30:00Z", "signature": "..."}]}
```

**Reserve** (idempotent; the most important endpoint):

```http
POST /v1/reservations
Idempotency-Key: 3b1f7c2e-...
{"offer_id": "of_9Qx", "rooms": 1, "guest": {"name": "...", "email": "..."},
 "payment": {"mode": "prepay", "payment_method_id": "pm_7"}}

201 {"reservation_id": "rsv_88", "status": "CONFIRMED", "version": 1}
202 {"reservation_id": "rsv_88", "status": "PENDING_PAYMENT", "next_action": {"type": "3ds_redirect", "url": "..."}}
409 {"code": "NO_AVAILABILITY", "nights_unavailable": ["2026-12-21"]}
410 {"code": "OFFER_EXPIRED"}      402 {"code": "PAYMENT_DECLINED"}
```

Same key + different body → 422; concurrent duplicate → 409 in flight; retries replay the stored
response, including the reservation id ([`idempotency.hpp`](../api_design/idempotency.hpp)). Keys are
scoped to the user and kept ≥ 24 h.

**Cancel / modify:** `POST /v1/reservations/rsv_88:cancel` and `PATCH /v1/reservations/rsv_88`
(`{"checkout": "2026-12-24"}`), both with `If-Match: "1"` ([`etag.hpp`](../api_design/etag.hpp)) so a
cancel racing a modification cannot silently win; `412` on a stale version.

**Hotel side** (extranet or channel manager, authenticated per property):

```http
PUT /v1/properties/h_42/inventory
{"room_type": "deluxe_king", "from": "2026-12-01", "to": "2026-12-31",
 "total": 40, "overbook_limit": 2, "stop_sell": false, "version": 17}
409 {"code": "BELOW_RESERVED", "nights": ["2026-12-21"]}   // cannot set total + limit below reserved
```

**PSP webhooks** (payment succeeded/failed, 3-D Secure completed) are verified with HMAC and a timestamp
tolerance and processed idempotently by event id ([`webhooks.hpp`](../api_design/webhooks.hpp)).

## 4. Data model and storage choice

A relational database (PostgreSQL/MySQL, or Spanner/CockroachDB for consensus replication) because the
core operation is a multi-row, conditional, all-or-nothing update. **Partition by `property_id`**: all of
a property's inventory and reservations live in one shard, so every booking is a single-shard
transaction.

```sql
CREATE TABLE room_inventory (
  property_id    BIGINT,
  room_type_id   INT,
  night          DATE,
  total          SMALLINT NOT NULL,
  overbook_limit SMALLINT NOT NULL DEFAULT 0,   -- policy from the hotel's revenue management
  reserved       SMALLINT NOT NULL DEFAULT 0,
  held           SMALLINT NOT NULL DEFAULT 0,   -- in-flight bookings awaiting payment
  stop_sell      BOOLEAN NOT NULL DEFAULT false,
  version        INT NOT NULL DEFAULT 0,
  PRIMARY KEY (property_id, room_type_id, night),
  CHECK (reserved + held <= total + overbook_limit));    -- the invariant, enforced by the DB

CREATE TABLE reservations (
  reservation_id BIGINT PRIMARY KEY, property_id BIGINT, room_type_id INT,
  checkin DATE, checkout DATE, rooms SMALLINT, guest_id BIGINT,
  status TEXT,          -- HELD, PENDING_PAYMENT, CONFIRMED, CANCELLED, EXPIRED, NO_SHOW, WALKED
  rate_plan TEXT, amount_cents BIGINT, currency CHAR(3), payment_mode TEXT,
  hold_expires TIMESTAMPTZ, version INT,
  user_id BIGINT, idempotency_key TEXT, UNIQUE (user_id, idempotency_key));

CREATE TABLE payments (
  payment_id BIGINT PRIMARY KEY, reservation_id BIGINT, kind TEXT,  -- AUTH, CAPTURE, REFUND, VOID
  psp_reference TEXT UNIQUE, psp_idempotency_key TEXT UNIQUE,
  amount_cents BIGINT, status TEXT, created_at TIMESTAMPTZ);

CREATE TABLE outbox (id BIGSERIAL PRIMARY KEY, aggregate_id BIGINT, type TEXT, payload JSONB);
```

**Single-unit variant** (vacation rentals): one row per booking with a date range and an exclusion
constraint (PostgreSQL range types and `btree_gist`), so overlapping stays are impossible by construction:

```sql
CREATE TABLE unit_stays (unit_id BIGINT, stay DATERANGE, reservation_id BIGINT,
  status TEXT NOT NULL, hold_expires TIMESTAMPTZ,          -- HELD, CONFIRMED, CANCELLED, EXPIRED
  EXCLUDE USING gist (unit_id WITH =, stay WITH &&)
    WHERE (status IN ('HELD', 'CONFIRMED')));               -- partial: dead rows don't block
```

The `WHERE` makes it a partial exclusion constraint: cancelled and expired stays stay in the table
for audit without blocking the dates. The predicate cannot mention `now()` (index predicates must be
immutable), so a `HELD` row whose `hold_expires` has passed **still blocks** until something flips
it to `EXPIRED`. Two fixes: run the sweeper often (every ~30 s), and have the booking transaction
first expire stale conflicting holds itself (`UPDATE unit_stays SET status = 'EXPIRED' WHERE
unit_id = :u AND stay && :r AND status = 'HELD' AND hold_expires < now()`) before its `INSERT`.

**Derived stores:** the search availability matrix and rate cache (in memory per region, fed by CDC
from the outbox/WAL); Kafka topics `reservation-events`, `inventory-changes`; a ledger in the payment
system.

| Access pattern | Store | Key | Peak rate | Consistency |
|---|---|---|---|---|
| Search availability and from-price | in-memory matrix per region | (dest → properties), (room type, night) | 35k/s | ≤ ~10 s stale |
| Offer re-check | inventory DB (replica with LSN check, or primary) | (property, room type, nights) | ~5k/s | fresh |
| Reserve (hold N nights) | room_inventory + reservations | property shard | 116/s | strong, one txn |
| Confirm / cancel / modify | same shard | reservation_id + version | ~150/s | strong |
| Hotel inventory update | room_inventory | (property, room type, night range) | bursts | strong, CHECK-guarded |
| Payment record | payments | reservation_id, psp keys unique | 12/s | strong, idempotent |
| Guest's trips | reservations by user (global index) | user_id | low | replica OK |

## 5. High-level design

```mermaid
flowchart LR
    G["Guest apps"] --> GW["API gateway<br/>auth, rate limits"]
    GW --> S["Search service<br/>per region"]
    S --> AM["Availability and rate matrix<br/>in memory, about 7 GB"]
    GW --> OF["Offer service<br/>live re-check, signed offers"]
    OF --> INV
    GW --> RS["Reservation service<br/>idempotency, saga"]
    RS --> INV["Inventory and reservations DB<br/>sharded by property,<br/>consensus-replicated"]
    RS --> PO["Payment orchestrator"]
    PO --> PSP["Payment service provider"]
    PSP -->|"signed webhooks"| PO
    INV -->|"outbox and CDC"| K["Event log"]
    K --> AM
    K --> NT["Confirmations<br/>email, hotel"]
    K --> CM["Channel sync<br/>hotel CRS and other channels"]
    H["Hotel extranet and<br/>channel managers"] --> IS["Inventory admin service"]
    IS --> INV
    K --> AN["Analytics, reconciliation"]
```

1. **Search** answers from the in-memory availability and rate matrix of its region, filters and ranks
   2,000 candidates per query, and never touches the inventory database.
2. **Offer service** re-checks the chosen property live and issues a signed offer (price frozen ~15 min).
3. **Reservation service** verifies the offer, runs the booking transaction (6.2), and orchestrates
   payment (6.4) with idempotency at every step.
4. **Inventory DB** is the booking source of truth, consensus-replicated so failover loses no
   acknowledged booking and can't produce two primaries (section 7).
5. **Outbox → event log** feeds the search index, confirmations, channel sync and analytics, so none of
   them is a dual write ([`outbox.hpp`](../messaging/outbox.hpp)).

```mermaid
sequenceDiagram
    participant U as Guest
    participant R as Reservation service
    participant DB as Inventory DB shard
    participant P as Payment orchestrator
    participant X as PSP
    participant K as Event log
    U->>R: POST reservations with offer and Idempotency-Key
    R->>R: verify offer signature, claim idempotency key
    R->>DB: txn: held += 1 on 3 nights if invariant holds, insert HELD reservation
    DB-->>R: 3 of 3 rows updated, committed
    R->>P: authorize total, key = rsv_88 auth
    P->>X: create payment, idempotency key rsv_88 auth
    X-->>P: authorized
    P-->>R: authorized
    R->>DB: txn: held -= 1, reserved += 1 on 3 nights, status CONFIRMED, outbox row
    R-->>U: 201 CONFIRMED
    DB-->>K: ReservationConfirmed via outbox
    K-->>U: confirmation email
    Note over P,X: capture now for prepaid, later for flexible rates
```

## 6. Deep dives

### 6.1 Modelling multi-night inventory

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Physical room assignment at booking | each room has a calendar; booking picks room 412 for 3 nights | guest can pick a specific room | fragmentation: 3 free nights spread over 3 rooms can't host one stay; assignment is the hotel's job | small inns, specific-room products |
| **Counters per (room type, night)** | `reserved` per night; a stay decrements a vector of nights | matches how hotels sell; one row per night; invariant is a `CHECK` | room assignment deferred to the PMS (can fail rarely, handled by upgrades) | **hotels** |
| Date ranges + exclusion constraint | one row per stay; DB forbids overlapping ranges per unit | perfect for count = 1; no per-night rows | only for single units | **vacation rentals** |
| Inventory event ledger | append `+1/−1` events; availability = fold | full audit trail | invariant checks need a fold under concurrency | as an audit log beside counters |

**Choice: counters per night for hotels, exclusion constraints for single units, events in the outbox
for audit.** Note what the counter model implies: a 3-night stay is three independent resources that
must all be acquired atomically; a hotel with 1 room left on the 21st and 5 on the 20th and 22nd cannot
sell a 20th–23rd stay. That is also why search must evaluate the minimum over the nights of the stay.

### 6.2 Concurrency and overbooking: one transaction, one invariant

**The bug to name first.** "SELECT availability for the nights; if enough, INSERT a reservation" is
write skew via phantom: two guests both read "1 left", both insert, both commit. It is the
"double booking" row of the [`anomalies.hpp`](../databases/anomalies.hpp) table, red under READ COMMITTED,
MySQL REPEATABLE READ and snapshot isolation alike.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| SERIALIZABLE (SSI) + retries | keep the read-then-insert code, let the DB abort conflicts | code stays naive | aborts and retries under contention; every caller must retry `40001` | mixed complex logic |
| `SELECT ... FOR UPDATE` on the night rows, then update | lock N rows, check in app, write | explicit | 2 round trips holding locks; under PostgreSQL REPEATABLE READ locking alone is not enough (section 5 of [`databases`](../databases/)) | complex per-night rules |
| **Conditional `UPDATE` + `CHECK` constraint** | one statement increments all N nights only where the invariant holds; row count must equal N | atomic, READ COMMITTED is enough, locks held for one statement | logic must fit a predicate | **the default** |
| Optimistic version per row | read versions, write with `version = ?` | no locks during think time | retries on hot nights (New Year's Eve) | low contention |

**The booking transaction:**

```sql
BEGIN;
UPDATE room_inventory
   SET held = held + :rooms, version = version + 1
 WHERE property_id = :p AND room_type_id = :rt
   AND night >= :checkin AND night < :checkout
   AND NOT stop_sell
   AND reserved + held + :rooms <= total + overbook_limit;
-- rows_updated must equal (checkout - checkin); otherwise ROLLBACK -> 409 NO_AVAILABILITY
INSERT INTO reservations (..., status, hold_expires) VALUES (..., 'HELD', now() + interval '15 minutes');
COMMIT;
```

Why it is correct: each row's predicate is evaluated under that row's lock against the latest committed
value (the "one atomic statement" fix from [`databases`](../databases/) section 10), and the `CHECK`
constraint is a second, independent guard: even a buggy code path that forgets the predicate cannot
commit an oversell. Two multi-night bookings over overlapping nights normally scan the same primary-key
index in ascending date order, so they lock in the same order and queue instead of deadlocking; the
order is a property of the plan, not a guarantee (a bitmap or parallel scan locks in another order), so
still treat a deadlock error (`40P01` in PostgreSQL) as retryable with the same idempotency key. Contention is
negligible: 116 bookings/s spread over 10M room types; even New Year's Eve in one city is a few
bookings/s per hot row.

**Overbooking is policy, oversell is a bug.** `overbook_limit` comes from the hotel. How would a
revenue manager set it? Model a 100-room type where each booking shows up independently with
probability $p = 0.95$, a stay earns $R = 200$ only if the guest shows, and walking a guest
(relocation + compensation) costs $W = 1{,}000$. With $b$ bookings already accepted, let $q_b$ be
the chance that the house is full without the new guest, that is, that at least 100 of those $b$
guests show up. If the new guest comes (chance $p$), you earn $R$ when a room is free and lose $W$
when none is. Accept while this is positive on average:

```math
p\big[(1 - q_b) R - q_b W\big] > 0 \iff q_b (R + W) < R \iff q_b < \frac{R}{R + W} = \frac{200}{1{,}200} = \frac{1}{6}
```

$q_{100} = 0.95^{100} = 0.006$, because all 100 must come.
$q_{101} = 101 \times 0.05 \times 0.95^{100} + 0.95^{101} = 0.036$, because at most one may stay
away. In the same way $q_{102} = 0.110$ and $q_{103} = 0.237$. So the 101st, 102nd and 103rd
bookings each pass the test, the 104th fails: **limit = 103 (3% overbooking)**. Expected profit
rises from 19,000 to 19,397 per night (+2.1%) at a cost of 0.144 expected walks per night. With
$W = 400$ the threshold is 1/3 and the limit becomes 104. The model assumes that guests decide
independently: a group or bad weather makes many of them come or stay away together, a full house is
then more likely, and the safe limit is lower. The system's job is to enforce whatever limit the
hotel sets *exactly*, publish `reserved` vs `total` to the hotel, and support the walk process
(status `WALKED`, relocation booking) when the bet loses.

### 6.3 Availability search at 35k queries/s

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Query the inventory DB | SQL per search | always fresh | ~1B cell reads/s at peak; would melt the booking path | never |
| Cache full search responses | key = (dest, dates, guests, filters) | trivial | date x guest x filter combinations make hit ratios low; staleness unbounded without invalidation | popular head queries only |
| Search engine documents per property with nested per-night availability | Elasticsearch-style index updated per booking | flexible filters, geo, text | each booking re-indexes a large nested doc; per-night math in queries is awkward | text/geo-heavy discovery |
| **In-memory availability + rate matrix per region, fed by CDC** | arrays of counts per (room type, night); stream of changes applies deltas | 7.3 GB for the planet; a search evaluates 30k cells in microseconds; freshness = stream lag | one more derived system to build and run | **the target** |

**Choice: in-memory matrix per region**, replicated across many stateless search nodes, with geo
candidate retrieval from a geo index ([`search_geo`](../search_geo/) geohash cover) and ranking on top.
Freshness: inventory changes (~1,000/s) flow DB → outbox/CDC → Kafka → every search node in ~1–5 s.
A search for 3 nights computes, per room type, the minimum over the stay's nights of
$\text{total} + \text{limit} - \text{reserved} - \text{held}$; 2,000 properties x 5 types x 3 nights = 30,000 array reads ≈ well
under a millisecond. Cold start: a node loads a snapshot (7.3 GB at ~1 GB/s ≈ 7 s) and replays the log
from the snapshot's offset.

**Staleness is measured, not hoped away.** The bridge is the live re-check at offer time and the
conditional `UPDATE` at booking. The SLI is **"sold out at re-check" rate**: offers shown as available
by search but unavailable live; keep it below ~1%. When it spikes, stream lag is the first suspect
(the same lesson as replication lag in [`replication`](../replication/)). Prices are cached the same way
and frozen by the signed offer, so a price change between search and booking is explicit, not a surprise
at payment.

### 6.4 Payments and idempotency across a non-transactional PSP

**Problem.** The reservation lives in your DB, the money at the PSP. A timeout after "authorize" leaves
you not knowing whether the card was charged; a client retry can double everything.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| 2PC across DB and PSP | prepare both, commit both | atomic in theory | PSPs don't participate in 2PC; blocking ([`two_pc.hpp`](../consensus/two_pc.hpp)) | never |
| Charge first, then reserve | capture, then decrement inventory | simple | sold out after charging → refunds, fees, angry guests | never |
| **Hold → authorize → confirm → capture (saga)** | inventory held first, payment authorized with an idempotency key, then confirm in one DB txn; capture per rate plan; compensations release holds and void authorizations | no money for unavailable rooms; every step retryable | more states; needs a sweeper and reconciliation | **the target** |

**Choice: an orchestrated saga** exactly as [`architecture/saga.hpp`](../architecture/saga.hpp) builds it:
compensatable steps first (hold inventory), the pivot (authorization), then retriable steps (confirm,
capture, notify). The rules that make it correct:

- **Every external call carries a deterministic idempotency key** (`rsv_88:auth`, `rsv_88:capture:1`),
  stored in `payments` with a unique index *before* the call. A retry after a timeout reuses the key, so
  the PSP returns the original result instead of charging again: the [`idempotency.hpp`](../api_design/idempotency.hpp)
  pattern, on the client side of someone else's API.
- **Unknown outcome is a state.** On timeout, the payment row stays `UNKNOWN`; a resolver queries the PSP
  by idempotency key or waits for the webhook. Never create a new key for the same intent.
- **Holds expire** (15 min, covering 3-D Secure challenges). A sweeper moves expired `HELD` reservations
  to `EXPIRED` and returns `held` to inventory with a conditional update; an authorization that arrives
  after expiry is voided.
- **Capture follows the rate plan:** prepaid non-refundable captures immediately; flexible rates authorize
  or store a guarantee and capture near the stay (authorizations expire after days, so long-lead bookings
  re-authorize); pay-at-property only verifies the card.
- **Reconciliation daily:** join `payments` with the PSP's settlement report; every capture maps to one
  confirmed reservation and vice versa. Anything else is an incident.

### 6.5 Inventory you do not fully own: channel sync

The hotel sells the same 40 rooms on its own site, on you, and on other agencies. Each channel
decrements its own copy.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Allotments per channel | hotel gives each channel a fixed number of rooms | no cross-channel race | unsold allotment on one channel while another is sold out | small hotels, contracts |
| Shared pool, pushed updates | channel manager pushes availability changes to all channels (seconds to minutes) | maximizes sell-through | sync lag can oversell the last room across channels | **most hotels**, with a buffer |
| Book-through to the hotel's reservation system | at booking, call the hotel's CRS synchronously to confirm | single source of truth | latency and availability depend on the hotel's system | large chains with direct connectivity |

**Choice: book-through for directly connected chains, shared pool with pushed updates elsewhere**, and
treat the hotel's small overbooking buffer as the shock absorber for sync lag. Your outbox feeds a
channel-sync consumer that pushes changes in industry message formats (OpenTravel-style availability
and reservation notifications); conflicts discovered later are handled as walks or rebookings, which is
why `WALKED` is a first-class status.

## 7. Scaling and evolution

| Growth | What breaks | Fix |
|---|---|---|
| 10x search | search fleet CPU | more stateless search nodes; cache head queries; precompute "from price" per property and date bucket |
| 10x properties (vacation rentals) | matrix 73 GB; rate cache | partition by region; per-node memory budgets; unit variant uses exclusion constraints |
| 10x bookings | still ~10k row updates/s: shard count | more property shards (resharding with [`resharding.hpp`](../partitioning/resharding.hpp) patterns) |
| Multi-region | latency, RPO, split brain | home each property's shard in one region (single writer); synchronous consensus replication across 3 nearby regions/zones; search and offers served from every region |

**Why consensus here.** An async replica promoted after a primary failure loses the bookings in the lag
window, and the guest arrives holding a confirmation for a reservation that no longer exists. A primary
that keeps accepting writes during a partition while a replica is promoted produces two primaries and
oversells. A Raft/Paxos-replicated store (Spanner, CockroachDB, or MySQL/PostgreSQL with a
consensus-managed failover and fencing) gives RPO 0 and one leader per shard
([`consensus`](../consensus/) sections 5–10, fencing in [`lock.hpp`](../consensus/lock.hpp)). The cost is the
RTT to the nearest majority per commit, tens of milliseconds across regions
([`quorum_latency.hpp`](../consensus/quorum_latency.hpp)), which a ~100/s, human-paced booking path absorbs easily.

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Inventory shard leader fails | consensus election | new leader within seconds; fenced old leader; clients retry with the same idempotency key | a few seconds of booking errors for that shard's properties |
| PSP timeout | call timeout | payment row `UNKNOWN`; resolve by key/webhook; hold kept until resolved | "processing" for seconds to minutes |
| PSP outage | error rate, breaker open | pay-at-property and saved guarantees continue; prepaid offers paused or switched to a second PSP | fewer payment options |
| Search stream lag | lag metric, re-check failure rate | serve with `availability_as_of`; tighten re-check | more "sold out at re-check" |
| Sweeper stops | expired-hold backlog | holds block inventory until it resumes; alert; invariant still safe | rooms look unavailable |
| Duplicate webhook | event id seen | idempotent receiver | none |
| Hotel lowers total below reserved | `CHECK` rejects, `409 BELOW_RESERVED` | hotel must stop-sell instead; walk workflow if physically necessary | none silently |
| Region outage | health, quorum loss in one region | shards with majority elsewhere keep booking; search from other regions | latency, not data loss |

## 9. Security, privacy and abuse

- **PII and payments:** guest names, emails, phone numbers and stay dates are sensitive; encrypt at rest,
  restrict access by role and purpose, retain per regulation (GDPR erasure must keep financial records
  required by law). Card data never touches your servers: tokenize with the PSP to stay out of most PCI
  DSS scope.
- **Inventory abuse:** bots creating holds to block availability or scrape prices; holds require an
  authenticated user and a payment method on file, are capped per user, and expire quickly; search is
  rate-limited per client.
- **Fraud:** stolen cards (3-D Secure, risk scoring), fake listings (verification for hosts), chargebacks
  after stays (keep evidence: confirmation, check-in).
- **Hotel side:** per-property authorization for inventory and rate changes; audit every change; signed
  channel-manager integrations.

## 10. Observability and SLOs

| SLI | SLO | Why |
|---|---|---|
| Invariant violations (reserved + held > total + limit) | 0; the `CHECK` makes it structural, an audit query verifies | the core promise |
| Booking success latency | p99 < 2 s excluding PSP | conversion |
| Sold out at re-check rate | < 1% of offer checks | measures search staleness |
| Search p99 | < 300 ms | conversion |
| Payment reconciliation mismatches | 0 unexplained per day | money |
| Stuck sagas (reservations `HELD`/`UNKNOWN` > 30 min) | 0 | orphaned holds and charges |
| Event-log lag to search | p99 < 10 s | freshness budget |

Dashboards per region and per large chain; burn-rate alerts (error rate ÷ allowed error rate,
[`slo.hpp`](../observability/slo.hpp)) on booking latency and error rate; a daily report of walks and
overbooking outcomes for hotels.

## 11. Cost

Assumed prices (approximate): 8-vCPU VM \$0.35/h ≈ \$255/month; DB node \$0.70/h ≈ \$510/month; CDN egress
\$0.01/GB at very high volume; card processing fee 2.9% (assumption; real rates vary by region and method).

| Component | Arithmetic | ≈ \$/month |
|---|---|---|
| Search fleet | 35k/s x ~5 ms CPU = 175 cores; at 50% → 350 cores = 44 x \$255 | 11,200 |
| Inventory DB | 8 shards x 3 replicas = 24 x \$510 | 12,200 |
| Reservation, offer, payment services | 20 x \$255 | 5,100 |
| Event log and stream consumers | | 3,000 |
| Rate cache and misc | | 3,000 |
| Property images (CDN) | 1 billion searches x 10 new thumbnails x 15 KB = 150 TB/day = 4.5 PB/month x \$0.01/GB | 45,000 |
| **Infrastructure total** | | **≈ 80,000** |

Images, not databases, dominate the infrastructure bill: the lever is thumbnail size (modern formats,
~10 KB), long client cache lifetimes and lazy loading. And the infrastructure bill is noise next to payment
fees: 1M prepaid charges/day x \$400 average x 2.9% = **\$11.6M per day**. A 0.1 percentage-point
improvement in blended fee rate (local acquiring, cheaper payment methods, fewer failed retries) saves
1M x \$400 x 0.001 = \$400k per day, five times the monthly infrastructure total. That is where a
principal looks first.

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | Search, book, cancel; "no double booking" | Per-night inventory, holds, rate plans, overbooking as a requirement | Separates policy (overbooking limit, from revenue management) from mechanism (exact enforcement); asks who owns inventory across channels |
| Data & storage | Rooms and bookings tables | Counters per (room type, night), conditional `UPDATE`, `CHECK`, exclusion constraints for units | Invariant enforced by the database itself; consensus replication for RPO 0; audit ledger |
| Scaling | Cache search results | In-memory availability matrix via CDC; re-check bridge | Two consistency regimes with an SLI for the gap ("sold out at re-check"); region-homed single writers |
| Failure handling | Retries | Saga with idempotency keys, sweeper, webhooks | Unknown-outcome states, reconciliation as an SLO, walk workflows when the bet loses |
| Cost / operability | Server counts | Search fleet and DB sizing | Payment fees and images dominate; fee-rate levers with \$ math |
| Evolution | More hotels | Vacation rentals, modifications | Channel connectivity strategy (book-through vs pushed pool); inventory as a shared platform across products |

Principal-only insights:

- **Overbooking is a bet the hotel chooses; oversell is a bug you cause.** The newsvendor math gives the
  limit (103 rooms for 100 here); your job is to make the limit exact under any concurrency, and to make
  losing the bet operable (walk process, compensation, reporting).
- **Two systems with different physics.** Search at 35k/s on a derived copy, booking at ~100/s on the
  truth; the re-check is the contract between them, and its failure rate is the SLI that tells you when
  the copy drifted.
- **Put the invariant where no code path can skip it.** A `CHECK` constraint or exclusion constraint
  survives the next engineer's shortcut; application checks don't.
- **The source of truth may be outside your company.** Channel managers and hotel systems mean
  reconciliation and conflict handling are permanent features, not edge cases; design statuses like
  `WALKED` and `UNKNOWN` from day one.
- **Money dwarfs machines.** The highest-leverage engineering in this product is payment routing and
  retry correctness, not shaving search servers.
- **Holds are inventory you are not selling.** By Little's law (number present = arrivals per hour x
  hours each one stays), abandoned holds lock (attempt rate x abandonment x hold time) rooms: a
  hotel getting 10 booking attempts/hour on New Year's Eve with 30% abandoned at a 15-minute expiry
  has 10 x 0.3 x 0.25 h = 0.75 rooms invisibly blocked at any moment, over a third of the inventory
  when 2 rooms are left. Release holds on explicit abandon signals (3-D Secure failure, closed
  checkout), shorten them as payment completes faster, and watch "held" on hot nights as closely as
  "reserved".

## 13. Common mistakes and red flags

- "Check availability, then insert a booking" without discussing isolation (write skew).
- One row per hotel with a single "rooms available" number, ignoring nights.
- Querying the inventory database on every search, or caching search results with no re-check.
- Charging the card before securing inventory; no idempotency key on PSP calls; a new key on retry.
- Treating overbooking as a bug to eliminate, or letting races overbook beyond the policy.
- Async replication with automatic failover for the booking store (lost confirmations, split brain).
- Ignoring the hotel's other channels.

## 14. Follow-up questions

1. A guest changes checkout from the 23rd to the 24th. How do you make it atomic?
   <details><summary>Answer</summary>

   One transaction on the property's shard: conditionally increment the new night (the 23rd) with the
   invariant predicate, and update the reservation with `If-Match` on its version. If the new night is
   unavailable, roll back and the original booking is untouched. Shortening a stay decrements released
   nights in the same transaction. Price difference goes through the payment saga with a new
   idempotency key for the adjustment.

   </details>

2. Only 2 of 3 requested nights are available. What does the system do?
   <details><summary>Answer</summary>

   The conditional `UPDATE` touches 2 rows instead of 3, so the transaction rolls back and returns
   `409` with the unavailable night. Search should have filtered the property using the minimum over
   the nights; the product can suggest alternatives (another room type for that night, shorter stay),
   but never a partial booking silently.

   </details>

3. Why not use SERIALIZABLE and keep the simple read-then-insert code?
   <details><summary>Answer</summary>

   It is correct (SSI aborts the write skew), and acceptable at ~100 bookings/s if every caller retries
   serialization failures. The conditional `UPDATE` is preferred because it needs no retries for the
   common race, works at READ COMMITTED, holds locks for one statement, and the `CHECK` constraint keeps
   the invariant even if someone later lowers the isolation level.

   </details>

4. The PSP webhook "payment succeeded" arrives before your authorize call returns. Problem?
   <details><summary>Answer</summary>

   Not if both paths are idempotent state transitions keyed by the PSP reference and your idempotency
   key: whichever arrives first moves the payment row from `PENDING` to `AUTHORIZED`; the second finds it
   already there and does nothing. Never assume ordering between a synchronous response and a webhook.

   </details>

5. How long should a hold last, and what happens to inventory during 3-D Secure?
   <details><summary>Answer</summary>

   Long enough for the payment step's p99 including a 3-D Secure challenge (a few minutes), with slack:
   ~15 minutes. During that time the nights count in `held`, so search and other bookers see them as taken.
   The sweeper releases expired holds with a conditional update, and a late authorization is voided.

   </details>

6. A hotel wants to reduce total rooms for a night below what is already reserved. Allowed?
   <details><summary>Answer</summary>

   The `CHECK (reserved + held <= total + overbook_limit)` rejects it; the API returns `409
   BELOW_RESERVED`. The hotel can stop-sell (no new bookings) and, if rooms are physically unavailable
   (renovation, flood), trigger a walk/relocation workflow for affected reservations explicitly.

   </details>

7. How do you handle Airbnb-style single listings?
   <details><summary>Answer</summary>

   Use one row per stay with a date range, a status, and a partial exclusion constraint
   `EXCLUDE USING gist (unit_id WITH =, stay WITH &&) WHERE (status IN ('HELD','CONFIRMED'))`: the
   database rejects any overlapping live stay for the unit regardless of isolation level, while
   cancelled and expired rows are ignored. Holds are `HELD` rows with `hold_expires`; because the
   predicate cannot use `now()`, an expired hold keeps blocking until the sweeper (or the next
   booking transaction, which expires stale conflicting holds before inserting) marks it `EXPIRED`.

   </details>

8. Search said "3 rooms left", booking says sold out. Users complain. What do you check?
   <details><summary>Answer</summary>

   The "sold out at re-check" rate by region and property: if it rose, check stream lag from the
   inventory DB to search nodes, nodes that stopped consuming, or a channel manager pushing large
   availability changes. Fixes: alert on lag, drop stale nodes from rotation, show `availability_as_of`,
   and down-rank properties with very low remaining inventory in search.

   </details>

9. How would you choose the overbooking limit for a property?
   <details><summary>Answer</summary>

   From the show-up probability (history by season, lead time, rate plan), revenue per room and the
   cost of walking a guest. Accept the next booking while the chance that the house is already full
   is below $R/(R+W)$; with $p = 0.95$, 100 rooms, $R = 200$, $W = 1{,}000$ the limit is 103. That
   is the hotel's revenue management decision; the platform exposes it as `overbook_limit` per night
   and enforces it exactly.

   </details>

10. Your inventory store fails over to another region. What can go wrong and how do you prevent it?
    <details><summary>Answer</summary>

    With async replication: lost acknowledged bookings and two primaries both accepting writes, i.e.
    oversell. Prevent it with consensus replication (commit only when a majority has the write, one leader
    per term) and fencing of the old leader, so failover is a leader election with RPO 0. Clients retry
    with the same idempotency keys, so in-flight requests resolve without duplicates.

    </details>

11. How do you guarantee the guest is never charged twice?
    <details><summary>Answer</summary>

    Client → you: the reservation `Idempotency-Key`. You → PSP: deterministic keys per intent
    (`rsv_88:auth`) recorded before the call and reused on retry. Unknown outcomes resolved by querying the
    PSP, never by a new attempt. Unique indexes on PSP references. Daily reconciliation against settlement
    files catches anything left.

    </details>

### Variants to practice

1. **Revenue management switches to dynamic pricing: a model reprices rate cells continuously, and the price a guest saw in search must be honoured at booking.**

   <details><summary>What changes</summary>

   Rates were a slow-moving 44 GB cache next to inventory; if the model reprices 10% of the ~11
   billion rate cells (10M room types × 3 rate plans × 365 nights) every hour, that is ~300k
   updates/s, 300x the ~1,000 inventory updates/s the outbox and CDC path was sized for. The
   decision that flips is where prices live: a price has no invariant to protect, so move rates out
   of the transactional shard into a versioned, append-only rate store with its own stream to the
   search matrix, and keep the inventory DB for the `CHECK`-guarded counters only
   ([`stream_processing`](../stream_processing/)). Search results carry a rate version, and the
   signed offer pins that version for its 15 minutes, so honouring the displayed price is a lookup,
   not a race. Add "price changed at re-check" beside "sold out at re-check" as an SLI, because
   rate-stream lag now shows up as broken price promises rather than stale availability.

   </details>

2. **A tour operator books packages: 30 rooms across three hotels plus flights, all or nothing.**

   <details><summary>What changes</summary>

   Partitioning by property made every booking a single-shard transaction; a package spans three
   property shards and an airline inventory that, like the PSP, will not join your transaction. The
   decision that flips is the unit of atomicity: the package becomes an orchestrated saga
   ([`architecture`](../architecture/) sagas) whose compensatable steps are the three `held` updates
   (each still one conditional `UPDATE` per shard) and the flight hold, whose pivot is payment, and
   whose retriable steps are confirmations. Order the holds scarcest first so a failure compensates
   as little as possible, and set the hold TTL by the slowest participant (an airline's ticketing
   time limit, not 15 minutes). Thirty rooms on one night can exceed a hotel's availability or eat
   its whole overbooking buffer, so groups draw from hotel-defined group allotments rather than the
   public pool.

   </details>

3. **Most large chains require book-through: 70% of bookings must be confirmed synchronously by the chain's reservation system, whose p99 is 3 s and availability 99.5%.**

   <details><summary>What changes</summary>

   Your inventory DB stops being the source of truth for those properties and becomes a cache of
   someone else's, and a dependency at 99.5% caps a synchronous booking path at 0.9999 x 0.995 =
   99.49%, far below the 99.99% target. The decision that flips is the booking contract: accept the
   booking as `PENDING_HOTEL_CONFIRMATION` with a hold in your copy, confirm asynchronously within
   minutes, and compensate (release, void the authorization, rebook) if the chain declines. Most
   chain systems offer no idempotency keys, so send your reservation id as their reference and treat
   a timeout as `UNKNOWN`, resolved by querying that reference before any retry, exactly the no-key
   PSP case of the [`payment system`](17-payment-system.md). Put a circuit breaker per chain, a
   small owned allotment as fallback while the breaker is open, and reconcile your copy against the
   chain daily ([`reliability`](../reliability/)).

   </details>

4. **Guests in Asia booking a Paris hotel must get a confirmed booking in p99 < 300 ms, with no single home region for any property.**

   <details><summary>What changes</summary>

   Section 7 homes each property's shard in one region with a consensus quorum nearby; a booking
   from Asia then pays a round trip to Europe plus a majority commit, roughly 200–250 ms before any
   other work, and a quorum spanning Asia and Europe costs at least that on every commit. The
   decision that flips is the invariant's location: split each (room type, night)'s sellable count
   into **regional escrow slices** whose sum never exceeds `total + overbook_limit` (O'Neil's escrow
   method; the per-partition credit slice of the [`stock exchange`](23-stock-exchange.md) is the
   same idea), so a booking commits against its region's slice locally. The cost is sell-through: a
   region whose slice is empty must borrow from another through a slower cross-region transfer, so
   the slicing policy follows each property's demand by region, and the last few rooms of a night
   can sit in one shared slice that accepts the slower cross-region commit
   ([`consensus`](../consensus/), [`databases`](../databases/)).

   </details>

## 15. Real-world references

- **Airbnb Engineering, "Avoiding Double Payments in a Distributed Payments System"** (2019): Orpheus, an
  idempotency library that splits each request into pre-RPC, RPC and post-RPC phases with idempotency keys
  and database transactions, the client-side discipline of section 6.4.
- **Stripe, "Designing robust and predictable APIs with idempotency"** (Stripe blog, 2017) and **Brandur
  Leach, "Implementing Stripe-like Idempotency Keys in Postgres"** (2017): keys, recovery points and
  atomic phases, implemented in [`api_design/idempotency.hpp`](../api_design/idempotency.hpp).
- **PostgreSQL documentation: exclusion constraints (9.0) and range types (9.2)**, with `btree_gist` for
  equality on scalar columns: the single-unit booking model of section 4.
- **Kleppmann, *Designing Data-Intensive Applications*** (O'Reilly, 2017), chapter 7: write skew and
  phantoms with a meeting-room booking example, the anomaly in section 6.2.
- **Garcia-Molina and Salem, "Sagas"** (SIGMOD 1987): long-lived transactions as sequences with
  compensations, the structure of the booking-and-payment flow.
- **Talluri and van Ryzin, *The Theory and Practice of Revenue Management*** (Kluwer, 2004): overbooking
  models and the expected-value rule used in section 6.2.
- **Corbett et al., "Spanner: Google's Globally-Distributed Database"** (OSDI 2012): consensus-replicated
  shards with externally consistent transactions, one way to get RPO 0 for bookings.
- **Haldar et al., "Applying Deep Learning to Airbnb Search"** (KDD 2019): how the ranking layer that sits
  on top of availability filtering evolved.
- **OpenTravel Alliance message specifications** (hotel availability and reservation notification
  messages): the industry formats channel managers use to push availability between hotels and channels.
- Related designs: [`14-ticket-booking.md`](14-ticket-booking.md) (flash-sale contention, waiting rooms,
  seat holds), [`17-payment-system.md`](17-payment-system.md) (ledger and PSP integration),
  [`13-proximity-service.md`](13-proximity-service.md) (geo candidate retrieval).
