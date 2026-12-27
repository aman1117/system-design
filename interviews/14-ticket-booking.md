# Design Ticketmaster: booking with flash sales

> **Asked at:** Ticketmaster/Live Nation, StubHub, SeatGeek, Amazon, Microsoft, Google, Meta, Shopify, Stripe · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`databases`](../databases/) (write skew, conditional updates, `FOR UPDATE`, `SKIP LOCKED`), [`reliability`](../reliability/) (admission control, load shedding, rate limits), [`caching`](../caching/) (CDN, stampedes, hot keys), [`partitioning`](../partitioning/) (hot rows), [`api_design`](../api_design/) (idempotency), [`architecture`](../architecture/) (sagas, holds, cells), [`estimation`](../estimation/) (Little's law)
> **Prerequisite reading:** sections 5 and 10 of [`databases`](../databases/) with [`anomalies.hpp`](../databases/anomalies.hpp) and [`contention.hpp`](../databases/contention.hpp), section 6 of [`reliability`](../reliability/) (overload), [`api_design/idempotency.hpp`](../api_design/idempotency.hpp), [`architecture/saga.hpp`](../architecture/saga.hpp)

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

This problem is about one moment: 2 million people press "buy" for 50,000 seats at 10:00:00. Storage
is trivial and steady-state traffic is boring. The interviewer wants to see you protect a small,
correct core (the seat inventory) from an enormous, partly hostile crowd, decide who gets in and in
what order, and guarantee that no seat is ever sold twice. Multi-night inventory, overbooking and
availability search are the subject of the sibling problem
[`26-hotel-reservation.md`](26-hotel-reservation.md); here everything is about the flash sale.

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants to see |
|---|---|---|
| 0–5 | Clarify: reserved seats vs general admission, onsale size, fairness, hold time, bots | You find the flash sale is the problem |
| 5–10 | Estimates with and without a waiting room | Demand is 100x supply (2M people for 20,000 orders); the DB needs hundreds of writes/s, the edge hundreds of thousands of requests/s |
| 10–14 | APIs: queue, admission, seat map, hold, order | Signed tokens, idempotent holds and orders |
| 14–18 | Data model: seats, holds, orders, per-event partition | One atomic statement per hold |
| 18–26 | High-level design + the critical path | Edge-enforced admission, small origin |
| 26–42 | Deep dives: waiting room, seat holds with TTL, hot inventory rows, hold-to-payment race | Options tables and numbers |
| 42–55 | Failures, security (bots), cost, level-up | Fairness, isolation of a mega onsale, cost at the edge |
| 55–60 | Follow-ups | |

## 1. Clarify the problem

- **Reserved seating or general admission (GA)?** Both: stadium shows have numbered seats (pick a
  seat or "best available"); festivals sell GA quantities. They stress different things (seat rows
  vs one counter).
- **How big is the worst onsale?** One stadium show: 50,000 seats, ~2 million people arriving within
  minutes, plus bots. Many popular onsales run at once on a busy morning.
- **Fairness?** A queue position the user can see; arrival before the onsale time must not reward
  whoever refreshes fastest. Per-account ticket limits (e.g. 6).
- **Hold semantics?** Selected seats are held for the user for a fixed time (5–10 min) while they pay;
  unpaid holds return to inventory.
- **Payment?** Via a payment service provider (PSP); the payment system internals are out of scope
  ([`17-payment-system.md`](17-payment-system.md)).

**Functional:** browse events; join the queue for an onsale; when admitted, view the seat map and hold
seats (specific or best available) or a GA quantity; pay within the hold; receive tickets; release
holds on expiry or cancel.

**Non-functional**

| Property | Target | Why |
|---|---|---|
| No double sale | 0 seats sold twice, ever (audited) | The core invariant |
| No oversell of GA | sold ≤ capacity | Safety and legal capacity limits |
| Hold latency for admitted users | p99 < 500 ms (99 of 100 are faster) | They are racing others for seats |
| Waiting room availability | 99.99% during an onsale; it is the front door | If it fails, the crowd hits the origin |
| Fairness | admission in queue order; randomized among those who arrived before the onsale time | Trust, regulation, PR |
| Throughput | sell out 50k seats in ~15 min without errors | Business expectation |
| Isolation | one mega onsale cannot degrade other events | Blast radius |

**Out of scope:** resale marketplace, dynamic pricing algorithms, venue mapping tools, the PSP.

## 2. Back-of-the-envelope estimates

Assumptions: 50,000 seats; 2.5 tickets per order → **20,000 orders**; 2,000,000 humans arrive in the
first few minutes; bots multiply request volume (assume 3x humans' request rate); 80% of admitted
users complete a purchase; a purchase flow (seat map → hold → pay) takes **W = 180 s** on average.

**Without a waiting room.** 2M users refreshing a dynamic page every 5 s:

```math
\frac{2{,}000{,}000}{5\text{ s}} = 400{,}000\text{ req/s} \times 4 \text{ (humans + 3x bots)} = 1.6\text{M req/s at the origin}
```

Each request reads seat availability and many try to hold the same "best" seats. Contention aside, no
inventory database survives a million dynamic requests per second, and autoscaling cannot react in
the seconds between 09:59:59 and 10:00:05. **Demand is 2M / 20k orders = 100x the number of
orders**: 99% of these users will not get tickets whatever you build.

**With a waiting room.** Choose how many concurrent shoppers the purchase path can serve comfortably,
say $L = 5{,}000$. Each place is free again after 180 s, so 5,000/180 places open up every second.
That is Little's law, and it gives the admission rate:

```math
\lambda = \frac{L}{W} = \frac{5{,}000}{180\text{ s}} = 28\text{ admits/s}
```

At 80% conversion you need 20,000 / 0.8 = 25,000 admits: 25,000 / 28 = **893 s ≈ 15 min** to sell
out. Behind that gate:

| Path | Arithmetic | Rate |
|---|---|---|
| Hold attempts | 28 admits/s x ~3 attempts (conflicts on popular seats) | **~85/s** |
| Seat-map reads | 5,000 shoppers / refresh every 5 s | 1,000/s, served from cache |
| Seats changing state | 28 x 0.8 x 2.5 tickets | ~56 seats/s sold |
| Queue status polls | 2M waiting / every 15 s | **133k/s** at the edge |
| First page load | 2M x 500 KB = 1 TB in ~5 min: 1 TB / 300 s = 3.3 GB/s | **27 Gb/s**, CDN only |

**Seat map size:** 50,000 seats x 1 bit (available or not) = 50,000 bits = **6.25 KB** per event; the
whole availability picture fits in one cache value and one HTTP response.

**Storage (platform-wide, per year):** 200k events x 5,000 average seats = 1B seat rows x ~100 B =
**100 GB**; 200M tickets x 1 KB of order/ticket data = 200 GB. One event's seats: 50,000 x 100 B = 5 MB.

**So what.** (1) The database needs **~85 writes/s** for the hottest onsale on Earth, provided it is
shielded; the hard engineering is at the edge (133k status polls/s, 1.6M req/s of hostile load to
reject cheaply). (2) The admission rate is a **control knob** derived from the origin's capacity,
not from demand. (3) One event's inventory is 5 MB: it fits in one partition, so every multi-seat
hold is a single-shard transaction. (4) With demand at 100x supply, fairness and early "sold out"
messaging matter more than throughput.

## 3. API design

**Join the queue** (allowed from e.g. 30 minutes before the onsale):

```http
POST /v1/onsales/os_77/queue
Authorization: Bearer <user token>
201 {"queue_token": "eyJ...", "joined_before_open": true}
```

The `queue_token` is signed (HMAC, see [`api_design/webhooks.hpp`](../api_design/webhooks.hpp)) and
contains `{onsale, user_id, device_id, number, issued_at}`. A user who joins before the opening gets
a pseudorandom `number` in [0, 1) that is a pure function of who they are:
`number = HMAC-SHA256(onsale_secret, user_id)`, first 8 bytes / $2^{64}$ (the shuffle, done up front:
8 bytes are a whole number from 0 to $2^{64} - 1$, and a good hash makes each equally likely).
Because it is recomputed rather than drawn, re-joining from another tab or device returns the same
number with no lookup and nobody can redraw; because `onsale_secret` is server-only, nobody can
predict or grind it. Publish `SHA-256(onsale_secret)` before the onsale and reveal the secret after,
and anyone can audit their own draw: nobody can find a second secret with the same hash, so the
published hash fixes the draw in advance. Later arrivals get 1, 2, 3, ... in arrival order, so every
pre-open joiner sorts ahead of every late one. The number lives **in the token** and, for pre-open
joiners, is reproducible from the user id, so the queue service keeps almost no state.

**Queue status** (identical for everyone, so cacheable at the CDN for 2 s):

```http
GET /v1/onsales/os_77/queue/status
200 Cache-Control: public, max-age=2
{"serving": 0.0103, "preopen_count": 1950000, "admit_rate_per_s": 28, "shoppers_inside": 5000,
 "remaining_estimate": 20000, "state": "SELLING"}
```

The client computes its own position (`(number - serving) x preopen_count` for a pre-open draw,
because the draws are spread evenly and a share x of the early joiners drew less than x;
`number - serving` after) and wait (`position / admit_rate`). In the example, 0.0103 x 1.95M ≈
20,000 admitted so far (~12 minutes at 28/s). About $L$ = 5,000 of them are still shopping
(`shoppers_inside`), so (20,000 − 5,000) x 0.8 = 12,000 orders have completed, 30,000 seats are
sold, and 20,000 seats are unsold or held: the `remaining_estimate` above. 2M clients polling every
15 s cost the origin one request per CDN node per 2 s.

**Admission** (exchange a queue token whose number is ≤ `serving` for an access token):

```http
POST /v1/onsales/os_77/admission   {"queue_token": "eyJ..."}
200 {"access_token": "eyJ...", "expires_at": "2026-11-18T10:21:00Z"}   // 15 min, user+device bound
403 {"code": "NOT_YET_ADMITTED"}
```

Every purchase endpoint requires the access token, **verified at the edge** (signature + expiry, no
origin call), so un-admitted traffic never reaches the origin.

**Seat map:** `GET /v1/events/ev_9/seatmap` → `{"version": 88123, "bitmap": "base64...", "sections": [...]}`
(6.25 KB, cached 1 s; deltas pushed over SSE to admitted users).

**Hold seats** (idempotent; a timeout retry must not create a second hold):

```http
POST /v1/events/ev_9/holds
Idempotency-Key: 0d8c...
{"seats": ["A-12-7", "A-12-8"]}              // or {"section": "A", "quantity": 2, "best_available": true}
201 {"hold_id": "h_301", "seats": ["A-12-7", "A-12-8"], "expires_at": "...T10:14:00Z"}
409 {"code": "SEATS_UNAVAILABLE", "unavailable": ["A-12-8"], "seatmap_version": 88130}
429 {"code": "HOLD_LIMIT"}                     // one active hold per access token
```

**Order:** `POST /v1/orders` with `Idempotency-Key` and `{"hold_id": "h_301", "payment_method": "pm_1"}`
→ `201 {"order_id": "o_5", "status": "CONFIRMED", "tickets": [...]}`, `410 HOLD_EXPIRED`,
`402 PAYMENT_DECLINED` (hold stays until it expires so the user can retry another card).
`DELETE /v1/holds/h_301` releases early. Idempotency follows [`idempotency.hpp`](../api_design/idempotency.hpp):
same key + different body → 422; concurrent duplicate → 409; replay returns the stored response.

## 4. Data model and storage choice

A relational database with real transactions (PostgreSQL/MySQL, or a NewSQL store) because the
invariant is a multi-row, check-then-act decision. **Partition by `event_id`**: an event's whole
inventory (5 MB) lives in one shard, and a mega onsale gets a dedicated shard (its own cell).

```sql
CREATE TABLE seats (
  event_id       BIGINT,
  seat_id        TEXT,                -- 'A-12-7'
  section        TEXT, price_tier SMALLINT,
  status         TEXT NOT NULL,       -- AVAILABLE, HELD, SOLD
  hold_id        BIGINT,
  hold_expires   TIMESTAMPTZ,
  order_id       BIGINT,
  version        INT NOT NULL,
  PRIMARY KEY (event_id, seat_id));
CREATE INDEX seats_free ON seats (event_id, section, price_tier) WHERE status <> 'SOLD';

CREATE TABLE holds (
  hold_id BIGINT PRIMARY KEY, event_id BIGINT, user_id BIGINT, seat_ids TEXT[],
  status TEXT,                         -- ACTIVE, PAYING, CONVERTED, EXPIRED, RELEASED
  expires_at TIMESTAMPTZ, version INT);
CREATE UNIQUE INDEX one_active_hold ON holds (event_id, user_id) WHERE status IN ('ACTIVE','PAYING');

CREATE TABLE orders (
  order_id BIGINT PRIMARY KEY, user_id BIGINT, event_id BIGINT,
  hold_id BIGINT UNIQUE,               -- a hold converts at most once
  status TEXT, amount_cents INT, psp_payment_id TEXT, idempotency_key TEXT,
  UNIQUE (user_id, idempotency_key));

CREATE TABLE ga_tickets (               -- general admission: one row per sellable ticket
  event_id BIGINT, ticket_no INT, status TEXT, hold_id BIGINT, hold_expires TIMESTAMPTZ,
  PRIMARY KEY (event_id, ticket_no));
```

**Waiting room state** (Redis, per onsale, small): `os:{id}:next` (INCR for late arrivals),
`os:{id}:serving` (the serving value), `os:{id}:late` (hash user id → sequence number, only for the
~50k post-open arrivals, so a re-join returns the same number), and the pre-open count as a
HyperLogLog (`PFADD` per join: 16,384 registers of 6 bits = 12 KB, standard error
$1.04/\sqrt{16{,}384}$ = 0.8%, ample for a position estimate, and a re-join is not double-counted;
[`probabilistic`](../probabilistic/)). Pre-open numbers need no state at all: they are recomputed
from the HMAC. Total: a few MB.

**Seat-map cache:** `seatmap:{event}` = bitmap + version, rebuilt from the database's change stream
(CDC) every second; the database is never read for the map.

| Access pattern | Store | Key | Peak rate | Consistency |
|---|---|---|---|---|
| Queue status | CDN ← Redis | onsale | 133k/s (edge), ~1/s/POP origin | 2 s stale OK |
| Admission | queue service | signed token + serving value | 28/s | exact |
| Seat map | Redis/CDN | event | 1k/s | 1 s stale OK; the hold re-checks |
| Hold seats | seats | (event, seat) | ~85/s | serializable effect via one atomic UPDATE |
| GA hold | ga_tickets | (event, ticket_no) | ~85/s | `SKIP LOCKED` |
| Convert hold to order | holds, seats, orders | event shard | ~22/s | one transaction |
| Expire holds | seats, holds | `hold_expires` index | ~10/s | idempotent sweeper |
| My tickets | orders by user | user_id | low | replica OK |

## 5. High-level design

```mermaid
flowchart LR
    U["Fans and bots"] --> CDN["CDN and edge<br/>WAF, bot scoring,<br/>token verification"]
    CDN -->|"static pages, cached status"| ST["Static event pages"]
    CDN -->|"join, admission"| WR["Waiting room service"]
    WR --> RQ["Redis per onsale<br/>serving value, joins"]
    AC["Admission controller"] -->|"set admit rate"| WR
    CDN -->|"admitted only"| API["Booking API<br/>stateless"]
    API --> INV["Inventory service<br/>holds, conversions"]
    INV --> DB["Inventory DB<br/>shard per event or cell"]
    API --> SM["Seat-map cache<br/>6 KB bitmap per event"]
    DB -->|"CDC"| SM
    API --> ORD["Order service"]
    ORD --> PAY["Payment service<br/>idempotent, PSP"]
    ORD --> INV
    SW["Hold expiry sweeper"] --> DB
    DB -->|"outbox"| K["Event log"]
    K --> TIX["Ticket issuance, email"]
    INV -->|"latency, concurrency"| AC
```

1. **Edge:** serves everything static, caches the queue status, scores bots, and verifies access
   tokens so that only admitted users reach the origin. This is where 99% of requests end.
2. **Waiting room:** issues signed queue tokens (HMAC-of-user-id draws before the opening, sequence numbers
   after), advances `serving` at the admit rate, exchanges tokens for access tokens.
3. **Admission controller:** a feedback loop (section 6.1) that sets the admit rate from concurrent
   shoppers and the hold endpoint's latency.
4. **Inventory service:** the only writer of seats and holds; one atomic statement per hold.
5. **Order service:** runs the hold → authorize → convert → capture saga (section 6.4).
6. **Sweeper:** returns expired holds and publishes the change; correctness does not depend on it.

```mermaid
sequenceDiagram
    participant F as Fan
    participant E as Edge
    participant W as Waiting room
    participant I as Inventory service
    participant DB as Inventory DB
    participant O as Order service
    participant P as PSP
    F->>W: join queue before 10:00
    W-->>F: signed queue token
    Note over W: HMAC draws per user act as the shuffle, then FIFO
    loop every 15 s
        F->>E: GET queue status
        E-->>F: serving value from CDN cache
    end
    F->>W: admission with queue token
    W-->>F: access token, 15 min
    F->>E: POST hold with access token and Idempotency-Key
    E->>I: token verified at edge
    I->>DB: UPDATE seats set HELD where AVAILABLE or expired
    DB-->>I: 2 rows updated of 2
    I-->>F: 201 hold, expires in 8 min
    F->>O: POST order with hold and Idempotency-Key
    O->>DB: hold ACTIVE to PAYING, extend expiry
    O->>P: authorize amount, key = order id
    P-->>O: authorized
    O->>DB: one txn: seats HELD to SOLD, hold CONVERTED, order CONFIRMED
    O->>P: capture
    O-->>F: 201 confirmed, tickets issued async
```

## 6. Deep dives

### 6.1 The virtual waiting room: admission control and fairness

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Autoscale + rate limit (429) | scale the origin, reject the excess | no new component | autoscaling reacts in minutes, the spike lasts seconds; 429s cause retry storms; whoever retries fastest (bots) wins | steady traffic |
| FIFO by arrival time | number = arrival order | simple, understandable | rewards arriving at 09:59:59.9, i.e. bots and fast networks | after the opening |
| Randomized pre-queue, then FIFO | everyone who joins before open gets a pseudorandom number HMAC(onsale_secret, user_id) in [0, 1); later arrivals get 1, 2, 3, ... | removes the incentive to hammer at T−1 s | must explain randomness to users | **flash onsales** |
| Registration/lottery ahead (verified fans) | demand registers days ahead; invitations sized to supply | cuts load and bots before the day; strongest fairness | a product and policy decision; longer lead time | mega tours |

**Choice: randomized pre-queue + FIFO, with an optional registration step for the largest tours.**
Three mechanisms make it robust:

- **State in the token, not the server.** The signed queue token carries the user's number, and a
  pre-open number is a keyed hash of the user id, so the only shared state is one value per onsale
  (`serving`), a HyperLogLog count and the late-arrival hash. If Redis
  restarts, users keep their numbers; the waiting room restarts from the last published serving
  value.
- **Everything the crowd reads is identical and cacheable.** One status document per onsale, 2 s CDN
  TTL: 133k polls/s become a few origin requests per second. The stampede protections of
  [`caching`](../caching/) (`stampede.hpp`: request coalescing at the CDN) apply as is.
- **The admit rate is a feedback loop.** Start at $\lambda = L/W = 28$/s. Every 5 s, if hold p99 <
  300 ms and concurrent shoppers < $L$, add 2 admits/s; if p99 > 500 ms or DB CPU > 70%, halve the
  rate (additive increase, multiplicative decrease, as in TCP congestion control). This is admission control from
  [`reliability`](../reliability/) section 6 applied before the request exists, so the origin never
  enters the congestion-collapse region measured in [`metastable.hpp`](../reliability/metastable.hpp).

**Tell people early.** `remaining_estimate` = unsold + held seats, but part of it is already spoken
for. In the status above, the 5,000 shoppers inside will buy 5,000 × 0.8 × 2.5 = 10,000 of the
20,000 remaining seats, so only the next 10,000 / 2.5 / 0.8 = 5,000 people in the queue still have a
chance. In general, a fan whose position exceeds `remaining / 2.5 / 0.8 - shoppers_inside` is very
unlikely to buy; show it. 1.9M people leaving early is a feature for them and for your edge bill.

### 6.2 Seat holds with a TTL, without double sale

**Problem.** "Is A-12-7 free? Then mark it held" is a check-then-act. Under READ COMMITTED or
snapshot isolation two transactions can both see it free: the lost update and write-skew rows of the
[`anomalies.hpp`](../databases/anomalies.hpp) table.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| `SELECT ... FOR UPDATE` then `UPDATE` | lock rows, check in app, write | explicit, any logic | 2 round trips with locks held across app latency; deadlocks on overlapping multi-seat holds | complex rules per seat |
| **One conditional `UPDATE`** | `UPDATE ... WHERE status = 'AVAILABLE'`; count rows | atomic, row locks held microseconds, works under READ COMMITTED | logic must fit in a `WHERE` | **the default** |
| Optimistic version column | read versions, `UPDATE ... WHERE version = ?` | no locks while the user thinks | many retries when everyone wants the same seats | low contention |
| Redis `SET seat NX PX` per seat | the hold lives in Redis with a TTL | very fast, TTL native | two sources of truth; a Redis failover can lose holds → double sale unless the DB re-checks at sale | a pre-filter only |

**Choice: one conditional statement, all-or-nothing, with lazy expiry.**

```sql
BEGIN;
UPDATE seats
   SET status = 'HELD', hold_id = :hold, hold_expires = now() + interval '8 minutes',
       version = version + 1
 WHERE event_id = :event
   AND seat_id = ANY(:seats)               -- sorted ids; lock explicitly in this order if needed
   AND (status = 'AVAILABLE' OR (status = 'HELD' AND hold_expires < now()));
-- if rows_updated <> cardinality(:seats): ROLLBACK and return 409 with the unavailable seats
INSERT INTO holds (...) VALUES (...);      -- the partial unique index allows one active hold per user
COMMIT;
```

- **Why it is correct:** each row is re-checked under its row lock by the `WHERE` clause (the "one
  atomic statement" fix that is never red in the [`databases`](../databases/) section 5 table;
  question 18 of its interview check is this exact pattern). Two fans racing for A-12-8: one updates it, the other
  re-evaluates the predicate after the first commits and finds `HELD`.
- **All-or-nothing:** a hold for 4 seats either takes 4 or rolls back; the client gets the exact
  unavailable seats and the new map version.
- **Deadlocks:** two holds over overlapping seat sets can lock in different orders; always lock in
  sorted `seat_id` order (or `SELECT ... ORDER BY seat_id FOR UPDATE` first). A deadlock needs a
  circle, someone who holds a later seat and waits for an earlier one, and sorted order never does
  that; it is the cycle [`twopl.hpp`](../databases/twopl.hpp) detects otherwise.
- **Lazy expiry:** an expired hold counts as available in the predicate itself, so a slow sweeper
  never blocks sales; the sweeper only tidies rows and publishes seat-map changes. The `holds` row
  needs the same treatment: the transaction first runs `UPDATE holds SET status = 'EXPIRED' WHERE
  event_id = :event AND user_id = :user AND status = 'ACTIVE' AND expires_at < now()`, otherwise
  the `one_active_hold` index would lock a fan out until the sweeper catches up.

**The TTL is an economic parameter.** The 20% of admits who do not buy (section 2's 80% conversion)
abandon their holds, and each abandoned hold locks its seats for the full TTL. By Little's law again,
locked seats = seats locked per second × how long each stays locked:

```math
28\ \tfrac{\text{admits}}{\text{s}} \times 2.5\ \text{seats} \times 0.2\ \text{abandon} \times 600\text{ s} = 8{,}400\text{ seats} \quad (17\%\text{ of the house})
```

With an 8-minute hold it is 6,720; with 5 minutes 4,200. The formula needs a sale that outlasts the
TTL: admits take 28 × 2.5 = 70 seats/s, so after 714 s all 50,000 seats are sold or held. A
20-minute TTL never reaches 16,800; it locks the 14 × 714 = 10,000 seats of everyone who abandons,
20% of the house, until those holds expire. Use a short TTL during flash sales, release on explicit
cancel and on page exit, and **extend** the hold only when payment starts (section 6.4).

### 6.3 Hot inventory rows: general admission and "best available"

**Problem.** GA has no seat identity; the naive model is one counter row per event (`remaining`).
Every purchase updates the same row, and a row lock is held until commit (including the WAL flush),
so one hot row serializes all buyers: roughly $1/t_{\text{lock}}$, about 1,000 updates/s at ~1 ms per
transaction, fewer with replication waits. Through the waiting room you need ~85/s for one show, but
a festival with 200k tickets and a higher admit rate, or a platform that sells many GA events from
one row each, approaches that ceiling, and `contention.hpp` shows throughput falling as hot rows shrink.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Single counter row | `UPDATE inv SET remaining = remaining - :n WHERE event = ? AND remaining >= :n` | trivially correct | ~1k/s ceiling; all buyers queue on one lock | small events |
| Bucketed counters | N rows of `remaining`; pick a random bucket, fall back to others when empty | ~N x throughput | the last tickets are scattered (scan buckets); "sold out" needs a sum | high-rate GA |
| Pre-generated ticket rows + `SKIP LOCKED` | `SELECT ticket_no FROM ga_tickets WHERE status = 'AVAILABLE' LIMIT :n FOR UPDATE SKIP LOCKED`, then update them | no single hot row; each ticket has identity (barcode) | more rows (200k is still tiny); index scan cost | **GA default** |
| Redis `DECRBY` gate (Lua) + DB record | Redis decides fast, DB records asynchronously | 100k+ ops/s | Redis failover can oversell unless DB also enforces; reconciliation | pre-filter for extreme rates |
| Batch the requests | collect requests for 10 ms, apply one `UPDATE` for the batch | one lock per batch | added latency, batch failure semantics | very high single-SKU rates |

**Choice: pre-generated ticket rows with `SKIP LOCKED`** (PostgreSQL 9.5+, MySQL 8.0+): concurrent
buyers skip each other's locked rows instead of queueing, every ticket already has an identity for
barcode issuance, and the hold logic is the same as seats (status + expiry). For "best available" in
reserved seating, the service picks candidates from the cached bitmap (contiguous seats in the best
section), then runs the conditional `UPDATE` of 6.2; on conflict it picks the next block. If a single
SKU ever needs more than a few thousand holds/s, put a Redis counter in front as a **gate that can only
say no** (it rejects when its count hits zero); the database's conditional write still decides every
sale, and a reconciliation job compares the two. This is the hot-key toolbox of
[`partitioning`](../partitioning/) section 8 (split the key) applied to a write-hot row.

### 6.4 The hold-to-payment race

**Problem.** The hold expires at 10:14:00; the PSP authorizes at 10:14:02; meanwhile another fan held
and bought the seat. Charging the first fan for a seat they cannot get is the bug.

| Option | How it works | Pros | Cons | Use when |
|---|---|---|---|---|
| Long TTL | 20-minute holds | fewer races | locks inventory (6.2 math: 10,000 seats, 20% of the house, until the holds expire) | low-demand events |
| Charge, then convert | capture payment, then mark seats sold | simple | race above → refunds, angry fans | never in flash sales |
| Extend on payment start | hold → `PAYING`, expiry + 5 min, guarded by hold version | closes the common race | a crashed payment holds seats 5 min longer | **part of the choice** |
| Authorize → convert → capture | authorization reserves funds; convert hold in one DB txn; capture only if converted, else void | no money moves for a seat you can't deliver | two PSP calls | **the choice** |

**Choice: extend on payment start, then authorize → convert → capture**, an orchestrated saga with
the holds before the pivot exactly as in [`architecture/saga.hpp`](../architecture/saga.hpp):

```sql
-- convert: succeeds only if this hold still owns every seat
UPDATE seats SET status = 'SOLD', order_id = :order
 WHERE event_id = :event AND hold_id = :hold AND status = 'HELD';   -- must equal seat count
UPDATE holds SET status = 'CONVERTED' WHERE hold_id = :hold AND status = 'PAYING' AND version = :v;
INSERT INTO orders (..., hold_id) ...;                                -- UNIQUE(hold_id): converts once
```

Every PSP call carries an idempotency key derived from the order id, so a retried authorize or
capture is the same operation ([`idempotency.hpp`](../api_design/idempotency.hpp)). **The extension
must touch the seat rows, not just the hold row:** the lazy-expiry predicate of 6.2 reads
`seats.hold_expires`, so "hold → `PAYING`, expiry + 5 min" is one transaction that also runs
`UPDATE seats SET hold_expires = now() + interval '5 minutes' WHERE hold_id = :hold AND status =
'HELD' AND hold_expires > now()` and requires it to match every seat; extending only `holds` would
let another fan's hold reclaim seats mid-payment. If the conversion
matches fewer rows than seats, void the authorization: the fan sees "your hold expired", no money
moved. The order's state machine and the outbox ([`messaging/outbox.hpp`](../messaging/outbox.hpp))
trigger ticket issuance and email exactly once from the committed state. Multi-step payments,
pay-later and reconciliation are deepened in [`26-hotel-reservation.md`](26-hotel-reservation.md).

## 7. Scaling and evolution

| Growth | What breaks | Fix |
|---|---|---|
| 10x crowd (20M for a stadium tour of 40 dates) | edge request budget, waiting-room joins, bots | one queue per onsale with a selector for dates; registration ahead to size invitations; edge compute for token checks |
| Many mega onsales at 10:00 | shared DB and services | a cell per mega onsale ([`architecture`](../architecture/) `cells.hpp`): dedicated inventory shard, Redis and booking pool; the rest of the catalogue in shared cells |
| 10x events overall | catalogue and order volume (still GBs) | shard by `event_id`; orders by `user_id` with a global index on `event_id` |
| Global onsales | latency for distant fans | edge and waiting room global; inventory for an event homed in one region (single writer, no multi-master on seats) |
| Resale, transfers | ticket identity and ownership | tickets as first-class rows with ownership history and rotating barcodes |

The inventory core never needs to be large; what scales is the edge and the number of isolated cells.

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| Origin overload despite queue | hold p99, DB CPU | controller halves the admit rate; shed seat-map refreshes before holds | slower admission, no errors for admitted users |
| Redis (waiting room) restart | health check | numbers are in signed tokens; restore `serving` from its last durable checkpoint | status pauses seconds |
| Inventory DB primary failover | replication health | synchronous replica, RPO 0; pause admissions; extend active holds by the outage length | a minute of "please wait" |
| PSP slow or down | auth latency, error rate | holds in `PAYING` extended; circuit breaker ([`resilience.hpp`](../reliability/resilience.hpp)); pause admissions so seats aren't held by people who cannot pay | checkout waits |
| Sweeper stops | expired-hold backlog | lazy expiry keeps sales correct; alert on backlog | stale seat map |
| Retry storm from clients | request rate per token | idempotency keys; jittered client retries; per-token rate limits | none |
| Bot surge at open | edge bot scores, ASN spikes | block/challenge at the edge; queue tokens bound to device and account | humans unaffected |
| Double sale bug | reconciliation: any seat with two orders | page; freeze event; refund later order | the SLO you must never miss |

## 9. Security, privacy and abuse

- **Bots and scalpers** are the main adversary: they buy to resell. Layer defences: registration with
  verified accounts before big onsales, device attestation and bot scoring at the edge, challenges on
  suspicious joins, per-account/card/address limits enforced in the database (a unique index on
  `(event, payment fingerprint)` beats an app check), velocity rules. In the US the BOTS Act (2016)
  makes circumventing purchase limits with bots illegal, which gives you a legal lever, not a
  technical one.
- **Token theft and sharing:** access tokens are short-lived and bound to user and device; one active
  hold per token.
- **Ticket fraud:** rotating, time-based barcodes and identity-bound tickets reduce screenshot resale
  and counterfeits.
- **Privacy:** minimal PII in queue and hold paths (ids only); payment data stays with the PSP (tokens).
- **Abuse of holds:** holding seats to block others (one active hold per user, short TTL, account
  reputation).

## 10. Observability and SLOs

| SLI | SLO | Why |
|---|---|---|
| Seats sold twice / GA sold beyond capacity | 0 (reconciliation every minute during onsales) | the invariant |
| Hold latency for admitted users | p99 < 500 ms | fairness inside the room |
| Hold success rate | tracked, not an SLO (conflicts are normal) | spot seat-map staleness |
| Waiting room availability | 99.99% during onsale | the front door |
| Admission order inversions (pairs of people let in in the wrong order, as a share of all pairs) | < 0.1% | fairness |
| Queue status staleness | < 5 s | trust |
| Time to sell out, conversion per admit | dashboards | tune $L$, TTL, admit rate |

Run a dedicated "onsale war room" dashboard: admit rate, concurrent shoppers, hold p99, DB CPU and
lock waits, PSP latency, bot block rate, remaining inventory. Load-test each mega onsale's cell
ahead of time with recorded traffic shapes ([`observability`](../observability/) for burn-rate
alerts: errors now ÷ errors the SLO allows).

## 11. Cost

Assumed prices (approximate, list): CDN \$0.085/GB egress and \$1 per million HTTPS requests; WAF/bot
management \$0.60 per million requests inspected; 8-vCPU VM \$0.35/h; managed Redis node \$0.40/h;
database node \$1.00/h.

**One mega onsale (15 minutes):**

| Item | Arithmetic | ≈ \$ |
|---|---|---|
| First page loads | 1 TB x \$0.085/GB | 85 |
| Status polls | 133k/s x 900 s = 120M x \$1/M | 120 |
| All edge requests through WAF/bot scoring | 1.6M/s peak, say 400M in total x \$0.60/M | 240 |
| Origin for 5,000 shoppers | already part of the baseline fleet | 0 |
| **Total burst** | | **≈ 450** |

**Without the waiting room** you would need an origin able to serve 1.6M req/s for minutes: at
~2,000 dynamic req/s per 8-vCPU server, that is 800 servers. Pre-scaled for the morning (3 h) every
onsale day, 800 x \$0.35 x 3 h = \$840 per onsale, and it still fails, because the inventory rows,
not the web tier, are the bottleneck.

**Baseline monthly platform:** 40 API/service VMs x \$255 = \$10,200; 6 inventory DB nodes x \$730 =
\$4,380 plus 2 dedicated mega-onsale cells kept warm (\$4,400); Redis 6 x \$292 = \$1,750; CDN for
normal browsing ~\$5,000. **Total ≈ \$26,000/month.** The cost lever is the waiting room itself:
it converts an origin capacity problem into a cheap, elastic edge problem.

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | Seat holds, payment, no double booking | Flash sale as the problem; fairness; hold TTL | Demand ≫ supply as a product reality: registration, randomized pre-queue, early "sold out" messaging |
| Data & storage | SQL with `FOR UPDATE` | One atomic conditional `UPDATE`, lazy expiry, `SKIP LOCKED`, per-event partition | Redis only as a gate that can say no; reconciliation as an SLO; why seat inventory never goes multi-master |
| Scaling | Autoscaling, caching | Waiting room with Little's law admit rate, CDN-cached status | Admission as a feedback controller; a cell per mega onsale; edge-enforced tokens |
| Failure handling | Retries | Idempotent holds/orders, hold extension, PSP breaker | Saga with authorize → convert → capture; stateless queue via signed tokens; pause-and-extend playbooks |
| Cost / operability | Server counts | War-room dashboard, load tests | Edge vs origin cost math; TTL as an economic parameter (seat-minutes) |
| Evolution | More events | Resale, transfers | Ticket identity and anti-fraud as the long-term platform; legal and PR constraints in the design |

Principal-only insights:

- **You are designing a rationing system.** 2M people, 20k orders: the design's job is to disappoint
  99% of users fairly, quickly and cheaply. Randomizing early arrivals and telling people early are
  design features, not UX polish.
- **Make the crowd's reads identical.** A per-user queue position needs per-user state and per-user
  requests; a global serving value plus a number in a signed token makes the crowd's polling one
  cacheable document.
- **Admission rate is derived from the origin, never from demand.** $\lambda = L/W$, then closed-loop
  control on latency. Autoscaling is the wrong tool for a spike that lasts seconds.
- **Isolate the blast radius.** A mega onsale gets its own cell so a famous tour cannot take down every
  other event's checkout, which is how flash sales become company-wide incidents.
- **Randomization moves the bot incentive from speed to identity count.** Once arriving at T−1 s
  stops helping, the winning strategy becomes holding 10,000 accounts and taking 10,000 draws: of 2M
  draws 25,000 win, so they buy about 10,000 × 25,000 / 2,000,000 = 125 admissions. The
  random pre-queue is only fair when paired with something scarce per human: verified
  registration, a payment-instrument fingerprint unique per event, phone or device attestation.
  Say what the attacker will do next after your mechanism works.
- **Hold TTL and per-account limits are business parameters with measurable cost.** Seat-minutes locked
  by abandoned holds and bot-held inventory are what the business feels; instrument them.

## 13. Common mistakes and red flags

- Scaling the web tier for 1.6M req/s instead of gating admission.
- "Check availability, then insert a booking" under READ COMMITTED: double sale by construction.
- Redis `SETNX` as the source of truth for seats.
- A per-user queue position that every client polls from the origin.
- A sweeper that must run for sales to be correct (no lazy expiry).
- Charging before confirming the seats; no idempotency on holds and orders.
- One counter row for a large GA event with no plan for contention.
- Ignoring bots, or "rate limit by IP" as the whole answer.

## 14. Follow-up questions

1. Why randomize the pre-open roster instead of strict arrival order?
   <details><summary>Answer</summary>

   Arrival order before the opening rewards whoever can hit the endpoint at exactly the right
   millisecond: bots, scripts and low-latency networks. Randomizing everyone who joined in the
   pre-open window removes the incentive to hammer at T−1 s and spreads join load over 30 minutes.
   After the opening, FIFO by arrival is fair and intuitive.

   </details>

2. How does a client know its position without asking the server?
   <details><summary>Answer</summary>

   Its number is inside its signed queue token; the server publishes one global `serving` value
   and the admit rate in a CDN-cached document. Position = (number − serving) x pre-open count for a pre-open draw,
   number − serving after; wait = position / rate.
   The client can't forge a better number because the token is HMAC-signed.

   </details>

3. Two fans select overlapping seats (A1–A4 and A3–A6) at the same moment. Walk through it.
   <details><summary>Answer</summary>

   Both run the conditional `UPDATE` over sorted seat ids. Locks are taken in the same order, so the
   second waits on A3 instead of deadlocking. The first commits 4 rows; the second re-evaluates
   A3 and A4, finds `HELD`, updates only A5–A6 (2 of 4 rows), rolls back, and returns 409 listing A3
   and A4 with the new seat-map version.

   </details>

4. Why not hold seats in Redis with a TTL and write to the DB only at purchase?
   <details><summary>Answer</summary>

   It splits the source of truth. A Redis failover with async replication can lose recent holds, and
   two users then "own" one seat until purchase, where the DB must re-check anyway. Holds are ~85
   writes/s: the database handles them easily. Use Redis as a pre-filter only if a measurement shows
   you need it.

   </details>

5. How do you pick the hold TTL?
   <details><summary>Answer</summary>

   From the payment-flow duration distribution (p95 of time from hold to pay) and the cost of locked
   seats: admit rate x seats per hold x abandon rate x TTL. At 28/s, 2.5 seats, 20% abandon (the
   complement of 80% conversion), a 10-minute TTL locks 8,400 seats; 5 minutes 4,200. Use a short
   TTL, extend on payment start, release on cancel.

   </details>

6. The PSP has a 20-minute outage mid-onsale. What do you do?
   <details><summary>Answer</summary>

   Open the circuit breaker on payments, pause admissions (admitting more people only creates holds
   that cannot convert), extend existing holds by the outage length so admitted users don't lose
   seats, show a clear status message, and resume admissions slowly when the PSP recovers. If you
   have a second PSP, fail over authorizations to it.

   </details>

7. How do you detect and stop bots without blocking real fans?
   <details><summary>Answer</summary>

   Move the fight before the sale: verified registration, account age and history, invitation codes.
   At the edge: device attestation, behaviour scoring, challenges only for suspicious traffic, limits
   per account, card and address enforced as unique constraints. Measure false positives with
   challenge pass rates and support tickets.

   </details>

8. How would you show near-real-time seat availability to 5,000 shoppers?
   <details><summary>Answer</summary>

   A 6.25 KB bitmap per event in a cache, rebuilt from CDC every second, plus SSE deltas (seat id +
   new status) to admitted clients. The map may be a second stale; the hold's conditional `UPDATE` is
   the truth and returns the fresh version on conflict.

   </details>

9. Ticket sales for a GA festival: 200k tickets, admit rate 500/s. Does a counter row work?
   <details><summary>Answer</summary>

   500 admits/s x ~1.2 attempts ≈ 600 updates/s on one row: near the ~1,000/s ceiling of a hot row
   with commit inside the lock, with no headroom. Use pre-generated ticket rows with `SKIP LOCKED`
   (or 16 bucketed counters for ~16x headroom).

   </details>

10. How do you prove after the onsale that nothing was sold twice?
    <details><summary>Answer</summary>

    Unique constraints make the invariant structural (`orders.hold_id UNIQUE`, one `order_id` per
    seat row). Then a reconciliation job joins seats, orders, tickets and PSP captures: every SOLD
    seat has exactly one confirmed order, every capture maps to one order, GA sold ≤ capacity. Run it
    every minute during onsales and alert on any mismatch.

    </details>

### Variants to practice

1. **Seats are also sold by venue box offices that must keep selling for up to 10 minutes when their
   network link is down.**

   <details><summary>What changes</summary>

   The single conditional `UPDATE` on the event's shard (6.2) cannot run offline, so a box office
   cannot share seats with the online sale. Use escrow: give each box office an exclusive block of
   seats (or a GA quantity) ahead of time, sold locally and reconciled later, the bounded-counter
   idea from the CRDT literature ([`replication`](../replication/) section 11) and the same block
   allocation as the URL shortener's counter blocks. Online inventory is the remainder, and unsold
   escrow is pulled back by a conditional transfer when the box office is online, so every seat
   always has exactly one seller. The cost is stranded inventory: size each escrow for a 10-minute
   outage at that box office's peak rate, not for the whole day.

   </details>

2. **A buyer may hold at most 6 tickets across all 40 dates of a tour, and each date is its own event
   shard or cell.**

   <details><summary>What changes</summary>

   The per-account limit is today a constraint inside one event's shard (the unique index on
   `(event, payment fingerprint)` of section 9); across 40 shards it becomes a cross-shard
   check-then-act. Add a per-user quota row in a user-sharded table and make it the first step of
   the saga ([`architecture`](../architecture/) section 6):
   `UPDATE quota SET held = held + :n WHERE user_id = :u AND held + sold + :n <= 6`, then the seat
   hold of 6.2, with a compensating release if the seat hold fails. The quota reservation needs the
   same TTL and lazy expiry as the seat hold, or an abandoned hold locks the fan out of the whole
   tour. It costs one single-row write per hold (~85/s per onsale), but every onsale cell now
   depends on that table, so it must meet the waiting room's availability target.

   </details>

3. **The largest tours replace the queue with a lottery: 5 M fans register over a week for 50,000
   seats, and winners get 24 hours to buy.**

   <details><summary>What changes</summary>

   The flash crowd disappears (the waiting room of 6.1 becomes a registration form), so the hard
   parts become a draw that is provably fair and identity. Commit to the random seed by publishing
   its hash before registration closes and reveal it afterwards, so anyone can recompute the
   winners, and dedupe registrants by verified phone, card fingerprint or device, since section 12
   notes that randomisation moves the bot incentive to account count ([`security`](../security/)).
   The hold TTL becomes a 24-hour purchase window, and the seat-minutes economics of 6.2 now apply
   at the scale of a day: unredeemed windows lock seats for 24 hours, so plan second-chance draws
   sized from the measured redemption rate. Inventory load spreads over a day, and the database
   barely notices.

   </details>

4. **A theatre forbids leaving a single empty seat between sold or held seats in a row (the
   orphan-seat rule).**

   <details><summary>What changes</summary>

   Section 6.2's per-seat conditional `UPDATE` is no longer enough, because the rule spans
   neighbouring seats: two fans holding A-3–A-4 and A-6–A-7 concurrently each see a valid row, and
   together they orphan A-5, the write-skew anomaly of [`databases`](../databases/) section 5. The
   hold must lock the row segment it validates (`SELECT ... FOR UPDATE` over the row's seats in seat
   order, the first row of the 6.2 table) or run under serializable isolation, which turns the
   conflict into an abort and a retry. Lock scope grows from 2 seats to a row of ~30, so popular
   rows serialise, harmless at ~85 holds/s but a reason for best-available to prefer whole-row
   blocks. The rule also applies when holds expire or are released, because releasing A-4 alone
   between two sold seats orphans it.

   </details>

## 15. Real-world references

- **Ticketmaster, "Taylor Swift | The Eras Tour Onsale Explained"** (Ticketmaster business blog,
  November 2022): over 3.5 million people pre-registered for Verified Fan; about 1.5 million were
  sent codes, sized from history (~40% of invitees buy, ~3 tickets each: the conversion arithmetic
  of section 2); bots and fans without codes still drove 3.5 billion total system requests, 4x the
  previous peak; Ticketmaster slowed or postponed parts of the sale and estimated ~15% of site
  interactions had issues. The lesson: registration sized admission correctly, but uninvited
  traffic must be rejected cheaply at the edge, not by the origin. The episode led to a US Senate
  Judiciary Committee hearing in January 2023.
- **AWS, "Virtual Waiting Room on AWS"** (AWS Solutions, 2021): an open-source reference
  implementation of a waiting room with serving counters, signed tokens and edge-cached status, the
  pattern in section 6.1.
- **Cloudflare Waiting Room** (Cloudflare blog; offered free to COVID-19 vaccine-registration sites under
  "Project Fair Shot", 2021): a waiting room run at the edge, the same admission-at-the-edge idea.
- **Shopify Engineering, "Surviving Flashes of High-Write Traffic Using Scriptable Load Balancers"**
  (2017–2018): Lua in the load balancer to queue and throttle checkout during flash sales.
- **PostgreSQL documentation, `SELECT ... FOR UPDATE SKIP LOCKED`** (added in 9.5, 2016): the
  queue-claiming primitive used in section 6.3; MySQL 8.0 added the same clause.
- **Flexcoin and Poloniex (2014)**: check-then-act races drained balances; the
  [`databases`](../databases/) case study is the same bug class as double-selling a seat.
- **US Better Online Ticket Sales (BOTS) Act** (2016): outlaws circumventing ticket purchase limits
  with bots.
- **Kleppmann, *Designing Data-Intensive Applications*** (O'Reilly, 2017), chapter 7: write skew and
  phantoms with the meeting-room booking example, materialized in [`anomalies.hpp`](../databases/anomalies.hpp).
- Related designs: [`26-hotel-reservation.md`](26-hotel-reservation.md) (multi-night inventory,
  overbooking, payments), [`02-rate-limiter.md`](02-rate-limiter.md), [`17-payment-system.md`](17-payment-system.md).
